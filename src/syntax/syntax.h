// tree-sitter integration (Helix's model): grammar shared libraries are
// compiled per language at build time and loaded at runtime; parsing is
// incremental — edits fold into the tree via ts_tree_edit plus a reparse
// that reads the document through a callback (no full-text copy).

#pragma once

#include <cstddef>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "document/document.h"
#include "platform/dynamic_library.h"

#include <tree_sitter/api.h>

namespace otter::log {
class Logger;
}

namespace otter::syntax {

enum class Error_code {
  grammar_not_found, // no built-in grammar and no loadable shared library
  symbol_missing,    // the library lacks tree_sitter_<lang>
  abi_incompatible,  // tree-sitter language ABI does not match
  parser_failed,     // ts_parser_new / set_language / parse failed
};

struct Error {
  Error_code code = Error_code::grammar_not_found;
  std::string language;
  std::string detail;
};

template <class T> using Result = std::expected<T, Error>;

std::string message(const Error &error);

// Statically linked grammar registry (GENERATED from the grammar manifest,
// xmake/packages/grammar_manifest.lua); nullptr when the language is not
// compiled in.
const TSLanguage *builtin_grammar(std::string_view name);

// Extension -> language map from the same manifest (empty when the
// grammars are not compiled in).
const std::vector<std::pair<std::string_view, std::string_view>> &
builtin_extension_map();

// Runtime-loaded grammar: grammars/<name>.so exporting
// const TSLanguage *tree_sitter_<name>(). Search order:
// $OTTER_GRAMMAR_DIR, <exe dir>/grammars, ./grammars.
class Grammar {
public:
  Grammar() = default;
  ~Grammar();

  Grammar(const Grammar &) = delete;
  Grammar &operator=(const Grammar &) = delete;

  // An error when the library, the symbol, or a compatible ABI version is
  // missing (Helix degrades to plain text in that case — so do we).
  [[nodiscard]] Result<void> load(std::string_view name);

  const TSLanguage *language() const { return language_; }

  // True when the language was dlopen'd through the engine-owned fallback
  // handle: opening another language closes that handle, and a parser still
  // pointing into the closed library would run freed code. Built-ins and
  // registry languages live for the process, so only this shape blocks
  // Syntax_engine::park.
  bool from_shared_library() const { return handle_ != nullptr; }

private:
  void *handle_ = nullptr;
  const TSLanguage *language_ = nullptr;
};

// One colored byte range: scope is the query capture name ("keyword",
// "string.fenced", ...). Spans from highlight_spans are sorted and
// non-overlapping.
struct Span {
  std::size_t start_byte = 0;
  std::size_t end_byte = 0;
  std::string_view scope;
};

// Incremental parse state for one document.
class Syntax_engine {
  static const otter::log::Logger log_;

public:
  Syntax_engine() = default;
  ~Syntax_engine();

  Syntax_engine(const Syntax_engine &) = delete;
  Syntax_engine &operator=(const Syntax_engine &) = delete;

  // Full parse; an error when the grammar is unavailable (engine
  // inactive) or the parser cannot be created.
  [[nodiscard]] Result<void> open(std::string_view lang,
                                  const document::Document &doc);
  void close();

  bool active() const {
    return parser_ != nullptr && (tree_ != nullptr || windowed_);
  }

  // -- per-Tab park/resume cache -------------------------------------------
  // Move the active parse into the LRU cache keyed by `key` (the App's
  // Tab::id). No-op when the engine is inactive or `doc` streams — a
  // streaming document's window state is tied to the viewport that built it,
  // and a dlopen-fallback grammar must not outlive its library handle. Heap
  // documents over 8 MiB are refused, and the cache holds at most four
  // entries within an aggregate 16 MiB of document bytes (oldest evicted
  // first), so the cache is memory-bounded.
  void park(std::uint64_t key, const document::Document &doc);

  // Restore the entry parked for `key` when the document's revision and the
  // language still match: tree, parser, query, query source, capture names,
  // generation and span memoization swap back in as pointer moves (zero
  // copy), so a switch-back neither reparses nor re-runs the query. False —
  // and the entry dropped — when the key is unknown, the revision moved (a
  // background edit landed while the tab was parked: the parked tree would
  // lie about the buffer) or the language changed (the parked tree speaks a
  // different grammar than the extension now selects).
  [[nodiscard]] bool resume(std::uint64_t key, const document::Document &doc,
                            std::string_view lang);

  // Drop the entry parked for `key`; false when there was none (the dying
  // buffer's tree must not survive its tab).
  bool evict(std::uint64_t key);

  // Full parse invocations since construction (open, consume and
  // ensure_window funnel through parse(); the test seam reads the counter).
  [[nodiscard]] std::uint64_t parse_count() const { return parse_count_; }
  // Wall time spent inside ts_parser_parse over this engine's lifetime.
  // OTTER_RENDER_STATS prints it: a per-keystroke incremental reparse of a
  // large heap document is the remaining edit-path cost.
  [[nodiscard]] std::uint64_t parse_ns() const { return parse_ns_; }

  // Entries currently parked.
  [[nodiscard]] std::size_t cached() const { return entries_.size(); }

  // Fold one document change into the tree: ts_tree_edit + reparse.
  void consume(const document::Change &change, const document::Document &doc);

  // Deferred reparse for large documents. An incremental parse at this size
  // costs 10-40 ms, so paying it per keystroke makes a fast typist the
  // largest CPU consumer in the editor. Above kDeferredParseBytes consume()
  // only records where the tree went stale; highlight_spans then serves the
  // text BEFORE that point (an edit never changes earlier bytes) and stays
  // blank after it, until the App calls service_reparse once typing pauses —
  // one full parse per burst instead of one per key. Small documents keep
  // the immediate incremental path.
  static constexpr std::size_t kDeferredParseBytes = 256 * 1024;
  [[nodiscard]] bool stale() const { return stale_; }
  // First byte offset whose highlighting the stale tree can no longer
  // vouch for (kNoLimit when not stale).
  static constexpr std::size_t kNoLimit = static_cast<std::size_t>(-1);
  [[nodiscard]] std::size_t stale_from() const { return stale_from_; }
  // Reparse from scratch when stale; no-op otherwise. Returns true when a
  // parse actually ran (the caller schedules a redraw).
  bool service_reparse(const document::Document &doc);

  // Streaming documents parse only a window around the viewport (a whole-
  // file parse of a 1GB buffer is not an option). Called once per frame
  // before highlight_spans; re-windows (full window parse) only when the
  // visible byte range leaves the current window.
  void ensure_window(std::size_t first_byte, std::size_t last_byte,
                     const document::Document &doc);

  // Byte range of the root node (== document span while healthy).
  std::pair<std::size_t, std::size_t> root_range() const;

  // Highlight spans for [from, to) from the tree + highlights.scm query.
  // Empty when parsing or the query is inactive. Memoized: unchanged trees
  // are served from a cached over-fetched range, so wheel scrolling does
  // not re-run the query.
  std::vector<Span> highlight_spans(std::size_t from, std::size_t to);

private:
  bool load_query(std::string_view lang);
  TSTree *parse(const document::Document &doc, TSTree *old);
  void rebuild_span_cache(std::size_t from, std::size_t to);

  // One parked parse: the live engine's state moved out wholesale when its
  // tab switched away. No cursor — the engine's single cursor_ is reused
  // across trees (rebuild_span_cache rebinds it per exec), and the language
  // rides in the parser, so the grammar need not move.
  struct Parked {
    std::uint64_t tab_id = 0;
    std::uint64_t revision = 0;
    std::string lang;
    TSTree *tree = nullptr;
    TSParser *parser = nullptr;
    TSQuery *query = nullptr;
    // must outlive `query` (the pattern source the query indexes into)
    std::string query_source;
    // capture names are query-owned and live as long as `query`
    std::vector<std::string_view> capture_names;
    bool windowed = false;
    bool window_valid = false;
    std::size_t window_start_byte = 0;
    std::size_t window_end_byte = 0;
    std::size_t generation = 0;
    std::size_t span_gen = 0;
    std::size_t span_from = 0;
    std::size_t span_to = 0;
    std::size_t doc_bytes = 0; // for the aggregate-bytes eviction cap
    std::vector<Span> span_cache;

    Parked() = default;
    // The tree/parser/query are owned: free them on the way out (eviction,
    // a failed resume, the engine's dtor), and hand them over pointer-null
    // on the way in/out so the live engine and the entry never share one.
    void free_state() {
      if (tree)
        ts_tree_delete(tree);
      if (parser)
        ts_parser_delete(parser);
      if (query)
        ts_query_delete(query);
    }
    ~Parked() { free_state(); }
    Parked(const Parked &) = delete;
    Parked &operator=(const Parked &) = delete;
    Parked(Parked &&other) noexcept
        : tab_id(other.tab_id), revision(other.revision),
          lang(std::move(other.lang)), tree(std::exchange(other.tree, nullptr)),
          parser(std::exchange(other.parser, nullptr)),
          query(std::exchange(other.query, nullptr)),
          query_source(std::move(other.query_source)),
          capture_names(std::move(other.capture_names)),
          windowed(other.windowed), window_valid(other.window_valid),
          window_start_byte(other.window_start_byte),
          window_end_byte(other.window_end_byte), generation(other.generation),
          span_gen(other.span_gen), span_from(other.span_from),
          span_to(other.span_to), doc_bytes(other.doc_bytes),
          span_cache(std::move(other.span_cache)) {}
    Parked &operator=(Parked &&other) noexcept {
      if (this != &other) {
        // the target may own a still-live entry: free it before the
        // overwrite (vector::erase moves through the tail this way)
        free_state();
        tab_id = other.tab_id;
        revision = other.revision;
        lang = std::move(other.lang);
        tree = std::exchange(other.tree, nullptr);
        parser = std::exchange(other.parser, nullptr);
        query = std::exchange(other.query, nullptr);
        query_source = std::move(other.query_source);
        capture_names = std::move(other.capture_names);
        windowed = other.windowed;
        window_valid = other.window_valid;
        window_start_byte = other.window_start_byte;
        window_end_byte = other.window_end_byte;
        generation = other.generation;
        span_gen = other.span_gen;
        span_from = other.span_from;
        span_to = other.span_to;
        doc_bytes = other.doc_bytes;
        span_cache = std::move(other.span_cache);
      }
      return *this;
    }
  };

  // LRU: back = newest (park appends, the depth cap pops the front).
  std::vector<Parked> entries_;
  std::size_t parked_bytes_ = 0; // sum of entries_ doc_bytes
  // The language of the active parse (park stamps it into the entry).
  std::string open_lang_;
  std::uint64_t parse_count_ = 0;
  std::uint64_t parse_ns_ = 0;
  Grammar grammar_;
  TSParser *parser_ = nullptr;
  TSTree *tree_ = nullptr;
  TSQuery *query_ = nullptr;
  TSQueryCursor *cursor_ = nullptr;
  std::string query_source_; // must outlive the TSQuery
  // Windowed parsing (streaming documents). window_valid_ means tree_ was
  // parsed over [window_start_byte_, window_end_byte_); an edit outside
  // that range drops the tree and the next ensure_window reparses.
  bool windowed_ = false;
  bool window_valid_ = false;
  std::size_t window_start_byte_ = 0;
  std::size_t window_end_byte_ = 0;
  // Capture names are query-owned and live as long as query_; collected
  // once per query instead of per frame.
  std::vector<std::string_view> capture_names_;
  // Languages already reported as lacking a highlight query: one warning
  // per language per session, however many documents open.
  std::unordered_set<std::string> warned_languages_;
  // Span cache: valid while generation_ == span_gen_ and the requested
  // range falls inside [span_from_, span_to_). generation_ bumps on every
  // tree change (edit, close, reopen).
  std::size_t generation_ = 1;
  std::size_t span_gen_ = 0;
  std::size_t span_from_ = 0;
  std::size_t span_to_ = 0;
  std::vector<Span> span_cache_;
  // A deferred-reparse tree: edits arrived but the parse has not run yet, so
  // offsets at or past stale_from_ predate them (see kDeferredParseBytes).
  bool stale_ = false;
  std::size_t stale_from_ = kNoLimit;
};

// File extension -> language id ("" = no grammar). Built-in table for now;
// the languages.toml equivalent comes with more languages.
std::string_view language_for_path(std::string_view path);

// -- runtime languages (spec §2) -------------------------------------------
// Languages registered while the editor runs (otter.language.register):
// grammars compiled by the script engine from a user checkout. The
// registry owns the TSLanguage pointer AND the loaded Dynamic_library
// forever — a parser keeps pointers into its grammar, so the library can
// never be unloaded under a live engine. Replacements keep the previous
// handle open too (retired): whether any parser still references the old
// language is unknowable cheaply, and dlopen's refcount makes holding it
// free.
class Language_registry {
  static const otter::log::Logger log_;

public:
  // The process-wide registry: the builtin side is generated data with
  // process scope, and the script engine's compile completions must land
  // on whatever engine instance opens the language next.
  static Language_registry &instance();

  Language_registry(const Language_registry &) = delete;
  Language_registry &operator=(const Language_registry &) = delete;

  // Registers (or replaces) a runtime language. The ABI version of
  // `language` must sit inside the compatible range — an out-of-range
  // version is rejected (Error_code::abi_incompatible) and nothing is
  // stored. Replacement warns (ruling 11's later-wins) and every
  // extension that moves from another runtime language warns too.
  [[nodiscard]] Result<void>
  register_runtime(std::string name, const TSLanguage *language,
                   std::vector<std::string> extensions,
                   std::string highlights_path,
                   platform::Dynamic_library handle);

  // One runtime language's entry, nullptr when the name is unknown.
  struct Runtime_language {
    std::string name;
    const TSLanguage *language = nullptr;
    std::vector<std::string> extensions; // dot-less ("hosts", not ".hosts")
    std::string highlights;              // file path, empty = none
  };
  const Runtime_language *find(std::string_view name) const;

  // The runtime extension -> language mapping, consulted by
  // language_for_path BEFORE the built-in table (a runtime registration
  // is by definition the later one; ruling 11: later wins). Empty when
  // the extension is unknown.
  std::string_view language_for_extension(std::string_view extension) const;

private:
  Language_registry() = default;

  struct Entry {
    Runtime_language language;
    platform::Dynamic_library library; // held open for the process lifetime
  };
  std::unordered_map<std::string, Entry> languages_;
  // Handles of replaced registrations: kept open (see the class comment).
  std::vector<platform::Dynamic_library> retired_;
  std::unordered_map<std::string, std::string> extension_to_language_;
};

} // namespace otter::syntax

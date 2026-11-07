// tree-sitter integration (Helix's model): grammar shared libraries are
// compiled per language at build time and loaded at runtime; parsing is
// incremental — edits fold into the tree via ts_tree_edit plus a reparse
// that reads the document through a callback (no full-text copy).

#pragma once

#include <cstddef>
#include <expected>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "document/document.h"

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

  // Fold one document change into the tree: ts_tree_edit + reparse.
  void consume(const document::Change &change, const document::Document &doc);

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
  // Span cache: valid while generation_ == span_gen_ and the requested
  // range falls inside [span_from_, span_to_). generation_ bumps on every
  // tree change (edit, close, reopen).
  std::size_t generation_ = 1;
  std::size_t span_gen_ = 0;
  std::size_t span_from_ = 0;
  std::size_t span_to_ = 0;
  std::vector<Span> span_cache_;
};

// File extension -> language id ("" = no grammar). Built-in table for now;
// the languages.toml equivalent comes with more languages.
std::string_view language_for_path(std::string_view path);

} // namespace otter::syntax

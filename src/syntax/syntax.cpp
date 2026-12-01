#include "syntax/syntax.h"

#include "log/log.h"
#include "platform/config.h"

// The dynamic-loading path is POSIX-only; Windows builds compile but stay
// embedded-grammar-only (the registry compiled into the binary).
#ifndef _WIN32
#include <dlfcn.h>
#endif

#include <chrono>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace otter::syntax {

const otter::log::Logger Syntax_engine::log_;
const otter::log::Logger Language_registry::log_;

namespace {

// tree-sitter addresses bytes with uint32_t; this is its coordinate ceiling.
constexpr std::size_t kTsOffsetLimit = 0xFFFFFFFFull;

// Park-cache bounds. A parked entry holds a full tree (in practice a few
// times the source bytes for C-like grammars), so the cap is on DOCUMENT
// bytes: 8 MiB per entry, four entries, 16 MiB aggregate — the worst case
// stays bounded (~160 MiB of tree with adversarial content) while typical
// code tabs (sub-MiB) cost at most a few tens of MiB.
constexpr std::size_t kPark_max_doc_bytes = 8 * 1024 * 1024;
constexpr std::size_t kPark_max_entries = 4;
constexpr std::size_t kPark_max_total_doc_bytes = 16 * 1024 * 1024;

#ifndef _WIN32
void *lib_open(const std::filesystem::path &path) {
  return dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
}
void *lib_sym(void *handle, const char *name) { return dlsym(handle, name); }
void lib_close(void *handle) { dlclose(handle); }
#else
// Windows stays embedded-grammar-only for now; the path type keeps the
// call site platform-neutral (wchar_t on Windows, char elsewhere).
void *lib_open(const std::filesystem::path &) { return nullptr; }
void *lib_sym(void *, const char *) { return nullptr; }
void lib_close(void *) {}
#endif

// The tail every runtime lookup shares: the executable's directory, then
// the working directory (a deleted cwd keeps the exe root serving).
void push_runtime_tails(std::vector<std::filesystem::path> &roots) {
  if (auto exe_dir = platform::executable_dir(); !exe_dir.empty())
    roots.push_back(std::move(exe_dir));
  // a deleted cwd makes current_path throw; the other roots still serve
  std::error_code cwd_ec;
  const auto cwd = std::filesystem::current_path(cwd_ec);
  if (!cwd_ec)
    roots.push_back(cwd);
}

// Search roots for the grammar-library lookup: an env-var override, then
// the shared tail. (The query lookup spells its own head — the resource
// root sits between the env escape and this tail.)
std::vector<std::filesystem::path> candidate_roots(const char *env_name) {
  std::vector<std::filesystem::path> roots;
  if (auto env = platform::env_var(env_name))
    roots.emplace_back(*env);
  push_runtime_tails(roots);
  return roots;
}

std::optional<std::filesystem::path> find_runtime_query(std::string_view lang) {
  // 1. The OTTER_RUNTIME_DIR dev escape redirects the whole lookup
  //    (dev tooling points it at a repo runtime checkout; it wins when
  //    the file exists — a miss falls through to the roots below).
  if (auto env = platform::env_var("OTTER_RUNTIME_DIR")) {
    const auto f = std::filesystem::path(*env) / "runtime" / "queries" / lang /
                   "highlights.scm";
    if (std::filesystem::exists(f))
      return f;
  }
  // 2. The install-time resource root (asset-ownership B): an installed
  //    layout keeps queries/ at the resource root, NOT under runtime/.
  //    Consulted only when OTTER_RESOURCE_DIR set — a dev tree falls
  //    through to the runtime/queries search below.
  if (const auto root = platform::resource_dir(); !root.empty()) {
    const auto f = root / "queries" / lang / "highlights.scm";
    if (std::filesystem::exists(f))
      return f;
  }
  // 3. The executable's directory, then the working directory — the
  //    same tail candidate_roots appends (the env head is the escape
  //    handled in step 1, so it is not repeated here).
  std::vector<std::filesystem::path> roots;
  push_runtime_tails(roots);
  for (const auto &root : roots) {
    const auto f = root / "runtime" / "queries" / lang / "highlights.scm";
    if (std::filesystem::exists(f))
      return f;
  }
  return std::nullopt;
}

void *open_grammar_lib(std::string_view name) {
  const std::string rel = "grammars/lib" + std::string(name) + ".so";
  const std::string plain = "grammars/" + std::string(name) + ".so";

  for (const auto &dir : candidate_roots("OTTER_GRAMMAR_DIR")) {
    for (const std::string &file : {rel, plain}) {
      const auto full = dir / file;
      if (std::filesystem::exists(full)) {
        if (void *h = lib_open(full))
          return h;
      }
    }
  }
  return nullptr;
}

bool compatible(const TSLanguage *language) {
  const int version = ts_language_abi_version(language);
  return version <= TREE_SITTER_LANGUAGE_VERSION &&
         version >= TREE_SITTER_MIN_COMPATIBLE_LANGUAGE_VERSION;
}

} // namespace

Grammar::~Grammar() {
  if (handle_)
    lib_close(handle_);
}

std::string message(const Error &error) {
  std::string out;
  switch (error.code) {
  case Error_code::grammar_not_found:
    out = "no grammar for '" + error.language + "'";
    break;
  case Error_code::symbol_missing:
    out = "grammar library for '" + error.language +
          "' lacks the tree_sitter entry point";
    break;
  case Error_code::abi_incompatible:
    out = "grammar for '" + error.language + "' has an incompatible ABI";
    break;
  case Error_code::parser_failed:
    out = "parser setup failed for '" + error.language + "'";
    break;
  }
  if (!error.detail.empty())
    out += ": " + error.detail;
  return out;
}

Result<void> Grammar::load(std::string_view name) {
  // a reload replaces the previous grammar: drop its dlopen handle (and
  // stale language) before anything else can fail and leave it dangling
  if (handle_) {
    lib_close(handle_);
    handle_ = nullptr;
  }
  language_ = nullptr;
  const std::string lang(name);

  // Runtime languages first: the explicit otter.language.register
  // registration is the freshest one and was ABI-checked at registration
  // (a registration named like a built-in overrides it — ruling 11's
  // later-wins). The registry holds its own dlopen handle, so nothing to
  // open here.
  if (const auto *runtime = Language_registry::instance().find(lang)) {
    language_ = runtime->language;
    return {};
  }

  // Embedded grammars next (default mode); the shared-library path below
  // is the fallback for languages not compiled in.
  bool builtin_incompatible = false;
  if (const TSLanguage *builtin = builtin_grammar(name)) {
    if (compatible(builtin)) {
      language_ = builtin;
      return {};
    }
    builtin_incompatible = true;
  }

  handle_ = open_grammar_lib(name);
  if (!handle_) {
    if (builtin_incompatible)
      return std::unexpected(
          Error{Error_code::abi_incompatible, lang, "built-in grammar"});
    return std::unexpected(Error{Error_code::grammar_not_found, lang, {}});
  }

  const std::string symbol = "tree_sitter_" + lang;
  void *sym = lib_sym(handle_, symbol.c_str());
  if (!sym) {
    lib_close(handle_);
    handle_ = nullptr;
    return std::unexpected(Error{Error_code::symbol_missing, lang, symbol});
  }
  language_ = reinterpret_cast<const TSLanguage *(*)()>(sym)();

  if (!compatible(language_)) {
    language_ = nullptr;
    lib_close(handle_);
    handle_ = nullptr;
    return std::unexpected(Error{Error_code::abi_incompatible, lang, {}});
  }
  return {};
}

Syntax_engine::~Syntax_engine() {
  close();
  if (cursor_)
    ts_query_cursor_delete(cursor_);
  if (query_)
    ts_query_delete(query_);
  if (parser_)
    ts_parser_delete(parser_);
}

Result<void> Syntax_engine::open(std::string_view lang,
                                 const document::Document &doc) {
  close();
  // park() stamps the entry's language from this: resume checks it against
  // the freshly computed language of the path being opened.
  open_lang_ = std::string(lang);
  // close() drops the tree and query but keeps the parser for reuse; a new
  // language needs its own parser, so the old one must go first
  if (parser_) {
    ts_parser_delete(parser_);
    parser_ = nullptr;
  }
  if (auto loaded = grammar_.load(lang); !loaded)
    return loaded;

  parser_ = ts_parser_new();
  if (parser_ == nullptr)
    return std::unexpected(
        Error{Error_code::parser_failed, std::string(lang), "ts_parser_new"});
  if (!ts_parser_set_language(parser_, grammar_.language())) {
    ts_parser_delete(parser_);
    parser_ = nullptr;
    return std::unexpected(Error{Error_code::parser_failed, std::string(lang),
                                 "ts_parser_set_language"});
  }
  if (doc.streaming()) {
    // No whole-file parse: the first draw's ensure_window parses the
    // viewport window instead.
    windowed_ = true;
    window_valid_ = false;
    load_query(lang); // optional: highlighting degrades alone
    return {};
  }
  tree_ = parse(doc, nullptr);
  load_query(lang); // optional: highlighting degrades alone
  if (!active())
    return std::unexpected(
        Error{Error_code::parser_failed, std::string(lang), "parse"});
  return {};
}

void Syntax_engine::close() {
  if (tree_) {
    ts_tree_delete(tree_);
    tree_ = nullptr;
  }
  if (query_) {
    ts_query_delete(query_);
    query_ = nullptr;
  }
  capture_names_.clear();
  windowed_ = false;
  window_valid_ = false;
  stale_ = false;
  window_start_byte_ = 0;
  window_end_byte_ = 0;
  ++generation_; // cached spans belonged to the old tree/query
}

// -- per-Tab park/resume cache ----------------------------------------------

void Syntax_engine::park(std::uint64_t key, const document::Document &doc) {
  // Only a healthy live parse can park: an engine that cannot highlight
  // cannot promise anything on resume either.
  if (!active())
    return;
  // A streaming document's window is tied to the viewport that built it; its
  // resume would serve a window of the wrong bytes. Per-document bound: the
  // tree of a huge buffer is not worth caching.
  if (doc.streaming() || doc.byte_length() > kPark_max_doc_bytes)
    return;
  // A fallback grammar's dlopen handle is engine-owned and closed by the
  // next open of a DIFFERENT language; a parked parser would then run freed
  // code on resume. Built-ins and registry languages live for the process.
  if (grammar_.from_shared_library())
    return;

  // Re-parking one key replaces the old entry: a parked tab cannot edit (the
  // change listener folds only the ACTIVE tab), so the old entry is a peer
  // snapshot of a live parse, not a stale one.
  for (auto it = entries_.begin(); it != entries_.end(); ++it)
    if (it->tab_id == key) {
      parked_bytes_ -= it->doc_bytes;
      entries_.erase(it);
      break;
    }
  // Capacity: depth first, then the aggregate document bytes, both evicting
  // the oldest entry until the newcomer fits.
  while (!entries_.empty() &&
         (entries_.size() >= kPark_max_entries ||
          parked_bytes_ + doc.byte_length() > kPark_max_total_doc_bytes)) {
    parked_bytes_ -= entries_.front().doc_bytes;
    entries_.erase(entries_.begin());
  }

  Parked entry;
  entry.tab_id = key;
  entry.revision = doc.revision();
  entry.lang = open_lang_;
  // Pointer moves, zero copy: the parse survives the switch wholesale.
  entry.tree = std::exchange(tree_, nullptr);
  entry.parser = std::exchange(parser_, nullptr);
  entry.query = std::exchange(query_, nullptr);
  entry.query_source = std::move(query_source_);
  entry.capture_names = std::move(capture_names_);
  entry.windowed = windowed_;
  entry.window_valid = window_valid_;
  entry.window_start_byte = window_start_byte_;
  entry.window_end_byte = window_end_byte_;
  entry.generation = generation_;
  entry.span_gen = span_gen_;
  entry.span_from = span_from_;
  entry.span_to = span_to_;
  entry.doc_bytes = doc.byte_length();
  entry.span_cache = std::move(span_cache_);
  parked_bytes_ += entry.doc_bytes;
  entries_.push_back(std::move(entry));
}

bool Syntax_engine::resume(std::uint64_t key, const document::Document &doc,
                           std::string_view lang) {
  const auto found =
      std::find_if(entries_.begin(), entries_.end(),
                   [&key](const Parked &e) { return e.tab_id == key; });
  if (found == entries_.end())
    return false;
  if (found->revision != doc.revision() || found->lang != lang) {
    // The parked tree would lie about the buffer (an edit landed while the
    // tab was parked) or speak the wrong grammar (the extension changed) —
    // the entry is dropped and the caller cold-opens.
    entries_.erase(found);
    return false;
  }
  // Swap the parse back in: pointer moves, zero copy. The entry leaves the
  // cache — the live engine owns the state again, and a later park moves it
  // right back. generation_ rides with the entry, so the span memoization
  // (generation_ == span_gen_ over the cached range) survives the detour
  // and a switch-back does not re-run the query.
  tree_ = std::exchange(found->tree, nullptr);
  parser_ = std::exchange(found->parser, nullptr);
  query_ = std::exchange(found->query, nullptr);
  query_source_ = std::move(found->query_source);
  capture_names_ = std::move(found->capture_names);
  windowed_ = found->windowed;
  window_valid_ = found->window_valid;
  window_start_byte_ = found->window_start_byte;
  window_end_byte_ = found->window_end_byte;
  generation_ = found->generation;
  span_gen_ = found->span_gen;
  span_from_ = found->span_from;
  span_to_ = found->span_to;
  span_cache_ = std::move(found->span_cache);
  open_lang_ = found->lang;
  parked_bytes_ -= found->doc_bytes;
  entries_.erase(found);
  return true;
}

bool Syntax_engine::evict(std::uint64_t key) {
  const auto found =
      std::find_if(entries_.begin(), entries_.end(),
                   [&key](const Parked &e) { return e.tab_id == key; });
  if (found == entries_.end())
    return false;
  parked_bytes_ -= found->doc_bytes;
  entries_.erase(found);
  return true;
}

void Syntax_engine::consume(const document::Change &c,
                            const document::Document &doc) {
  if (!active())
    return;
  // Large documents (heap or streamed): defer the reparse to
  // service_reparse (one parse per typing burst, not one per keystroke — an
  // incremental parse at this size is 10-40 ms). Bytes before the edit are
  // unchanged, so highlighting up to that point stays valid; offsets at or
  // past it do not, and the draw path clips there.
  if (doc.byte_length() > kDeferredParseBytes) {
    // An already-stale tree keeps the EARLIEST point it can no longer vouch
    // for (later edits only shrink the valid prefix).
    stale_from_ =
        stale_ ? std::min(stale_from_, c.byte_offset) : c.byte_offset;
    stale_ = true;
    return;
  }

  if (windowed_) {
    // Windowed trees only know their window. An edit after it leaves the
    // parsed bytes untouched; an edit before or across it shifts/breaks
    // them and the next ensure_window reparses. An edit inside is folded
    // in-place; the byte window stays fixed (the margins absorb the shift).
    if (!window_valid_ || tree_ == nullptr)
      return;
    const std::size_t change_end = c.byte_offset + c.old_len;
    if (c.byte_offset >= window_end_byte_)
      return;
    if (c.byte_offset < window_start_byte_ || change_end > window_end_byte_ ||
        window_end_byte_ > doc.byte_length()) {
      ts_tree_delete(tree_);
      tree_ = nullptr;
      window_valid_ = false;
      ++generation_;
      return;
    }
  }

  // Points: rows + byte columns (exactly what the document provides). A
  // windowed tree is offset by its window start; the whole-document tree
  // (base 0) is unchanged.
  const std::size_t base = windowed_ ? window_start_byte_ : 0;
  const auto base_lc = windowed_ ? doc.offset_to_line_col(window_start_byte_)
                                 : std::pair<std::size_t, std::size_t>{0, 0};
  const auto tree_point = [&](std::size_t row, std::size_t col) -> TSPoint {
    return {static_cast<uint32_t>(row - base_lc.first),
            static_cast<uint32_t>(row == base_lc.first ? col - base_lc.second
                                                       : col)};
  };
  const auto start = doc.offset_to_line_col(c.byte_offset);
  const TSPoint start_point = tree_point(start.first, start.second);
  TSPoint old_end = start_point;
  TSPoint new_end = start_point;
  if (c.kind == document::Change::Kind::insert) {
    const auto p = doc.offset_to_line_col(c.byte_offset + c.new_len);
    new_end = tree_point(p.first, p.second);
  } else {
    old_end = tree_point(c.old_end_line, c.old_end_col);
  }

  // tree-sitter addresses bytes with uint32_t. A windowed tree's start and
  // old end are provably inside its window (checked above), but an insert
  // can push the new end past the ceiling — a mapped insert larger than the
  // window, or any edit in a whole-document tree (base 0) once the document
  // exceeds 4 GiB. A wrapped coordinate silently corrupts the tree, so fail
  // closed: a windowed engine reparses on the next ensure_window, while a
  // whole-document one stays inactive until reopen. The document cannot be
  // split across trees because every node lives in one coordinate space.
  const std::size_t rel_start = c.byte_offset - base;
  const std::size_t rel_old_end = c.byte_offset + c.old_len - base;
  const std::size_t rel_new_end = c.byte_offset + c.new_len - base;
  if (rel_start > kTsOffsetLimit || rel_old_end > kTsOffsetLimit ||
      rel_new_end > kTsOffsetLimit) {
    ts_tree_delete(tree_);
    tree_ = nullptr;
    window_valid_ = false;
    ++generation_;
    return;
  }

  const TSInputEdit edit{
      static_cast<uint32_t>(rel_start),
      static_cast<uint32_t>(rel_old_end),
      static_cast<uint32_t>(rel_new_end),
      start_point,
      old_end,
      new_end,
  };
  ts_tree_edit(tree_, &edit);

  TSTree *next = parse(doc, tree_);
  ts_tree_delete(tree_);
  tree_ = next;
  ++generation_;
}

TSTree *Syntax_engine::parse(const document::Document &doc, TSTree *old) {
  // Counts every parse request (open/consume/ensure_window funnel here),
  // including the fail-closed early return below.
  ++parse_count_;
  // tree-sitter's byte coordinates are uint32_t, so a whole-document tree
  // over a heap document larger than that would be parsed with wrapped
  // offsets. Fail closed: load() then reports parser_failed and edits delete
  // the tree through consume's coordinate guard. Windowed trees are bounded
  // by ensure_window and are not affected.
  if (!windowed_ && doc.byte_length() > kTsOffsetLimit)
    return nullptr;
  // Read callback: a stable view into the mapped/heap leaf — no copy. The
  // pointer only has to live until the next callback (synchronous parse).
  // Windowed trees are parsed in window-relative coordinates (see
  // ensure_window), so the read offset is rebased onto the document here.
  struct Payload {
    const document::Document *doc;
    std::size_t base;
  } payload{&doc, windowed_ ? window_start_byte_ : 0};

  const auto read = [](void *p, uint32_t byte_index, TSPoint,
                       uint32_t *bytes_read) -> const char * {
    const auto *pl = static_cast<Payload *>(p);
    const std::string_view view = pl->doc->view_at(pl->base + byte_index);
    *bytes_read = static_cast<uint32_t>(view.size());
    return view.empty() ? "" : view.data();
  };

  TSInput input{&payload, read, TSInputEncodingUTF8};
  const auto parse_begin = std::chrono::steady_clock::now();
  TSTree *parsed = ts_parser_parse(parser_, old, input);
  parse_ns_ += static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now() - parse_begin)
          .count());
  return parsed;
}

bool Syntax_engine::service_reparse(const document::Document &doc) {
  if (!stale_ || parser_ == nullptr || query_ == nullptr)
    return false;
  if (windowed_) {
    // A windowed tree is cheap to rebuild around the viewport; drop it and
    // let the next ensure_window parse the current window. The draw path
    // only calls ensure_window while !stale_, so this is the service point.
    stale_ = false;
    window_valid_ = false;
    if (tree_ != nullptr) {
      ts_tree_delete(tree_);
      tree_ = nullptr;
    }
    ++generation_;
    return true;
  }
  TSTree *next = parse(doc, nullptr);
  if (next == nullptr) {
    // Fail closed: keep the old tree but stop claiming it is current.
    return false;
  }
  stale_ = false;
  if (tree_ != nullptr)
    ts_tree_delete(tree_);
  tree_ = next;
  ++generation_;
  return true;
}

void Syntax_engine::ensure_window(std::size_t first_byte, std::size_t last_byte,
                                  const document::Document &doc) {
  if (stale_)
    return; // the draw path must not parse mid-typing (see consume)
  if (!windowed_ || parser_ == nullptr || !query_)
    return;
  if (window_valid_ && tree_ != nullptr && first_byte >= window_start_byte_ &&
      last_byte <= window_end_byte_)
    return;

  // Window margin. A streamed document's window is reparsed whole when the
  // viewport leaves it, so the total parse CPU for a long scroll is
  // independent of this value (cost per window x windows = distance);
  // the margin decides the WORST-CASE HITCH and how often it happens.
  // Measured on a 68 MB file, worst draw per re-window: 1 MiB 240-380 ms,
  // 256 KiB 86-91 ms, 128 KiB 40-51 ms, 64 KiB 24-32 ms, 32 KiB ~10 ms,
  // 16 KiB 7.4-7.9 ms — one 120 Hz budget, so scrolling never misses the
  // pace. The cost is parser context at the leading edge: a construct
  // starting before the window is parsed without its header. The window is
  // snapped out to a whole line when that costs at most one margin; a single
  // line longer than the margin starts mid-line on purpose (parsing it whole
  // would stall the frame). The query reports only spans inside the window,
  // so visible rows keep their highlighting; only a multi-screen construct
  // that begins before the window can lose a little precision.
  constexpr std::size_t kMargin = 16 * 1024; // bytes around the viewport
  const std::size_t length = doc.byte_length();
  std::size_t start = first_byte > kMargin ? first_byte - kMargin : 0;
  std::size_t end = std::min(length, last_byte + kMargin);
  // Whole lines at the boundaries (statements parse better); EOF ends at
  // the document end. A single line longer than the margin must not grow
  // the window past it: parsing a multi-GiB line would stall the frame.
  const std::size_t line_start =
      doc.byte_offset_of_line(doc.offset_to_line_col(start).first);
  if (start - line_start <= kMargin)
    start = line_start;
  const std::size_t end_line = doc.offset_to_line_col(end).first;
  const std::size_t next_line = doc.line_exists(end_line + 1)
                                    ? doc.byte_offset_of_line(end_line + 1)
                                    : length;
  if (next_line - end <= kMargin)
    end = next_line;
  if (end <= start) {
    window_valid_ = false;
    return;
  }
  // A window longer than tree-sitter's uint32 byte coordinates cannot be
  // represented; the margins keep real windows far below that.
  if (end - start > 0xFFFFFFFFull) {
    window_valid_ = false;
    return;
  }

  if (tree_ != nullptr) {
    ts_tree_delete(tree_);
    tree_ = nullptr;
  }
  // Rebase the window onto its start: positions become rows/byte-columns
  // relative to window_start_byte_. A viewport past 4 GiB then still fits
  // tree-sitter's uint32 coordinates, and parse() maps byte 0 back onto the
  // document offset.
  std::uint32_t rows = 0;
  std::size_t last_row_start = start;
  doc.for_each_span(start, end, [&](std::size_t off, std::string_view chunk) {
    rows += static_cast<std::uint32_t>(
        std::count(chunk.begin(), chunk.end(), '\n'));
    if (const auto nl = chunk.rfind('\n'); nl != std::string_view::npos)
      last_row_start = off + nl + 1;
    return true;
  });
  const TSRange range{
      TSPoint{0, 0},
      TSPoint{rows, static_cast<std::uint32_t>(end - last_row_start)}, 0,
      static_cast<std::uint32_t>(end - start)};
  if (!ts_parser_set_included_ranges(parser_, &range, 1)) {
    window_valid_ = false;
    return;
  }
  window_start_byte_ = start;
  window_end_byte_ = end;
  tree_ = parse(doc, nullptr);
  window_valid_ = tree_ != nullptr;
  ++generation_;
}

std::pair<std::size_t, std::size_t> Syntax_engine::root_range() const {
  if (!tree_)
    return {0, 0};
  const TSNode root = ts_tree_root_node(tree_);
  // Windowed trees are window-relative; report document offsets.
  const std::size_t base = windowed_ ? window_start_byte_ : 0;
  return {base + ts_node_start_byte(root), base + ts_node_end_byte(root)};
}

bool Syntax_engine::load_query(std::string_view lang) {
  // A runtime-registered language carries its query path in the registry
  // (the explicit registration is authoritative: an empty highlights
  // entry stays empty — no fall-through to the shipped queries). Built-in
  // and dlopen'd languages keep the shipped runtime/queries search.
  std::optional<std::filesystem::path> path;
  if (const auto *runtime = Language_registry::instance().find(lang))
    path = runtime->highlights.empty()
               ? std::nullopt
               : std::optional<std::filesystem::path>(runtime->highlights);
  else
    path = find_runtime_query(lang);
  if (!path) {
    // Once per language per session: every document of an unsupported
    // language opens through here, and the absence is not news.
    if (warned_languages_.insert(std::string(lang)).second)
      log_.warning("syntax: no highlight query for {}", lang);
    return false;
  }
  std::ifstream in(*path);
  if (!in) {
    log_.warning("syntax: cannot read {}", path->string());
    return false;
  }
  std::ostringstream buffer;
  buffer << in.rdbuf();
  query_source_ = buffer.str();

  uint32_t err_offset = 0;
  TSQueryError err_type = TSQueryErrorNone;
  query_ = ts_query_new(grammar_.language(), query_source_.c_str(),
                        static_cast<uint32_t>(query_source_.size()),
                        &err_offset, &err_type);
  if (!query_) {
    log_.warning("syntax: {} highlight query failed (type {}, offset {})", lang,
                 static_cast<int>(err_type), err_offset);
    return false;
  }

  // capture names are query-owned; collect them once instead of per frame
  const uint32_t captures = ts_query_capture_count(query_);
  capture_names_.clear();
  capture_names_.reserve(captures);
  for (uint32_t i = 0; i < captures; ++i) {
    uint32_t len = 0;
    const char *nm = ts_query_capture_name_for_id(query_, i, &len);
    capture_names_.emplace_back(nm, len);
  }
  return true;
}

std::vector<Span> Syntax_engine::highlight_spans(std::size_t from,
                                                 std::size_t to) {
  if (!query_ || !tree_ || from >= to)
    return {};
  // A stale tree (deferred reparse) still vouches for bytes BEFORE the first
  // edit of the burst: those never change, so the visible screen keeps its
  // colors while the user types further down. Past that point the spans are
  // dropped rather than shifted.
  if (stale_) {
    to = std::min(to, stale_from_);
    if (from >= to)
      return {};
  }
  const std::size_t base = windowed_ ? window_start_byte_ : 0;
  if (windowed_) {
    from = std::max(from, window_start_byte_);
    to = std::min(to, window_end_byte_);
    if (from >= to)
      return {};
  }
  // Tree coordinates are window-relative; the cache is kept in that space.
  const std::size_t tree_from = from - base;
  const std::size_t tree_to = to - base;

  // memoized with over-fetch: while the tree is unchanged (wheel ticks,
  // window events), a request inside the cached range is a slice, not a
  // query re-run
  if (generation_ != span_gen_ || tree_from < span_from_ ||
      tree_to > span_to_) {
    constexpr std::size_t kMargin = 1024; // bytes beyond the view
    const std::size_t tree_end = ts_node_end_byte(ts_tree_root_node(tree_));
    rebuild_span_cache(tree_from > kMargin ? tree_from - kMargin : 0,
                       std::min(tree_to + kMargin, tree_end));
    span_gen_ = generation_;
  }

  // clip the cached spans to the requested range
  std::vector<Span> out;
  for (const auto &s : span_cache_) {
    if (s.end_byte <= tree_from)
      continue;
    if (s.start_byte >= tree_to)
      break;
    out.push_back({std::max(s.start_byte, tree_from) + base,
                   std::min(s.end_byte, tree_to) + base, s.scope});
  }
  return out;
}

void Syntax_engine::rebuild_span_cache(std::size_t from, std::size_t to) {
  span_from_ = from;
  span_to_ = to;
  span_cache_.clear();
  if (from >= to)
    return;
  if (!cursor_)
    cursor_ = ts_query_cursor_new();
  ts_query_cursor_set_byte_range(cursor_, static_cast<uint32_t>(from),
                                 static_cast<uint32_t>(to));
  ts_query_cursor_exec(cursor_, query_, ts_tree_root_node(tree_));

  // last-write-wins style map over the range, then compress into spans.
  // The fill is a bulk store per capture (a per-byte assignment loop was a
  // measurable slice of the post-edit re-query cost); the LAST capture to
  // cover a byte wins, exactly as the element-wise version did.
  const std::size_t n = to - from;
  std::vector<int32_t> style(n, -1);
  TSQueryMatch match;
  while (ts_query_cursor_next_match(cursor_, &match)) {
    for (uint32_t c = 0; c < match.capture_count; ++c) {
      const TSNode node = match.captures[c].node;
      const auto s = std::max<uint32_t>(ts_node_start_byte(node),
                                        static_cast<uint32_t>(from));
      const auto e =
          std::min<uint32_t>(ts_node_end_byte(node), static_cast<uint32_t>(to));
      if (s >= e)
        continue;
      std::fill(style.begin() + (s - from), style.begin() + (e - from),
                static_cast<int32_t>(match.captures[c].index));
    }
  }
  for (std::size_t b = 0; b < n;) {
    if (style[b] < 0) {
      ++b;
      continue;
    }
    std::size_t e = b;
    while (e < n && style[e] == style[b])
      ++e;
    span_cache_.push_back({from + b, from + e,
                           capture_names_[static_cast<std::size_t>(style[b])]});
    b = e;
  }
}

std::string_view language_for_path(std::string_view path) {
  const auto dot = path.find_last_of('.');
  if (dot == std::string_view::npos)
    return {};
  const std::string_view ext = path.substr(dot + 1);
  // Runtime registrations first (ruling 11: the later one wins — a
  // runtime registration is by definition later than the built-in table).
  if (const std::string_view runtime =
          Language_registry::instance().language_for_extension(ext);
      !runtime.empty())
    return runtime;
  for (const auto &[extension, language] : builtin_extension_map())
    if (ext == extension)
      return language;
  return {};
}

// -- Language_registry ------------------------------------------------------

Language_registry &Language_registry::instance() {
  static Language_registry registry;
  return registry;
}

Result<void> Language_registry::register_runtime(
    std::string name, const TSLanguage *language,
    std::vector<std::string> extensions, std::string highlights_path,
    platform::Dynamic_library handle) {
  if (name.empty() || language == nullptr)
    return std::unexpected(
        Error{Error_code::parser_failed, name, "invalid registration"});
  // ABI gate: a language built against an incompatible tree-sitter would
  // read its parse tables out of bounds — the same check Grammar::load
  // applies to embedded and dlopen'd grammars.
  if (!compatible(language))
    return std::unexpected(
        Error{Error_code::abi_incompatible, name, "runtime language"});

  auto [slot, inserted] = languages_.try_emplace(std::move(name));
  Entry &entry = slot->second;
  if (inserted) {
    entry.language.name = slot->first;
  } else {
    log_.warning("syntax: runtime language '{}' replaced the previous "
                 "registration",
                 entry.language.name);
    // The old grammar stays open (parsers may still point into it); the
    // handle moves to the retired set, closed when the process exits.
    retired_.push_back(std::move(entry.library));
    // The previous registration's extension rows go before the new ones
    // are written, so a replacement that drops extensions leaves no
    // stale mappings behind.
    std::erase_if(extension_to_language_, [&slot](const auto &row) {
      return row.second == slot->first;
    });
    entry.language.extensions.clear();
  }
  entry.language.language = language;
  entry.language.extensions = std::move(extensions);
  entry.language.highlights = std::move(highlights_path);
  entry.library = std::move(handle);

  // Extension map: later-wins per extension, conflicts warn (ruling 11).
  for (const std::string &extension : entry.language.extensions) {
    if (extension.empty())
      continue;
    if (const auto existing = extension_to_language_.find(extension);
        existing != extension_to_language_.end() &&
        existing->second != slot->first)
      log_.warning("syntax: extension '{}' moved to runtime language '{}'",
                   extension, slot->first);
    extension_to_language_.insert_or_assign(extension, slot->first);
  }
  return {};
}

const Language_registry::Runtime_language *
Language_registry::find(std::string_view name) const {
  const auto found = languages_.find(std::string(name));
  return found == languages_.end() ? nullptr : &found->second.language;
}

std::string_view
Language_registry::language_for_extension(std::string_view extension) const {
  const auto found = extension_to_language_.find(std::string(extension));
  return found == extension_to_language_.end() ? std::string_view{}
                                               : found->second;
}

} // namespace otter::syntax

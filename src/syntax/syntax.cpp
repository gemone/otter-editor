#include "syntax/syntax.h"

#include "platform/config.h"

// The dynamic-loading path is POSIX-only; Windows builds compile but stay
// embedded-grammar-only (the registry compiled into the binary).
#ifndef _WIN32
#include <dlfcn.h>
#endif

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace otter::syntax {

namespace {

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

// Search roots shared by the query and grammar-library lookups: an env-var
// override, the executable's directory, then the working directory.
std::vector<std::filesystem::path> candidate_roots(const char *env_name) {
  std::vector<std::filesystem::path> roots;
  if (auto env = platform::env_var(env_name))
    roots.emplace_back(*env);
#ifndef _WIN32
  std::error_code ec;
  const auto exe = std::filesystem::canonical("/proc/self/exe", ec);
  if (!ec)
    roots.push_back(exe.parent_path());
#endif
  // a deleted cwd makes current_path throw; the other roots still serve
  std::error_code cwd_ec;
  const auto cwd = std::filesystem::current_path(cwd_ec);
  if (!cwd_ec)
    roots.push_back(cwd);
  return roots;
}

std::optional<std::filesystem::path> find_runtime_query(std::string_view lang) {
  for (const auto &root : candidate_roots("OTTER_RUNTIME_DIR")) {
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

  // Embedded grammars win (default mode); the shared-library path below is
  // the fallback for languages not compiled in.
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
  ++generation_; // cached spans belonged to the old tree/query
}

void Syntax_engine::consume(const document::Change &c,
                            const document::Document &doc) {
  if (!active())
    return;

  // Points: rows + byte columns (exactly what the document provides).
  const auto start = doc.offset_to_line_col(c.byte_offset);
  const TSPoint start_point{static_cast<uint32_t>(start.first),
                            static_cast<uint32_t>(start.second)};
  TSPoint old_end = start_point;
  TSPoint new_end = start_point;
  if (c.kind == document::Change::Kind::insert) {
    const auto p = doc.offset_to_line_col(c.byte_offset + c.new_len);
    new_end = {static_cast<uint32_t>(p.first), static_cast<uint32_t>(p.second)};
  } else {
    old_end = {static_cast<uint32_t>(c.old_end_line),
               static_cast<uint32_t>(c.old_end_col)};
  }

  const TSInputEdit edit{
      static_cast<uint32_t>(c.byte_offset),
      static_cast<uint32_t>(c.byte_offset + c.old_len),
      static_cast<uint32_t>(c.byte_offset + c.new_len),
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
  // Read callback: serve the rope in 4KB chunks — no full-text copy per
  // edit; the returned pointer only has to live until the next call.
  struct Payload {
    const document::Document *doc;
    std::string *chunk;
  } payload{&doc, &chunk_};

  const auto read = [](void *p, uint32_t byte_index, TSPoint,
                       uint32_t *bytes_read) -> const char * {
    auto *pl = static_cast<Payload *>(p);
    const std::size_t len = pl->doc->byte_length();
    if (byte_index >= len) {
      *bytes_read = 0;
      return "";
    }
    const std::size_t n = std::min<std::size_t>(4096, len - byte_index);
    pl->chunk->assign(pl->doc->text_in_range(byte_index, byte_index + n));
    *bytes_read = static_cast<uint32_t>(n);
    return pl->chunk->data();
  };

  TSInput input{&payload, read, TSInputEncodingUTF8};
  return ts_parser_parse(parser_, old, input);
}

std::pair<std::size_t, std::size_t> Syntax_engine::root_range() const {
  if (!tree_)
    return {0, 0};
  const TSNode root = ts_tree_root_node(tree_);
  return {ts_node_start_byte(root), ts_node_end_byte(root)};
}

bool Syntax_engine::load_query(std::string_view lang) {
  const auto path = find_runtime_query(lang);
  if (!path)
    return false;
  std::ifstream in(*path);
  if (!in)
    return false;
  std::ostringstream buffer;
  buffer << in.rdbuf();
  query_source_ = buffer.str();

  uint32_t err_offset = 0;
  TSQueryError err_type = TSQueryErrorNone;
  query_ = ts_query_new(grammar_.language(), query_source_.c_str(),
                        static_cast<uint32_t>(query_source_.size()),
                        &err_offset, &err_type);
  if (!query_)
    return false;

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

  // memoized with over-fetch: while the tree is unchanged (wheel ticks,
  // window events), a request inside the cached range is a slice, not a
  // query re-run
  if (generation_ != span_gen_ || from < span_from_ || to > span_to_) {
    constexpr std::size_t kMargin = 4096; // bytes beyond the view
    const std::size_t doc_end = ts_node_end_byte(ts_tree_root_node(tree_));
    rebuild_span_cache(from > kMargin ? from - kMargin : 0,
                       std::min(to + kMargin, doc_end));
    span_gen_ = generation_;
  }

  // clip the cached spans to the requested range
  std::vector<Span> out;
  for (const auto &s : span_cache_) {
    if (s.end_byte <= from)
      continue;
    if (s.start_byte >= to)
      break;
    out.push_back(
        {std::max(s.start_byte, from), std::min(s.end_byte, to), s.scope});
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

  // last-write-wins style map over the range, then compress into spans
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
      for (auto b = s; b < e; ++b)
        style[b - from] = static_cast<int32_t>(match.captures[c].index);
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
  for (const auto &[extension, language] : builtin_extension_map())
    if (ext == extension)
      return language;
  return {};
}

} // namespace otter::syntax

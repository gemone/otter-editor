#include "syntax/syntax.h"

#include <dlfcn.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace otter::syntax {

namespace {

std::string find_runtime_query(std::string_view lang) {
  std::vector<std::filesystem::path> roots;
  if (const char *env = std::getenv("OTTER_RUNTIME_DIR"))
    roots.emplace_back(env);
  std::error_code ec;
  const auto exe = std::filesystem::canonical("/proc/self/exe", ec);
  if (!ec) {
    roots.push_back(exe.parent_path());
  }
  roots.emplace_back(std::filesystem::current_path());

  for (const auto &root : roots) {
    const auto f = root / "runtime" / "queries" / lang / "highlights.scm";
    if (std::filesystem::exists(f))
      return f.string();
  }
  return {};
}

void *open_grammar_lib(std::string_view name) {
  const std::string rel = "grammars/lib" + std::string(name) + ".so";
  const std::string plain = "grammars/" + std::string(name) + ".so";

  std::vector<std::filesystem::path> candidates;
  if (const char *env = std::getenv("OTTER_GRAMMAR_DIR")) {
    candidates.emplace_back(env);
  }
  std::error_code ec;
  const auto exe = std::filesystem::canonical("/proc/self/exe", ec);
  if (!ec) {
    candidates.push_back(exe.parent_path());
  }
  candidates.emplace_back(std::filesystem::current_path());

  for (const auto &dir : candidates) {
    for (const std::string &file : {rel, plain}) {
      const auto full = dir / file;
      if (std::filesystem::exists(full)) {
        if (void *h = dlopen(full.c_str(), RTLD_NOW | RTLD_LOCAL))
          return h;
      }
    }
  }
  return nullptr;
}

} // namespace

Grammar::~Grammar() {
  if (handle_)
    dlclose(handle_);
}

bool Grammar::load(std::string_view name) {
  // Embedded grammars win (default mode); the shared-library path below is
  // the fallback for languages not compiled in.
  if (const TSLanguage *builtin = builtin_grammar(name)) {
    const int version = ts_language_abi_version(builtin);
    if (version <= TREE_SITTER_LANGUAGE_VERSION &&
        version >= TREE_SITTER_MIN_COMPATIBLE_LANGUAGE_VERSION) {
      language_ = builtin;
      return true;
    }
  }

  handle_ = open_grammar_lib(name);
  if (!handle_)
    return false;

  const std::string symbol = "tree_sitter_" + std::string(name);
  void *sym = dlsym(handle_, symbol.c_str());
  if (!sym) {
    dlclose(handle_);
    handle_ = nullptr;
    return false;
  }
  language_ = reinterpret_cast<const TSLanguage *(*)()>(sym)();

  const int version = ts_language_abi_version(language_);
  if (version > TREE_SITTER_LANGUAGE_VERSION ||
      version < TREE_SITTER_MIN_COMPATIBLE_LANGUAGE_VERSION) {
    language_ = nullptr;
    dlclose(handle_);
    handle_ = nullptr;
    return false;
  }
  return true;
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

bool Syntax_engine::open(std::string_view lang, const document::Document &doc) {
  close();
  if (!grammar_.load(lang))
    return false;

  parser_ = ts_parser_new();
  if (!ts_parser_set_language(parser_, grammar_.language())) {
    ts_parser_delete(parser_);
    parser_ = nullptr;
    return false;
  }
  tree_ = parse(doc, nullptr);
  load_query(lang); // optional: highlighting degrades alone
  return active();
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
  const std::string path = find_runtime_query(lang);
  if (path.empty())
    return false;
  std::ifstream in(path);
  if (!in)
    return false;
  std::ostringstream buffer;
  buffer << in.rdbuf();
  query_source_ = buffer.str();

  char err[256] = {0};
  uint32_t err_offset = 0;
  TSQueryError err_type = TSQueryErrorNone;
  query_ = ts_query_new(grammar_.language(), query_source_.c_str(),
                        static_cast<uint32_t>(query_source_.size()),
                        &err_offset, &err_type);
  if (!query_) {
    (void)err_type;
    return false;
  }
  return true;
}

std::vector<Span> Syntax_engine::highlight_spans(std::size_t from,
                                                 std::size_t to) {
  std::vector<Span> out;
  if (!query_ || !tree_ || from >= to)
    return out;
  if (!cursor_)
    cursor_ = ts_query_cursor_new();
  ts_query_cursor_set_byte_range(cursor_, static_cast<uint32_t>(from),
                                 static_cast<uint32_t>(to));
  ts_query_cursor_exec(cursor_, query_, ts_tree_root_node(tree_));

  // capture index -> name (query-owned, valid for the query's lifetime)
  const uint32_t captures = ts_query_capture_count(query_);
  std::vector<std::string_view> names;
  names.reserve(captures);
  for (uint32_t i = 0; i < captures; ++i) {
    uint32_t len = 0;
    const char *nm = ts_query_capture_name_for_id(query_, i, &len);
    names.emplace_back(nm, len);
  }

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
    out.push_back(
        {from + b, from + e, names[static_cast<std::size_t>(style[b])]});
    b = e;
  }
  return out;
}

std::string_view language_for_path(std::string_view path) {
  const auto dot = path.find_last_of('.');
  if (dot == std::string_view::npos)
    return {};
  const std::string_view ext = path.substr(dot + 1);
  if (ext == "c" || ext == "h")
    return "c";
  if (ext == "cpp" || ext == "cc" || ext == "cxx" || ext == "hpp" ||
      ext == "hxx")
    return "cpp";
  if (ext == "lua")
    return "lua";
  return {};
}

} // namespace otter::syntax

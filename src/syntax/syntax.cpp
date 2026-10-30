#include "syntax/syntax.h"

#include <dlfcn.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>

namespace otter::syntax {

namespace {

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
  return active();
}

void Syntax_engine::close() {
  if (tree_) {
    ts_tree_delete(tree_);
    tree_ = nullptr;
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

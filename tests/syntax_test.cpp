// Headless tree-sitter integration tests. The grammar shared libraries are
// shipped next to this binary by the build (grammars/ dir), so dlopen finds
// them via the executable's own directory.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "document/document.h"
#include "env_helper.h"
#include "mapped_blob.h"
#include "syntax/syntax.h"

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winioctl.h> // FSCTL_SET_SPARSE
#endif

using otter::document::Document;
using otter::syntax::Syntax_engine;

namespace {

#ifdef _WIN32
// NTFS allocates a hole only after this flag; without it the 4 GiB probe
// would write real zeros to disk.
bool make_sparse(const std::filesystem::path &path) {
  HANDLE file = ::CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE)
    return false;
  DWORD bytes = 0;
  const BOOL ok = ::DeviceIoControl(file, FSCTL_SET_SPARSE, nullptr, 0, nullptr,
                                    0, &bytes, nullptr);
  ::CloseHandle(file);
  return ok != FALSE;
}
#endif

// A small but real C translation unit: functions, types, comments, strings.
const char *kCSource = "#include <stdio.h>\n"
                       "\n"
                       "/* greeting */\n"
                       "int main(int argc, char **argv) {\n"
                       "  const char *msg = \"hello tree-sitter\";\n"
                       "  if (argc > 1) { printf(\"%s\\n\", msg); }\n"
                       "  return 0;\n"
                       "}\n";

// Every JSON token class: keys, string/number/literal values.
const char *kJson = "{\n"
                    "  \"name\": \"otter\",\n"
                    "  \"count\": 42,\n"
                    "  \"ratio\": 1.5e3,\n"
                    "  \"enabled\": true,\n"
                    "  \"missing\": null\n"
                    "}\n";

} // namespace

TEST_CASE("grammar loads and parses") {
  Document doc;
  doc.insert(0, kCSource);

  Syntax_engine engine;
  REQUIRE(engine.open("c", doc));
  CHECK(engine.active());

  // healthy tree: the root spans the whole document
  const auto [start, end] = engine.root_range();
  CHECK(start == 0);
  CHECK(end == doc.byte_length());
}

TEST_CASE("incremental edits through the change listener") {
  Document doc;
  doc.insert(0, kCSource);

  Syntax_engine engine;
  REQUIRE(engine.open("c", doc));
  doc.set_change_listener([&engine, &doc](const otter::document::Change &c) {
    engine.consume(c, doc);
  });

  doc.insert(0, "static int counter = 7;\n");
  CHECK(engine.active());
  auto [s1, e1] = engine.root_range();
  CHECK(s1 == 0);
  CHECK(e1 == doc.byte_length());

  // erase across lines: remove the comment block
  const std::size_t comment_start =
      doc.text_in_range(0, doc.byte_length()).find("/* greeting */");
  REQUIRE(comment_start != std::string::npos);
  doc.erase(comment_start, 15);
  CHECK(engine.active());
  auto [s2, e2] = engine.root_range();
  CHECK(s2 == 0);
  CHECK(e2 == doc.byte_length());
}

TEST_CASE("cpp grammar parses and highlights") {
  Document doc;
  doc.insert(0, "#include <cstdio>\nint main() { return 0; }\n");
  Syntax_engine engine;
  REQUIRE(engine.open("cpp", doc));
  CHECK(engine.active());
  const auto spans = engine.highlight_spans(0, doc.byte_length());
  CHECK(!spans.empty());
}

TEST_CASE("package grammars parse and highlight") {
  struct Sample {
    const char *language;
    const char *text;
  };
  const Sample samples[] = {
      {"python", "def greet(name):\n    return f\"hi {name}\"\n"},
      {"rust", "fn main() { let x = 42; println!(\"{}\", x); }\n"},
      {"javascript", "const x = 1; function f(a) { return a + x; }\n"},
      {"go", "package main\nfunc main() { x := 42; _ = x }\n"},
  };
  for (const Sample &sample : samples) {
    Document doc;
    doc.insert(0, sample.text);
    Syntax_engine engine;
    REQUIRE(engine.open(sample.language, doc));
    CHECK(engine.active());
    CHECK(!engine.highlight_spans(0, doc.byte_length()).empty());
  }
}

TEST_CASE("lua grammar parses") {
  Document doc;
  doc.insert(0, "-- greeting\nlocal function greet(name)\n"
                "  print(string.format('hello %s', name))\n"
                "end\nreturn greet\n");

  Syntax_engine engine;
  REQUIRE(engine.open("lua", doc));
  const auto [start, end] = engine.root_range();
  CHECK(start == 0);
  CHECK(end == doc.byte_length());
}

TEST_CASE("lua highlights keywords, strings, comments and numbers") {
  const std::string text = "-- greet\n"
                           "local function greet(name)\n"
                           "  if x then\n"
                           "    return 'a'\n"
                           "  end\n"
                           "  return 42\n"
                           "end\n";
  Document doc;
  doc.insert(0, text);

  Syntax_engine engine;
  REQUIRE(engine.open("lua", doc));
  const auto spans = engine.highlight_spans(0, doc.byte_length());
  REQUIRE(!spans.empty());

  bool saw_keyword = false, saw_string = false, saw_comment = false,
       saw_number = false;
  for (const auto &sp : spans) {
    const std::string chunk =
        text.substr(sp.start_byte, sp.end_byte - sp.start_byte);
    if (sp.scope.find("keyword") != std::string_view::npos) {
      saw_keyword = true;
      const bool known = chunk == "local" || chunk == "function" ||
                         chunk == "if" || chunk == "then" ||
                         chunk == "return" || chunk == "end";
      CHECK(known);
    } else if (sp.scope.find("string") != std::string_view::npos) {
      saw_string = true;
      CHECK(chunk == "'a'");
    } else if (sp.scope.find("comment") != std::string_view::npos) {
      saw_comment = true;
      CHECK(chunk == "-- greet");
    } else if (sp.scope.find("number") != std::string_view::npos) {
      saw_number = true;
      CHECK(chunk == "42");
    }
  }
  CHECK(saw_keyword);
  CHECK(saw_string);
  CHECK(saw_comment);
  CHECK(saw_number);
}

TEST_CASE("highlight spans map captures to byte ranges") {
  Document doc;
  doc.insert(0, kCSource);
  Syntax_engine engine;
  REQUIRE(engine.open("c", doc));

  const auto spans = engine.highlight_spans(0, doc.byte_length());
  REQUIRE(!spans.empty());

  // sorted and non-overlapping (the style-map compression guarantees it)
  for (std::size_t i = 0; i + 1 < spans.size(); ++i)
    CHECK(spans[i].end_byte <= spans[i + 1].start_byte);

  const std::string text = kCSource;
  bool saw_keyword = false, saw_number = false, saw_string = false,
       saw_comment = false;
  for (const auto &sp : spans) {
    const std::string chunk =
        text.substr(sp.start_byte, sp.end_byte - sp.start_byte);
    const bool is_keyword_scope =
        sp.scope.find("keyword") != std::string_view::npos;
    const bool is_number_scope =
        sp.scope.find("number") != std::string_view::npos;
    const bool is_string_scope =
        sp.scope.find("string") != std::string_view::npos;
    const bool is_comment_scope =
        sp.scope.find("comment") != std::string_view::npos;
    if (is_keyword_scope) {
      saw_keyword = true;
      const bool known = chunk == "return" || chunk == "if" ||
                         chunk == "const" || chunk == "#include";
      CHECK(known);
    } else if (is_number_scope) {
      saw_number = true;
      const bool known = chunk == "0" || chunk == "1";
      CHECK(known);
    } else if (is_string_scope) {
      saw_string = true;
      const bool quoted = chunk.front() == '"' || chunk.front() == '<';
      CHECK(quoted);
    } else if (is_comment_scope) {
      saw_comment = true;
      const bool exact = chunk == "/* greeting */";
      CHECK(exact);
    }
  }
  CHECK(saw_keyword);
  CHECK(saw_number);
  CHECK(saw_string);
  CHECK(saw_comment);
}

TEST_CASE("missing grammar degrades gracefully") {
  Document doc;
  doc.insert(0, "plain text");
  Syntax_engine engine;
  const auto opened = engine.open("nosuchlang", doc);
  REQUIRE_FALSE(opened);
  CHECK(opened.error().code == otter::syntax::Error_code::grammar_not_found);
  CHECK(otter::syntax::message(opened.error()).find("nosuchlang") !=
        std::string::npos);
  CHECK_FALSE(engine.active());
  // consuming while inactive is a no-op, not a crash
  otter::document::Change c{};
  engine.consume(c, doc);
}

TEST_CASE("language_for_path maps extensions") {
  using otter::syntax::language_for_path;
  CHECK(language_for_path("a.c") == "c");
  CHECK(language_for_path("a.h") == "c");
  CHECK(language_for_path("a.cpp") == "cpp");
  CHECK(language_for_path("a.hpp") == "cpp");
  CHECK(language_for_path("a.lua") == "lua");
  CHECK(language_for_path("a.json") == "json");
  CHECK(language_for_path("a.py") == "python");
  CHECK(language_for_path("a.pyi") == "python");
  CHECK(language_for_path("a.rs") == "rust");
  CHECK(language_for_path("a.js") == "javascript");
  CHECK(language_for_path("a.jsx") == "javascript");
  CHECK(language_for_path("a.mjs") == "javascript");
  CHECK(language_for_path("a.cjs") == "javascript");
  CHECK(language_for_path("a.go") == "go");
  CHECK(language_for_path("a.txt") == "");
  CHECK(language_for_path("noext") == "");
}

// Asset-ownership B: the install-time query root. OTTER_RESOURCE_DIR
// points at the installed share/otter layout (queries/<lang>/, no
// runtime/ segment); it beats the executable's runtime/queries tree but
// not the OTTER_RUNTIME_DIR dev escape.
TEST_CASE("OTTER_RESOURCE_DIR queries beat the executable's "
          "runtime/queries") {
  // The resource root's query is minimal on purpose: with only
  // identifiers captured as keywords, ANY non-keyword scope in the
  // spans proves the shipped runtime/queries tree answered instead.
  const std::string res = otter::test::fresh_temp_dir("otter_resource_queries");
  const std::string dir = res + "/queries/c";
  std::filesystem::create_directories(dir);
  {
    std::ofstream out(dir + "/highlights.scm", std::ios::binary);
    out << "(identifier) @keyword\n";
  }
  otter::test::set_env_var("OTTER_RESOURCE_DIR", res.c_str());
  {
    Document doc;
    doc.insert(0, kCSource);
    Syntax_engine engine;
    REQUIRE(engine.open("c", doc));
    const auto spans = engine.highlight_spans(0, doc.byte_length());
    REQUIRE(!spans.empty());
    bool saw_comment_or_string = false;
    for (const auto &sp : spans)
      if (sp.scope.find("comment") != std::string_view::npos ||
          sp.scope.find("string") != std::string_view::npos)
        saw_comment_or_string = true;
    CHECK_FALSE(saw_comment_or_string);
  }
  otter::test::unset_env_var("OTTER_RESOURCE_DIR");

  // Unset keeps the current lookup: the executable's runtime/queries
  // tree answers again (its C query colors comments).
  {
    Document doc;
    doc.insert(0, kCSource);
    Syntax_engine engine;
    REQUIRE(engine.open("c", doc));
    const auto spans = engine.highlight_spans(0, doc.byte_length());
    REQUIRE(!spans.empty());
    bool saw_comment = false;
    for (const auto &sp : spans)
      if (sp.scope.find("comment") != std::string_view::npos)
        saw_comment = true;
    CHECK(saw_comment);
  }
}

TEST_CASE("streamed documents parse only the viewport window") {
  std::string text;
  for (int i = 0; i < 20000; ++i) {
    text += "int value_";
    text += std::to_string(i);
    text += " = ";
    text += std::to_string(i);
    text += ";\n";
  }
  auto blob = otter::test::make_blob("otter_syntax_window.c", text);
  Document doc;
  doc.open_mapped(blob.file, 4096);

  Syntax_engine engine;
  REQUIRE(engine.open("c", doc));
  CHECK(engine.active());
  // no whole-file parse at open: the first ensure_window does the work
  CHECK(engine.root_range() == std::pair<std::size_t, std::size_t>{0, 0});

  engine.ensure_window(0, 2000, doc);
  const auto [start, end] = engine.root_range();
  CHECK(start <= 2000);
  CHECK(end > 2000);
  CHECK(!engine.highlight_spans(0, 2000).empty());

  // Far outside the parsed window there are no spans (and none are
  // fabricated from a stale tree).
  CHECK(engine.highlight_spans(end + 100000, end + 200000).empty());

  // Moving the viewport re-windows around the new position.
  const std::size_t mid = doc.byte_length() / 2;
  engine.ensure_window(mid, mid + 1000, doc);
  const auto [mid_start, mid_end] = engine.root_range();
  CHECK(mid_start <= mid);
  CHECK(mid_end >= mid + 1000);
  CHECK(!engine.highlight_spans(mid, mid + 1000).empty());

  // An edit marks a large document's tree STALE instead of parsing per
  // keystroke (the deferred-reparse contract). Bytes BEFORE the edit never
  // change, so their highlighting is still served — the visible screen keeps
  // its colors while the user types further down — and only the edited tail
  // is blank until the service call re-parses.
  doc.set_change_listener(
      [&](const otter::document::Change &c) { engine.consume(c, doc); });
  doc.insert(mid, "int inserted = 1;\n");
  CHECK(engine.stale());
  CHECK(engine.stale_from() == mid);
  CHECK(engine.highlight_spans(mid, mid + 1000).empty());
  // The window's own prefix (before the edit) keeps its highlighting: the
  // bytes never changed, so the stale tree still describes them.
  CHECK_FALSE(engine.highlight_spans(mid - 600, mid - 100).empty());
  REQUIRE(engine.service_reparse(doc));
  CHECK_FALSE(engine.stale());
  engine.ensure_window(mid, mid + 1000, doc);
  CHECK(!engine.highlight_spans(mid, mid + 1000).empty());
}

TEST_CASE("a window inside one very long line stays bounded") {
  // A single line larger than the parse margin must not pull the whole
  // line into the window (that parse would block the frame).
  std::string text;
  text.reserve(7 * 1024 * 1024);
  for (int i = 0; text.size() < 6u * 1024 * 1024; ++i) {
    text += "int v";
    text += std::to_string(i);
    text += " = ";
    text += std::to_string(i);
    text += "; ";
  }
  auto blob = otter::test::make_blob("otter_syntax_longline.c", text);
  Document doc;
  doc.open_mapped(blob.file, 4096);
  REQUIRE(doc.streaming());

  Syntax_engine engine;
  REQUIRE(engine.open("c", doc));

  constexpr std::size_t kMargin = 1024 * 1024;
  const std::size_t mid = doc.byte_length() / 2;
  engine.ensure_window(mid, mid + 1000, doc);
  const auto [start, end] = engine.root_range();
  CHECK(start >= mid - kMargin);
  CHECK(start <= mid);
  CHECK(end >= mid + 1000);
  CHECK(end <= mid + 1000 + kMargin);
}

TEST_CASE("json highlights strings, numbers and literals") {
  Document doc;
  doc.insert(0, kJson);
  Syntax_engine engine;
  REQUIRE(engine.open("json", doc));
  CHECK(engine.active());

  const auto [start, end] = engine.root_range();
  CHECK(start == 0);
  CHECK(end == doc.byte_length());

  const std::string_view text = kJson;
  const auto spans = engine.highlight_spans(0, doc.byte_length());
  REQUIRE(!spans.empty());
  for (std::size_t i = 0; i + 1 < spans.size(); ++i)
    CHECK(spans[i].end_byte <= spans[i + 1].start_byte);

  auto scope_of = [&](std::string_view token) {
    for (const auto &sp : spans)
      if (text.substr(sp.start_byte, sp.end_byte - sp.start_byte) == token)
        return std::string_view(sp.scope);
    return std::string_view{};
  };
  CHECK(scope_of("\"otter\"").find("string") != std::string_view::npos);
  CHECK(scope_of("\"name\"").find("string") != std::string_view::npos);
  CHECK(scope_of("42").find("number") != std::string_view::npos);
  CHECK(scope_of("1.5e3").find("number") != std::string_view::npos);
  CHECK(scope_of("true").find("constant") != std::string_view::npos);
  CHECK(scope_of("null").find("constant") != std::string_view::npos);
}

TEST_CASE("streamed json parses and highlights only the viewport window") {
  std::string text = "[\n";
  for (int i = 0; i < 30000; ++i) {
    text += "  {\"id\": ";
    text += std::to_string(i);
    text += ", \"name\": \"item-";
    text += std::to_string(i);
    text += "\", \"ok\": true},\n";
  }
  text += "  {\"id\": -1}\n]\n";
  auto blob = otter::test::make_blob("otter_syntax_window.json", text);
  Document doc;
  doc.open_mapped(blob.file, 4096);

  Syntax_engine engine;
  REQUIRE(engine.open("json", doc));
  CHECK(engine.active());
  // no whole-file parse at open; the first ensure_window does the work
  CHECK(engine.root_range() == std::pair<std::size_t, std::size_t>{0, 0});

  const std::size_t mid = doc.byte_length() / 2;
  engine.ensure_window(mid, mid + 4000, doc);
  const auto [start, end] = engine.root_range();
  CHECK(start <= mid);
  CHECK(end >= mid + 4000);

  // The mid-window sits inside the array: object fields highlight.
  bool saw_string = false, saw_number = false, saw_constant = false;
  for (const auto &sp : engine.highlight_spans(mid, mid + 4000)) {
    const std::string_view scope = sp.scope;
    saw_string = saw_string || scope.find("string") != std::string_view::npos;
    saw_number = saw_number || scope.find("number") != std::string_view::npos;
    saw_constant =
        saw_constant || scope.find("constant") != std::string_view::npos;
  }
  CHECK(saw_string);
  CHECK(saw_number);
  CHECK(saw_constant);
  CHECK(engine.highlight_spans(end + 100000, end + 200000).empty());
}

// A streamed window past 4 GiB: tree-sitter addresses bytes with uint32, so
// the engine must parse windows rebased onto their start. Sparse file: the
// first 4 GiB are a hole, only the tail is real text.
TEST_CASE("streamed window past 4 GiB parses and highlights") {
  namespace fs = std::filesystem;
  constexpr std::size_t kBase = 4ull * 1024 * 1024 * 1024; // past uint32

  // Two MiB on each side of the marker so the +-1 MiB window lands on real
  // code, not on the sparse hole's zeros.
  std::string body;
  body.reserve(2 * 1024 * 1024 + 64);
  for (std::size_t i = 0; body.size() < 2 * 1024 * 1024; ++i)
    body +=
        "int filler_" + std::to_string(i) + " = " + std::to_string(i) + ";\n";
  const std::string marker = "/* finale_marker */\n";
  const std::string fill = body + marker + body;
  const std::size_t size = kBase + fill.size();
  const std::size_t marker_off = kBase + body.size();

  otter::test::Mapped_blob blob;
  blob.path = fs::temp_directory_path() / "otter_syntax_window_4gib.c";
#ifdef _WIN32
  // NTFS writes real zeros for a hole unless the file is marked sparse.
  if (!make_sparse(blob.path))
    return; // skip: no sparse support on the temp filesystem
#endif
  std::error_code ec;
  const auto space = fs::space(fs::temp_directory_path(), ec);
  if (ec || space.available < fill.size() + (64ull << 20))
    return; // skip: only the real tail is allocated

  {
    std::ofstream out(blob.path, std::ios::binary | std::ios::trunc);
    REQUIRE(out);
    out.seekp(static_cast<std::streamoff>(kBase));
    out.write(fill.data(), static_cast<std::streamsize>(fill.size()));
  }
  // A low-disk temp volume can refuse to materialize the sparse hole (the
  // write then fails silently): skip instead of asserting on an empty map.
  std::error_code size_ec;
  if (fs::file_size(blob.path, size_ec) != size || size_ec)
    return; // skip: the filesystem could not hold the sparse file
  auto opened = otter::platform::Mapped_file::open(blob.path.string());
  REQUIRE(opened.has_value());
  blob.file =
      std::make_shared<const otter::platform::Mapped_file>(std::move(*opened));

  Document doc;
  doc.open_mapped(blob.file, 64 * 1024 * 1024);
  REQUIRE(doc.streaming());
  REQUIRE(doc.byte_length() == size);

  Syntax_engine engine;
  REQUIRE(engine.open("c", doc));
  engine.ensure_window(marker_off, marker_off + marker.size(), doc);

  const auto [start, end] = engine.root_range();
  CHECK(start > 0xFFFFFFFFull); // the window really sits past 4 GiB
  CHECK(start <= marker_off);
  CHECK(end >= marker_off + marker.size());
  CHECK(end <= size);

  const auto spans =
      engine.highlight_spans(marker_off, marker_off + marker.size());
  bool saw_comment = false;
  for (const auto &sp : spans) {
    if (sp.start_byte == marker_off &&
        sp.scope.find("comment") != std::string_view::npos) {
      saw_comment = true;
      CHECK(sp.end_byte == marker_off + marker.size() - 1); // no newline
    }
  }
  CHECK(saw_comment);
}

// Opt-in on a real large file: OTTER_BIG_JSON=/path/to/huge.json test_syntax
// exercises the mmap skeleton + viewport-window parse on a multi-MB input.
TEST_CASE("big json file highlights the viewport window") {
  const char *path = std::getenv("OTTER_BIG_JSON");
  if (!path)
    return; // opt-in: no fixture in the repository

  auto opened = otter::platform::Mapped_file::open(path);
  REQUIRE(opened.has_value());
  auto file =
      std::make_shared<const otter::platform::Mapped_file>(std::move(*opened));
  Document doc;
  doc.open_mapped(file, 64 * 1024 * 1024);
  CHECK(doc.streaming());

  Syntax_engine engine;
  REQUIRE(engine.open("json", doc));
  const std::size_t mid = doc.byte_length() / 2;
  engine.ensure_window(mid, mid + 4000, doc);
  const auto [start, end] = engine.root_range();
  CHECK(start <= mid);
  CHECK(end >= mid + 4000);

  bool saw_string = false, saw_number = false;
  for (const auto &sp : engine.highlight_spans(mid, mid + 4000)) {
    saw_string =
        saw_string || sp.scope.find("string") != std::string_view::npos;
    saw_number =
        saw_number || sp.scope.find("number") != std::string_view::npos;
  }
  CHECK(saw_string);
  CHECK(saw_number);
  CHECK(engine.highlight_spans(end + 100000, end + 200000).empty());
}

// -- per-Tab park/resume cache ----------------------------------------------

namespace {

// Element-wise Span compare (Span has no operator==; the scope is a
// query-owned view, so compare the bytes — not the pointer).
bool spans_equal(const std::vector<otter::syntax::Span> &a,
                 const std::vector<otter::syntax::Span> &b) {
  if (a.size() != b.size())
    return false;
  for (std::size_t i = 0; i < a.size(); ++i)
    if (a[i].start_byte != b[i].start_byte || a[i].end_byte != b[i].end_byte ||
        a[i].scope != b[i].scope)
      return false;
  return true;
}

// A document body of exactly `mib` MiB (code lines plus a space tail) for
// the park cache's size-bound cases.
std::string exact_mib(std::size_t mib) {
  const std::size_t total = mib * 1024 * 1024;
  std::string text;
  while (text.size() + 64 < total)
    text += "int v = 0;\n";
  text.append(total - text.size(), ' ');
  return text;
}

} // namespace

TEST_CASE("park/resume round-trip preserves spans without reparsing") {
  Document doc;
  doc.insert(0, kCSource);
  Syntax_engine engine;
  REQUIRE(engine.open("c", doc));
  const auto before = engine.highlight_spans(0, doc.byte_length());
  REQUIRE(!before.empty());
  const auto parses = engine.parse_count();

  engine.park(1, doc);
  CHECK_FALSE(engine.active());
  CHECK(engine.cached() == 1);
  CHECK(engine.resume(1, doc, "c"));
  CHECK(engine.active());
  const auto after = engine.highlight_spans(0, doc.byte_length());
  CHECK(spans_equal(after, before));
  CHECK(engine.parse_count() == parses);
  // The restored entry's memoized range is re-servable: a second identical
  // request must serve from the restored cache (same generation, same
  // cached range), not rebuild.
  CHECK(spans_equal(engine.highlight_spans(0, doc.byte_length()), before));
}

TEST_CASE("resume drops the entry on a language mismatch") {
  Document doc;
  doc.insert(0, kCSource);
  Syntax_engine engine;
  REQUIRE(engine.open("c", doc));
  engine.park(7, doc);
  CHECK_FALSE(engine.resume(7, doc, "json"));
  CHECK(engine.cached() == 0);
}

TEST_CASE("resume drops the entry when the document changed while parked") {
  Document doc;
  doc.insert(0, kCSource);
  Syntax_engine engine;
  REQUIRE(engine.open("c", doc));
  engine.park(3, doc);
  doc.insert(0, "int bumped = 0;\n"); // the parked tree no longer matches
  CHECK_FALSE(engine.resume(3, doc, "c"));
  CHECK(engine.cached() == 0);
}

TEST_CASE("park skips streaming documents") {
  std::string text;
  for (int i = 0; i < 20000; ++i) {
    text += "int value_";
    text += std::to_string(i);
    text += " = ";
    text += std::to_string(i);
    text += ";\n";
  }
  auto blob = otter::test::make_blob("otter_syntax_park_stream.c", text);
  Document doc;
  doc.open_mapped(blob.file, 4096);
  REQUIRE(doc.streaming());

  Syntax_engine engine;
  REQUIRE(engine.open("c", doc));
  engine.ensure_window(0, 2000, doc);
  REQUIRE(engine.active());

  engine.park(9, doc);
  CHECK(engine.cached() == 0);
  CHECK_FALSE(engine.resume(9, doc, "c"));
  CHECK(engine.active()); // the refused park left the live state alone
}

TEST_CASE("the park cache evicts by LRU depth and by aggregate doc bytes") {
  // Five sub-MiB tabs: depth 4 evicts the oldest (key 1) at the fifth park;
  // keys 2..5 survive, key 2 as the oldest survivor.
  std::vector<Document> docs(5);
  for (auto &d : docs)
    d.insert(0, kCSource);
  Syntax_engine engine;
  for (std::size_t i = 0; i < docs.size(); ++i) {
    REQUIRE(engine.open("c", docs[i]));
    engine.park(i + 1, docs[i]);
  }
  CHECK(engine.cached() == 4);
  CHECK_FALSE(engine.resume(1, docs[0], "c"));
  CHECK(engine.resume(2, docs[1], "c"));
  engine.park(2, docs[1]); // back into the cache to keep the LRU shape

  // Aggregate cap: two 8 MiB entries + a third = 24 MiB > 16 MiB, so the
  // first of the big entries is evicted while the later ones survive.
  std::vector<Document> big(3);
  for (auto &d : big)
    d.insert(0, exact_mib(8));
  for (std::size_t i = 0; i < big.size(); ++i) {
    REQUIRE(engine.open("c", big[i]));
    engine.park(10 + i, big[i]);
  }
  CHECK(engine.cached() == 2); // 16 MiB aggregate exactly
  CHECK_FALSE(engine.resume(10, big[0], "c"));
  CHECK(engine.resume(12, big[2], "c"));

  // Per-document bound: a 9 MiB heap doc never parks (the two 9 MiB parks of
  // the spec example are refused at park, not evicted by the aggregate cap).
  Document huge;
  huge.insert(0, exact_mib(9));
  REQUIRE(engine.open("c", huge));
  engine.park(42, huge);
  CHECK(engine.cached() == 1);
}

TEST_CASE("evict drops a parked entry and park needs an active engine") {
  Document doc;
  doc.insert(0, kCSource);
  Syntax_engine engine;
  CHECK(engine.parse_count() == 0);
  REQUIRE(engine.open("c", doc));
  engine.park(5, doc);
  CHECK(engine.cached() == 1);
  CHECK(engine.evict(5));
  CHECK(engine.cached() == 0);
  CHECK_FALSE(engine.evict(5)); // nothing left to drop
  engine.park(6, doc);          // inactive engine: refused
  CHECK(engine.cached() == 0);
  CHECK_FALSE(engine.resume(6, doc, "c"));
}

TEST_CASE("resumed state folds later edits normally") {
  Document doc;
  doc.insert(0, kCSource);
  Syntax_engine engine;
  REQUIRE(engine.open("c", doc));
  doc.set_change_listener([&engine, &doc](const otter::document::Change &c) {
    engine.consume(c, doc);
  });
  engine.park(4, doc);
  CHECK(engine.resume(4, doc, "c"));
  doc.insert(0, "static int counter = 7;\n");
  CHECK(engine.active());
  const auto [start, end] = engine.root_range();
  CHECK(start == 0);
  CHECK(end == doc.byte_length());
  CHECK(!engine.highlight_spans(0, doc.byte_length()).empty());
}

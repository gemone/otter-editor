// Headless tree-sitter integration tests. The grammar shared libraries are
// shipped next to this binary by the build (grammars/ dir), so dlopen finds
// them via the executable's own directory.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "document/document.h"
#include "syntax/syntax.h"

#include <string>

using otter::document::Document;
using otter::syntax::Syntax_engine;

namespace {

// A small but real C translation unit: functions, types, comments, strings.
const char *kCSource = "#include <stdio.h>\n"
                       "\n"
                       "/* greeting */\n"
                       "int main(int argc, char **argv) {\n"
                       "  const char *msg = \"hello tree-sitter\";\n"
                       "  if (argc > 1) { printf(\"%s\\n\", msg); }\n"
                       "  return 0;\n"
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
  CHECK(language_for_path("a.rs") == "");
  CHECK(language_for_path("noext") == "");
}

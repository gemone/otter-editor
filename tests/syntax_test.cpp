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

TEST_CASE("missing grammar degrades gracefully") {
  Document doc;
  doc.insert(0, "plain text");
  Syntax_engine engine;
  CHECK_FALSE(engine.open("nosuchlang", doc));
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

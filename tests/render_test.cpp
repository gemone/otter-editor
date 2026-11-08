// Style table, segment building and theme loading (headless; no renderer).

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "document/property.h"
#include "render/segment.h"
#include "render/style.h"
#include "render/theme.h"

#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

using namespace otter::render;
using otter::document::PropertyIntervalTree;
using otter::document::PropertySpan;

namespace {

PropertySpan prop(std::size_t start, std::size_t end, std::uint32_t face,
                  std::uint8_t priority = 10, std::string source = "test") {
  PropertySpan out;
  out.start_byte = start;
  out.end_byte = end;
  out.source = std::move(source);
  out.priority = priority;
  out.props.emplace("face", face);
  return out;
}

std::vector<PropertySpan> line_props(const PropertyIntervalTree &tree,
                                     std::size_t start, std::size_t end) {
  return tree.query(start, end);
}

} // namespace

TEST_CASE("style table: defaults, define, find, duplicate") {
  StyleTable table;
  CHECK(table.get(StyleTable::kDefaultStyleId) == Style{});
  CHECK(table.find("missing") == StyleTable::kDefaultStyleId);

  Style red;
  red.r = 255;
  red.g = 0;
  red.b = 0;
  const std::uint32_t id = table.define("keyword", red);
  CHECK(id != StyleTable::kDefaultStyleId);
  CHECK(table.find("keyword") == id);
  CHECK(table.get(id) == red);

  // Defining the same name updates in place (stable id).
  Style blue;
  blue.b = 255;
  CHECK(table.define("keyword", blue) == id);
  CHECK(table.get(id) == blue);

  table.set_default(red);
  CHECK(table.get(StyleTable::kDefaultStyleId) == red);

  table.clear();
  CHECK(table.find("keyword") == StyleTable::kDefaultStyleId);
  CHECK(table.get(StyleTable::kDefaultStyleId) == Style{}); // clear resets all
}

TEST_CASE("build_segments: coverage, overlaps, invisibility, clamping") {
  const std::string_view text = "abcdef";
  constexpr std::size_t kLine = 100;

  SUBCASE("no properties: one default segment") {
    const auto segments = build_segments(text, kLine, {});
    REQUIRE(segments.size() == 1);
    CHECK(segments[0].text == "abcdef");
    CHECK(segments[0].style_id == 0);
    CHECK(segments[0].doc_offset == kLine);
  }

  SUBCASE("a property splits the line") {
    PropertyIntervalTree tree;
    tree.insert(prop(102, 104, 5));
    const auto segments =
        build_segments(text, kLine, line_props(tree, kLine, kLine + 6));
    REQUIRE(segments.size() == 3);
    CHECK(segments[0].text == "ab");
    CHECK(segments[0].style_id == 0);
    CHECK(segments[1].text == "cd");
    CHECK(segments[1].style_id == 5);
    CHECK(segments[1].doc_offset == 102);
    CHECK(segments[2].text == "ef");
    CHECK(segments[2].style_id == 0);
  }

  SUBCASE("higher priority wins inside an overlap") {
    PropertyIntervalTree tree;
    tree.insert(prop(100, 106, 1, 10, "syntax"));
    tree.insert(prop(102, 104, 2, 50, "lsp"));
    const auto segments =
        build_segments(text, kLine, line_props(tree, kLine, kLine + 6));
    REQUIRE(segments.size() == 3);
    CHECK(segments[0].style_id == 1);
    CHECK(segments[1].style_id == 2);
    CHECK(segments[2].style_id == 1);
  }

  SUBCASE("invisible runs are omitted") {
    PropertyIntervalTree tree;
    PropertySpan hidden = prop(102, 104, 0);
    hidden.props.emplace("invisible", true);
    tree.insert(std::move(hidden));
    const auto segments =
        build_segments(text, kLine, line_props(tree, kLine, kLine + 6));
    REQUIRE(segments.size() == 2);
    CHECK(segments[0].text == "ab");
    CHECK(segments[1].text == "ef");
  }

  SUBCASE("a string face resolves through the style table") {
    PropertyIntervalTree tree;
    PropertySpan named = prop(102, 104, 0);
    named.props.insert_or_assign("face", std::string("warn"));
    tree.insert(std::move(named));
    StyleTable styles;
    const std::uint32_t warn = styles.define("warn", Style{200, 40, 40, 255});
    const auto props = line_props(tree, kLine, kLine + 6);
    const auto resolved = build_segments(text, kLine, props, &styles);
    REQUIRE(resolved.size() == 3);
    CHECK(resolved[1].style_id == warn);
    // Without a table the name is inert; an unknown name resolves to the
    // default style either way.
    const auto bare = build_segments(text, kLine, props);
    REQUIRE(bare.size() == 3);
    CHECK(bare[1].style_id == StyleTable::kDefaultStyleId);
    StyleTable empty;
    const auto missing = build_segments(text, kLine, props, &empty);
    REQUIRE(missing.size() == 3);
    CHECK(missing[1].style_id == StyleTable::kDefaultStyleId);
  }

  SUBCASE("properties outside the line are clamped or ignored") {
    PropertyIntervalTree tree;
    tree.insert(prop(90, 96, 4));   // entirely before the line
    tree.insert(prop(105, 120, 6)); // tail of the line
    const auto segments =
        build_segments(text, kLine, line_props(tree, kLine, kLine + 6));
    REQUIRE(segments.size() == 2);
    CHECK(segments[0].text == "abcde");
    CHECK(segments[0].style_id == 0);
    CHECK(segments[1].text == "f");
    CHECK(segments[1].style_id == 6);
    CHECK(segments[1].doc_offset == 105);
  }
}

TEST_CASE("theme: default palette and capture resolution") {
  Applied_theme applied;
  apply_theme(default_theme(), applied);
  CHECK(applied.styles.get(0).r == 208);

  const auto keyword = applied.styles.find("keyword");
  CHECK(keyword != StyleTable::kDefaultStyleId);
  CHECK(capture_style(applied, "keyword") == keyword);
  CHECK(capture_style(applied, "keyword.control") == keyword);
  CHECK(capture_style(applied, "function.call.builtin") ==
        applied.styles.find("function"));
  CHECK(capture_style(applied, "unknown.capture") ==
        StyleTable::kDefaultStyleId);
}

TEST_CASE("theme: JSON load and apply") {
  const auto path =
      std::filesystem::temp_directory_path() / "otter_render_test_theme.json";
  {
    std::ofstream out(path);
    out << R"({
      "name": "test",
      "styles": {
        "default": {"fg": "#010203"},
        "keyword": {"fg": "#aabbcc", "bold": true}
      },
      "captures": {"keyword": "keyword"}
    })";
  }

  ThemeDef theme;
  REQUIRE(load_theme(path.string(), theme));
  CHECK(theme.name == "test");
  Applied_theme applied;
  apply_theme(theme, applied);
  CHECK(applied.styles.get(0).r == 1);
  CHECK(applied.styles.get(0).g == 2);
  CHECK(applied.styles.get(0).b == 3);
  const std::uint32_t keyword = applied.styles.find("keyword");
  CHECK(applied.styles.get(keyword).r == 0xaa);
  CHECK(applied.styles.get(keyword).bold);
  CHECK(capture_style(applied, "keyword.control") == keyword);

  {
    std::ofstream bad(path);
    bad << "{ not json";
  }
  ThemeDef broken;
  CHECK_FALSE(load_theme(path.string(), broken));

  std::error_code ec;
  std::filesystem::remove(path, ec);
}

TEST_CASE("theme: mistyped JSON fields are rejected, not thrown") {
  const auto path =
      std::filesystem::temp_directory_path() / "otter_render_bad_theme.json";
  const auto write = [&](std::string_view text) {
    std::ofstream out(path, std::ios::trunc);
    out << text;
  };

  ThemeDef theme;
  theme.name = "keep";
  const auto untouched = [&] {
    CHECK(theme.name == "keep");
    CHECK(theme.styles.empty());
  };

  // wrong-typed name
  write(R"({"name": 5, "styles": {"keyword": {"fg": "#aabbcc"}}})");
  CHECK_FALSE(load_theme(path.string(), theme));
  untouched();

  // wrong-typed channel
  write(
      R"({"name": "x", "styles": {"keyword": {"r": "198", "g": 1, "b": 2}}})");
  CHECK_FALSE(load_theme(path.string(), theme));
  untouched();

  // wrong-typed flag
  write(
      R"({"name": "x", "styles": {"keyword": {"r": 1, "g": 2, "b": 3, "bold": 1}}})");
  CHECK_FALSE(load_theme(path.string(), theme));
  untouched();

  // a well-formed theme still loads
  write(R"({"name": "good", "styles": {"keyword": {"r": 198, "g": 120,
            "b": 221, "bold": true}}})");
  ThemeDef good;
  REQUIRE(load_theme(path.string(), good));
  CHECK(good.name == "good");
  REQUIRE(good.styles.count("keyword") == 1);
  CHECK(good.styles.at("keyword").r == 198);
  CHECK(good.styles.at("keyword").bold);

  std::error_code ec;
  std::filesystem::remove(path, ec);
}

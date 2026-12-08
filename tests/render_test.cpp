// Style table, segment building and theme loading (headless; no renderer).

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "document/property.h"
#include "platform/config.h"
#include "render/markdown.h"
#include "render/segment.h"
#include "render/svg.h"
#include "render/style.h"
#include "render/theme.h"
#include "ui/metrics.h"
#include "ui/text_fit.h"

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
    // Without a table the name is inert, so every run resolves to the default
    // style and the whole contiguous line coalesces into ONE draw (see the
    // segment builder's same-style/contiguous merge).
    const auto bare = build_segments(text, kLine, props);
    REQUIRE(bare.size() == 1);
    CHECK(bare[0].style_id == StyleTable::kDefaultStyleId);
    CHECK(bare[0].text == "abcdef");
    StyleTable empty;
    const auto missing = build_segments(text, kLine, props, &empty);
    REQUIRE(missing.size() == 1);
    CHECK(missing[0].style_id == StyleTable::kDefaultStyleId);
  }

  SUBCASE("same-style runs coalesce unless an invisible gap separates them") {
    // Two syntax spans that resolve to the SAME face: one draw, not two.
    PropertyIntervalTree same;
    same.insert(prop(100, 102, 3, 10, "syntax"));
    same.insert(prop(102, 104, 3, 10, "syntax"));
    const auto merged =
        build_segments(text, kLine, line_props(same, kLine, kLine + 6));
    REQUIRE(merged.size() == 2); // "abcd" + "ef"
    CHECK(merged[0].text == "abcd");
    CHECK(merged[0].doc_offset == kLine);

    // ...but a hidden run in the middle must NOT be bridged: the bytes after
    // it would slide left and the line would misalign.
    PropertyIntervalTree gapped;
    gapped.insert(prop(100, 102, 3, 10, "syntax"));
    PropertySpan hidden = prop(102, 104, 0);
    hidden.props.emplace("invisible", true);
    gapped.insert(std::move(hidden));
    gapped.insert(prop(104, 106, 3, 10, "syntax"));
    const auto split =
        build_segments(text, kLine, line_props(gapped, kLine, kLine + 6));
    REQUIRE(split.size() == 2);
    CHECK(split[0].text == "ab");
    CHECK(split[1].text == "ef");
    CHECK(split[1].doc_offset == kLine + 4);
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
  // The built-in default is the logo-sampled cream (#e6e1d3); a stale pin
  // here means the palette moved without its test.
  CHECK(applied.styles.get(0).r == 230);

  const auto keyword = applied.styles.find("keyword");
  CHECK(keyword != StyleTable::kDefaultStyleId);
  CHECK(capture_style(applied, "keyword") == keyword);
  CHECK(capture_style(applied, "keyword.control") == keyword);
  CHECK(capture_style(applied, "function.call.builtin") ==
        applied.styles.find("function"));
  CHECK(capture_style(applied, "unknown.capture") ==
        StyleTable::kDefaultStyleId);

  // The file-tree panel and the editor gutter resolve these names through the
  // applied theme; a missing one would silently paint with a fallback constant.
  for (const std::string_view icon_style :
       {"icon.dir", "icon.source", "icon.doc", "icon.config", "icon.image",
        "icon.binary", "icon.unknown"})
    CHECK(applied.styles.find(icon_style) != StyleTable::kDefaultStyleId);

  // Chrome names: layout seams, gutter numbers and tree rows. The gutter must
  // be distinguishable from the tree text (the panels used to blend), and the
  // tree selection band is translucent and unlike the gutter tint.
  for (const std::string_view chrome_style :
       {"line.number", "line.number.current", "tree.text", "tree.selection",
        "panel.separator"})
    CHECK(applied.styles.find(chrome_style) != StyleTable::kDefaultStyleId);

  const Style &line_number =
      applied.styles.get(applied.styles.find("line.number"));
  const Style &line_number_current =
      applied.styles.get(applied.styles.find("line.number.current"));
  const Style &tree_text = applied.styles.get(applied.styles.find("tree.text"));
  const Style &tree_selection =
      applied.styles.get(applied.styles.find("tree.selection"));
  const Style &separator =
      applied.styles.get(applied.styles.find("panel.separator"));
  CHECK(line_number != tree_text);
  // The caret-line gutter number must stand out from the tree rows too, not
  // just the dim normal numbers (the panels used to blend together).
  CHECK(line_number_current.r > tree_text.r + 32);
  CHECK(tree_selection.a < 255); // translucent band
  CHECK(tree_selection != line_number);
  // Mid-grey, not the dark panel background (kPanelBg = 24,24,24).
  CHECK(separator != Style{24, 24, 24, 255});
}

TEST_CASE("theme: shipped dark.json carries the icon and chrome styles") {
  // The built-in default above is only a fallback; the App actually loads the
  // shipped themes/dark.json, so assert the authored file keeps every icon.*
  // and chrome id too (an edit dropping one would otherwise fall back
  // silently).
  const std::filesystem::path dir = otter::platform::executable_dir();
  REQUIRE_FALSE(dir.empty());
  const std::string path = (dir / "themes" / "dark.json").string();
  ThemeDef theme;
  REQUIRE(load_theme(path, theme));
  for (const std::string_view style :
       {"icon.dir", "icon.source", "icon.doc", "icon.config", "icon.image",
        "icon.binary", "icon.unknown", "line.number", "line.number.current",
        "tree.text", "tree.selection", "panel.separator", "message.info",
        "message.success", "message.warn", "message.error",
        "message.progress"})
    CHECK(theme.styles.count(std::string(style)) == 1);
}

TEST_CASE("theme: panel chrome resolves per panel, then shared, then fallback") {
  // chrome_color/chrome_metric are the panel-chrome entry points: a widget
  // asks for "panel.<id>.<key>, then panel.<key>, then its built-in
  // constant", so one panel can be restyled without disturbing the rest.
  ThemeDef theme;
  theme.styles = {
      {"panel.background", {10, 11, 12, 255}},
      {"panel.files.background", {20, 21, 22, 255}},
  };
  theme.metrics = {{"panel.border.width", 3.0f},
                   {"panel.files.border.width", 2.0f}};
  Applied_theme applied;
  apply_theme(theme, applied);

  const Color fallback{9, 9, 9, 255};
  // Per-panel key wins.
  CHECK(chrome_color(&applied.styles, "panel", "files", "background", fallback) ==
        Color{20, 21, 22, 255});
  // A panel without its own key takes the shared one.
  CHECK(chrome_color(&applied.styles, "panel", "output", "background", fallback) ==
        Color{10, 11, 12, 255});
  // An absent key falls through to the widget's constant.
  CHECK(chrome_color(&applied.styles, "panel", "output", "text", fallback) ==
        fallback);
  CHECK(chrome_color(nullptr, "panel", "files", "background", fallback) ==
        fallback);

  CHECK(chrome_metric(applied, "panel", "files", "border.width", 1.0f) == 2.0f);
  CHECK(chrome_metric(applied, "panel", "", "border.width", 1.0f) == 3.0f);
  CHECK(chrome_metric(applied, "panel", "", "missing", 7.0f) == 7.0f);
}

TEST_CASE("theme: message.* resolves by key and falls back when omitted") {
  // The App resolves the toast/notice colours through ui::resolve_color with
  // the pre-theme palette as the fallback; this is the same contract.
  ThemeDef theme;
  theme.styles = {
      {"message.success", {1, 2, 3, 255}},
      {"message.warn", {4, 5, 6, 255}},
  };
  Applied_theme applied;
  apply_theme(theme, applied);
  const Color fallback{9, 9, 9, 255};
  const Color success =
      otter::ui::resolve_color(&applied.styles, "message.success", fallback);
  CHECK(success.r == 1);
  CHECK(success.g == 2);
  CHECK(success.b == 3);
  const Color warn =
      otter::ui::resolve_color(&applied.styles, "message.warn", fallback);
  CHECK(warn.r == 4);
  // An omitted key keeps the compiled constant (an old theme's pixels).
  const Color error =
      otter::ui::resolve_color(&applied.styles, "message.error", fallback);
  CHECK(error.r == 9);
  CHECK(error.g == 9);
  CHECK(error.b == 9);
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

TEST_CASE("markdown: headings, inline emphasis, code and links become runs") {
  const auto lines = parse_markdown(
      "# Title **bold** and `code`\n\nA [link](https://example.com) end\n");
  REQUIRE(lines.size() == 3);
  REQUIRE_FALSE(lines[0].runs.empty());
  CHECK(lines[0].runs.front().style == "markup.heading");
  CHECK(lines[0].runs.front().bold);
  bool saw_code = false;
  for (const auto &run : lines[0].runs) {
    if (run.style == "markup.code") {
      saw_code = true;
      CHECK(run.text == "code");
    }
  }
  CHECK(saw_code);
  CHECK(lines[1].runs.empty()); // blank line
  bool saw_link = false;
  for (const auto &run : lines[2].runs) {
    if (run.style == "markup.link") {
      saw_link = true;
      CHECK(run.text == "link");
      CHECK(run.underline);
    }
  }
  CHECK(saw_link);
}

TEST_CASE("markdown: fences, lists, quotes and rules") {
  const auto lines =
      parse_markdown("```cpp\nint x = 1;\n```\n- one\n1. two\n> quote\n---\n");
  REQUIRE(lines.size() == 5);
  REQUIRE(lines[0].runs.size() == 1);
  CHECK(lines[0].runs[0].style == "markup.code");
  CHECK(lines[0].runs[0].text == "int x = 1;");
  CHECK(lines[1].runs[0].style == "markup.list");
  CHECK(lines[1].runs[0].text == "• ");
  CHECK(lines[2].runs[0].text == "1. ");
  CHECK(lines[3].runs[0].style == "markup.quote");
  CHECK(lines[4].runs[0].style == "markup.rule");
}

TEST_CASE("markdown: snake_case stays literal and unmatched markers survive") {
  const auto lines = parse_markdown("foo_bar_baz and *unclosed\n");
  REQUIRE(lines.size() == 1);
  std::string joined;
  for (const auto &run : lines[0].runs)
    joined += run.text;
  CHECK(joined == "foo_bar_baz and *unclosed");
}

TEST_CASE("markdown: emphasis flags, strike and escapes") {
  const auto lines =
      parse_markdown("**b** *i* __B__ _I_ ~~s~~ \\*lit\\* <b>tag</b> x <y>");
  REQUIRE(lines.size() == 1);
  std::vector<Markdown_run> runs = lines[0].runs;
  const auto find_run = [&](std::string_view text) -> const Markdown_run * {
    for (const Markdown_run &run : runs)
      if (run.text == text)
        return &run;
    return nullptr;
  };
  const Markdown_run *bold = find_run("b");
  REQUIRE(bold != nullptr);
  CHECK(bold->bold);
  CHECK_FALSE(bold->italic);
  const Markdown_run *italic = find_run("i");
  REQUIRE(italic != nullptr);
  CHECK(italic->italic);
  CHECK_FALSE(italic->bold);
  const Markdown_run *bold2 = find_run("B");
  REQUIRE(bold2 != nullptr);
  CHECK(bold2->bold);
  const Markdown_run *italic2 = find_run("I");
  REQUIRE(italic2 != nullptr);
  CHECK(italic2->italic);
  const Markdown_run *strike = find_run("s");
  REQUIRE(strike != nullptr);
  CHECK(strike->strike);
  std::string joined;
  for (const Markdown_run &run : runs)
    joined += run.text;
  CHECK(joined.find("*lit*") != std::string::npos);
  CHECK(joined.find("tag") != std::string::npos);
  CHECK(joined.find("<y>") != std::string::npos); // unknown tag stays literal
}

TEST_CASE("text_fit: horizontal scroll window keeps the caret visible") {
  const auto measure = [](std::string_view text) {
    return static_cast<float>(text.size());
  };
  const std::string text = "abcdefghij";
  // Window of 5 px, 3 for "...": only two bytes before the caret fit.
  CHECK(otter::ui::text_fit::scroll_window_start(text, 8, 5.0f, 3.0f,
                                                 measure) == 6);
  CHECK(otter::ui::text_fit::scroll_window_start(text, 0, 5.0f, 3.0f,
                                                 measure) == 0);
  // UTF-8 boundaries: "a中b" is 5 bytes (中 spans 1..3). A byte-wise walk
  // could land inside the code point; the window must start on its lead
  // byte instead.
  const std::string cjk = "a\xe4\xb8\xad"
                          "b";
  CHECK(otter::ui::text_fit::scroll_window_start(cjk, 5, 7.0f, 3.0f, measure) ==
        1);
}

// The dashboard's logo seam: a known shape rasterizes to the expected
// size and colour; garbage and empty input refuse.
TEST_CASE("rasterize_svg draws a known shape") {
  const std::string svg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 10 10">)"
      R"(<rect width="10" height="10" fill="#ff0000"/></svg>)";
  const auto image = otter::render::rasterize_svg(svg, 20.0f);
  REQUIRE(image.has_value());
  CHECK(image->width == 20);
  CHECK(image->height == 20);
  REQUIRE(image->pixels.size() == 20 * 20 * 4);
  // The centre pixel is the fill colour (the edges antialias).
  const std::size_t at = (10 * 20 + 10) * 4;
  CHECK(image->pixels[at] == 255);
  CHECK(image->pixels[at + 1] == 0);
  CHECK(image->pixels[at + 2] == 0);
  CHECK(image->pixels[at + 3] == 255);
}

TEST_CASE("rasterize_svg refuses garbage and empty input") {
  CHECK_FALSE(otter::render::rasterize_svg("not svg", 20.0f).has_value());
  CHECK_FALSE(otter::render::rasterize_svg("", 20.0f).has_value());
}

// The shipped logo asset must rasterize into real content: nanosvg ignores
// <g transform>, so a traced asset with baked-in transforms is the contract.
// These pins catch an empty or palette-degraded rasterization.
TEST_CASE("shipped logo asset rasterizes with all four plane colours") {
  std::filesystem::path asset;
  for (auto dir = std::filesystem::current_path(); !dir.empty();
       dir = dir.parent_path()) {
    const auto candidate = dir / "src" / "render" / "assets" / "logo.svg";
    if (std::filesystem::exists(candidate)) {
      asset = candidate;
      break;
    }
  }
  REQUIRE_MESSAGE(!asset.empty(), "logo.svg not found from the working tree");
  std::ifstream in(asset, std::ios::binary);
  REQUIRE(in.good());
  const std::string bytes{std::istreambuf_iterator<char>(in),
                          std::istreambuf_iterator<char>()};

  const auto image = otter::render::rasterize_svg(bytes, 96.0f);
  REQUIRE(image.has_value());
  CHECK(image->width > 0);
  CHECK(image->height == 96);
  REQUIRE(image->pixels.size() ==
          static_cast<std::size_t>(image->width) * image->height * 4);

  std::size_t opaque = 0;
  bool teal = false, cream = false, tan = false, dark = false;
  for (std::size_t i = 0; i + 3 < image->pixels.size(); i += 4) {
    if (image->pixels[i + 3] < 200)
      continue;
    ++opaque;
    const int r = image->pixels[i], g = image->pixels[i + 1],
              b = image->pixels[i + 2];
    const bool is_cream = r > 210 && g > 200 && b > 180;   // mane
    const bool is_tan = r > 160 && r < 220 && g > 115 && g < 170 && b < 130;
    const bool is_dark = r < 40 && g < 70 && b < 90;       // nose / eyes / brace
    const bool is_teal = !is_cream && !is_tan && !is_dark && b > g && g > r;
    teal |= is_teal;
    cream |= is_cream;
    tan |= is_tan;
    dark |= is_dark;
  }
  CHECK(opaque > static_cast<std::size_t>(image->width) * image->height / 10);
  CHECK_MESSAGE(teal, "head colour missing from the rasterization");
  CHECK_MESSAGE(cream, "mane colour missing from the rasterization");
  CHECK_MESSAGE(tan, "chest colour missing from the rasterization");
  CHECK_MESSAGE(dark, "nose/brace colour missing from the rasterization");
}

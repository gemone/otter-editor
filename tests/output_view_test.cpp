// Output log model (no SDL, no window): append/cap eviction, follow-the-tail
// and scroll transitions, plus the shared UTF-8 width-fitting helpers.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "render/render.h"
#include "ui/output_view.h"
#include "ui/text_fit.h"

using otter::ui::Output_view;

namespace {

// A deterministic stand-in for the font: width == byte length. Enough to
// exercise code-point-boundary truncation without loading freetype.
float byte_width(std::string_view text) {
  return static_cast<float>(text.size());
}

// Records what the panel paints so the clip/ellipsis/row-bound logic can be
// checked without a window. measure_text stays 1 column per byte.
class Recording_backend final : public otter::render::Backend {
public:
  struct Text_run {
    float x;
    float y;
    std::string text;
    otter::render::Color color;
  };

  void clear(otter::render::Color) override {}
  void draw_rect(float x, float y, float w, float h,
                 otter::render::Color) override {
    rects.push_back({x, y, w, h});
  }
  void draw_text(float x, float y, std::string_view text,
                 otter::render::Color color) override {
    texts.push_back({x, y, std::string(text), color});
  }
  void present() override {}
  float line_height() const override { return line_height_; }
  float text_ascent() const override { return 0.0f; }
  float measure_text(std::string_view text) const override {
    return byte_width(text);
  }

  struct Rect_run {
    float x, y, w, h;
  };
  float line_height_ = 10.0f;
  std::vector<Rect_run> rects;
  std::vector<Text_run> texts;
};

} // namespace

TEST_CASE("output: append keeps the last line visible while following") {
  Output_view panel;
  CHECK(panel.following());
  // No geometry pass ran, so the viewport floors at one row: the tail is the
  // last line and a follower sits on it.
  panel.append("one");
  CHECK(panel.first_row() == 0);
  panel.append("two");
  CHECK(panel.first_row() == 1);
  panel.append("three");
  CHECK(panel.first_row() == 2);
  REQUIRE(panel.lines().size() == 3);
  CHECK(panel.lines().back() == "three");
}

TEST_CASE("output: appending past the cap drops the oldest lines") {
  Output_view panel(/*cap=*/3);
  CHECK(panel.cap() == 3);
  for (const char *line : {"a", "b", "c", "d", "e"})
    panel.append(line);
  REQUIRE(panel.lines().size() == 3);
  CHECK(panel.lines()[0] == "c");
  CHECK(panel.lines()[1] == "d");
  CHECK(panel.lines()[2] == "e");
  // A follower stays on the new tail.
  CHECK(panel.first_row() == 2);
}

TEST_CASE("output: scrolling up detaches following") {
  Output_view panel;
  panel.append("one");
  panel.append("two");
  panel.append("three");
  REQUIRE(panel.following());
  panel.scroll_rows(-1);
  CHECK_FALSE(panel.following());
  CHECK(panel.first_row() == 1);
  // Detached: a new line must not yank the view back to the tail.
  panel.append("four");
  CHECK_FALSE(panel.following());
  CHECK(panel.first_row() == 1);
}

TEST_CASE("output: scrolling back to the bottom re-attaches following") {
  Output_view panel;
  for (const char *line : {"a", "b", "c"})
    panel.append(line);
  panel.scroll_rows(-2);
  REQUIRE_FALSE(panel.following());
  // Down one does not reach the tail yet (rows 0..0 would be the top of a
  // one-row window over three lines: bottom is 2).
  panel.scroll_rows(1);
  CHECK_FALSE(panel.following());
  // Down again reaches the tail.
  panel.scroll_rows(1);
  CHECK(panel.following());
  CHECK(panel.first_row() == 2);
  panel.append("d");
  CHECK(panel.first_row() == 3); // following kept the new tail visible
}

TEST_CASE("output: scroll_to_bottom resumes following from anywhere") {
  Output_view panel;
  panel.append("a");
  panel.append("b");
  panel.scroll_to_top();
  // Two lines, a one-row viewport: the top is NOT the tail, so following is
  // off, but a later scroll_to_bottom turns it back on at the tail.
  REQUIRE_FALSE(panel.following());
  CHECK(panel.first_row() == 0);
  panel.scroll_to_bottom();
  CHECK(panel.following());
  CHECK(panel.first_row() == 1);
}

TEST_CASE("output: clear resets lines, scroll and following") {
  Output_view panel;
  panel.append("a");
  panel.append("b");
  panel.scroll_to_top();
  REQUIRE_FALSE(panel.following());
  panel.clear();
  CHECK(panel.lines().empty());
  CHECK(panel.first_row() == 0);
  CHECK(panel.following());
  panel.append("fresh");
  CHECK(panel.first_row() == 0);
  REQUIRE(panel.lines().size() == 1);
  CHECK(panel.lines()[0] == "fresh");
}

TEST_CASE("output: cap eviction keeps a detached window on the same lines") {
  Output_view panel(/*cap=*/4);
  for (const char *line : {"a", "b", "c", "d"})
    panel.append(line);
  // Detach from the tail, parking the window on "c" (index 2).
  panel.scroll_rows(-1);
  REQUIRE_FALSE(panel.following());
  REQUIRE(panel.first_row() == 2);
  REQUIRE(panel.lines()[2] == "c");

  // The append evicts "a"; first_row_ shifts by the dropped count so the
  // window still shows "c" instead of jumping a line.
  panel.append("e");
  REQUIRE(panel.lines().size() == 4);
  CHECK(panel.lines()[0] == "b");
  CHECK(panel.first_row() == 1);
  CHECK(panel.lines()[panel.first_row()] == "c");
}

TEST_CASE("output: render paints one row per line, clipped to the rect") {
  Output_view panel;
  for (const char *line : {"a", "b", "c"})
    panel.append(line);
  Recording_backend backend;
  // Ten-pixel rows in a twenty-pixel rect: only two rows fit, and a follower
  // shows the newest two.
  panel.render(backend, otter::ui::Rect{0.0f, 0.0f, 10.0f, 20.0f},
               otter::ui::Chrome{});
  CHECK(panel.viewport_rows() == 2);
  CHECK(panel.first_row() == 1);
  REQUIRE(backend.texts.size() == 2);
  CHECK(backend.texts[0].text == "b");
  CHECK(backend.texts[0].y == 0.0f);
  CHECK(backend.texts[1].text == "c");
  CHECK(backend.texts[1].y == 10.0f);
  // The background is painted even before any text, so a toggle cannot leave
  // the panel beneath showing through.
  REQUIRE(backend.rects.size() == 1);
  CHECK(backend.rects[0].w == 10.0f);
  CHECK(backend.rects[0].h == 20.0f);
}

TEST_CASE("output: render ellipsizes a line wider than the panel") {
  Output_view panel;
  panel.append(std::string(100, 'x'));
  Recording_backend backend;
  // x = 4px pad, available = 6px; the ellipsis is 3 bytes wide, so the
  // prefix can keep 3 bytes and the glyph lands right after it.
  panel.render(backend, otter::ui::Rect{0.0f, 0.0f, 10.0f, 10.0f},
               otter::ui::Chrome{});
  REQUIRE(backend.texts.size() == 2);
  CHECK(backend.texts[0].text == "xxx");
  CHECK(backend.texts[0].x == 4.0f);
  CHECK(backend.texts[1].text == "\xe2\x80\xa6"); // U+2026
  CHECK(backend.texts[1].x == 7.0f);
}

TEST_CASE("output: render bounds a pathological line") {
  Output_view panel;
  panel.append(std::string(100000, 'x'));
  Recording_backend backend;
  // The candidate is capped before fitting, so this still resolves to the
  // same tiny prefix instead of measuring the whole line per code point.
  panel.render(backend, otter::ui::Rect{0.0f, 0.0f, 10.0f, 10.0f},
               otter::ui::Chrome{});
  REQUIRE(backend.texts.size() == 2);
  CHECK(backend.texts[0].text == "xxx");
}

TEST_CASE("output: a degenerate rect paints no text") {
  Output_view panel;
  panel.append("a");
  Recording_backend backend;
  panel.render(backend, otter::ui::Rect{}, otter::ui::Chrome{});
  CHECK(backend.texts.empty());
  CHECK(panel.viewport_rows() == 1);
}

TEST_CASE("text_fit: utf8_floor never splits a code point") {
  const std::string_view text = "汉字"; // 6 bytes, two 3-byte code points
  CHECK(otter::ui::text_fit::utf8_floor(text, 6) == 6);
  CHECK(otter::ui::text_fit::utf8_floor(text, 3) == 3);
  // 4 and 5 land on continuation bytes of the second character: walk back.
  CHECK(otter::ui::text_fit::utf8_floor(text, 4) == 3);
  CHECK(otter::ui::text_fit::utf8_floor(text, 5) == 3);
  // 2 is inside the first character: walk back to its lead byte (0).
  CHECK(otter::ui::text_fit::utf8_floor(text, 2) == 0);
  // Out-of-range clamps to the end (still a boundary).
  CHECK(otter::ui::text_fit::utf8_floor(text, 99) == 6);
}

TEST_CASE("text_fit: fit_prefix truncates on a code-point boundary") {
  const std::string_view text = "aé"; // 'a' + 2-byte 'é' = 3 bytes
  const std::string_view fitted =
      otter::ui::text_fit::fit_prefix(text, 2.0f, 0.0f, byte_width);
  CHECK(fitted == "a");
  // The whole string fits: returned verbatim.
  CHECK(otter::ui::text_fit::fit_prefix(text, 3.0f, 0.0f, byte_width) == text);
  // A wide character that does not fit whole is dropped, not split.
  const std::string_view wide = "a汉"; // 4 bytes
  CHECK(otter::ui::text_fit::fit_prefix(wide, 3.0f, 0.0f, byte_width) == "a");
}

TEST_CASE("text_fit: ellipsize reports truncation and reserves its glyph") {
  const std::string_view fits = "abc";
  const auto exact =
      otter::ui::text_fit::ellipsize(fits, 3.0f, 1.0f, byte_width);
  CHECK_FALSE(exact.truncated);
  CHECK(exact.prefix == "abc");

  // Reserve one column for the ellipsis, so "abcd" keeps only "ab".
  const auto cut =
      otter::ui::text_fit::ellipsize("abcd", 3.0f, 1.0f, byte_width);
  CHECK(cut.truncated);
  CHECK(cut.prefix == "ab");

  // A multi-byte character at the cut is never split.
  const auto unicode =
      otter::ui::text_fit::ellipsize("a汉", 3.0f, 1.0f, byte_width);
  CHECK(unicode.truncated);
  CHECK(unicode.prefix == "a");
}

TEST_CASE("output: severity-tagged rows use distinct colours") {
  Output_view panel;
  for (const char *line :
       {"[ERROR] e", "[WARNING] w", "[INFO] i", "[DEBUG] d", "plain"})
    panel.append(line);
  Recording_backend backend;
  panel.render(backend, otter::ui::Rect{0.0f, 0.0f, 400.0f, 50.0f},
               otter::ui::Chrome{});
  const auto colour_of = [&](std::string_view prefix) {
    for (const Recording_backend::Text_run &run : backend.texts)
      if (run.text.rfind(prefix, 0) == 0)
        return run.color;
    return otter::render::Color{0, 0, 0, 0};
  };
  const otter::render::Color plain = colour_of("plain");
  CHECK(colour_of("[ERROR]") != plain);
  CHECK(colour_of("[WARNING]") != plain);
  CHECK(colour_of("[INFO]") != plain);
  CHECK(colour_of("[DEBUG]") != plain);
}

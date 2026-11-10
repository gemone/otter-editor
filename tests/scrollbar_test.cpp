// Overlay scrollbar geometry: pure maths, no Backend/SDL. Tracks hug the
// panel's right/bottom edge, thumbs scale with the page and hide when the
// content fits, and the pointer mapping centres the thumb under the cursor.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "ui/scrollbar.h"

#include <cmath>

using namespace otter::ui;

namespace {

Scrollbar_input make_input(Rect panel, Scrollbar_metrics vertical,
                           bool vertical_allowed) {
  Scrollbar_input in;
  in.panel = panel;
  in.vertical = vertical;
  in.vertical_allowed = vertical_allowed;
  return in;
}

} // namespace

TEST_CASE("an empty panel has no bars and no hit zone") {
  Scrollbar_input in;
  in.panel = Rect{0.0f, 0.0f, 0.0f, 0.0f};
  in.vertical = {0.0f, 0.5f};
  in.vertical_allowed = true;
  const Scrollbar_geometry geo = compute_scrollbars(in);
  CHECK_FALSE(geo.vertical.visible);
  CHECK_FALSE(geo.horizontal.visible);
  CHECK(scrollbar_hit(geo, 0.0f, 0.0f) == Scroll_axis::none);
}

TEST_CASE("vertical track hugs the right edge and the thumb the page") {
  const Scrollbar_geometry geo = compute_scrollbars(
      make_input({0.0f, 0.0f, 100.0f, 200.0f}, {0.0f, 0.2f}, true));
  REQUIRE(geo.vertical.visible);
  CHECK(geo.vertical.track.x == 90.0f);
  CHECK(geo.vertical.track.y == 0.0f);
  CHECK(geo.vertical.track.w == 10.0f);
  CHECK(geo.vertical.track.h == 200.0f);
  // 20% page -> 40 px thumb, at the top for position 0.
  CHECK(geo.vertical.thumb.x == 90.0f);
  CHECK(geo.vertical.thumb.y == 0.0f);
  CHECK(geo.vertical.thumb.w == 10.0f);
  CHECK(geo.vertical.thumb.h == 40.0f);
  CHECK_FALSE(geo.horizontal.visible);
}

TEST_CASE("the thumb never shrinks below the minimum grab size") {
  const Scrollbar_geometry geo = compute_scrollbars(
      make_input({0.0f, 0.0f, 100.0f, 200.0f}, {0.0f, 0.01f}, true));
  REQUIRE(geo.vertical.visible);
  CHECK(geo.vertical.thumb.h == kScrollbarMinThumb);
  // Literal, independent of the constant: the spec fixes the floor at 24 px.
  CHECK(geo.vertical.thumb.h >= 24.0f);
}

TEST_CASE("auto-hide when the whole content fits") {
  // Page 1 (or more) means nothing to scroll on that axis.
  CHECK_FALSE(
      compute_scrollbars(make_input({0, 0, 100, 200}, {0.0f, 1.0f}, true))
          .vertical.visible);
  CHECK_FALSE(
      compute_scrollbars(make_input({0, 0, 100, 200}, {0.5f, 2.0f}, true))
          .vertical.visible);
  // An axis the caller suppresses is hidden regardless of the page.
  CHECK_FALSE(
      compute_scrollbars(make_input({0, 0, 100, 200}, {0.0f, 0.5f}, false))
          .vertical.visible);
}

TEST_CASE("thumb edges round to whole pixels") {
  const float page = 1.0f / 3.0f; // 66.67 px of a 200 px track
  const Scrollbar_geometry geo =
      compute_scrollbars(make_input({0, 0, 100, 200}, {0.0f, page}, true));
  REQUIRE(geo.vertical.visible);
  CHECK(geo.vertical.thumb.h == 67.0f);
}

TEST_CASE("mid position places the thumb mid travel") {
  // page 0.5 -> thumb 100, travel 100; position 0.25 of the free range
  // (0..0.5) is halfway, so the thumb starts at 50.
  const Scrollbar_geometry geo =
      compute_scrollbars(make_input({0, 0, 100, 200}, {0.25f, 0.5f}, true));
  REQUIRE(geo.vertical.visible);
  CHECK(geo.vertical.thumb.y == 50.0f);
  CHECK(geo.vertical.thumb.h == 100.0f);
}

TEST_CASE("horizontal track hugs the bottom edge") {
  Scrollbar_input in = make_input({0.0f, 0.0f, 200.0f, 100.0f}, {}, false);
  in.horizontal = {0.0f, 0.5f};
  in.horizontal_allowed = true;
  const Scrollbar_geometry geo = compute_scrollbars(in);
  REQUIRE(geo.horizontal.visible);
  CHECK(geo.horizontal.track.x == 0.0f);
  CHECK(geo.horizontal.track.y == 90.0f);
  CHECK(geo.horizontal.track.w == 200.0f);
  CHECK(geo.horizontal.track.h == 10.0f);
  CHECK(geo.horizontal.thumb.x == 0.0f);
  CHECK(geo.horizontal.thumb.y == 90.0f);
  CHECK(geo.horizontal.thumb.w == 100.0f);
  CHECK(geo.horizontal.thumb.h == 10.0f);
  CHECK_FALSE(geo.vertical.visible);
}

TEST_CASE("the horizontal bar only exists when its axis is allowed") {
  Scrollbar_input in = make_input({0.0f, 0.0f, 200.0f, 100.0f}, {}, false);
  in.horizontal = {0.0f, 0.5f};
  in.horizontal_allowed = false;
  CHECK_FALSE(compute_scrollbars(in).horizontal.visible);
  in.horizontal_allowed = true;
  CHECK(compute_scrollbars(in).horizontal.visible);
}

TEST_CASE("horizontal thumb reaches the far end at max position") {
  Scrollbar_input in = make_input({0.0f, 0.0f, 200.0f, 100.0f}, {}, false);
  in.horizontal = {0.5f, 0.5f}; // max position == 1 - page
  in.horizontal_allowed = true;
  const Scrollbar_geometry geo = compute_scrollbars(in);
  REQUIRE(geo.horizontal.visible);
  CHECK(geo.horizontal.thumb.x == 100.0f);
}

TEST_CASE("the corner belongs to the horizontal bar") {
  Scrollbar_input in =
      make_input({0.0f, 0.0f, 100.0f, 100.0f}, {0.0f, 0.5f}, true);
  in.horizontal = {0.0f, 0.5f};
  in.horizontal_allowed = true;
  const Scrollbar_geometry geo = compute_scrollbars(in);
  REQUIRE(geo.vertical.visible);
  REQUIRE(geo.horizontal.visible);
  // Bottom-right pixel: both tracks cover it; horizontal wins by design.
  CHECK(scrollbar_hit(geo, 95.0f, 95.0f) == Scroll_axis::horizontal);
  // Right edge above the horizontal strip: vertical.
  CHECK(scrollbar_hit(geo, 95.0f, 50.0f) == Scroll_axis::vertical);
  // Bottom edge left of the vertical strip: horizontal.
  CHECK(scrollbar_hit(geo, 50.0f, 95.0f) == Scroll_axis::horizontal);
  // Interior: none.
  CHECK(scrollbar_hit(geo, 50.0f, 50.0f) == Scroll_axis::none);
}

TEST_CASE("fraction reads the thumb centre and clamps at the ends") {
  Scrollbar_bar bar;
  bar.visible = true;
  bar.track = Rect{0.0f, 0.0f, 10.0f, 100.0f};
  bar.thumb = Rect{0.0f, 0.0f, 10.0f, 20.0f}; // travel 80
  // Pointer at the track's top is before the thumb centre -> 0.
  CHECK(scrollbar_fraction(bar, Scroll_axis::vertical, 0.0f) == 0.0f);
  // Centred on the thumb's centre -> 0.
  CHECK(scrollbar_fraction(bar, Scroll_axis::vertical, 10.0f) == 0.0f);
  // Halfway along the travel.
  CHECK(scrollbar_fraction(bar, Scroll_axis::vertical, 50.0f) == 0.5f);
  // Past the end clamps to 1.
  CHECK(scrollbar_fraction(bar, Scroll_axis::vertical, 100.0f) == 1.0f);
  CHECK(scrollbar_fraction(bar, Scroll_axis::vertical, 1000.0f) == 1.0f);
}

TEST_CASE("a full-length thumb has no travel and maps to zero") {
  Scrollbar_bar bar;
  bar.visible = true;
  bar.track = Rect{0.0f, 0.0f, 10.0f, 100.0f};
  bar.thumb = Rect{0.0f, 0.0f, 10.0f, 100.0f};
  CHECK(scrollbar_travel(bar, Scroll_axis::vertical) == 0.0f);
  CHECK(scrollbar_fraction(bar, Scroll_axis::vertical, 50.0f) == 0.0f);
}

TEST_CASE("tiny panels clamp the strip and the thumb") {
  // Thickness is min(10, w, h): an 8 px tall panel gets an 8 px strip and the
  // 24 px minimum thumb clamps down to the track.
  const Scrollbar_geometry short_panel = compute_scrollbars(
      make_input({0.0f, 0.0f, 100.0f, 8.0f}, {0.0f, 0.1f}, true));
  REQUIRE(short_panel.vertical.visible);
  CHECK(short_panel.vertical.track.h == 8.0f);
  CHECK(short_panel.vertical.thumb.h == 8.0f);

  const Scrollbar_geometry tiny = compute_scrollbars(
      make_input({0.0f, 0.0f, 4.0f, 4.0f}, {0.0f, 0.1f}, true));
  REQUIRE(tiny.vertical.visible);
  CHECK(tiny.vertical.track.h == 4.0f);
  CHECK(tiny.vertical.thumb.h == 4.0f);
}

TEST_CASE("make_bar and scrollbar_fraction round-trip") {
  // position 0.5 of the free range, page 0.25 on a 200 px track: thumb 50,
  // travel 150, scroll = 0.5/0.75 = 0.667, thumb starts at 100 and its
  // centre at 125. The fraction there is (125 - 25) / 150 = 0.667 (1 px tol).
  const Scrollbar_geometry v = compute_scrollbars(
      make_input({0.0f, 0.0f, 100.0f, 200.0f}, {0.5f, 0.25f}, true));
  REQUIRE(v.vertical.visible);
  const float v_centre = v.vertical.thumb.y + v.vertical.thumb.h / 2.0f;
  // The pointer grabs the thumb's centre, so its fraction is the position
  // fraction of the free travel (0.5/0.75 -> 0.667) — allow 1 px of rounding.
  CHECK(scrollbar_fraction(v.vertical, Scroll_axis::vertical, v_centre) ==
        doctest::Approx(0.667f).epsilon(0.01f));

  Scrollbar_input in = make_input({0.0f, 0.0f, 200.0f, 100.0f}, {}, false);
  in.horizontal = {0.5f, 0.25f};
  in.horizontal_allowed = true;
  const Scrollbar_geometry h = compute_scrollbars(in);
  REQUIRE(h.horizontal.visible);
  const float h_centre = h.horizontal.thumb.x + h.horizontal.thumb.w / 2.0f;
  CHECK(scrollbar_fraction(h.horizontal, Scroll_axis::horizontal, h_centre) ==
        doctest::Approx(0.667f).epsilon(0.01f));

  // A hidden bar has no fraction to report.
  CHECK(scrollbar_fraction(Scrollbar_bar{}, Scroll_axis::vertical, 10.0f) ==
        0.0f);
}

TEST_CASE("a stale position keeps the thumb inside the track") {
  // position 1.0 is past the scrollable range for page 0.5; it must clamp to
  // the far end, never paint outside the track.
  const Scrollbar_geometry v = compute_scrollbars(
      make_input({0.0f, 0.0f, 100.0f, 200.0f}, {1.0f, 0.5f}, true));
  REQUIRE(v.vertical.visible);
  CHECK(v.vertical.thumb.y >= v.vertical.track.y);
  CHECK(v.vertical.thumb.y + v.vertical.thumb.h <=
        v.vertical.track.y + v.vertical.track.h);

  // A page just under 1 rounds the thumb to a full track; it must still stay
  // inside and report no travel (so a drag is a no-op, not a snap to top).
  const Scrollbar_geometry full = compute_scrollbars(
      make_input({0.0f, 0.0f, 100.0f, 200.0f}, {0.0f, 0.998f}, true));
  REQUIRE(full.vertical.visible);
  CHECK(full.vertical.thumb.y + full.vertical.thumb.h <=
        full.vertical.track.y + full.vertical.track.h);
  CHECK(scrollbar_travel(full.vertical, Scroll_axis::vertical) == 0.0f);
  CHECK(scrollbar_fraction(full.vertical, Scroll_axis::vertical, 150.0f) ==
        0.0f);
}

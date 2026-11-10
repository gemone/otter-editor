// Pure list-panel row geometry: hit testing, scroll clamping and the
// minimal scroll that reveals a row. No window, no render backend.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "ui/list_view.h"

using otter::ui::list_view::clamp_first_row;
using otter::ui::list_view::row_at;
using otter::ui::list_view::scroll_to_show;

TEST_CASE("row_at maps local y through the scroll offset and line height") {
  // Rows start at the top edge; y=0 is the first drawn row, not row -1.
  CHECK(row_at(0.0f, 10.0f, 0, 30) == std::optional<std::size_t>(0));
  CHECK(row_at(9.9f, 10.0f, 0, 30) == std::optional<std::size_t>(0));
  CHECK(row_at(10.0f, 10.0f, 0, 30) == std::optional<std::size_t>(1));
  CHECK(row_at(25.0f, 10.0f, 0, 30) == std::optional<std::size_t>(2));
  // The offset shifts the mapping: the first drawn row IS first_row.
  CHECK(row_at(0.0f, 10.0f, 5, 30) == std::optional<std::size_t>(5));
  CHECK(row_at(19.0f, 10.0f, 5, 30) == std::optional<std::size_t>(6));
  // Past the last row (and above the list, or a degenerate line height) is
  // "no row": a click there must keep the selection.
  CHECK_FALSE(row_at(300.0f, 10.0f, 0, 30).has_value());
  CHECK_FALSE(row_at(0.0f, 10.0f, 30, 30).has_value());
  CHECK_FALSE(row_at(-1.0f, 10.0f, 0, 30).has_value());
  CHECK_FALSE(row_at(0.0f, 0.0f, 0, 30).has_value());
  CHECK_FALSE(row_at(0.0f, 10.0f, 0, 0).has_value());
}

TEST_CASE("clamp_first_row keeps the offset inside the list") {
  CHECK(clamp_first_row(0, 10, 4) == 0);
  CHECK(clamp_first_row(6, 10, 4) == 6);
  CHECK(clamp_first_row(20, 10, 4) == 6); // last full page starts at 6
  CHECK(clamp_first_row(5, 2, 4) == 0);   // the list fits: no scroll
  CHECK(clamp_first_row(5, 0, 4) == 0);   // empty
  // A zero-height viewport cannot pin anything: only the lower bound holds.
  CHECK(clamp_first_row(7, 10, 0) == 7);
}

TEST_CASE("scroll_to_show moves the offset by the minimum amount") {
  // Already visible: untouched.
  CHECK(scroll_to_show(5, 7, 30, 5) == 5);
  // Above the window: snap it to the top edge.
  CHECK(scroll_to_show(5, 2, 30, 5) == 2);
  // Below the window: snap it to the bottom edge.
  CHECK(scroll_to_show(5, 12, 30, 5) == 8);
  // Clamped at the last page.
  CHECK(scroll_to_show(0, 29, 30, 5) == 25);
  // A viewport that has not been measured yet still scrolls to the row.
  CHECK(scroll_to_show(0, 3, 30, 0) == 3);
  CHECK(scroll_to_show(0, 0, 30, 0) == 0);
  // A selection on a row that no longer exists clamps instead of scrolling
  // past the end.
  CHECK(scroll_to_show(0, 99, 10, 4) == 6);
}

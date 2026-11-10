// Pure row geometry for a single-column list panel: which row a pointer
// hits, how the scroll offset clamps, and the minimal scroll that reveals a
// row. No render, no SDL: the arithmetic is unit-tested without a window,
// and the file tree panel feeds its rendered rect and line height through
// here.

#pragma once

#include <algorithm>
#include <cstddef>
#include <optional>

#include "ui/layout.h"

namespace otter::ui::list_view {

// The row under a local y. A point past the last row is "no row" (a click
// below the list must keep the selection rather than clear it).
inline std::optional<std::size_t> row_at(float local_y, float line_height,
                                         std::size_t first_row,
                                         std::size_t row_count) {
  if (local_y < 0.0f || line_height <= 0.0f || first_row >= row_count)
    return std::nullopt;
  const std::size_t offset = static_cast<std::size_t>(local_y / line_height);
  const std::size_t row = first_row + offset;
  if (row >= row_count)
    return std::nullopt;
  return row;
}

// The largest valid first row: the last full page of the list.
inline std::size_t max_first_row(std::size_t row_count,
                                 std::size_t visible_rows) {
  return row_count > visible_rows ? row_count - visible_rows : 0;
}

// The offset never passes the last full page, and an offset left behind by a
// shrunken list snaps back into range.
inline std::size_t clamp_first_row(std::size_t first_row, std::size_t row_count,
                                   std::size_t visible_rows) {
  return std::min(first_row, max_first_row(row_count, visible_rows));
}

// Row geometry for one rect: whole rows that fit, the scroll-window floor
// (never zero, so a follower has a coherent window before the first geometry
// pass) and the rows actually painted from `first_row` down. Shared by every
// single-column panel so a degenerate rect cannot make render and the metrics
// pass disagree.
struct Row_window {
  std::size_t full_rows = 0;
  std::size_t viewport_rows = 1;
  std::size_t drawn_rows = 0;
};

inline Row_window window(const Rect &area, float line_height,
                         std::size_t row_count, std::size_t first_row) {
  Row_window out;
  if (area.empty() || line_height <= 0.0f)
    return out;
  out.full_rows = static_cast<std::size_t>(area.h / line_height);
  out.viewport_rows = std::max<std::size_t>(1, out.full_rows);
  const std::size_t remaining =
      row_count > first_row ? row_count - first_row : 0;
  out.drawn_rows = std::min(out.full_rows, remaining);
  return out;
}

// The smallest move that puts `row` inside [first_row, first_row + visible).
// A zero-height viewport counts as one row so a selection made before the
// first geometry pass still scrolls to itself instead of leaving the offset
// unclamped; the caller replaces it once the real geometry is known.
inline std::size_t scroll_to_show(std::size_t first_row, std::size_t row,
                                  std::size_t row_count,
                                  std::size_t visible_rows) {
  const std::size_t rows = std::max<std::size_t>(1, visible_rows);
  std::size_t out = first_row;
  if (row < out)
    out = row; // above the window: put it on the top edge
  else if (row >= out + rows)
    out = row - rows + 1; // below it: put it on the bottom edge
  return clamp_first_row(out, row_count, rows);
}

} // namespace otter::ui::list_view

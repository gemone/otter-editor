#include "editor/viewport.h"

#include <algorithm>

namespace otter::editor {

namespace {
constexpr std::size_t kWindow = 128; // cached lines around the viewport
}

Viewport::Viewport(const document::Document &doc) : doc_(doc) {
  entries_.resize(kWindow);
}

void Viewport::reset_window(std::size_t line) {
  const std::size_t base = (line >= kWindow / 2) ? line - kWindow / 2 : 0;
  if (base == base_)
    return;

  if (base > base_ && base < base_ + kWindow) {
    // slide down: entries for lines >= base survive, shifted left; a small
    // wheel scroll reuses ~125 of the 128 fetched lines instead of none
    const std::size_t delta = base - base_;
    std::shift_left(entries_.begin(), entries_.end(),
                    static_cast<std::ptrdiff_t>(delta));
    for (std::size_t i = kWindow - delta; i < kWindow; ++i)
      entries_[i] = Entry{};
  } else if (base < base_ && base + kWindow > base_) {
    // slide up: entries for lines < base_ + kWindow survive, shifted right
    const std::size_t delta = base_ - base;
    std::shift_right(entries_.begin(), entries_.end(),
                     static_cast<std::ptrdiff_t>(delta));
    for (std::size_t i = 0; i < delta; ++i)
      entries_[i] = Entry{};
  } else {
    entries_.assign(kWindow, {}); // far jump: nothing is worth keeping
  }
  base_ = base;
}

void Viewport::on_change(const document::Change &change) {
  if (change.first_line < base_) {
    // edit above the cached window shifted every line number: the whole
    // cache is stale, not just the tail (the scroll position survives)
    invalidate_all();
  } else {
    const std::size_t first = change.first_line - base_;
    for (std::size_t i = first; i < entries_.size(); ++i) {
      // clear without shrinking: refills reuse the buffer, so steady-state
      // editing does not churn allocations
      entries_[i].valid = false;
      entries_[i].text.clear();
      entries_[i].byte_start = 0;
    }
  }
  // a shrinking edit may pull the last valid line under the view
  if (first_line_ > max_first())
    first_line_ = max_first();
}

void Viewport::invalidate_all() {
  for (auto &e : entries_) {
    e.valid = false;
    e.text.clear();
    e.byte_start = 0;
  }
  base_ = 0;
}

void Viewport::drop_all() {
  invalidate_all();
  first_line_ = 0;
}

void Viewport::set_geometry(std::size_t visible_rows) {
  visible_rows_ = visible_rows == 0 ? 1 : visible_rows;
}

std::size_t Viewport::max_first() const {
  const std::size_t total = doc_.line_count();
  return total >= visible_rows_ ? total - visible_rows_ : 0;
}

void Viewport::scroll_by(int lines) {
  const std::ptrdiff_t target =
      static_cast<std::ptrdiff_t>(first_line_) + lines;
  if (target <= 0) {
    first_line_ = 0;
  } else if (static_cast<std::size_t>(target) > max_first()) {
    first_line_ = max_first();
  } else {
    first_line_ = static_cast<std::size_t>(target);
  }
}

void Viewport::center_on(std::size_t line) {
  // clamp inside [0, max_first] like everything else; a short document
  // naturally clamps to 0
  const std::size_t rows = visible_rows_;
  const std::size_t max_first =
      doc_.line_count() > rows ? doc_.line_count() - rows : 0;
  const std::size_t want = line > rows / 2 ? line - rows / 2 : 0;
  first_line_ = std::min(want, max_first);
}

void Viewport::ensure_cursor_visible(std::size_t line) {
  if (line < first_line_)
    first_line_ = line;
  const std::size_t last = first_line_ + visible_rows_ - 1;
  if (line > last)
    first_line_ = line + 1 - visible_rows_;
  if (first_line_ > max_first())
    first_line_ = max_first();
}

Viewport::Entry &Viewport::fetch(std::size_t line) {
  if (line < base_ || line >= base_ + entries_.size())
    reset_window(line);
  Entry &e = entries_[line - base_];
  if (!e.valid) {
    e.text = doc_.line_at(line);
    e.byte_start = doc_.byte_offset_of_line(line);
    e.valid = true;
  }
  return e;
}

std::string_view Viewport::line_text(std::size_t line) {
  return fetch(line).text;
}

std::size_t Viewport::line_offset(std::size_t line) {
  return fetch(line).byte_start;
}

} // namespace otter::editor

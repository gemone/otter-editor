#include "editor/viewport.h"

#include <algorithm>

namespace otter::editor {

namespace {
constexpr std::size_t kWindow = 128; // cached lines around the viewport
}

Viewport::Viewport(const document::Document &doc) : doc_(&doc) {
  entries_.resize(kWindow);
}

void Viewport::rebind(const document::Document &doc) {
  doc_ = &doc;
  drop_all();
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
      entries_[i].next_start = Entry::npos;
    }
  }
  // a shrinking edit may pull the last valid line under the view
  clamp_window_end();
}

void Viewport::invalidate_all() {
  for (auto &e : entries_) {
    e.valid = false;
    e.text.clear();
    e.byte_start = 0;
    e.next_start = Entry::npos;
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

void Viewport::clamp_window_end() {
  // The window fits when its last row exists. Only a window running past
  // EOF needs the true total, and the failed line_exists scan has already
  // reached EOF, so line_count() is free.
  if (doc_->line_exists(first_line_ + visible_rows_ - 1))
    return;
  const std::size_t total = doc_->line_count();
  first_line_ = total >= visible_rows_ ? total - visible_rows_ : 0;
}

void Viewport::scroll_by(int lines) {
  const std::ptrdiff_t target =
      static_cast<std::ptrdiff_t>(first_line_) + lines;
  first_line_ = target <= 0 ? 0 : static_cast<std::size_t>(target);
  clamp_window_end();
}

void Viewport::set_first_line(std::size_t line) {
  first_line_ = line;
  clamp_window_end();
}

void Viewport::center_on(std::size_t line) {
  // center the line, then pull the view back only if it runs past EOF
  const std::size_t rows = visible_rows_;
  first_line_ = line > rows / 2 ? line - rows / 2 : 0;
  clamp_window_end();
}

void Viewport::ensure_cursor_visible(std::size_t line) {
  if (line < first_line_)
    first_line_ = line;
  const std::size_t last = first_line_ + visible_rows_ - 1;
  if (line > last)
    first_line_ = line + 1 - visible_rows_;
  clamp_window_end();
}

Viewport::Entry &Viewport::fetch(std::size_t line) {
  if (line < base_ || line >= base_ + entries_.size())
    reset_window(line);
  const std::size_t index = line - base_;
  Entry &e = entries_[index];
  if (!e.valid) {
    // The previous entry already recorded where this line begins, so only a
    // window edge or an invalidated neighbour needs the rope walk.
    const Entry &prev = entries_[index > 0 ? index - 1 : index];
    e.byte_start = index > 0 && prev.valid && prev.next_start != Entry::npos
                       ? prev.next_start
                       : doc_->byte_offset_of_line(line);
    // The next line's existence is known for free inside the line index;
    // only the incomplete frontier needs the (bounded) scan of line_exists.
    const bool has_next =
        line + 1 < doc_->known_line_count() ||
        (!doc_->line_index_complete() && doc_->line_exists(line + 1));
    const std::size_t next_start =
        has_next ? doc_->byte_offset_of_line(line + 1) : doc_->byte_length();
    e.next_start = has_next ? next_start : Entry::npos;
    // Slice a bounded prefix instead of materializing the whole line: the
    // end is the line's own end (the newline or EOF), never the next line.
    std::size_t line_end = next_start;
    if (has_next && line_end > e.byte_start)
      --line_end; // drop the '\n' (same end as Document::line_at)
    e.text = doc_->text_in_range(
        e.byte_start, std::min(line_end, e.byte_start + kLineTextCap));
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

bool Viewport::line_exists(std::size_t line) const {
  return doc_->line_exists(line);
}

} // namespace otter::editor

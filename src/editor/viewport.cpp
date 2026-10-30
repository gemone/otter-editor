#include "editor/viewport.h"

namespace otter::editor {

namespace {
constexpr std::size_t kWindow = 128; // cached lines around the viewport
}

Viewport::Viewport(const document::Document &doc) : doc_(doc) {
  entries_.assign(kWindow, {});
}

void Viewport::reset_window(std::size_t line) {
  base_ = (line >= kWindow / 2) ? line - kWindow / 2 : 0;
  entries_.assign(kWindow, {});
}

void Viewport::on_change(const document::Change &change) {
  if (change.first_line < base_) {
    // edit above the cached window shifted every line number: the whole
    // cache is stale, not just the tail
    drop_all();
    return;
  }
  const std::size_t first = change.first_line - base_;
  for (std::size_t i = first; i < entries_.size(); ++i) {
    entries_[i].valid = false;
    entries_[i].text.clear();
    entries_[i].text.shrink_to_fit();
    entries_[i].width = -1.0f;
  }
}

void Viewport::drop_all() {
  entries_.assign(kWindow, {});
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

void Viewport::ensure_cursor_visible(std::size_t line) {
  if (line < first_line_)
    first_line_ = line;
  const std::size_t last = first_line_ + visible_rows_ - 1;
  if (line > last)
    first_line_ = line + 1 - visible_rows_;
  if (first_line_ > max_first())
    first_line_ = max_first();
}

std::string_view Viewport::line_text(std::size_t line) {
  if (line < base_ || line >= base_ + entries_.size())
    reset_window(line);
  Entry &e = entries_[line - base_];
  if (!e.valid) {
    e.text = doc_.line_at(line);
    e.width = -1.0f;
    e.valid = true;
  }
  return e.text;
}

float Viewport::line_width(std::size_t line, const Measure &measure) {
  const std::string_view text = line_text(line);
  Entry &e = entries_[line - base_];
  if (e.width < 0.0f)
    e.width = measure(text);
  return e.width;
}

} // namespace otter::editor

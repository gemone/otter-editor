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

void Viewport::drop_all() { entries_.assign(kWindow, {}); }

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

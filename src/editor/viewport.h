// Window-level cache of the visible lines' text and measured widths.
// line_at() allocates a std::string per call; the viewport stores a
// sliding window of lines and invalidates from the first affected line on
// edits (tail invalidation — the 50-line-chunk precision from the design
// notes is a later step).

#pragma once

#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "document/document.h"

namespace otter::editor {

class Viewport {
public:
  // Measures a line's rendered width (injected: the editor layer stays
  // render-free).
  using Measure = std::function<float(std::string_view)>;

  explicit Viewport(const document::Document &doc);

  // Fold a document change into the cache: everything from the change's
  // first line on is dropped (line shifts are handled by refetch).
  void on_change(const document::Change &change);

  void drop_all();

  // Cached text of a line (fetches from the document on miss).
  std::string_view line_text(std::size_t line);

  // Cached rendered width; measured on first request per (line, text).
  float line_width(std::size_t line, const Measure &measure);

private:
  struct Entry {
    bool valid = false;
    std::string text;
    float width = -1.0f; // < 0: not measured yet
  };

  // Re-center the window so `line` is covered.
  void reset_window(std::size_t line);

  const document::Document &doc_;
  std::size_t base_ = 0; // line number of entries_[0]
  std::vector<Entry> entries_;
};

} // namespace otter::editor

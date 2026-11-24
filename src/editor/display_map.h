// The view layer between the document and the pixels: document lines in,
// visual rows out. Wrapping, the scroll anchor and the horizontal offset
// live here; nothing in this file knows about fonts, SDL or the App.
//
// The anchor is (document line, wrap segment), never a global row index:
// a streamed multi-gigabyte document has no cheap total row count, and EOF
// is discovered lazily through Viewport::line_exists exactly like the
// editor's own line window.

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <unordered_map>
#include <vector>

#include "document/document.h"
#include "editor/viewport.h"
#include "editor/wrap.h"

namespace otter::editor {

struct Visual_row {
  std::size_t line = 0;         // document line
  std::uint32_t segment = 0;    // wrap segment inside the line (0 based)
  std::uint32_t byte_begin = 0; // offset inside the line text (inclusive)
  std::uint32_t byte_end = 0;   // offset inside the line text (exclusive)
  bool continuation() const { return segment > 0; }
};

class Display_map {
public:
  // The viewport caches line text lazily and is reached non-const.
  explicit Display_map(Viewport &viewport);

  // Re-wrap with new rules. The anchor is preserved by BYTE: the segment
  // holding the old anchor's first byte stays on screen after a resize.
  void set_rules(Wrap_rules rules);
  const Wrap_rules &rules() const { return rules_; }
  // Visible row count (caret visibility needs it); 0 is treated as 1.
  void set_rows(std::size_t rows);

  // Anchor = first visible visual row.
  void set_anchor(std::size_t line, std::uint32_t segment);
  Visual_row anchor() const;

  // Append up to `count` visible rows starting at the anchor. Stops at EOF.
  void fill(std::size_t count, std::vector<Visual_row> &out);

  // Scroll by visual rows (crossing document lines as needed). Clamped at
  // the first row; EOF is discovered lazily.
  void scroll_rows(int delta);
  // Horizontal offset in columns; only meaningful when wrapping is off.
  void scroll_columns(int delta);
  void scroll_columns_to(std::int32_t column);
  std::uint32_t left_column() const { return left_column_; }

  // Pull the anchor so the given caret lands inside the window.
  void ensure_caret_visible(std::size_t line, std::size_t byte_in_line);

  // Segment containing `byte_in_line`; nullopt when the line is unknown.
  std::optional<std::uint32_t> segment_of(std::size_t line,
                                          std::size_t byte_in_line);
  // Break offsets for a line (empty vector when the line does not exist).
  const std::vector<std::uint32_t> &wrap_starts(std::size_t line);

  // Document edit: drop the wrap cache from the first affected line on.
  void on_document_change(const document::Change &change);
  // Another buffer's viewport (a tab switch) or new bytes for the same
  // one: the wrap cache and the horizontal offset belonged to the old
  // buffer and reset, and the anchor re-seats at `anchor` (clamped into the
  // new buffer).
  void rebind(Viewport &viewport, Visual_row anchor = {});

private:
  struct Line_wrap {
    std::vector<std::uint32_t> starts;
  };

  const Line_wrap &wrap_of(std::size_t line);
  std::size_t segment_count(std::size_t line);
  std::uint32_t segment_begin(std::size_t line, std::uint32_t segment);
  std::uint32_t segment_end(std::size_t line, std::uint32_t segment);
  bool line_exists(std::size_t line) const {
    return viewport_->line_exists(line);
  }
  bool advance();
  bool retreat();
  void clamp_anchor();

  // The buffer's viewport; a pointer because one Display_map serves every
  // tab (rebind moves it).
  Viewport *viewport_;
  Wrap_rules rules_;
  std::size_t rows_ = 1;
  std::size_t anchor_line_ = 0;
  std::uint32_t anchor_segment_ = 0;
  std::uint32_t left_column_ = 0;
  std::unordered_map<std::size_t, Line_wrap> wraps_;
  static constexpr std::size_t kMaxCachedLines = 512;
};

} // namespace otter::editor

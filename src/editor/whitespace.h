// Whitespace display (vim 'listchars' / emacs 'whitespace-style'): expand a
// visual row's tabs to their tab stops and mark selected runs for drawing.
// Pure text math — no fonts, no UI — so the tab stops match wrap_line and the
// renderer never hands a raw '\t' to the font stack (no mono font has that
// glyph; a fallback would draw a boxed control picture instead).
//
// Off by default: every tab becomes blanks up to its stop. Markers, when
// configured, replace the first cell of the run they mark and occupy one
// display column each.

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace otter::editor {

struct Whitespace_markers {
  std::string tab;   // first cell of a tab run; the rest is spaces to the stop
  std::string trail; // trailing spaces at the end of the line
  std::string eol;   // one cell after the line's last character
  std::string space; // every space that is not trailing

  // True when nothing is marked: tabs expand to plain stops and the drawn
  // text is the source bytes (expand_whitespace's identity fast path).
  bool off() const {
    return tab.empty() && trail.empty() && eol.empty() && space.empty();
  }
};

struct Expanded_row {
  // Display text: the expanded body, then the eol marker (if any). Draw the
  // body through the lookup map; the eol marker is painted after it.
  std::string text;
  // Input byte boundary (0..source.size()) -> offset in `text`. The final
  // boundary stops BEFORE the eol marker, so a caret at end-of-line sits on
  // the text, not after the marker.
  std::vector<std::size_t> lookup;
  // text[body..] is the eol marker (body == text.size() when none).
  std::size_t body = 0;
};

// Expand one visual row. `text` is the row's slice of the line (soft-wrap
// segment or horizontally scrolled suffix), `line_end` says whether it holds
// the line's final byte, and `start_column` is the display column text[0]
// sits at (0 for wrapped rows, the scrolled-to column otherwise). Tabs expand
// to the next `tab_width` stop exactly as wrap_line counts them. A `trail`
// marker applies only when `line_end` is true; an `eol` marker is appended
// outside the lookup map.
Expanded_row expand_whitespace(std::string_view text, bool line_end,
                               std::uint32_t start_column,
                               std::uint32_t tab_width,
                               const Whitespace_markers &markers);

// The general path behind expand_whitespace's fast case (exposed for the
// identity check's own TU; not part of the public vocabulary).
Expanded_row expand_slow_path(std::string_view text, bool line_end,
                              std::uint32_t start_column,
                              std::uint32_t tab_width,
                              const Whitespace_markers &markers);

} // namespace otter::editor

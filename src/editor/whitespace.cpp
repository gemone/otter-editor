#include "editor/whitespace.h"

#include <numeric>

#include "editor/wrap.h"

namespace otter::editor {

Expanded_row expand_whitespace(std::string_view text, bool line_end,
                               std::uint32_t start_column,
                               std::uint32_t tab_width,
                               const Whitespace_markers &markers) {
  // Identity fast path (the default config: no markers, no tabs): the drawn
  // text is the source bytes verbatim and every boundary maps to itself.
  // This runs per visible row per frame, so the cheap case must stay cheap.
  if (markers.off() && text.find('\t') == std::string_view::npos) {
    Expanded_row out;
    out.text.assign(text);
    out.lookup.resize(text.size() + 1);
    std::iota(out.lookup.begin(), out.lookup.end(), 0);
    out.body = text.size();
    return out;
  }
  return expand_slow_path(text, line_end, start_column, tab_width, markers);
}

Expanded_row expand_slow_path(std::string_view text, bool line_end,
                              std::uint32_t start_column,
                              std::uint32_t tab_width,
                              const Whitespace_markers &markers) {
  Expanded_row out;
  out.lookup.resize(text.size() + 1);

  // The trailing run is the ASCII spaces just before the line end; a row
  // that is not the line's last segment has no line end to trail.
  std::size_t trail_from = text.size();
  if (line_end && !markers.trail.empty()) {
    while (trail_from > 0 && text[trail_from - 1] == ' ')
      --trail_from;
  }

  const std::uint32_t stop = tab_width == 0 ? 1 : tab_width;
  std::uint32_t col = start_column;
  std::size_t pos = 0;
  while (pos < text.size()) {
    const std::size_t start = pos;
    out.lookup[start] = out.text.size();
    const char32_t cp = next_code_point(text, pos);
    if (cp == U'\t') {
      const std::uint32_t width = stop - (col % stop);
      if (!markers.tab.empty()) {
        out.text += markers.tab;
        out.text.append(width - 1, ' ');
      } else {
        out.text.append(width, ' ');
      }
      col += width;
    } else if (cp == U' ' && pos == start + 1) {
      const bool trailing = line_end && start >= trail_from;
      const std::string_view mark =
          trailing && !markers.trail.empty() ? std::string_view(markers.trail)
          : !markers.space.empty()           ? std::string_view(markers.space)
                                             : std::string_view(" ");
      out.text += mark;
      ++col;
    } else {
      // Copy the original bytes: the renderer keeps its replacement handling
      // for invalid UTF-8, and the column model still advances correctly.
      out.text.append(text.substr(start, pos - start));
      col += column_width(cp);
    }
    // Continuation bytes of a multi-byte sequence map to the sequence start;
    // every consumer splits at code point boundaries, never inside one.
    for (std::size_t i = start + 1; i < pos; ++i)
      out.lookup[i] = out.lookup[start];
  }
  out.lookup[text.size()] = out.text.size();
  out.body = out.text.size();
  if (line_end && !markers.eol.empty())
    out.text += markers.eol;
  return out;
}

} // namespace otter::editor

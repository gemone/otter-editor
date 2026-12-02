// Width fitting for a single text run. Panels clip as a backstop, but a
// clipped glyph still wastes work and loses the "…": every single-line
// surface narrows its text here first. Kept header-only and measure-callback
// driven so the arithmetic is unit-testable without a font.

#pragma once

#include <cstddef>
#include <string_view>

namespace otter::ui::text_fit {

// The largest code-point boundary <= `end`. `end == size()` is itself a
// boundary; an index that lands on a UTF-8 continuation byte walks back to
// the lead byte of that character. Never splits a character.
inline std::size_t utf8_floor(std::string_view text, std::size_t end) {
  if (end > text.size())
    end = text.size();
  while (end > 0 && end < text.size() &&
         (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80)
    --end;
  return end;
}

// The widest prefix of `text` that leaves `reserve` columns free within
// `max_width`, on a code-point boundary. Returns the whole text when it
// already fits, and an empty view when not even one character does. `reserve`
// exists for callers that append an ellipsis after the prefix.
//
// Width is non-decreasing in prefix length, so the truncation point is found
// by binary search: the old linear walk re-measured every shorter prefix,
// which made a single wide line O(n) measures (and O(n^2) bytes measured) per
// frame -- a visible stall on a long log line. Byte offsets that land inside a
// code point are floored to the previous boundary before they are measured, so
// the result is still never split.
template <class Measure>
inline std::string_view fit_prefix(std::string_view text, float max_width,
                                   float reserve, Measure &&measure) {
  if (max_width <= reserve || text.empty())
    return {};
  if (measure(text) + reserve <= max_width)
    return text;
  // Invariant: `low` fits, `high` does not. The full text is already known not
  // to fit, and an empty prefix always fits because max_width > reserve.
  // `g(i) = measure(text[0 .. utf8_floor(i)])` is non-decreasing in `i`, so the
  // binary search runs over raw byte offsets and only snaps to a code-point
  // boundary when deciding what to return.
  std::size_t low = 0;
  std::size_t high = text.size();
  while (low + 1 < high) {
    const std::size_t mid = low + (high - low) / 2;
    if (measure(text.substr(0, utf8_floor(text, mid))) + reserve <= max_width)
      low = mid;
    else
      high = mid;
  }
  return text.substr(0, utf8_floor(text, low));
}

// The byte offset a horizontally scrolled edit line should start drawing
// from: the earliest UTF-8 boundary such that [start, caret) plus the
// leading "..." marker fits `max_width`. The full text already fits returns
// 0; a caret at 0 also returns 0. Width is measured through `measure`, so
// callers can pass a styled (bold/italic) measurer.
template <class Measure>
inline std::size_t scroll_window_start(std::string_view text, std::size_t caret,
                                       float max_width, float ellipsis_width,
                                       Measure &&measure) {
  if (caret > text.size())
    caret = text.size();
  if (max_width <= ellipsis_width || caret == 0)
    return 0;
  std::size_t at = caret;
  while (at > 0) {
    const std::size_t previous = utf8_floor(text, at - 1);
    if (measure(text.substr(previous, caret - previous)) + ellipsis_width >
        max_width)
      break;
    at = previous;
  }
  return at;
}

// fit_prefix plus the decision to append an ellipsis: `truncated` is true
// exactly when some character had to be dropped, so the caller draws
// `prefix` and then its own ellipsis glyph.
struct Ellipsized {
  std::string_view prefix;
  bool truncated = false;
};

template <class Measure>
inline Ellipsized ellipsize(std::string_view text, float max_width,
                            float ellipsis_width, Measure &&measure) {
  if (text.empty() || measure(text) <= max_width)
    return {text, false};
  return {fit_prefix(text, max_width, ellipsis_width, measure), true};
}

} // namespace otter::ui::text_fit

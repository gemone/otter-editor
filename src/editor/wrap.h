// Soft-wrap layout in the column model: no font metrics, no shaping, and
// no allocation beyond the returned break offsets. The rules live here (and
// in editor/display_map.h) so a window, a test and a future panel all wrap
// the same way.

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

namespace otter::editor {

// A pathological line is never laid out whole: wrapping stops at this many
// bytes, and the renderer draws only a bounded prefix. Shared with the App's
// property-pass budget so the two can never drift apart.
inline constexpr std::size_t kMaxWrapBytes = 4096;

struct Wrap_rules {
  bool enabled = true;
  // Content width in columns; 0 also means "no wrapping".
  std::uint32_t columns = 80;
  std::uint8_t tab_width = 4;
  // A pathological line is never laid out whole (the renderer draws a
  // bounded prefix); wrapping stops at this many bytes.
  std::size_t max_bytes = kMaxWrapBytes;
  // A very narrow panel must not turn a 4 KiB line into thousands of
  // segments; wrapping stops after this many rows.
  std::size_t max_segments = 1024;
  // The panel pushes rules into Display_map only when they differ: an
  // unconditional set_rules() would drop the wrap cache and re-anchor.
  bool operator==(const Wrap_rules &) const = default;
};

// Display width of one code point in columns: 0 for combining / zero-width,
// 2 for East Asian wide and fullwidth, 1 otherwise. Control characters are
// 0 (they are not drawn). A tab is not handled here: its width depends on
// the column it starts at, so the scanner expands it.
std::uint8_t column_width(char32_t code_point);

// Decode one UTF-8 code point at `pos` and advance past it. An invalid byte
// decodes as U+FFFD and advances exactly one byte (the scanner never loops).
char32_t next_code_point(std::string_view text, std::size_t &pos);

// Break offsets (byte offsets into `text`, ascending, always starting at 0)
// for a soft-wrapped line. The last segment runs to the end of the text, or
// to max_bytes when the line is longer. Empty text yields {0}.
//
// Breaks prefer the last whitespace/punctuation opportunity when it lies in
// the final quarter of the row; otherwise the row hard-breaks at the
// overflowing code point. Wide (CJK) characters are break opportunities
// after themselves; a zero-width code point always stays with its base.
std::vector<std::uint32_t> wrap_line(std::string_view text,
                                     const Wrap_rules &rules);

// Columns the whole string occupies under the same rules (a tab depends on
// its position, so this is not a sum of column_width).
std::uint32_t line_columns(std::string_view text, const Wrap_rules &rules);

// -- block selection ---------------------------------------------------------
// The byte <-> display-column pair behind rectangular (block) selections.
// Columns are 0-based display columns under the same model line_columns
// measures (tabs expand to their stop, CJK counts 2); both walks stop at
// the target, so a gigabyte line costs the walk to the target column, not
// the whole line.

// Byte of the character boundary at or before `column`; nullopt when the
// column lies past the line's end. A column landing inside a wide glyph or
// a tab's run snaps left to that glyph's/tab's start byte (the same
// half-glyph rule byte_at applies to clicks).
std::optional<std::size_t> byte_at_column(std::string_view text,
                                          std::uint32_t column,
                                          std::uint8_t tab_width);

// Display column where `byte` starts, measured from absolute column 0 of
// the line (a wrapped row needs no left-column special case). A byte inside
// a multi-byte code point measures that code point's start column.
std::uint32_t column_at_byte(std::string_view text, std::size_t byte,
                             std::uint8_t tab_width);

} // namespace otter::editor

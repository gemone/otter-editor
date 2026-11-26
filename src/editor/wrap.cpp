#include "editor/wrap.h"

#include <algorithm>

namespace otter::editor {

namespace {

// East Asian Wide / Fullwidth ranges (UAX #11, the compact common set).
bool is_wide(char32_t cp) {
  return (cp >= 0x1100 && cp <= 0x115F) || (cp >= 0x2E80 && cp <= 0x303E) ||
         (cp >= 0x3041 && cp <= 0x33FF) || (cp >= 0x3400 && cp <= 0x4DBF) ||
         (cp >= 0x4E00 && cp <= 0x9FFF) || (cp >= 0xA000 && cp <= 0xA4CF) ||
         (cp >= 0xA960 && cp <= 0xA97F) || (cp >= 0xAC00 && cp <= 0xD7A3) ||
         (cp >= 0xF900 && cp <= 0xFAFF) || (cp >= 0xFE10 && cp <= 0xFE19) ||
         (cp >= 0xFE30 && cp <= 0xFE6F) || (cp >= 0xFF00 && cp <= 0xFF60) ||
         (cp >= 0xFFE0 && cp <= 0xFFE6) || (cp >= 0x1F300 && cp <= 0x1FAFF) ||
         (cp >= 0x20000 && cp <= 0x3FFFD);
}

// Zero-width code points: combining marks (the common blocks), format
// characters, and variation selectors. Indic/Arabic combining marks outside
// the listed blocks count as one column in v1 (documented limitation).
bool is_zero_width(char32_t cp) {
  return (cp >= 0x0300 && cp <= 0x036F) || (cp >= 0x0483 && cp <= 0x0489) ||
         (cp >= 0x0591 && cp <= 0x05C7) || (cp >= 0x0610 && cp <= 0x061A) ||
         (cp >= 0x064B && cp <= 0x065F) || cp == 0x0670 ||
         (cp >= 0x06D6 && cp <= 0x06ED) || (cp >= 0x0711 && cp <= 0x074A) ||
         (cp >= 0x07A6 && cp <= 0x07F3) || (cp >= 0x0816 && cp <= 0x0902) ||
         (cp >= 0x093A && cp <= 0x0957) || (cp >= 0x1AB0 && cp <= 0x1AFF) ||
         (cp >= 0x1DC0 && cp <= 0x1DFF) || (cp >= 0x200B && cp <= 0x200F) ||
         (cp >= 0x202A && cp <= 0x202E) || (cp >= 0x2060 && cp <= 0x2064) ||
         (cp >= 0x20D0 && cp <= 0x20FF) || (cp >= 0xFE00 && cp <= 0xFE0F) ||
         (cp >= 0xFE20 && cp <= 0xFE2F) || cp == 0xFEFF ||
         (cp >= 0xE0100 && cp <= 0xE01EF);
}

// Characters a line may break after (in addition to spaces and wide chars).
bool is_break_char(char32_t cp) {
  switch (cp) {
  case '-':
  case '/':
  case '\\':
  case ',':
  case '.':
  case ';':
  case ':':
  case '!':
  case '?':
  case ')':
  case ']':
  case '}':
  case '>':
  case '=':
    return true;
  default:
    return false;
  }
}

// Columns one code point consumes when drawn at `col`: a tab rides to its
// stop, anything else its draw width. `width` is the raw tab-width knob —
// 0 arrives here and folds to 1, so the modulo never divides by zero.
std::uint32_t advance(std::uint32_t col, char32_t cp, std::uint32_t width) {
  const std::uint32_t w = width == 0 ? 1 : width;
  return cp == U'\t' ? w - (col % w) : column_width(cp);
}

// The stop `col`'s tab rides to under the panel's rules.
std::uint32_t tab_stop(std::uint32_t col, const Wrap_rules &rules) {
  return advance(col, U'\t', rules.tab_width);
}

} // namespace

std::uint8_t column_width(char32_t cp) {
  if (cp < 0x20 || (cp >= 0x7F && cp < 0xA0))
    return 0; // control: not drawn
  if (cp < 0x7F)
    return 1;
  if (is_zero_width(cp))
    return 0;
  if (is_wide(cp))
    return 2;
  return 1;
}

char32_t next_code_point(std::string_view text, std::size_t &pos) {
  if (pos >= text.size())
    return 0;
  const auto byte = [&](std::size_t i) {
    return static_cast<unsigned char>(text[i]);
  };
  const std::uint32_t lead = byte(pos);
  if (lead < 0x80) {
    ++pos;
    return lead;
  }
  std::size_t length = 0;
  char32_t cp = 0;
  char32_t minimum = 0;
  if ((lead & 0xE0) == 0xC0) {
    length = 2;
    cp = lead & 0x1F;
    minimum = 0x80;
  } else if ((lead & 0xF0) == 0xE0) {
    length = 3;
    cp = lead & 0x0F;
    minimum = 0x800;
  } else if ((lead & 0xF8) == 0xF0) {
    length = 4;
    cp = lead & 0x07;
    minimum = 0x10000;
  } else {
    ++pos;
    return 0xFFFD;
  }
  if (pos + length > text.size()) {
    ++pos;
    return 0xFFFD;
  }
  for (std::size_t i = 1; i < length; ++i) {
    if ((byte(pos + i) & 0xC0) != 0x80) {
      ++pos;
      return 0xFFFD;
    }
    cp = (cp << 6) | (byte(pos + i) & 0x3F);
  }
  if (cp < minimum || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
    ++pos;
    return 0xFFFD;
  }
  pos += length;
  return cp;
}

std::uint32_t line_columns(std::string_view text, const Wrap_rules &rules) {
  std::uint32_t col = 0;
  std::size_t pos = 0;
  while (pos < text.size()) {
    const char32_t cp = next_code_point(text, pos);
    col += advance(col, cp, rules.tab_width);
  }
  return col;
}

std::optional<std::size_t> byte_at_column(std::string_view text,
                                          std::uint32_t column,
                                          std::uint8_t tab_width) {
  std::uint32_t col = 0;
  std::size_t pos = 0;
  for (;;) {
    if (col >= column)
      return pos; // at the target column (or column 0): this boundary
    if (pos >= text.size())
      return std::nullopt; // the column lies past the line's end
    const std::size_t start = pos;
    const char32_t cp = next_code_point(text, pos);
    const std::uint32_t w = advance(col, cp, tab_width);
    if (col + w > column)
      return start; // the column lands inside this glyph: snap left
    col += w;
  }
}

std::uint32_t column_at_byte(std::string_view text, std::size_t byte,
                             std::uint8_t tab_width) {
  std::uint32_t col = 0;
  std::size_t pos = 0;
  while (pos < text.size() && pos < byte) {
    const char32_t cp = next_code_point(text, pos);
    if (byte < pos)
      return col; // `byte` sits inside the code point: its start column
    col += advance(col, cp, tab_width);
  }
  return col;
}

std::vector<std::uint32_t> wrap_line(std::string_view text,
                                     const Wrap_rules &rules) {
  std::vector<std::uint32_t> starts;
  starts.push_back(0);
  if (!rules.enabled || rules.columns == 0 || text.empty())
    return starts;

  const std::uint32_t columns = rules.columns;
  const std::size_t limit = std::min(text.size(), rules.max_bytes);
  const std::string_view view = text.substr(0, limit);

  std::size_t segment = 0;    // start byte of the current row
  std::size_t pos = 0;        // scan position
  std::size_t last_break = 0; // byte just after the last break opportunity
  std::uint32_t last_break_col = 0;
  std::uint32_t col = 0;

  // Re-measure [from, to) as a fresh row (a break may land before the
  // overflow point, so the tail's columns are recomputed from zero).
  const auto recount = [&](std::size_t from, std::size_t to) {
    std::uint32_t c = 0;
    std::size_t p = from;
    while (p < to) {
      const char32_t cp = next_code_point(view, p);
      c += cp == U'\t' ? tab_stop(c, rules) : column_width(cp);
    }
    return c;
  };

  while (pos < view.size()) {
    const std::size_t cp_start = pos;
    const char32_t cp = next_code_point(view, pos);
    const std::uint32_t width =
        cp == U'\t' ? tab_stop(col, rules) : column_width(cp);

    if (width > 0 && col + width > columns && cp_start > segment) {
      // A trailing space at the wrap point rides on the current row: it is
      // invisible, and starting the next row with it looks wrong.
      if (cp == U' ' || cp == U'\t') {
        starts.push_back(static_cast<std::uint32_t>(pos));
        if (starts.size() >= rules.max_segments)
          break;
        segment = pos;
        col = 0;
        last_break = 0;
        last_break_col = 0;
        continue;
      }
      // Prefer the last whitespace/punctuation opportunity when it sits in
      // the final quarter of the row; otherwise hard-break here.
      const bool prefer_break =
          last_break > segment &&
          static_cast<std::uint64_t>(last_break_col) * 4 >=
              static_cast<std::uint64_t>(columns) * 3;
      const std::size_t cut = prefer_break ? last_break : cp_start;
      if (cut > segment) {
        starts.push_back(static_cast<std::uint32_t>(cut));
        if (starts.size() >= rules.max_segments)
          break;
        segment = cut;
        col = recount(cut, cp_start);
        last_break = 0;
        last_break_col = 0;
        pos = cp_start; // re-examine the overflow code point on the new row
        continue;
      }
    }

    col += width;
    if (cp == U' ' || cp == U'\t' || is_break_char(cp) || width == 2) {
      last_break = pos;
      last_break_col = col;
    }
  }
  return starts;
}

} // namespace otter::editor

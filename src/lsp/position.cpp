#include "lsp/position.h"

#include "document/document.h"

#include <algorithm>
#include <string>
#include <string_view>

namespace otter::lsp {

namespace {

// Advance past one UTF-8 code point; return its UTF-16 length (astral code
// points are a surrogate pair). Invalid bytes count as one unit and one
// byte, so malformed input never desynchronises the rest of the line.
std::size_t advance_code_point(std::string_view text, std::size_t &i) {
  const auto byte = [&](std::size_t at) {
    return static_cast<unsigned char>(text[at]);
  };
  const unsigned char lead = byte(i);
  if (lead < 0x80) {
    ++i;
    return 1;
  }
  if ((lead & 0xE0) == 0xC0 && i + 1 < text.size()) {
    i += 2;
    return 1;
  }
  if ((lead & 0xF0) == 0xE0 && i + 2 < text.size()) {
    i += 3;
    return 1;
  }
  if ((lead & 0xF8) == 0xF0 && i + 3 < text.size()) {
    i += 4;
    return 2;
  }
  ++i;
  return 1;
}

} // namespace

Position to_lsp_position(const document::Document &doc,
                         std::size_t byte_offset) {
  const std::size_t length = doc.byte_length();
  if (byte_offset > length)
    byte_offset = length;
  const auto [line, byte_col] = doc.offset_to_line_col(byte_offset);
  const std::string text = doc.line_at(line);
  const std::size_t limit = std::min(byte_col, text.size());

  std::size_t i = 0;
  std::uint32_t units = 0;
  while (i < limit) {
    std::size_t next = i;
    const std::size_t step = advance_code_point(text, next);
    if (next > limit)
      break; // the offset sits inside this code point: clamp to its start
    i = next;
    units += static_cast<std::uint32_t>(step);
  }
  return {static_cast<std::uint32_t>(line), units};
}

std::size_t from_lsp_position(const document::Document &doc, Position pos) {
  const std::size_t lines = doc.line_count();
  const std::size_t line =
      lines == 0 ? 0 : std::min<std::size_t>(pos.line, lines - 1);
  const std::string text = doc.line_at(line);

  std::size_t i = 0;
  std::uint32_t units = 0;
  while (i < text.size() && units < pos.character) {
    std::size_t next = i;
    const std::size_t step = advance_code_point(text, next);
    if (units + step > pos.character)
      break; // the position points inside a surrogate pair: clamp
    i = next;
    units += static_cast<std::uint32_t>(step);
  }
  return doc.byte_offset_of_line(line) + i;
}

} // namespace otter::lsp

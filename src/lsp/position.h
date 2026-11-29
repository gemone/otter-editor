// LSP positions are (line, UTF-16 code unit) pairs; the editor works in
// byte offsets. These helpers are the only place the two systems meet.

#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace otter::document {
class Document;
}

namespace otter::lsp {

struct Position {
  std::uint32_t line = 0;
  std::uint32_t character = 0;

  bool operator==(const Position &) const = default;
};

// Byte offset -> {line, UTF-16 units from the line start}. Offsets past the
// end clamp to the end; an offset inside a multi-byte code point clamps to
// that code point's start.
Position to_lsp_position(const document::Document &doc,
                         std::size_t byte_offset);

// {line, UTF-16 units} -> byte offset. Out-of-range lines clamp to the last
// line, and a character past the line end (or inside a surrogate pair)
// clamps to the last valid boundary.
std::size_t from_lsp_position(const document::Document &doc, Position pos);

// The plain-text form: same clamping rules, for content that has no
// Document (rename applied to files no tab holds).
std::size_t from_lsp_position(std::string_view text, Position pos);

} // namespace otter::lsp

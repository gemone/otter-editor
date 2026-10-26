#pragma once

// std::string-based reference model shared by the document/editor tests.
// All positions are byte offsets; columns are character counts. Character
// stepping skips UTF-8 continuation bytes, matching the Rope's floor
// semantics for mid-character offsets.

#include <cstddef>
#include <string>
#include <string_view>

namespace shadow {

inline std::size_t chars(std::string_view s) {
  std::size_t n = 0;
  for (unsigned char c : s)
    if ((c & 0xC0) != 0x80)
      ++n;
  return n;
}

inline std::size_t lines(const std::string &s) {
  std::size_t n = 1;
  for (char c : s)
    if (c == '\n')
      ++n;
  return n;
}

inline std::string line_at(const std::string &s, std::size_t line) {
  std::size_t start = 0;
  for (std::size_t i = 0; i < line; ++i)
    start = s.find('\n', start) + 1;
  const std::size_t end = s.find('\n', start);
  return s.substr(start, (end == std::string::npos ? s.size() : end) - start);
}

// Byte offset where the given line starts (line == line count -> end).
inline std::size_t line_start(const std::string &s, std::size_t line) {
  std::size_t start = 0;
  for (std::size_t i = 0; i < line; ++i)
    start = s.find('\n', start) + 1;
  return start;
}

inline std::size_t line_of(std::string_view s, std::size_t byte) {
  std::size_t n = 0;
  for (std::size_t i = 0; i < byte; ++i)
    if (s[i] == '\n')
      ++n;
  return n;
}

// Character column of a byte offset within its line.
inline std::size_t col_of(std::string_view s, std::size_t byte) {
  std::size_t line_begin = 0;
  for (std::size_t i = 0; i < byte; ++i)
    if (s[i] == '\n')
      line_begin = i + 1;
  return chars(s.substr(line_begin, byte - line_begin));
}

// Character length of a line, excluding the terminating '\n'.
inline std::size_t line_len(const std::string &s, std::size_t line) {
  return chars(line_at(s, line));
}

// Byte length of the first `col` characters of a line.
inline std::size_t bytes_of_cols(const std::string &s, std::size_t line,
                                 std::size_t col) {
  const std::size_t start = line_start(s, line);
  const std::size_t end = s.find('\n', start);
  const std::size_t stop = (end == std::string::npos) ? s.size() : end;
  std::size_t i = start;
  for (std::size_t n = 0; n < col && i < stop; ++n) {
    ++i;
    while (i < stop && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80)
      ++i;
  }
  return i - start;
}

// Byte offset of the character `n` positions after `byte`.
inline std::size_t advance(std::string_view s, std::size_t byte,
                           std::size_t n = 1) {
  for (std::size_t i = 0; i < n && byte < s.size(); ++i) {
    ++byte;
    while (byte < s.size() &&
           (static_cast<unsigned char>(s[byte]) & 0xC0) == 0x80)
      ++byte;
  }
  return byte;
}

// Byte offset of the previous character start.
inline std::size_t retreat(std::string_view s, std::size_t byte) {
  if (byte == 0)
    return 0;
  --byte;
  while (byte > 0 && (static_cast<unsigned char>(s[byte]) & 0xC0) == 0x80)
    --byte;
  return byte;
}

} // namespace shadow

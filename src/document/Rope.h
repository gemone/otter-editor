#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>

namespace otter::document {
class Rope {
public:
  Rope();
  ~Rope();

  Rope(const Rope &) = delete;
  Rope &operator=(const Rope &) = delete;
  Rope(Rope &&) noexcept;
  Rope &operator=(Rope &&) noexcept;

  // For Write
  void insert(std::size_t byte_offset, std::string_view text);
  void erase(std::size_t byte_offset, std::size_t byte_len);

  // search
  std::size_t byte_length() const;
  std::size_t char_length() const;
  std::size_t line_count() const;

  // line index
  std::string line_at(std::size_t line) const;             // exclude '\n'
  std::size_t byte_offset_of_line(std::size_t line) const; // line start offset

  // position translate
  std::pair<std::size_t, std::size_t>
  byte_to_line_col(std::size_t byte_offset) const;
  std::size_t line_col_to_byte(std::size_t line, std::size_t byte_col) const;

  // byte <-> char
  std::size_t byte_to_char(std::size_t byte_offset) const;
  std::size_t char_to_byte(std::size_t char_offset) const;

  // slice
  std::string substring(std::size_t byte_start, std::size_t byte_end) const;
};

} // namespace otter::document

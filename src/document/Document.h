#pragma once

#include <cstddef>
#include <string_view>
#include <vector>
namespace otter::document {
class Document {
public:
  // write
  void insert(std::size_t byte_offset, std::string_view text);
  void erase(std::size_t byte_offset, std::size_t byte_len);

  // search
  std::size_t byte_length() const;
  std::size_t char_length() const;
  std::size_t line_count() const;
  std::string line_at(std::size_t line) const; // exclude '\n'
  std::string text_in_range(std::size_t byte_start, std::size_t byte_end) const;

  // position translate
  std::pair<std::size_t, std::size_t>
  offset_to_line_col(std::size_t byte_offset) const;
  std::size_t line_col_to_offset(std::size_t line, std::size_t byte_col) const;

  // byte <-> char
  std::size_t byte_to_char(std::size_t byte_offset) const;
  std::size_t char_to_byte(std::size_t char_offset) const;

private:
  void on_insert(std::size_t byte_offset, std::size_t byte_len,
                 std::size_t char_len);
  void on_erase(std::size_t byte_offset, std::size_t byte_len,
                std::size_t char_len);

private:
  struct Marker {
    std::size_t byte_offset;
  };
  std::vector<Marker> markers_;
};
} // namespace otter::document

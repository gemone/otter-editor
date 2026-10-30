// Document core: a rope-backed text buffer with byte/char/line accounting.
// All public positions are byte offsets; columns are character counts.

#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace otter::document {

// B-tree internals live in document.cpp; the interface only forward-declares
// the node type so the rope structure never leaks into this header.
struct RopeNode;

class Rope {
public:
  Rope();
  ~Rope();

  Rope(const Rope &) = delete;
  Rope &operator=(const Rope &) = delete;
  Rope(Rope &&) noexcept = default;
  Rope &operator=(Rope &&) noexcept = default;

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

private:
  static void recompute(RopeNode &node);
  static std::unique_ptr<RopeNode> split_node(RopeNode &node,
                                              std::size_t byte_offset);
  // Split an overweight node (leaf or internal) until the left remainder
  // fits its size limit; returns the pieces that follow it, each also fit.
  static std::vector<std::unique_ptr<RopeNode>> split_fits(RopeNode &node);

  std::vector<std::unique_ptr<RopeNode>>
  insert_into(RopeNode &node, std::size_t byte_offset, std::string_view text);
  void erase_from(RopeNode &node, std::size_t byte_offset,
                  std::size_t byte_len);

  std::unique_ptr<RopeNode> root_;
};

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

  Rope rope_;

  struct Marker {
    std::size_t byte_offset;
  };
  std::vector<Marker> markers_;
};

} // namespace otter::document

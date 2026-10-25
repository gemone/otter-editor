module otter.document;

import std;

namespace otter::document {

namespace {

constexpr std::size_t kMaxLeafBytes = 1024;
constexpr std::size_t kMaxChildren = 16;

std::size_t count_chars(std::string_view s) {
  std::size_t n = 0;
  for (unsigned char c : s) {
    if ((c & 0xc0) != 0x80)
      ++n;
  }

  return n;
}

std::size_t count_lines(std::string_view s) {
  std::size_t n = 1;
  for (char c : s)
    if (c == '\n')
      ++n;
  return n;
}

} // namespace

// B-tree node — defined here so the internals never leak into the interface.
struct Summary {
  std::size_t byte_count = 0;
  std::size_t char_count = 0;
  std::size_t line_count = 0;
};

struct RopeNode {
  bool is_leaf = true;
  Summary sum;
  std::string text;
  std::vector<std::unique_ptr<RopeNode>> children;
};

Rope::Rope() : root_(std::make_unique<RopeNode>()) {}

Rope::~Rope() = default;

} // namespace otter::document

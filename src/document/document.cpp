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

void Rope::recompute(RopeNode &node) {
  if (node.is_leaf) {
    node.sum = Summary{node.text.size(), count_chars(node.text),
                       count_lines(node.text)};
    return;
  }

  Summary s{};
  for (auto &child : node.children) {
    s.byte_count += child->sum.byte_count;
    s.char_count += child->sum.char_count;
    s.line_count += child->sum.line_count;
  }
  node.sum = s;
}

std::size_t Rope::byte_length() const { return root_->sum.byte_count; }
std::size_t Rope::char_length() const { return root_->sum.char_count; }
std::size_t Rope::line_count() const {
  return root_->sum.line_count == 0 ? 1 : root_->sum.line_count;
}

void Rope::insert(std::size_t byte_offset, std::string_view text) {
  if (text.empty())
    return;
  if (byte_offset > byte_length())
    throw std::out_of_range("Rope::insert");
  insert_into(*root_, byte_offset, text);
  recompute(*root_);
}

void Rope::insert_into(RopeNode &node, std::size_t byte_offset,
                       std::string_view text) {
  assert(node.is_leaf && "todo, and just support leaf");
  node.text.insert(byte_offset, text.data(), text.size());
}

} // namespace otter::document

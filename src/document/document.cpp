module;
#include <cassert>
#include <cstddef>
#include <stdexcept>
#include <string>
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

std::size_t count_newlines(std::string_view s) {
  return static_cast<std::size_t>(std::count(s.begin(), s.end(), '\n'));
}

} // namespace

// B-tree node — defined here so the internals never leak into the interface.
struct Summary {
  std::size_t byte_count = 0;
  std::size_t char_count = 0;
  // Counts '\n' bytes only (aggregation-safe across node splits). The
  // user-facing line count is Rope::line_count(), which adds 1 for the
  // implied first line.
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
                       count_newlines(node.text)};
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
  // Summary counts '\n' bytes; the implied first line makes the total.
  return root_->sum.line_count + 1;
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

void Rope::erase(std::size_t byte_offset, std::size_t byte_len) {
  if (byte_len == 0)
    return;
  if (byte_offset + byte_len > byte_length())
    throw std::out_of_range("Rope::erase");
  erase_from(*root_, byte_offset, byte_len);
  recompute(*root_);
}

void Rope::erase_from(RopeNode &node, std::size_t byte_offset,
                      std::size_t byte_len) {
  assert(node.is_leaf && "todo, and just support leaf");
  node.text.erase(byte_offset, byte_len);
}

std::string Rope::line_at(std::size_t line) const {
  if (line >= line_count())
    throw std::out_of_range("Rope::line_at");
  const std::string &s = root_->text;
  std::size_t start = 0;
  for (std::size_t i = 0; i < line; ++i) {
    std::size_t pos = s.find('\n', start);
    if (pos == std::string::npos)
      throw std::out_of_range("Rope::line_at");
    start = pos + 1;
  }
  std::size_t end = s.find('\n', start);
  if (end == std::string::npos)
    end = s.size();
  return s.substr(start, end - start);
}

std::size_t Rope::byte_offset_of_line(std::size_t line) const {
  if (line == line_count())
    return byte_length();
  if (line > line_count())
    throw std::out_of_range("Rope::byte_offset_of_line");
  const std::string &s = root_->text;
  std::size_t start = 0;
  for (std::size_t i = 0; i < line; ++i) {
    std::size_t pos = s.find('\n', start);
    if (pos == std::string::npos)
      throw std::out_of_range("Rope::byte_offset_of_line");
    start = pos + 1;
  }
  return start;
}

std::pair<std::size_t, std::size_t>
Rope::byte_to_line_col(std::size_t byte_offset) const {
  if (byte_offset > byte_length())
    throw std::out_of_range("Rope::byte_to_line_col");
  const std::string &s = root_->text;
  std::size_t line = 0;
  std::size_t line_start = 0;
  for (std::size_t i = 0; i < byte_offset && i < s.size(); ++i) {
    if (s[i] == '\n') {
      ++line;
      line_start = i + 1;
    }
  }

  return {line, byte_offset - line_start};
}

std::size_t Rope::line_col_to_byte(std::size_t line,
                                   std::size_t byte_col) const {
  if (line >= line_count())
    throw std::out_of_range("Rope::line_col_to_byte");
  std::size_t base = byte_offset_of_line(line);
  std::size_t next =
      (line + 1 < line_count()) ? byte_offset_of_line(line + 1) : byte_length();

  std::size_t line_len = next - base;
  if (line + 1 < line_count() && line_len > 0)
    --line_len;
  if (byte_col > line_len)
    throw std::out_of_range("Rope::line_col_to_byte");
  return base + byte_col;
}

std::size_t Rope::char_to_byte(std::size_t char_offset) const {
  if (char_offset > char_length())
    throw std::out_of_range("Rope::char_to_byte");
  const std::string &s = root_->text;
  std::size_t i = 0;
  for (std::size_t count = 0; count < char_offset; ++count) {
    ++i;
    // skip the continuation bytes of the character we just stepped over
    while (i < s.size() && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80)
      ++i;
  }

  return i;
}

std::size_t Rope::byte_to_char(std::size_t byte_offset) const {
  if (byte_offset > byte_length())
    throw std::out_of_range("Rope::byte_to_char");
  const std::string &s = root_->text;
  std::size_t count = 0;
  for (std::size_t i = 0; i < byte_offset; ++i) {
    if ((static_cast<unsigned char>(s[i]) & 0xC0) != 0x80)
      ++count;
  }
  // byte_offset inside a multibyte character: floor to that character
  if (byte_offset > 0 && byte_offset < s.size() &&
      (static_cast<unsigned char>(s[byte_offset]) & 0xC0) == 0x80)
    --count;

  return count;
}

std::string Rope::substring(std::size_t byte_start,
                            std::size_t byte_end) const {
  if (byte_start > byte_end || byte_end > byte_length())
    throw std::out_of_range("Rope::substring");
  return root_->text.substr(byte_start, byte_end - byte_start);
}

void Document::insert(std::size_t, std::string_view) {}
void Document::erase(std::size_t, std::size_t) {}
std::size_t Document::byte_length() const { return 0; }
std::size_t Document::char_length() const { return 0; }
std::size_t Document::line_count() const { return 1; }
std::string Document::line_at(std::size_t) const { return {}; }
std::string Document::text_in_range(std::size_t, std::size_t) const {
  return {};
}
std::pair<std::size_t, std::size_t>
Document::offset_to_line_col(std::size_t) const {
  return {0, 0};
}
std::size_t Document::line_col_to_offset(std::size_t, std::size_t) const {
  return 0;
}
std::size_t Document::byte_to_char(std::size_t) const { return 0; }
std::size_t Document::char_to_byte(std::size_t) const { return 0; }
void Document::on_insert(std::size_t, std::size_t, std::size_t) {}
void Document::on_erase(std::size_t, std::size_t, std::size_t) {}

} // namespace otter::document

#include "document/document.h"

#include "core/primitives.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cstddef>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace otter::document {

namespace {

// Leaf size limit. Overridable at compile time (bench sweeps only; the
// default is the product value): xmake add_defines("OTTER_MAX_LEAF_BYTES=256").
#ifndef OTTER_MAX_LEAF_BYTES
constexpr std::size_t kMaxLeafBytes = 1024;
#else
constexpr std::size_t kMaxLeafBytes = OTTER_MAX_LEAF_BYTES;
#endif
constexpr std::size_t kMaxChildren = 16;

std::size_t count_chars(std::string_view s) {
  std::size_t n = 0;
  for (unsigned char c : s) {
    if ((c & 0xc0) != 0x80)
      ++n;
  }

  return n;
}

} // namespace

// B-tree node — defined here so the internals never leak into the header.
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
  // Leaf-only bitmaps (internal nodes keep them zeroed). Inline and
  // fixed-size — they scale together with kMaxLeafBytes under the
  // OTTER_MAX_LEAF_BYTES sweep define and never heap-allocate.
  std::array<std::uint64_t, (kMaxLeafBytes + 63) / 64> nl_bits{};
  std::array<std::uint64_t, (kMaxLeafBytes + 63) / 64> cb_bits{};
};

Rope::Rope() : root_(std::make_unique<RopeNode>()) {}

Rope::~Rope() = default;

void Rope::recompute(RopeNode &node) {
  if (node.is_leaf) {
    // Single maintenance point for the leaf bitmaps: every leaf mutation
    // (insert/erase/split) funnels through here. A leaf can TRANSIENTLY
    // exceed kMaxLeafBytes (a large insert splits after the fact): the
    // bitmaps then map only the first kMaxLeafBytes bytes — queries only
    // ever run on fitted leaves — while the totals still count the whole
    // text so summaries stay correct through the split.
    const std::size_t capacity = node.nl_bits.size() * 64;
    const std::string_view mapped = std::string_view(node.text).substr(
        0, std::min(node.text.size(), capacity));
    core::map_text_info(mapped, node.nl_bits, node.cb_bits);

    std::size_t newlines = 0;
    std::size_t chars = 0;
    if (node.text.size() > capacity) {
      newlines = static_cast<std::size_t>(
          std::count(node.text.begin(), node.text.end(), '\n'));
      chars = count_chars(node.text);
    } else {
      for (std::uint64_t w : node.nl_bits)
        newlines += std::popcount(w);
      for (std::uint64_t w : node.cb_bits)
        chars += std::popcount(w);
    }
    node.sum = Summary{node.text.size(), chars, newlines};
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

std::unique_ptr<RopeNode> Rope::split_node(RopeNode &node,
                                           std::size_t byte_offset) {
  auto right = std::make_unique<RopeNode>();
  right->is_leaf = node.is_leaf;

  if (node.is_leaf) {
    // Never split inside a multibyte character: nudge the cut to the next
    // character start (direct byte test — the bitmaps are not valid on a
    // leaf this large). A >1KB leaf always has a boundary near the middle.
    while (byte_offset < node.text.size() &&
           (static_cast<unsigned char>(node.text[byte_offset]) & 0xC0) == 0x80)
      ++byte_offset;
    if (byte_offset == node.text.size())
      while (byte_offset > 0 &&
             (static_cast<unsigned char>(node.text[byte_offset - 1]) & 0xC0) ==
                 0x80)
        --byte_offset;

    right->text = node.text.substr(byte_offset);
    node.text.resize(byte_offset);
    recompute(node);
    recompute(*right);
    return right;
  }

  std::size_t acc = 0;
  std::size_t idx = 0;
  for (; idx < node.children.size(); ++idx) {
    if (byte_offset < acc + node.children[idx]->sum.byte_count)
      break;
    acc += node.children[idx]->sum.byte_count;
  }

  std::size_t local = byte_offset - acc;
  if (local == 0) {
    for (std::size_t i = idx; i < node.children.size(); ++i)
      right->children.push_back(std::move(node.children[i]));
    node.children.resize(idx);
  } else if (local == node.children[idx]->sum.byte_count) {
    for (std::size_t i = idx + 1; i < node.children.size(); ++i)
      right->children.push_back(std::move(node.children[i]));
    node.children.resize(idx + 1);
  } else {
    auto child_right = split_node(*node.children[idx], local);
    for (std::size_t i = idx + 1; i < node.children.size(); ++i)
      right->children.push_back(std::move(node.children[i]));
    node.children.resize(idx + 1);
    right->children.insert(right->children.begin(), std::move(child_right));
  }

  recompute(node);
  recompute(*right);
  return right;
}

std::vector<std::unique_ptr<RopeNode>> Rope::split_fits(RopeNode &node) {
  const bool leaf = node.is_leaf;
  const std::size_t size = leaf ? node.text.size() : node.children.size();
  if (size <= (leaf ? kMaxLeafBytes : kMaxChildren))
    return {};

  const std::size_t mid = leaf ? node.text.size() / 2 : [&] {
    // byte offset that separates the first half of the children
    std::size_t offset = 0;
    for (std::size_t i = 0; i < node.children.size() / 2; ++i)
      offset += node.children[i]->sum.byte_count;
    return offset;
  }();

  auto right = split_node(node, mid);   // node keeps [0, mid)
  auto right_rest = split_fits(*right); // pieces after `right`
  auto head = split_fits(node);         // pieces between node and `right`

  // positional order: node, head..., right, right_rest...
  head.push_back(std::move(right));
  head.insert(head.end(), std::make_move_iterator(right_rest.begin()),
              std::make_move_iterator(right_rest.end()));
  return head;
}

void Rope::insert(std::size_t byte_offset, std::string_view text) {
  if (text.empty())
    return;
  if (byte_offset > byte_length())
    throw std::out_of_range("Rope::insert");

  auto overflow = insert_into(*root_, byte_offset, text);
  if (!overflow.empty()) {
    // Grow the root upward; wrapping can itself overflow when many pieces
    // come back, so keep splitting until the new root fits.
    auto new_root = std::make_unique<RopeNode>();
    new_root->is_leaf = false;
    new_root->children.push_back(std::move(root_));
    for (auto &piece : overflow)
      new_root->children.push_back(std::move(piece));
    auto more = split_fits(*new_root);
    while (!more.empty()) {
      auto next = std::make_unique<RopeNode>();
      next->is_leaf = false;
      next->children.push_back(std::move(new_root));
      for (auto &piece : more)
        next->children.push_back(std::move(piece));
      new_root = std::move(next);
      more = split_fits(*new_root);
    }
    recompute(*new_root);
    root_ = std::move(new_root);
    return;
  }

  recompute(*root_);
}

std::vector<std::unique_ptr<RopeNode>>
Rope::insert_into(RopeNode &node, std::size_t byte_offset,
                  std::string_view text) {
  if (node.is_leaf) {
    node.text.insert(byte_offset, text.data(), text.size());
    recompute(node);
    return split_fits(node);
  }

  std::size_t acc = 0;
  std::size_t idx = 0;
  for (; idx < node.children.size(); ++idx) {
    std::size_t child_end = acc + node.children[idx]->sum.byte_count;
    if (byte_offset <= child_end)
      break;
    acc = child_end;
  }
  if (idx == node.children.size()) {
    idx = node.children.size() - 1;
    acc -= node.children[idx]->sum.byte_count;
  }

  std::size_t local = byte_offset - acc;
  auto overflow = insert_into(*node.children[idx], local, text);
  node.children.insert(node.children.begin() + idx + 1,
                       std::make_move_iterator(overflow.begin()),
                       std::make_move_iterator(overflow.end()));
  recompute(node);

  return split_fits(node);
}

void Rope::erase(std::size_t byte_offset, std::size_t byte_len) {
  if (byte_len == 0)
    return;
  if (byte_offset + byte_len > byte_length())
    throw std::out_of_range("Rope::erase");

  erase_from(*root_, byte_offset, byte_len);

  while (!root_->is_leaf && root_->children.size() == 1)
    root_ = std::move(root_->children[0]);

  if (!root_->is_leaf && root_->children.empty())
    root_ = std::make_unique<RopeNode>();

  recompute(*root_);
}

void Rope::erase_from(RopeNode &node, std::size_t byte_offset,
                      std::size_t byte_len) {
  if (byte_len == 0)
    return;

  if (node.is_leaf) {
    node.text.erase(byte_offset, byte_len);
    recompute(node);
    return;
  }

  std::size_t acc = 0;
  std::size_t erase_end = byte_offset + byte_len;
  std::vector<std::unique_ptr<RopeNode>> new_children;

  for (auto &child : node.children) {
    std::size_t child_start = acc;
    std::size_t child_end = acc + child->sum.byte_count;

    if (child_end <= byte_offset || child_start >= erase_end) {
      new_children.push_back(std::move(child));
    } else if (child_start >= byte_offset && child_end <= erase_end) {
      ;
    } else {
      std::size_t local_start =
          (byte_offset > child_start) ? byte_offset - child_start : 0;
      std::size_t local_end = (erase_end < child_end) ? erase_end - child_start
                                                      : child->sum.byte_count;

      erase_from(*child, local_start, local_end - local_start);
      if (child->sum.byte_count > 0)
        new_children.push_back(std::move(child));
    }
    acc = child_end;
  }

  node.children = std::move(new_children);
  recompute(node);
}

std::string Rope::line_at(std::size_t line) const {
  if (line >= line_count())
    throw std::out_of_range("Rope::line_at");

  std::size_t start = byte_offset_of_line(line);
  std::size_t end;

  if (line + 1 < line_count()) {
    end = byte_offset_of_line(line + 1);
    if (end > start)
      --end;
  } else {
    end = byte_length();
  }
  return substring(start, end);
}

std::size_t Rope::byte_offset_of_line(std::size_t line) const {
  if (line == line_count())
    return byte_length();
  if (line > line_count())
    throw std::out_of_range("Rope::byte_offset_of_line");
  if (line == 0)
    return 0;

  const RopeNode *cur = root_.get();
  std::size_t remaining = line;
  std::size_t offset_acc = 0;

  while (!cur->is_leaf) {
    std::size_t idx = 0;
    for (; idx < cur->children.size(); ++idx) {
      if (remaining <= cur->children[idx]->sum.line_count)
        break;
      remaining -= cur->children[idx]->sum.line_count;
      offset_acc += cur->children[idx]->sum.byte_count;
    }

    if (idx == cur->children.size())
      throw std::out_of_range("Rope::byte_offset_of_line");
    cur = cur->children[idx].get();
  }

  if (remaining == 0)
    return offset_acc;
  // The line starts right after the (remaining-1)-th newline of this leaf;
  // the descent guarantees the leaf holds that many newlines.
  const std::size_t p = core::bit_select(cur->nl_bits, remaining - 1);
  if (p == core::bit_npos)
    throw std::out_of_range("Rope::byte_offset_of_line");
  return offset_acc + p + 1;
}

std::pair<std::size_t, std::size_t>
Rope::byte_to_line_col(std::size_t byte_offset) const {
  if (byte_offset > byte_length())
    throw std::out_of_range("Rope::byte_to_line_col");

  const RopeNode *cur = root_.get();
  std::size_t line_acc = 0;
  std::size_t offset_acc = 0;

  while (!cur->is_leaf) {
    std::size_t idx = 0;
    // `<=` so a boundary offset descends the LEFT child: the column must
    // continue counting through it, not restart at 0 in the right sibling.
    for (; idx < cur->children.size(); ++idx) {
      if (byte_offset <= offset_acc + cur->children[idx]->sum.byte_count)
        break;
      offset_acc += cur->children[idx]->sum.byte_count;
      line_acc += cur->children[idx]->sum.line_count;
    }
    if (idx == cur->children.size())
      return {line_acc, 0};
    cur = cur->children[idx].get();
  }

  // Newlines before the offset, straight from the leaf's bitmap
  line_acc += core::bit_rank(cur->nl_bits, byte_offset - offset_acc);

  // The column must be measured from the global line start: a line can begin
  // in an earlier leaf, so a leaf-local "last newline" scan would restart the
  // column at the leaf boundary.
  return {line_acc, byte_offset - byte_offset_of_line(line_acc)};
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

  const RopeNode *cur = root_.get();
  std::size_t char_acc = 0;
  std::size_t offset_acc = 0;

  while (!cur->is_leaf) {
    std::size_t idx = 0;
    for (; idx < cur->children.size(); ++idx) {
      if (char_offset < char_acc + cur->children[idx]->sum.char_count)
        break;
      char_acc += cur->children[idx]->sum.char_count;
      offset_acc += cur->children[idx]->sum.byte_count;
    }
    if (idx == cur->children.size())
      return offset_acc;
    cur = cur->children[idx].get();
  }

  // Byte position of the local_chars-th character start = the
  // local_chars-th boundary bit. Only the single-leaf end-of-rope case can
  // overflow the select (the descent uses a strict <).
  const std::size_t local_chars = char_offset - char_acc;
  const std::size_t p = core::bit_select(cur->cb_bits, local_chars);
  return offset_acc + (p == core::bit_npos ? cur->text.size() : p);
}

std::size_t Rope::byte_to_char(std::size_t byte_offset) const {
  if (byte_offset > byte_length())
    throw std::out_of_range("Rope::byte_to_char");

  const RopeNode *cur = root_.get();
  std::size_t char_acc = 0;
  std::size_t offset_acc = 0;

  while (!cur->is_leaf) {
    std::size_t idx = 0;
    for (; idx < cur->children.size(); ++idx) {
      if (byte_offset < offset_acc + cur->children[idx]->sum.byte_count)
        break;
      offset_acc += cur->children[idx]->sum.byte_count;
      char_acc += cur->children[idx]->sum.char_count;
    }
    if (idx == cur->children.size())
      return char_acc;
    cur = cur->children[idx].get();
  }

  const std::size_t local = byte_offset - offset_acc;
  const std::string &s = cur->text;
  std::size_t count = core::bit_rank(cur->cb_bits, local);
  // rank counts the boundary of the character CONTAINING local; a position
  // inside a multibyte character floors to that character's index
  if (local > 0 && local < s.size() &&
      (static_cast<unsigned char>(s[local]) & 0xC0) == 0x80)
    --count;

  return char_acc + count;
}

std::string Rope::substring(std::size_t byte_start,
                            std::size_t byte_end) const {
  if (byte_start > byte_end || byte_end > byte_length())
    throw std::out_of_range("Rope::substring");

  std::string result;
  result.reserve(byte_end - byte_start);

  std::function<void(const RopeNode &, std::size_t)> collect;
  collect = [&](const RopeNode &node, std::size_t node_start) {
    std::size_t node_end = node_start + node.sum.byte_count;
    std::size_t is = std::max(node_start, byte_start);
    std::size_t ie = std::min(node_end, byte_end);
    if (is >= ie)
      return;

    if (node.is_leaf) {
      result.append(node.text, is - node_start, ie - is);
      return;
    }

    std::size_t acc = node_start;
    for (auto &child : node.children) {
      collect(*child, acc);
      acc += child->sum.byte_count;
    }
  };

  collect(*root_, 0);
  return result;
}

char Rope::byte_at(std::size_t byte_offset) const {
  if (byte_offset >= byte_length())
    return '\0';
  // one weighted descent — the per-byte path for word-motion scans, far
  // cheaper than substring's per-call string + std::function machinery
  const RopeNode *node = root_.get();
  std::size_t rel = byte_offset;
  while (!node->is_leaf) {
    for (const auto &child : node->children) {
      if (rel < child->sum.byte_count) {
        node = child.get();
        break;
      }
      rel -= child->sum.byte_count;
    }
  }
  return node->text[rel];
}

void Document::insert(std::size_t byte_offset, std::string_view text) {
  rope_.insert(byte_offset, text);
  modified_ = true;
  on_insert(
      byte_offset, text.size(),
      static_cast<std::size_t>(std::count(text.begin(), text.end(), '\n')));
}

void Document::erase(std::size_t byte_offset, std::size_t byte_len) {
  // pre-edit position of the removed range's end (post-erase state cannot
  // reconstruct it; tree-sitter's TSInputEdit needs it)
  const auto old_end = rope_.byte_to_line_col(byte_offset + byte_len);
  const std::size_t lines_before = rope_.line_count();
  rope_.erase(byte_offset, byte_len);
  modified_ = true;
  // removed newline count, without materializing the erased range
  const std::size_t newlines = lines_before - rope_.line_count();
  on_erase(byte_offset, byte_len, newlines, old_end);
}

void Document::set_text(std::string_view text) {
  const std::size_t old = rope_.byte_length();
  if (old)
    erase(0, old); // fires the change pipeline, invalidates caches
  if (!text.empty())
    insert(0, text);
  modified_ = false; // freshly loaded content starts clean
}

std::size_t Document::byte_length() const { return rope_.byte_length(); }

std::size_t Document::char_length() const { return rope_.char_length(); }

std::size_t Document::line_count() const { return rope_.line_count(); }

std::string Document::line_at(std::size_t line) const {
  return rope_.line_at(line);
}

std::size_t Document::byte_offset_of_line(std::size_t line) const {
  return rope_.byte_offset_of_line(line);
}

std::string Document::text_in_range(std::size_t byte_start,
                                    std::size_t byte_end) const {
  return rope_.substring(byte_start, byte_end);
}

std::pair<std::size_t, std::size_t>
Document::offset_to_line_col(std::size_t byte_offset) const {
  return rope_.byte_to_line_col(byte_offset);
}

std::size_t Document::line_col_to_offset(std::size_t line,
                                         std::size_t byte_col) const {
  return rope_.line_col_to_byte(line, byte_col);
}

std::size_t Document::byte_to_char(std::size_t byte_offset) const {
  return rope_.byte_to_char(byte_offset);
}

std::size_t Document::char_to_byte(std::size_t char_offset) const {
  return rope_.char_to_byte(char_offset);
}

void Document::set_change_listener(Change_listener listener) {
  listener_ = std::move(listener);
}

void Document::on_insert(std::size_t byte_offset, std::size_t byte_len,
                         std::size_t newlines) {
  const auto start = rope_.byte_to_line_col(byte_offset);
  notify({Change::Kind::insert, byte_offset, 0, byte_len, start.first,
          static_cast<std::ptrdiff_t>(newlines), start.first, start.second});
}

void Document::on_erase(std::size_t byte_offset, std::size_t byte_len,
                        std::size_t newlines,
                        std::pair<std::size_t, std::size_t> old_end) {
  // post-edit coordinates: first line still containing the erased range's
  // start; delta negative by the removed newline count
  notify({Change::Kind::erase, byte_offset, byte_len, 0,
          rope_.byte_to_line_col(byte_offset).first,
          -static_cast<std::ptrdiff_t>(newlines), old_end.first,
          old_end.second});
}

void Document::notify(const Change &change) {
  if (!listener_)
    return;
  if (in_listener_)
    throw std::logic_error("re-entrant edit inside the change listener");
  struct Guard {
    bool &flag;
    ~Guard() { flag = false; }
  } guard{in_listener_};
  in_listener_ = true;
  listener_(change);
}

} // namespace otter::document

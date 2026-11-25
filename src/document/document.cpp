#include "document/document.h"

#include "core/primitives.h"
#include "platform/mmap.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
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

bool is_continuation(unsigned char c) { return (c & 0xc0) == 0x80; }

} // namespace

// B-tree node — defined here so the internals never leak into the header.
struct Summary {
  std::size_t byte_count = 0;
  // Line/char sums are mutable so a const query can lazily fill counts
  // that were unknown when a mapped leaf was created (ensure_counts).
  mutable std::size_t char_count = 0;
  // Counts '\n' bytes only (aggregation-safe across node splits). The
  // user-facing line count is Rope::line_count(), which adds 1 for the
  // implied first line.
  mutable std::size_t line_count = 0;
  mutable bool counts_known = true;
};

struct RopeNode {
  bool is_leaf = true;
  Summary sum;
  std::string text;
  // A leaf with `mapping` set reads [map_offset, map_offset + map_length)
  // from the shared read-only file instead of `text`. Mapped leaves are
  // created only by the streaming skeleton and by splits/edits of it; their
  // line/char counts stay unknown until ensure_counts() scans them.
  std::shared_ptr<const platform::Mapped_file> mapping;
  std::uint64_t map_offset = 0;
  std::uint64_t map_length = 0;
  std::vector<std::unique_ptr<RopeNode>> children;
  // Leaf-only bitmaps (internal nodes keep them zeroed). Inline and
  // fixed-size — they scale together with kMaxLeafBytes under the
  // OTTER_MAX_LEAF_BYTES sweep define and never heap-allocate.
  std::array<std::uint64_t, (kMaxLeafBytes + 63) / 64> nl_bits{};
  std::array<std::uint64_t, (kMaxLeafBytes + 63) / 64> cb_bits{};
};

namespace {

// The bytes of a leaf, whichever source it reads from.
std::string_view leaf_view(const RopeNode &node) {
  if (node.mapping)
    return node.mapping->view(node.map_offset, node.map_length);
  return std::string_view(node.text);
}

std::size_t leaf_size(const RopeNode &node) {
  return node.mapping ? static_cast<std::size_t>(node.map_length)
                      : node.text.size();
}

std::unique_ptr<RopeNode> make_heap_leaf(std::string_view text) {
  auto leaf = std::make_unique<RopeNode>();
  leaf->text.assign(text);
  return leaf;
}

std::unique_ptr<RopeNode>
make_mapped_leaf(std::shared_ptr<const platform::Mapped_file> file,
                 std::uint64_t offset, std::uint64_t length) {
  auto leaf = std::make_unique<RopeNode>();
  leaf->mapping = std::move(file);
  leaf->map_offset = offset;
  leaf->map_length = length;
  // Exact byte weight; line/char counts stay unknown until scanned. Every
  // caller gets a fully summarized leaf (parents aggregate immediately).
  leaf->sum.byte_count = static_cast<std::size_t>(length);
  leaf->sum.char_count = 0;
  leaf->sum.line_count = 0;
  leaf->sum.counts_known = false;
  return leaf;
}

// Round a split point in a mapped leaf to a UTF-8 character start: forward
// to the next lead byte, or backward when that would run past the end.
std::size_t snap_char_start(std::string_view text, std::size_t pos) {
  if (pos == 0 || pos >= text.size())
    return pos;
  std::size_t cut = pos;
  while (cut < text.size() &&
         is_continuation(static_cast<unsigned char>(text[cut])))
    ++cut;
  if (cut >= text.size()) {
    cut = pos;
    while (cut > 0 && is_continuation(static_cast<unsigned char>(text[cut])))
      --cut;
  }
  return cut;
}

std::size_t count_newlines(std::string_view text) {
  return static_cast<std::size_t>(std::count(text.begin(), text.end(), '\n'));
}

// Offset in `text` just past its last '\n' (core::bit_npos when it has none), and
// the newline count up to that offset. The line index keeps this position
// as a checkpoint so a paste cannot leave one huge checkpoint-less gap.
std::pair<std::size_t, std::size_t> last_line_start(std::string_view text) {
  const std::size_t nl = text.rfind('\n');
  if (nl == std::string_view::npos)
    return {core::bit_npos, 0};
  const std::string_view upto = text.substr(0, nl + 1);
  return {nl + 1, count_newlines(upto)};
}

} // namespace

Rope::Rope() : root_(std::make_unique<RopeNode>()) {}

Rope::~Rope() = default;

void Rope::recompute(RopeNode &node) {
  if (node.is_leaf) {
    if (node.mapping) {
      // Mapped leaves carry exact byte weights. Their line/char counts
      // become known on first query (ensure_counts) and are IMMUTABLE —
      // the mapping never changes — so KEEP the cache across unrelated
      // edits. (Resetting it here made every insert invalidate every
      // mapped leaf, and the next cursor/line query rescanned the whole
      // file: the measured 55 ms inserts / 310 ms caret mappings on a
      // 2 GiB document.)
      node.sum.byte_count = static_cast<std::size_t>(node.map_length);
      if (node.sum.counts_known)
        return; // immutable mapping: the cached counts stay valid
      node.sum.char_count = 0;
      node.sum.line_count = 0;
      node.sum.counts_known = false;
      return;
    }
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
    node.sum = Summary{node.text.size(), chars, newlines, true};
    return;
  }

  Summary s{};
  bool known = true;
  for (auto &child : node.children) {
    s.byte_count += child->sum.byte_count;
    if (child->sum.counts_known) {
      s.char_count += child->sum.char_count;
      s.line_count += child->sum.line_count;
    } else {
      known = false;
    }
  }
  s.counts_known = known;
  if (!known) {
    s.char_count = 0;
    s.line_count = 0;
  }
  node.sum = s;
}

// Lazily fill mapped-leaf counts (and every ancestor's aggregate). The
// node's count fields are mutable: this is a const cache, not a content
// change. Heap-only trees are already fully known and this is a no-op.
void Rope::ensure_counts(const RopeNode &node) const {
  if (node.is_leaf) {
    if (!node.mapping || node.sum.counts_known)
      return;
    const std::string_view text = leaf_view(node);
    node.sum.char_count = count_chars(text);
    node.sum.line_count = count_newlines(text);
    node.sum.counts_known = true;
    return;
  }
  bool known = true;
  std::size_t chars = 0;
  std::size_t lines = 0;
  for (const auto &child : node.children) {
    ensure_counts(*child);
    if (child->sum.counts_known) {
      chars += child->sum.char_count;
      lines += child->sum.line_count;
    } else {
      known = false;
    }
  }
  node.sum.char_count = known ? chars : 0;
  node.sum.line_count = known ? lines : 0;
  node.sum.counts_known = known;
}

std::size_t Rope::byte_length() const { return root_->sum.byte_count; }
std::size_t Rope::char_length() const {
  if (!root_->sum.counts_known)
    ensure_counts(*root_);
  return root_->sum.char_count;
}
std::size_t Rope::line_count() const {
  if (!root_->sum.counts_known)
    ensure_counts(*root_);
  // Summary counts '\n' bytes; the implied first line makes the total.
  return root_->sum.line_count + 1;
}

std::unique_ptr<RopeNode> Rope::split_node(RopeNode &node,
                                           std::size_t byte_offset) {
  auto right = std::make_unique<RopeNode>();
  right->is_leaf = node.is_leaf;

  if (node.is_leaf) {
    if (node.mapping) {
      // Split a mapped span by adjusting offsets only — no bytes move.
      const std::string_view text = leaf_view(node);
      std::size_t cut = snap_char_start(text, byte_offset);
      if (cut == 0 || cut >= text.size())
        cut = byte_offset; // keep the caller's progress on a degenerate snap
      right->mapping = node.mapping;
      right->map_offset = node.map_offset + cut;
      right->map_length = node.map_length - cut;
      node.map_length = cut;
      recompute(node);
      recompute(*right);
      return right;
    }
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
    // Reallocate the left half at its exact size. resize() would keep the
    // parent's (possibly whole-document) capacity, and recursive halving
    // then retains that slack at every split level — ~9x the text size
    // for a 56 MB load.
    node.text = std::string(node.text.data(), byte_offset);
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
  // Mapped leaves are chunk-sized by design: their length is the streaming
  // source's granularity, not an edit-fitted heap buffer. Only heap leaves
  // and internal nodes participate in size splitting.
  if (node.is_leaf && node.mapping)
    return {};

  const bool leaf = node.is_leaf;
  const std::size_t size = leaf ? leaf_size(node) : node.children.size();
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
  if (text.size() > (256u << 10))
    shape_check_pending_ = true; // big edit: idle shape check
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
    if (node.mapping) {
      // The edit point refines the chunk: [left mapped][heap text][right
      // mapped]. Only the inserted text is new storage.
      const std::uint64_t length = node.map_length;
      const std::size_t cut = byte_offset;
      std::vector<std::unique_ptr<RopeNode>> kids;
      if (cut > 0)
        kids.push_back(make_mapped_leaf(node.mapping, node.map_offset, cut));
      auto heap = make_heap_leaf(text);
      recompute(*heap);
      auto overflow = split_fits(*heap);
      kids.push_back(std::move(heap));
      for (auto &piece : overflow)
        kids.push_back(std::move(piece));
      if (cut < length)
        kids.push_back(make_mapped_leaf(node.mapping, node.map_offset + cut,
                                        length - cut));
      node.mapping.reset();
      node.map_offset = 0;
      node.map_length = 0;
      node.text.clear();
      node.nl_bits.fill(0);
      node.cb_bits.fill(0);
      node.is_leaf = false;
      node.children = std::move(kids);
      recompute(node);
      return split_fits(node);
    }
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

std::vector<std::unique_ptr<RopeNode>> Rope::insert_mapped_into(
    RopeNode &node, std::size_t byte_offset,
    const std::shared_ptr<const platform::Mapped_file> &file,
    std::uint64_t file_offset, std::size_t length) {
  if (length == 0)
    return {};
  if (node.is_leaf) {
    const std::uint64_t size = node.mapping ? node.map_length
                                            : node.text.size();
    if (size == 0 && byte_offset == 0) {
      // Empty document: the range simply becomes the tree.
      auto leaf = make_mapped_leaf(file, file_offset, length);
      recompute(*leaf);
      node.is_leaf = true;
      node.mapping = std::move(leaf->mapping);
      node.map_offset = leaf->map_offset;
      node.map_length = leaf->map_length;
      node.sum = leaf->sum;
      node.text.clear();
      node.children.clear();
      return {};
    }
    if (byte_offset == size) {
      // An APPEND becomes a SIBLING. Converting the leaf into an internal
      // node here nested one level per append: a sequential paste built a
      // caterpillar thousands of levels deep and overflowed the stack in
      // insert_mapped_into's descent. (A prepend — byte_offset 0 — must
      // keep the [new][old] order and therefore takes the conversion path
      // below: as a sibling it would land AFTER the existing bytes.)
      std::vector<std::unique_ptr<RopeNode>> out;
      out.push_back(make_mapped_leaf(file, file_offset, length));
      return out;
    }
    std::vector<std::unique_ptr<RopeNode>> kids;
    if (node.mapping) {
      // [left mapped][new mapped][right mapped]
      const std::size_t cut = byte_offset;
      if (cut > 0)
        kids.push_back(make_mapped_leaf(node.mapping, node.map_offset, cut));
      kids.push_back(make_mapped_leaf(file, file_offset, length));
      if (cut < size)
        kids.push_back(make_mapped_leaf(node.mapping, node.map_offset + cut,
                                        size - cut));
      node.mapping.reset();
      node.map_offset = 0;
      node.map_length = 0;
      node.is_leaf = false;
      node.children = std::move(kids);
      recompute(node);
      return split_fits(node);
    }
    // [left heap][new mapped][right heap] — only the split halves are copies
    const std::size_t cut = std::min(byte_offset, node.text.size());
    if (cut > 0) {
      auto left = make_heap_leaf(std::string_view(node.text).substr(0, cut));
      recompute(*left);
      kids.push_back(std::move(left));
    }
    kids.push_back(make_mapped_leaf(file, file_offset, length));
    if (cut < node.text.size()) {
      auto right = make_heap_leaf(std::string_view(node.text).substr(cut));
      recompute(*right);
      kids.push_back(std::move(right));
    }
    node.text.clear();
    node.nl_bits.fill(0);
    node.cb_bits.fill(0);
    node.is_leaf = false;
    node.children = std::move(kids);
    recompute(node);
    return split_fits(node);
  }

  std::size_t acc = 0;
  std::size_t idx = 0;
  for (; idx < node.children.size(); ++idx) {
    const std::size_t child_end = acc + node.children[idx]->sum.byte_count;
    if (byte_offset <= child_end)
      break;
    acc = child_end;
  }
  if (idx == node.children.size()) {
    idx = node.children.size() - 1;
    acc -= node.children[idx]->sum.byte_count;
  }
  const std::size_t local = byte_offset - acc;
  auto overflow =
      insert_mapped_into(*node.children[idx], local, file, file_offset, length);
  node.children.insert(node.children.begin() + idx + 1,
                       std::make_move_iterator(overflow.begin()),
                       std::make_move_iterator(overflow.end()));
  recompute(node);
  return split_fits(node);
}

void Rope::insert_mapped(
    std::size_t byte_offset,
    const std::shared_ptr<const platform::Mapped_file> &file,
    std::uint64_t file_offset, std::size_t length) {
  if (length == 0)
    return;
  if (!file)
    throw std::out_of_range("Rope::insert_mapped");
  if (byte_offset > byte_length())
    throw std::out_of_range("Rope::insert_mapped");
  if (length > (256u << 10))
    shape_check_pending_ = true; // big edit: idle shape check
  // Mapped leaves are chunk-sized (their bitmaps cover only a prefix; line
  // queries memchr the span). 64 KiB keeps per-leaf scans short and the
  // node count negligible for gigabyte inserts.
  constexpr std::size_t kChunk = 64u << 10;
  for (std::size_t done = 0; done < length;) {
    std::size_t take = std::min(kChunk, length - done);
    // Never split a UTF-8 character across leaves.
    while (done + take < length &&
           is_continuation(static_cast<unsigned char>(
               file->view(file_offset + done + take, 1)[0])))
      ++take;
    auto overflow = insert_mapped_into(*root_, byte_offset + done, file,
                                       file_offset + done, take);
    if (!overflow.empty()) {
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
      root_ = std::move(new_root);
    }
    done += take;
  }
  recompute(*root_);
}

void Rope::erase(std::size_t byte_offset, std::size_t byte_len) {
  if (byte_len > (256u << 10))
    shape_check_pending_ = true; // big edit: idle shape check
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
    if (node.mapping) {
      // Keep the untouched mapped pieces; only offsets change.
      const std::size_t size = static_cast<std::size_t>(node.map_length);
      const std::size_t start = std::min(byte_offset, size);
      const std::size_t end = std::min(size, byte_offset + byte_len);
      if (start >= end)
        return;
      auto left = start > 0
                      ? make_mapped_leaf(node.mapping, node.map_offset, start)
                      : nullptr;
      auto right = end < size
                       ? make_mapped_leaf(node.mapping, node.map_offset + end,
                                          size - end)
                       : nullptr;
      if (left && right) {
        node.mapping.reset();
        node.map_offset = 0;
        node.map_length = 0;
        node.text.clear();
        node.nl_bits.fill(0);
        node.cb_bits.fill(0);
        node.is_leaf = false;
        node.children.clear();
        node.children.push_back(std::move(left));
        node.children.push_back(std::move(right));
        recompute(node);
      } else if (left || right) {
        node = std::move(*(left ? left : right));
        recompute(node);
      } else {
        node.mapping.reset();
        node.map_offset = 0;
        node.map_length = 0;
        node.text.clear();
        node.is_leaf = true;
        recompute(node);
      }
      return;
    }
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
  if (cur->mapping) {
    // Mapped leaf: walk the span with memchr (the bitmap covers only the
    // first kMaxLeafBytes and mapped leaves are chunk-sized).
    const std::string_view text = leaf_view(*cur);
    std::size_t skip = remaining - 1;
    std::size_t pos = 0;
    while (skip > 0) {
      if (pos >= text.size())
        throw std::out_of_range("Rope::byte_offset_of_line");
      const void *hit = std::memchr(text.data() + pos, '\n', text.size() - pos);
      if (hit == nullptr)
        throw std::out_of_range("Rope::byte_offset_of_line");
      pos = static_cast<std::size_t>(static_cast<const char *>(hit) -
                                     text.data()) +
            1;
      --skip;
    }
    if (pos >= text.size())
      throw std::out_of_range("Rope::byte_offset_of_line");
    const void *hit = std::memchr(text.data() + pos, '\n', text.size() - pos);
    if (hit == nullptr)
      throw std::out_of_range("Rope::byte_offset_of_line");
    return offset_acc +
           static_cast<std::size_t>(static_cast<const char *>(hit) -
                                    text.data()) +
           1;
  }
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

  // Newlines before the offset, straight from the leaf's bitmap (mapped
  // leaves have no bitmap; scan their span instead).
  if (cur->mapping) {
    const std::string_view text = leaf_view(*cur);
    line_acc += count_newlines(text.substr(0, byte_offset - offset_acc));
  } else {
    line_acc += core::bit_rank(cur->nl_bits, byte_offset - offset_acc);
  }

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
  if (cur->mapping) {
    const std::string_view text = leaf_view(*cur);
    std::size_t seen = 0;
    for (std::size_t i = 0; i < text.size(); ++i) {
      if (is_continuation(static_cast<unsigned char>(text[i])))
        continue;
      if (seen == local_chars)
        return offset_acc + i;
      ++seen;
    }
    return offset_acc + text.size();
  }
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
  if (cur->mapping) {
    const std::string_view text = leaf_view(*cur);
    std::size_t count = 0;
    for (std::size_t i = 0; i < local; ++i)
      if (!is_continuation(static_cast<unsigned char>(text[i])))
        ++count;
    if (local > 0 && local < text.size() &&
        is_continuation(static_cast<unsigned char>(text[local])))
      --count;
    return char_acc + count;
  }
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
  for_each_span(byte_start, byte_end, [&](std::size_t, std::string_view chunk) {
    result.append(chunk);
    return true;
  });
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
  return leaf_view(*node)[rel];
}

void Rope::reset_mapped(std::shared_ptr<const platform::Mapped_file> file,
                        std::size_t chunk_bytes) {
  if (!file || file->size() == 0) {
    root_ = std::make_unique<RopeNode>();
    return;
  }

  const std::uint64_t size = file->size();
  const std::uint64_t chunk =
      std::max<std::uint64_t>(chunk_bytes == 0 ? 1 : chunk_bytes, 1);
  std::vector<std::unique_ptr<RopeNode>> level;
  std::uint64_t start = 0;
  while (start < size) {
    std::uint64_t end = std::min<std::uint64_t>(size, start + chunk);
    // Never start a chunk inside a UTF-8 character: extend the previous
    // leaf by the few continuation bytes.
    while (end < size &&
           is_continuation(static_cast<unsigned char>(file->view(end, 1)[0])))
      ++end;
    auto leaf = make_mapped_leaf(file, start, end - start);
    recompute(*leaf);
    level.push_back(std::move(leaf));
    start = end;
  }

  // Balanced skeleton: group children up to kMaxChildren until one root.
  while (level.size() > 1) {
    std::vector<std::unique_ptr<RopeNode>> next;
    next.reserve((level.size() + kMaxChildren - 1) / kMaxChildren);
    for (std::size_t i = 0; i < level.size(); i += kMaxChildren) {
      auto node = std::make_unique<RopeNode>();
      node->is_leaf = false;
      const std::size_t stop = std::min(level.size(), i + kMaxChildren);
      for (std::size_t j = i; j < stop; ++j)
        node->children.push_back(std::move(level[j]));
      recompute(*node);
      next.push_back(std::move(node));
    }
    level = std::move(next);
  }
  root_ = std::move(level.front());
}

// Erased core: RopeNode is opaque outside this TU, so the walker cannot be
// header-templated here.
void Rope::for_each_span_erased(std::size_t start, std::size_t end,
                                bool (*fn)(void *, std::size_t,
                                           std::string_view),
                                void *ctx) const {
  const std::size_t length = byte_length();
  if (start >= end || start >= length)
    return;
  end = std::min(end, length);

  // A local struct, not a std::function: this walk runs on every save and
  // tree-sitter pass, and recursion through type-erasure storage allocates.
  struct Walker {
    bool (*fn)(void *, std::size_t, std::string_view);
    void *ctx;
    std::size_t start;
    std::size_t end;
    std::size_t chunk;
    bool walk(const RopeNode &node, std::size_t node_start) const {
      const std::size_t node_end = node_start + node.sum.byte_count;
      if (node_end <= start || node_start >= end)
        return true;
      if (node.is_leaf) {
        const std::size_t from = std::max(start, node_start) - node_start;
        const std::size_t to = std::min(end, node_end) - node_start;
        const std::string_view view = leaf_view(node);
        for (std::size_t off = from; off < to; off += chunk) {
          const std::size_t n = std::min(chunk, to - off);
          if (!fn(ctx, node_start + off, view.substr(off, n)))
            return false;
        }
        return true;
      }
      std::size_t acc = node_start;
      for (const auto &child : node.children) {
        if (!walk(*child, acc))
          return false;
        acc += child->sum.byte_count;
      }
      return true;
    }
  };
  constexpr std::size_t kChunk = 1024 * 1024; // bounded callback slices
  const Walker walker{fn, ctx, start, end, kChunk};
  (void)walker.walk(*root_, 0);
}

Rope::Stats Rope::stats() const {
  Stats out;
  // Explicit stack: a degenerate tree can be thousands of levels deep and a
  // recursive walk would risk the stack (the same reason maintain_shape uses
  // one).
  struct Item {
    const RopeNode *node;
    std::size_t depth;
  };
  std::vector<Item> stack{{root_.get(), 1}};
  while (!stack.empty()) {
    const auto [node, depth] = stack.back();
    stack.pop_back();
    ++out.nodes;
    out.max_depth = std::max(out.max_depth, depth);
    if (node->is_leaf) {
      if (node->mapping) {
        ++out.mapped_leaves;
        out.mapped_bytes += node->map_length;
        out.max_leaf_bytes = std::max(out.max_leaf_bytes, node->map_length);
      } else {
        ++out.heap_leaves;
        out.heap_bytes += node->text.size();
        out.heap_capacity += node->text.capacity();
        out.max_leaf_bytes = std::max<std::uint64_t>(out.max_leaf_bytes,
                                                     node->text.size());
      }
      continue;
    }
    for (const auto &child : node->children)
      stack.push_back(Item{child.get(), depth + 1});
  }
  return out;
}

std::size_t Rope::mapped_leaf_count() const {
  std::size_t count = 0;
  std::function<void(const RopeNode &)> walk = [&](const RopeNode &node) {
    if (node.is_leaf) {
      if (node.mapping)
        ++count;
      return;
    }
    for (const auto &child : node.children)
      walk(*child);
  };
  walk(*root_);
  return count;
}

void Rope::snapshot_into(std::vector<Snapshot_span> &out) const {
  if (!root_)
    return;
  // The heap copies are the cost of a snapshot, so count them first and
  // reserve once. Reserving by byte_length would massively over-reserve a
  // mapped document (a 1 GiB mapping is tens of thousands of real spans,
  // not millions of bytes). Sharing leaf text copy-on-write is a follow-up:
  // it changes split/merge and persistence semantics, so this batch keeps
  // the copy and only sizes the vector for it.
  std::size_t heap_spans = 0;
  struct Counter {
    std::size_t &count;
    void walk(const RopeNode &node) const {
      if (node.is_leaf) {
        if (!node.mapping && !node.text.empty())
          ++count;
        return;
      }
      for (const auto &child : node.children)
        walk(*child);
    }
  };
  Counter{heap_spans}.walk(*root_);
  out.reserve(out.size() + heap_spans);

  // Local struct: no std::function storage on the emit walk.
  struct Emitter {
    std::vector<Snapshot_span> &out;
    void walk(const RopeNode &node) const {
      if (node.is_leaf) {
        if (node.mapping) {
          if (node.map_length != 0) {
            Snapshot_span span;
            span.mapping = node.mapping;
            span.file_offset = node.map_offset;
            span.length = node.map_length;
            out.push_back(std::move(span));
          }
          return;
        }
        if (!node.text.empty()) {
          Snapshot_span span;
          span.text = node.text;
          out.push_back(std::move(span));
        }
        return;
      }
      for (const auto &child : node.children)
        walk(*child);
    }
  };
  Emitter{out}.walk(*root_);
}

std::string_view Rope::view_at(std::size_t offset) const {
  if (offset >= byte_length())
    return {};
  constexpr std::size_t kMax = 64 * 1024;
  const RopeNode *node = root_.get();
  std::size_t rel = offset;
  while (!node->is_leaf) {
    for (const auto &child : node->children) {
      if (rel < child->sum.byte_count) {
        node = child.get();
        break;
      }
      rel -= child->sum.byte_count;
    }
  }
  const std::string_view view = leaf_view(*node);
  return view.substr(rel, std::min(kMax, view.size() - rel));
}

// Sparse line index for streamed documents. Checkpoints record (line,
// byte-start) every kInterval lines; scanned_byte/scanned_line are the
// furthest LINE START discovered so far, so the frontier stays valid for
// line_start() scans. Queries scan only as far as they need.
struct Document::LineIndex {
  struct Checkpoint {
    std::size_t line;
    std::size_t byte;
  };
  static constexpr std::size_t kInterval = 1024;
  // Also cap the byte gap: a file of megabyte-long lines would otherwise
  // leave a gigabyte between line checkpoints and make a click O(gigabytes).
  static constexpr std::size_t kByteInterval = 1u << 20;

  std::vector<Checkpoint> checkpoints{{0, 0}};
  std::size_t scanned_byte = 0;
  std::size_t scanned_line = 0;
  bool complete = false;

  void reset(const Rope &rope) {
    checkpoints.assign(1, Checkpoint{0, 0});
    scanned_byte = 0;
    scanned_line = 0;
    complete = rope.byte_length() == 0;
  }

  std::size_t known_lines() const { return scanned_line + 1; }

  // Scan until the start of `target` is known (stops ON a line start).
  void scan_to(const Rope &rope, std::size_t target,
               const platform::Mapped_file *cache) {
    if (complete || target <= scanned_line)
      return;
    const std::size_t length = rope.byte_length();
    std::size_t line = scanned_line;
    std::size_t pos = scanned_byte;
    rope.for_each_span(
        scanned_byte, length, [&](std::size_t off, std::string_view chunk) {
          std::size_t i = 0;
          while (i < chunk.size()) {
            const void *hit =
                std::memchr(chunk.data() + i, '\n', chunk.size() - i);
            if (hit == nullptr) {
              i = chunk.size();
              break;
            }
            const std::size_t nl = static_cast<std::size_t>(
                static_cast<const char *>(hit) - chunk.data());
            pos = off + nl + 1;
            ++line;
            if (line % kInterval == 0 ||
                pos - checkpoints.back().byte >= kByteInterval)
              checkpoints.push_back(Checkpoint{line, pos});
            i = nl + 1;
            if (line >= target)
              return false;
          }
          pos = off + chunk.size();
          if (cache && chunk.size() >= 256 * 1024)
            cache->drop_cache(off, chunk.size());
          return true;
        });
    scanned_byte = pos;
    scanned_line = line;
    if (scanned_byte >= length)
      complete = true;
  }

  // Count every newline strictly before `byte` (byte -> line/column). The
  // frontier only advances when a newline is counted, so it stays a line
  // start; a long line costs one memchr pass, not a frontier corruption.
  void scan_through(const Rope &rope, std::size_t byte,
                    const platform::Mapped_file *cache) {
    if (complete || byte <= scanned_byte)
      return;
    const std::size_t length = rope.byte_length();
    const std::size_t stop = std::min(length, byte);
    std::size_t line = scanned_line;
    std::size_t pos = scanned_byte;
    bool moved = false;
    rope.for_each_span(
        scanned_byte, stop, [&](std::size_t off, std::string_view chunk) {
          std::size_t i = 0;
          while (i < chunk.size()) {
            const void *hit =
                std::memchr(chunk.data() + i, '\n', chunk.size() - i);
            if (hit == nullptr)
              break;
            const std::size_t nl = static_cast<std::size_t>(
                static_cast<const char *>(hit) - chunk.data());
            pos = off + nl + 1;
            ++line;
            moved = true;
            if (line % kInterval == 0 ||
                pos - checkpoints.back().byte >= kByteInterval)
              checkpoints.push_back(Checkpoint{line, pos});
            i = nl + 1;
          }
          if (cache && chunk.size() >= 256 * 1024)
            cache->drop_cache(off, chunk.size());
          return true;
        });
    if (moved) {
      scanned_byte = pos;
      scanned_line = line;
    }
    if (stop >= length) {
      // EOF: park the frontier on EOF itself (not the last newline) so the
      // complete branches of note_insert/note_erase stay valid.
      scanned_byte = length;
      scanned_line = line;
      complete = true;
    }
  }

  bool exists(const Rope &rope, std::size_t line,
              const platform::Mapped_file *cache) {
    if (line <= scanned_line)
      return true;
    if (complete)
      return false;
    scan_to(rope, line, cache);
    return line <= scanned_line;
  }

  std::size_t total_lines(const Rope &rope,
                          const platform::Mapped_file *cache) {
    scan_to(rope, static_cast<std::size_t>(-1), cache);
    return scanned_line + 1;
  }

  // Caller guarantees exists(line) already ran.
  std::size_t line_start(const Rope &rope, std::size_t line,
                         const platform::Mapped_file *cache) const {
    if (line == 0)
      return 0;
    // Binary search: checkpoints are sorted by line (== by byte). A linear
    // walk cost O(checkpoints) per query — tens of thousands of entries on
    // a multi-GiB file, once per visible row.
    const Checkpoint *cp =
        &*(std::upper_bound(checkpoints.begin(), checkpoints.end(), line,
                            [](std::size_t l, const Checkpoint &c) {
                              return l < c.line;
                            }) -
           1);
    std::size_t need = line - cp->line; // newlines still to skip
    if (need == 0)
      return cp->byte;
    const std::size_t need_before = need;
    std::size_t pos = cp->byte;
    std::size_t visited = 0; // bytes actually walked (diagnostics only)
    rope.for_each_span(
        cp->byte, scanned_byte, [&](std::size_t off, std::string_view chunk) {
          visited += chunk.size();
          std::size_t i = 0;
          while (i < chunk.size()) {
            const void *hit =
                std::memchr(chunk.data() + i, '\n', chunk.size() - i);
            if (hit == nullptr) {
              i = chunk.size();
              break;
            }
            const std::size_t nl = static_cast<std::size_t>(
                static_cast<const char *>(hit) - chunk.data());
            pos = off + nl + 1;
            --need;
            i = nl + 1;
            if (need == 0)
              return false;
          }
          pos = off + chunk.size();
          if (cache && chunk.size() >= 256 * 1024)
            cache->drop_cache(off, chunk.size());
          return true;
        });
    // `need != 0` means the index disagreed with the document (every valid
    // index satisfies the query within its checkpoint gap): always report.
    // A multi-MiB walk with the variable set is the G-freeze signature.
    if (need != 0 || (std::getenv("OTTER_DEBUG_LINEIDX") != nullptr &&
                      visited > (16u << 20))) {
      std::fprintf(
          stderr,
          "[lineidx] line=%zu cp=(%zu,%zu) need=%zu/%zu visited=%zu "
          "frontier=(%zu,%zu) cps=%zu complete=%d\n",
          line, cp->line, cp->byte, need, need_before, visited, scanned_line,
          scanned_byte, checkpoints.size(), static_cast<int>(complete));
    }
    return pos;
  }

  std::pair<std::size_t, std::size_t>
  line_col(const Rope &rope, std::size_t byte,
           const platform::Mapped_file *cache) {
    scan_through(rope, byte, cache);
    const Checkpoint &cp =
        *(std::upper_bound(checkpoints.begin(), checkpoints.end(), byte,
                           [](std::size_t b, const Checkpoint &c) {
                             return b < c.byte;
                           }) -
          1);
    std::size_t line = cp.line;
    std::size_t pos = cp.byte;
    if (cp.byte < byte) {
      rope.for_each_span(
          cp.byte, byte, [&](std::size_t off, std::string_view chunk) {
            std::size_t i = 0;
            while (i < chunk.size()) {
              const void *hit =
                  std::memchr(chunk.data() + i, '\n', chunk.size() - i);
              if (hit == nullptr) {
                i = chunk.size();
                break;
              }
              const std::size_t nl = static_cast<std::size_t>(
                  static_cast<const char *>(hit) - chunk.data());
              ++line;
              pos = off + nl + 1;
              i = nl + 1;
            }
            if (cache && chunk.size() >= 256 * 1024)
              cache->drop_cache(off, chunk.size());
            return true;
          });
    }
    return {line, byte - pos};
  }

  // An insert before a checkpoint shifts it by the edit's delta; the
  // checkpoint stays valid, so a click far from the edit remains a
  // <=1024-line rescan instead of a rescan from the edit point.
  //
  // `line_at` is the line number of `byte_offset` (the caller knows it;
  // computing it here would rescan). `last_start` is the offset in the
  // inserted text just past its last '\n' (core::bit_npos when it has none) and
  // `lines_before_last` the newline count up to it. When present, that
  // line start lands in the index: a big paste — at the frontier OR in
  // the middle of the document — would otherwise leave one giant
  // checkpoint-less gap and every later line query would walk it (the
  // 30 s G freeze). A checkpoint at the frontier itself is NOT valid: an
  // append that does not end with '\n' leaves the frontier inside a line,
  // and a mid-line checkpoint made line_start return it as a line start
  // (wrong line_at; with repeated appends, whole-prefix scans).
  // One insert's index bookkeeping. `line_at` is the insert point's line
  // number; `last_start`/`lines_before_last` describe the last line start
  // INSIDE the inserted text (bit_npos when it has none) — that line start
  // becomes the checkpoint that keeps a big paste from leaving a
  // checkpoint-less gap.
  struct Insert_info {
    std::size_t byte_offset = 0;
    std::size_t new_len = 0;
    std::size_t newlines = 0;
    std::size_t line_at = 0;
    std::size_t last_start = core::bit_npos;
    std::size_t lines_before_last = 0;
  };
  void note_insert(const Insert_info &info) {
    const std::size_t byte_offset = info.byte_offset;
    const std::size_t new_len = info.new_len;
    const std::size_t newlines = info.newlines;
    const std::size_t line_at = info.line_at;
    const std::size_t last_start = info.last_start;
    const std::size_t lines_before_last = info.lines_before_last;
    auto first = std::upper_bound(
        checkpoints.begin(), checkpoints.end(), byte_offset,
        [](std::size_t byte, const Checkpoint &c) { return byte < c.byte; });
    for (auto it = first; it != checkpoints.end(); ++it) {
      it->byte += new_len;
      it->line += newlines;
    }
    // Only a checkpoint BEHIND the frontier is valid here: scans append
    // their own checkpoints in frontier order, so one ahead of it would
    // leave the vector unsorted (an insert past the scanned prefix — the
    // frontier has not seen those bytes yet).
    if (last_start != core::bit_npos &&
        (complete || byte_offset <= scanned_byte)) {
      const Checkpoint cp{line_at + lines_before_last,
                          byte_offset + last_start};
      auto at = std::upper_bound(
          checkpoints.begin(), checkpoints.end(), cp.line,
          [](std::size_t line, const Checkpoint &c) { return line < c.line; });
      if (at == checkpoints.begin() || (at - 1)->byte != cp.byte)
        checkpoints.insert(at, cp);
    }
    // The frontier counts the inserted text when the insert touches the
    // scanned prefix (a complete index always sits at EOF).
    if (complete || scanned_byte >= byte_offset) {
      scanned_byte += new_len;
      scanned_line += newlines;
    }
  }

  // An erase drops the checkpoints inside the removed range (a line start
  // at its end stops being one: the newline before it went with the range)
  // and shifts the surviving ones; the index stays complete.
  void note_erase(const Rope &rope, std::size_t byte_offset,
                  std::size_t old_len, std::size_t newlines) {
    const std::size_t end = byte_offset + old_len;
    if (!complete && scanned_byte > byte_offset && scanned_byte < end) {
      // The scanned frontier falls inside the erased range: keep what is
      // certainly valid and rescan the rest on demand.
      auto keep = checkpoints.begin();
      for (auto it = checkpoints.begin(); it != checkpoints.end(); ++it) {
        if (it->byte <= byte_offset)
          keep = it;
        else
          break;
      }
      checkpoints.erase(keep + 1, checkpoints.end());
      // The frontier lands exactly at the erase point (not at the older
      // checkpoint): the bytes between the checkpoint and `byte_offset`
      // were scanned and still exist. Leaving the frontier at the
      // checkpoint left a gap that every later frontier-extending insert
      // (a paste at the erase point) missed — line_start then rescanned
      // from zero on every query and line resolution went wrong.
      std::size_t line_at = keep->line;
      if (keep->byte < byte_offset) {
        (void)rope.for_each_span(
            keep->byte, byte_offset, [&](std::size_t, std::string_view chunk) {
              line_at += static_cast<std::size_t>(
                  std::count(chunk.begin(), chunk.end(), '\n'));
              return true;
            });
      }
      scanned_byte = byte_offset;
      scanned_line = line_at;
      complete = false;
      return;
    }
    const auto key = [](std::size_t byte, const Checkpoint &c) {
      return byte < c.byte;
    };
    const auto drop_end =
        std::upper_bound(checkpoints.begin(), checkpoints.end(), end, key);
    const auto drop_begin = std::upper_bound(
        checkpoints.begin(), checkpoints.end(), byte_offset, key);
    for (auto it = drop_end; it != checkpoints.end(); ++it) {
      it->byte -= old_len;
      it->line -= newlines;
    }
    checkpoints.erase(drop_begin, drop_end);
    // Complete indexes keep the frontier at EOF (see scan_through), so a
    // complete index always takes this branch and lands on the new EOF.
    if (scanned_byte >= end) {
      scanned_byte -= old_len;
      scanned_line -= newlines;
    }
  }
};

struct Document::Background_scan {
  struct Result {
    std::size_t start_byte = 0;
    std::size_t start_line = 0;
    std::uint64_t generation = 0;
    std::vector<std::pair<std::size_t, std::size_t>> checkpoints;
    std::size_t scanned_byte = 0;
    std::size_t scanned_line = 0;
    bool complete = false;
  };

  std::jthread thread;
  std::mutex mutex;
  std::optional<Result> result;
  std::atomic<bool> running{false};
};

Document::Document() = default;

Document::~Document() { stop_background_scan(); }

void Document::stop_background_scan() {
  if (!scan_)
    return;
  if (scan_->thread.joinable()) {
    scan_->thread.request_stop();
    scan_->thread.join();
  }
  std::lock_guard<std::mutex> lock(scan_->mutex);
  scan_->result.reset();
  scan_->running.store(false);
}

void Document::request_stop_background_scan() {
  if (scan_ && scan_->thread.joinable())
    scan_->thread.request_stop();
}

void Document::start_background_scan() {
  if (!streaming_ || !mapping_pristine_ || !backing_ || !line_index_ ||
      line_index_->complete)
    return;
  if (!scan_)
    scan_ = std::make_unique<Background_scan>();
  if (scan_->running.load())
    return;
  const auto file = backing_;
  const std::size_t start_byte = line_index_->scanned_byte;
  const std::size_t start_line = line_index_->scanned_line;
  const std::uint64_t generation = edit_generation_;
  Background_scan *scan = scan_.get();
  scan->running.store(true);
  scan->thread = std::jthread([scan, file, start_byte, start_line,
                               generation](std::stop_token stop) {
    constexpr std::size_t kChunk = 1024 * 1024;
    constexpr std::size_t kInterval = LineIndex::kInterval;
    constexpr std::size_t kByteInterval = LineIndex::kByteInterval;
    std::vector<std::pair<std::size_t, std::size_t>> checkpoints;
    const std::uint64_t size = file->size();
    std::size_t base = start_byte;
    std::size_t line = start_line;
    std::size_t last_cp_byte = start_byte;
    while (base < size) {
      if (stop.stop_requested()) {
        scan->running.store(false);
        return;
      }
      const std::size_t n = static_cast<std::size_t>(
          std::min<std::uint64_t>(kChunk, size - base));
      const std::string_view chunk = file->view(base, n);
      std::size_t i = 0;
      while (i < chunk.size()) {
        const void *hit = std::memchr(chunk.data() + i, '\n', chunk.size() - i);
        if (hit == nullptr) {
          i = chunk.size();
          break;
        }
        const std::size_t nl = static_cast<std::size_t>(
            static_cast<const char *>(hit) - chunk.data());
        const std::size_t pos = base + nl + 1;
        ++line;
        if (line % kInterval == 0 || pos - last_cp_byte >= kByteInterval) {
          checkpoints.emplace_back(line, pos);
          last_cp_byte = pos;
        }
        i = nl + 1;
      }
      base += n;
      // Bound RSS: the scanned pages are not needed again here.
      file->drop_cache(base - n, n);
    }
    Background_scan::Result result;
    result.start_byte = start_byte;
    result.start_line = start_line;
    result.generation = generation;
    result.checkpoints = std::move(checkpoints);
    result.scanned_byte = size;
    result.scanned_line = line;
    result.complete = true;
    std::lock_guard<std::mutex> lock(scan->mutex);
    scan->result = std::move(result);
    scan->running.store(false);
  });
}

bool Document::poll_background_scan(bool idle) {
  if (!streaming_ || !line_index_)
    return false;
  const std::size_t known_before = line_index_->known_lines();
  const bool complete_before = line_index_->complete;

  bool have_result = false;
  Background_scan::Result result;
  if (scan_) {
    std::lock_guard<std::mutex> lock(scan_->mutex);
    if (scan_->result) {
      result = std::move(*scan_->result);
      scan_->result.reset();
      have_result = true;
    }
  }
  if (have_result && result.generation == edit_generation_ &&
      result.start_byte == line_index_->scanned_byte &&
      result.start_line == line_index_->scanned_line) {
    std::size_t last = line_index_->checkpoints.empty()
                           ? 0
                           : line_index_->checkpoints.back().line;
    for (const auto &cp : result.checkpoints) {
      if (cp.first > last) {
        line_index_->checkpoints.push_back(
            LineIndex::Checkpoint{cp.first, cp.second});
        last = cp.first;
      }
    }
    line_index_->scanned_byte = result.scanned_byte;
    line_index_->scanned_line = result.scanned_line;
    line_index_->complete = result.complete;
  }

  if (idle && (!scan_ || !scan_->running.load()) && !line_index_->complete)
    start_background_scan();
  return line_index_->known_lines() != known_before ||
         line_index_->complete != complete_before;
}

namespace {

std::size_t count_newlines_in_range(const Rope &rope, std::size_t from,
                                    std::size_t to) {
  std::size_t newlines = 0;
  rope.for_each_span(from, to, [&](std::size_t, std::string_view chunk) {
    newlines += count_newlines(chunk);
    return true;
  });
  return newlines;
}

} // namespace

void Document::open_mapped(std::shared_ptr<const platform::Mapped_file> file,
                           std::size_t chunk_bytes) {
  stop_background_scan();
  ++edit_generation_;
  ++revision_;
  backing_ = file;
  rope_.reset_mapped(std::move(file), chunk_bytes);
  streaming_ = true;
  if (!line_index_)
    line_index_ = std::make_unique<LineIndex>();
  line_index_->reset(rope_);
  modified_ = false;
  mapping_pristine_ = true;
}

bool for_each_snapshot_bytes(const Document_snapshot &snapshot,
                             std::uint64_t start, std::uint64_t end,
                             const std::function<bool(std::string_view)> &fn) {
  if (end <= start)
    return true;
  end = std::min<std::uint64_t>(end, snapshot.byte_length);
  start = std::min(start, end);
  std::uint64_t walked = 0;
  for (const Snapshot_span &span : snapshot.spans) {
    // heap spans carry their bytes in `text` and leave `length` at zero
    const std::uint64_t span_len =
        span.mapping ? span.length : span.text.size();
    const std::uint64_t span_end = walked + span_len;
    if (span_end <= start) {
      walked = span_end;
      continue;
    }
    if (walked >= end)
      break;
    const std::uint64_t from = std::max(start, walked);
    const std::uint64_t to = std::min(end, span_end);
    const std::uint64_t within = from - walked;
    const std::uint64_t take = to - from;
    if (span.mapping) {
      for (std::uint64_t off = 0; off < take;) {
        const std::uint64_t n = std::min<std::uint64_t>(take - off, 1u << 20);
        if (!fn(span.mapping->view(span.file_offset + within + off, n)))
          return false;
        off += n;
      }
    } else {
      if (!fn(std::string_view(span.text).substr(
              static_cast<std::size_t>(within),
              static_cast<std::size_t>(take))))
        return false;
    }
    walked = span_end;
  }
  return true;
}

std::size_t Rope::measured_depth(std::size_t cap) const {
  // Iterative DFS with an explicit stack: degenerate chains must not blow
  // the C++ stack, and the cap makes the probe O(cap) on exactly the
  // pathological shape it is looking for.
  struct Item {
    const RopeNode *node;
    std::size_t depth;
  };
  std::vector<Item> stack;
  stack.push_back({root_.get(), 1});
  std::size_t max_depth = 0;
  // Visit budget: a healthy tree needs no full walk to prove its depth;
  // a degenerate chain reveals itself within the first visits. Keeps the
  // probe from touching millions of nodes on every check.
  constexpr std::size_t kVisit_budget = 300000;
  std::size_t visits = 0;
  while (!stack.empty() && visits < kVisit_budget) {
    const Item item = stack.back();
    stack.pop_back();
    ++visits;
    max_depth = std::max(max_depth, item.depth);
    if (max_depth > cap)
      return max_depth;
    if (item.node->is_leaf)
      continue;
    for (const auto &child : item.node->children)
      stack.push_back({child.get(), item.depth + 1});
  }
  return max_depth;
}

void Rope::maintain_shape() {
  if (!shape_check_pending_)
    return;
  shape_check_pending_ = false;
  // A healthy tree is ~log16(leaves) levels (a 2 GiB doc of 1 KiB leaves
  // is ~6); anything near the cap means the edit storm degenerated it.
  // Rebuild from the leaves: one bounded O(leaves) pass at idle, keeping
  // every leaf (mapped views and heap texts move as-is).
  constexpr std::size_t kDepth_cap = 64;
  if (measured_depth(kDepth_cap) <= kDepth_cap)
    return;
  std::vector<std::unique_ptr<RopeNode>> pending;
  pending.push_back(std::move(root_));
  std::vector<std::unique_ptr<RopeNode>> leaves;
  while (!pending.empty()) {
    auto node = std::move(pending.back());
    pending.pop_back();
    if (node->is_leaf) {
      leaves.push_back(std::move(node));
      continue;
    }
    for (auto it = node->children.rbegin(); it != node->children.rend(); ++it)
      pending.push_back(std::move(*it));
  }
  std::vector<std::unique_ptr<RopeNode>> level = std::move(leaves);
  while (level.size() > 1) {
    std::vector<std::unique_ptr<RopeNode>> next;
    next.reserve((level.size() + kMaxChildren - 1) / kMaxChildren);
    for (std::size_t i = 0; i < level.size();) {
      auto node = std::make_unique<RopeNode>();
      node->is_leaf = false;
      const std::size_t take = std::min(kMaxChildren, level.size() - i);
      for (std::size_t j = 0; j < take; ++j)
        node->children.push_back(std::move(level[i + j]));
      i += take;
      recompute(*node);
      next.push_back(std::move(node));
    }
    if (next.size() >= 2 && next.back()->children.size() == 1) {
      auto tail = std::move(next.back());
      next.pop_back();
      auto &into = next.back();
      for (auto &child : tail->children)
        into->children.push_back(std::move(child));
      recompute(*into);
    }
    level = std::move(next);
  }
  root_ = std::move(level.front());
}

Document_snapshot Document::snapshot() const {
  Document_snapshot snap;
  snap.byte_length = rope_.byte_length();
  snap.revision = revision_;
  rope_.snapshot_into(snap.spans);
  return snap;
}

void Document::insert(std::size_t byte_offset, std::string_view text) {
  ++revision_;
  const std::size_t newlines = count_newlines(text);
  if (!streaming_) {
    rope_.insert(byte_offset, text);
    modified_ = true;
    on_insert(byte_offset, text.size(), newlines);
    return;
  }
  const auto [last_start, lines_before_last] = last_line_start(text);
  // The insert point's line/col (unchanged by the insert: nothing before
  // byte_offset moves), computed BEFORE the insert so the line index learns
  // the line number of the inserted line start without rescans.
  const auto start = line_index_->line_col(rope_, byte_offset, backing_.get());
  rope_.insert(byte_offset, text);
  line_index_->note_insert({byte_offset, text.size(), newlines, start.first,
                            last_start, lines_before_last});
  ++edit_generation_;
  mapping_pristine_ = false;
  request_stop_background_scan();
  modified_ = true;
  notify({Change::Kind::insert, byte_offset, 0, text.size(), start.first,
          static_cast<std::ptrdiff_t>(newlines), start.first, start.second});
}

void Document::insert(std::size_t byte_offset, std::string_view text,
                      std::size_t line, std::size_t col) {
  ++revision_;
  const std::size_t newlines = count_newlines(text);
  rope_.insert(byte_offset, text);
  if (!streaming_) {
    modified_ = true;
    on_insert(byte_offset, text.size(), newlines);
    return;
  }
  const auto [last_start, lines_before_last] = last_line_start(text);
  line_index_->note_insert(
      {byte_offset, text.size(), newlines, line, last_start,
       lines_before_last});
  ++edit_generation_;
  mapping_pristine_ = false;
  request_stop_background_scan();
  modified_ = true;
  notify({Change::Kind::insert, byte_offset, 0, text.size(), line,
          static_cast<std::ptrdiff_t>(newlines), line, col});
}

Document::Mapped_scan Document::scan_mapped(
    const platform::Mapped_file &file, std::uint64_t offset,
    std::size_t length) {
  Mapped_scan out;
  constexpr std::size_t kChunk = 1u << 20;
  std::size_t chars_at_last = 0;
  for (std::size_t done = 0; done < length;) {
    const std::size_t take = std::min(kChunk, length - done);
    const std::string_view chunk = file.view(offset + done, take);
    for (std::size_t i = 0; i < chunk.size(); ++i) {
      const char c = chunk[i];
      if ((static_cast<unsigned char>(c) & 0xC0) != 0x80)
        ++out.chars;
      if (c == '\n') {
        ++out.newlines;
        out.last_start = done + i + 1;
        out.lines_before_last = out.newlines;
        chars_at_last = out.chars;
      }
    }
    done += take;
  }
  out.chars_after_last = out.chars - chars_at_last;
  return out;
}

void Document::insert_mapped(
    std::size_t byte_offset,
    const std::shared_ptr<const platform::Mapped_file> &file,
    std::uint64_t file_offset, std::size_t length, std::size_t line,
    std::size_t col, const Mapped_scan &info) {
  ++revision_;
  rope_.insert_mapped(byte_offset, file, file_offset, length);
  if (!streaming_) {
    modified_ = true;
    on_insert(byte_offset, length, info.newlines);
    return;
  }
  line_index_->note_insert({byte_offset, length, info.newlines, line,
                            info.last_start, info.lines_before_last});
  ++edit_generation_;
  mapping_pristine_ = false;
  request_stop_background_scan();
  modified_ = true;
  notify({Change::Kind::insert, byte_offset, 0, length, line,
          static_cast<std::ptrdiff_t>(info.newlines), line, col});
}

void Document::erase(std::size_t byte_offset, std::size_t byte_len) {
  ++revision_;
  if (!streaming_) {
    // pre-edit position of the removed range's end (post-erase state cannot
    // reconstruct it; tree-sitter's TSInputEdit needs it)
    const auto old_end = rope_.byte_to_line_col(byte_offset + byte_len);
    const std::size_t lines_before = rope_.line_count();
    rope_.erase(byte_offset, byte_len);
    modified_ = true;
    // removed newline count, without materializing the erased range
    const std::size_t newlines = lines_before - rope_.line_count();
    on_erase(byte_offset, byte_len, newlines, old_end);
    return;
  }
  const auto old_end =
      line_index_->line_col(rope_, byte_offset + byte_len, backing_.get());
  const std::size_t newlines =
      count_newlines_in_range(rope_, byte_offset, byte_offset + byte_len);
  rope_.erase(byte_offset, byte_len);
  line_index_->note_erase(rope_, byte_offset, byte_len, newlines);
  ++edit_generation_;
  mapping_pristine_ = false;
  request_stop_background_scan();
  modified_ = true;
  const auto start = line_index_->line_col(rope_, byte_offset, backing_.get());
  notify({Change::Kind::erase, byte_offset, byte_len, 0, start.first,
          -static_cast<std::ptrdiff_t>(newlines), old_end.first,
          old_end.second});
}

void Document::set_text(std::string_view text) {
  stop_background_scan();
  ++revision_;
  if (streaming_) {
    // Drop the mapped buffer directly: erase(0, old) would scan the whole
    // old file only to discard the index. A replaced streamed buffer emits
    // just the insert change below (App::load_file detaches its listeners).
    streaming_ = false;
    mapping_pristine_ = false;
    backing_.reset();
    line_index_.reset();
    rope_ = Rope{};
  } else {
    const std::size_t old = rope_.byte_length();
    if (old)
      erase(0, old); // fires the change pipeline, invalidates caches
  }
  if (!text.empty())
    insert(0, text);
  modified_ = false; // freshly loaded content starts clean
}

std::size_t Document::byte_length() const { return rope_.byte_length(); }

std::size_t Document::char_length() const { return rope_.char_length(); }

std::size_t Document::line_count() const {
  if (!streaming_)
    return rope_.line_count();
  return line_index_->total_lines(rope_, backing_.get());
}

bool Document::line_exists(std::size_t line) const {
  if (!streaming_)
    return line < rope_.line_count();
  return line_index_->exists(rope_, line, backing_.get());
}

std::pair<std::size_t, std::size_t> Document::tail_line_col() const {
  const std::size_t length = byte_length();
  const std::size_t known = known_line_count();
  const std::size_t line = known == 0 ? 0 : known - 1;
  constexpr std::size_t kWindow = 4u << 20;
  const std::size_t from = length > kWindow ? length - kWindow : 0;
  std::size_t last_nl = from; // everything in the window counts if none
  std::size_t col = 0;
  for_each_span(from, length, [&](std::size_t off, std::string_view chunk) {
    const std::size_t hit = chunk.rfind('\n');
    if (hit != std::string_view::npos)
      last_nl = off + hit + 1;
    return true;
  });
  for_each_span(last_nl, length, [&](std::size_t, std::string_view chunk) {
    for (const char c : chunk)
      if ((static_cast<unsigned char>(c) & 0xC0) != 0x80)
        ++col;
    return true;
  });
  return {line, col};
}

std::size_t Document::known_line_count() const {
  if (!streaming_)
    return rope_.line_count();
  return line_index_->known_lines();
}

bool Document::line_index_complete() const {
  return !streaming_ || line_index_->complete;
}

std::size_t Document::line_index_scanned_bytes() const {
  if (!streaming_)
    return rope_.byte_length();
  return line_index_->scanned_byte;
}

std::size_t Document::line_index_checkpoint_count() const {
  if (!streaming_)
    return 0;
  return line_index_->checkpoints.size();
}

bool Document::line_index_consistent() const {
  if (!streaming_ || !line_index_)
    return true;
  const LineIndex &li = *line_index_;
  const std::size_t length = rope_.byte_length();
  if (li.scanned_byte > length || (li.complete && li.scanned_byte != length))
    return false;
  bool broken = false;
  std::size_t ci = 0;
  std::size_t line = 0;        // number of the line starting at `pos`
  std::size_t pos = 0;         // current line start
  std::size_t nl_before = 0;   // newlines strictly before the frontier
  auto match = [&](std::size_t at, std::size_t line_no) {
    while (ci < li.checkpoints.size() && li.checkpoints[ci].byte < at) {
      // a checkpoint that is not a line start in the current document
      broken = true;
      ++ci;
    }
    while (ci < li.checkpoints.size() && li.checkpoints[ci].byte == at) {
      if (li.checkpoints[ci].line != line_no)
        broken = true;
      ++ci;
    }
  };
  match(pos, line);
  rope_.for_each_span(0, length, [&](std::size_t off, std::string_view chunk) {
    std::size_t i = 0;
    while (i < chunk.size()) {
      const void *hit = std::memchr(chunk.data() + i, '\n', chunk.size() - i);
      if (hit == nullptr)
        break;
      const std::size_t nl = static_cast<std::size_t>(
          static_cast<const char *>(hit) - chunk.data());
      if (off + nl < li.scanned_byte)
        ++nl_before;
      pos = off + nl + 1;
      ++line;
      match(pos, line);
      i = nl + 1;
    }
    return true;
  });
  if (ci != li.checkpoints.size())
    broken = true; // checkpoints past EOF / not on line starts
  if (nl_before != li.scanned_line)
    broken = true;
  return !broken;
}

std::string Document::line_at(std::size_t line) const {
  if (!streaming_)
    return rope_.line_at(line);
  if (!line_index_->exists(rope_, line, backing_.get()))
    throw std::out_of_range("Document::line_at");
  const std::size_t start =
      line_index_->line_start(rope_, line, backing_.get());
  std::size_t end = rope_.byte_length();
  if (line_index_->exists(rope_, line + 1, backing_.get())) {
    end = line_index_->line_start(rope_, line + 1, backing_.get());
    if (end > start)
      --end;
  }
  return rope_.substring(start, end);
}

std::size_t Document::byte_offset_of_line(std::size_t line) const {
  if (!streaming_)
    return rope_.byte_offset_of_line(line);
  if (!line_index_->exists(rope_, line, backing_.get())) {
    if (line == line_count())
      return rope_.byte_length();
    throw std::out_of_range("Document::byte_offset_of_line");
  }
  return line_index_->line_start(rope_, line, backing_.get());
}

std::string Document::text_in_range(std::size_t byte_start,
                                    std::size_t byte_end) const {
  return rope_.substring(byte_start, byte_end);
}

std::size_t Document::find(std::string_view needle, std::size_t start) const {
  if (needle.empty())
    return start <= byte_length() ? start : std::string_view::npos;
  const std::size_t length = byte_length();
  if (start >= length || needle.size() > length - start)
    return std::string_view::npos;
  // Windows bounded in memory; each next window overlaps the previous one
  // by needle.size()-1 so matches crossing a boundary are still found.
  constexpr std::size_t kWindow = 64 * 1024;
  const std::size_t window = std::max(kWindow, needle.size() * 2);
  const std::size_t overlap = needle.size() - 1;
  std::size_t pos = start;
  while (pos + needle.size() <= length) {
    const std::size_t end = std::min(length, pos + window);
    const std::string chunk = text_in_range(pos, end);
    const std::size_t hit = chunk.find(needle);
    if (hit != std::string::npos)
      return pos + hit;
    if (end == length)
      break;
    pos = end - overlap;
  }
  return std::string_view::npos;
}

std::pair<std::size_t, std::size_t>
Document::offset_to_line_col(std::size_t byte_offset) const {
  if (!streaming_)
    return rope_.byte_to_line_col(byte_offset);
  if (byte_offset > rope_.byte_length())
    throw std::out_of_range("Document::offset_to_line_col");
  return line_index_->line_col(rope_, byte_offset, backing_.get());
}

std::size_t Document::line_col_to_offset(std::size_t line,
                                         std::size_t byte_col) const {
  if (!streaming_)
    return rope_.line_col_to_byte(line, byte_col);
  if (!line_index_->exists(rope_, line, backing_.get()))
    throw std::out_of_range("Document::line_col_to_offset");
  const std::size_t base = line_index_->line_start(rope_, line, backing_.get());
  const bool has_next = line_index_->exists(rope_, line + 1, backing_.get());
  const std::size_t next =
      has_next ? line_index_->line_start(rope_, line + 1, backing_.get())
               : rope_.byte_length();
  std::size_t line_len = next - base;
  if (has_next && line_len > 0)
    --line_len;
  if (byte_col > line_len)
    throw std::out_of_range("Document::line_col_to_offset");
  return base + byte_col;
}

std::size_t Document::byte_to_char(std::size_t byte_offset) const {
  if (!streaming_)
    return rope_.byte_to_char(byte_offset);
  const std::size_t length = rope_.byte_length();
  if (byte_offset > length)
    throw std::out_of_range("Document::byte_to_char");
  std::size_t count = 0;
  rope_.for_each_span(0, byte_offset, [&](std::size_t, std::string_view chunk) {
    count += count_chars(chunk);
    return true;
  });
  if (byte_offset > 0 && byte_offset < length &&
      is_continuation(static_cast<unsigned char>(rope_.byte_at(byte_offset))))
    --count;
  return count;
}

std::size_t Document::char_to_byte(std::size_t char_offset) const {
  if (char_offset > char_length())
    throw std::out_of_range("Document::char_to_byte");
  return rope_.char_to_byte(char_offset);
}

std::string_view Document::view_at(std::size_t offset) const {
  return rope_.view_at(offset);
}

std::size_t Document::mapped_leaf_count() const {
  return rope_.mapped_leaf_count();
}

Rope::Stats Document::rope_stats() const { return rope_.stats(); }

void Document::drop_cache(std::size_t offset, std::size_t length) const {
  if (backing_)
    backing_->drop_cache(offset, length);
}

std::size_t Document::char_count_in_range(std::size_t from,
                                          std::size_t to) const {
  if (from > to || to > rope_.byte_length())
    throw std::out_of_range("Document::char_count_in_range");
  std::size_t count = 0;
  rope_.for_each_span(from, to, [&](std::size_t, std::string_view chunk) {
    count += count_chars(chunk);
    return true;
  });
  return count;
}

std::size_t Document::char_to_byte_on_line(std::size_t line_start,
                                           std::size_t char_col) const {
  const std::size_t length = rope_.byte_length();
  if (line_start > length)
    throw std::out_of_range("Document::char_to_byte_on_line");
  if (char_col == 0)
    return line_start;
  std::size_t seen = 0;
  std::size_t found = length;
  rope_.for_each_span(
      line_start, length, [&](std::size_t off, std::string_view chunk) {
        for (std::size_t i = 0; i < chunk.size(); ++i) {
          if (is_continuation(static_cast<unsigned char>(chunk[i])))
            continue;
          if (seen == char_col) {
            found = off + i;
            return false;
          }
          ++seen;
        }
        return true;
      });
  return found;
}

std::size_t Document::prev_char(std::size_t byte) const {
  const std::size_t length = rope_.byte_length();
  if (byte == 0 || length == 0)
    return 0;
  std::size_t pos = std::min(byte, length) - 1;
  while (pos > 0 &&
         is_continuation(static_cast<unsigned char>(rope_.byte_at(pos))))
    --pos;
  return pos;
}

std::size_t Document::next_char(std::size_t byte) const {
  const std::size_t length = rope_.byte_length();
  if (byte >= length)
    return length;
  std::size_t pos = byte + 1;
  while (pos < length &&
         is_continuation(static_cast<unsigned char>(rope_.byte_at(pos))))
    ++pos;
  return pos;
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

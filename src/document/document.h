// Document core: a rope-backed text buffer with byte/char/line accounting.
// All public positions are byte offsets; columns are character counts.

#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace otter::document {

// A single completed edit, delivered to the change listener AFTER the rope
// has been updated. first_line/line_delta let caches invalidate without
// re-scanning (first_line is in post-edit coordinates; line_delta is
// line_count(after) - line_count(before)). Listeners must not edit the
// document — re-entrant edits throw.
struct Change {
  enum class Kind { insert, erase } kind;
  std::size_t byte_offset;
  std::size_t old_len = 0; // bytes removed (erase only)
  std::size_t new_len = 0; // bytes inserted (insert only)
  std::size_t first_line = 0;
  std::ptrdiff_t line_delta = 0;
  // Pre-edit position of the replaced range's end (== the start for an
  // insert; row + BYTE column). Consumers needing pre-edit geometry —
  // tree-sitter's TSInputEdit — cannot reconstruct it after the fact.
  std::size_t old_end_line = 0;
  std::size_t old_end_col = 0;
};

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

  // Single byte ('\0' past the end) via one weighted descent — the
  // per-byte path for word-motion scans.
  char byte_at(std::size_t byte_offset) const;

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
  // Replace the whole content. Fires the same change events as an
  // erase-all plus insert-all, so caches and the syntax engine follow;
  // the caller resets cursor and viewport around it.
  void set_text(std::string_view text);

  // Dirty-vs-disk flag: every edit sets it; set_text (freshly loaded
  // content) and mark_clean after a successful save clear it.
  bool modified() const { return modified_; }
  void mark_clean() { modified_ = false; }

  // search
  std::size_t byte_length() const;
  std::size_t char_length() const;
  std::size_t line_count() const;
  std::string line_at(std::size_t line) const;             // exclude '\n'
  std::size_t byte_offset_of_line(std::size_t line) const; // line start
  std::string text_in_range(std::size_t byte_start, std::size_t byte_end) const;
  // Single byte ('\0' past the end) via one weighted descent.
  char byte_at(std::size_t byte_offset) const {
    return rope_.byte_at(byte_offset);
  }

  // position translate
  std::pair<std::size_t, std::size_t>
  offset_to_line_col(std::size_t byte_offset) const;
  std::size_t line_col_to_offset(std::size_t line, std::size_t byte_col) const;

  // byte <-> char
  std::size_t byte_to_char(std::size_t byte_offset) const;
  std::size_t char_to_byte(std::size_t char_offset) const;

  // Edit notifications: one Change per insert/erase, after the rope is
  // updated. One listener slot (the app fans out internally).
  using Change_listener = std::function<void(const Change &)>;
  void set_change_listener(Change_listener listener);

private:
  void on_insert(std::size_t byte_offset, std::size_t byte_len,
                 std::size_t newlines);
  void on_erase(std::size_t byte_offset, std::size_t byte_len,
                std::size_t newlines,
                std::pair<std::size_t, std::size_t> old_end);
  // Shared listener path: null check, re-entrancy guard, delivery.
  void notify(const Change &change);

  Rope rope_;
  Change_listener listener_;
  bool in_listener_ = false;
  bool modified_ = false;

  struct Marker {
    std::size_t byte_offset;
  };
  std::vector<Marker> markers_;
};

} // namespace otter::document

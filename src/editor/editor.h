// Cursor/editing layer on top of otter::document.

#pragma once

#include <cstddef>
#include <string_view>

#include "document/document.h"

namespace otter::editor {

class Cursor {
public:
  Cursor() = default;

  std::size_t line() const { return line_; }
  std::size_t char_col() const { return char_col_; }

  void set(std::size_t line, std::size_t char_col) {
    line_ = line;
    char_col_ = char_col;
  }

  void clamp(const document::Document &doc);
  void move_left(const document::Document &doc);
  void move_right(const document::Document &doc);
  void move_up(const document::Document &doc);
  void move_down(const document::Document &doc);
  void move_home();
  void move_end(const document::Document &doc);

  std::size_t byte_offset(const document::Document &doc) const;

private:
  std::size_t line_ = 0;
  std::size_t char_col_ = 0;
};

enum class Key_action {
  left,
  right,
  up,
  down,
  home,
  end,
  backspace,
  del,
  enter,
  tab,
};

class Editor {
public:
  explicit Editor(document::Document &doc);

  bool on_text_input(std::string_view text);
  bool on_key_action(Key_action key);

  // Place the caret at a byte offset (mouse click). The offset derives
  // from pixel geometry the app computed; the caller guarantees it is a
  // valid position (<= byte_length()).
  bool on_click(std::size_t byte_offset);

  // Drop all cursor state (document replaced wholesale).
  void reset();

  document::Document &document() { return doc_; }
  const document::Document &document() const { return doc_; }
  const Cursor &cursor() const { return cursor_; }

private:
  document::Document &doc_;
  Cursor cursor_;
};

} // namespace otter::editor

// Cursor/editing layer on top of otter::document.

#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>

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
  // extend = shift held: the caret moves but the anchor stays (or becomes
  // the old caret when nothing was selected); plain moves collapse the
  // selection.
  bool on_key_action(Key_action key, bool extend = false);

  // Place the caret at a byte offset (mouse click). extend = shift+click:
  // the caret moves, the anchor stays. The offset derives from pixel
  // geometry the app computed; the caller guarantees it is a valid
  // position (<= byte_length()).
  bool on_click(std::size_t byte_offset, bool extend = false);
  // Select the word run around the byte (double click).
  bool on_double_click(std::size_t byte_offset);
  // Select the whole line including its trailing newline (triple click).
  bool on_triple_click(std::size_t byte_offset);

  // Drop all cursor state (document replaced wholesale).
  void reset();

  // -- selection ------------------------------------------------------------

  bool has_selection() const;

  // Byte range [first, second) of the selection, ordered; the caret
  // position twice when nothing is selected.
  std::pair<std::size_t, std::size_t> selection_range() const;

  // Copy the selected text into out; false when nothing is selected.
  bool copy_selection(std::string &out) const;
  // Copy, then remove the selection (the caret lands at its start).
  bool cut_selection(std::string &out);

  document::Document &document() { return doc_; }
  const document::Document &document() const { return doc_; }
  const Cursor &cursor() const { return cursor_; }

private:
  // Remove the selection and place the caret at its start; false when
  // nothing is selected. Every mutating action funnels through here.
  bool erase_selection();
  // Selection off, anchor back at the caret. Called after EVERY edit: an
  // anchor must never survive the edit that shifted the text under it
  // (line/col coordinates go stale, and an empty-but-active selection
  // counts too).
  void collapse();

  document::Document &doc_;
  Cursor cursor_;
  Cursor anchor_ = cursor_; // selection start; mirrors the caret when idle
  bool selecting_ = false;
};

} // namespace otter::editor

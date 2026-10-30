#include "editor/editor.h"

#include <cctype>
#include <cstddef>
#include <string_view>
#include <utility>

namespace otter::editor {

namespace {

std::size_t count_chars(std::string_view s) {
  std::size_t n = 0;
  for (unsigned char c : s) {
    if ((c & 0xC0) != 0x80)
      ++n;
  }
  return n;
}

// Word classes for double-click selection: ASCII word characters run
// together; UTF-8 lead AND continuation bytes form one "wide" run (CJK-ish
// — true script segmentation can refine this later); spaces and symbols
// each run with their own kind.
enum class Char_class { word, wide, space, symbol };

Char_class classify(unsigned char c) {
  if ((c & 0x80) != 0)
    return Char_class::wide;
  if (c == '_' || std::isalnum(c) != 0)
    return Char_class::word;
  if (c == ' ' || c == '\t')
    return Char_class::space;
  return Char_class::symbol;
}

// Character length of a line. The cursor's column unit is characters while
// the Document API speaks bytes; every hop between the two goes through
// byte_to_char/char_to_byte.
std::size_t line_chars(const document::Document &doc, std::size_t line) {
  return count_chars(doc.line_at(line));
}

// Place the cursor on the character at a global byte offset. Used after an
// edit so the position derives from the document itself instead of local
// bookkeeping (this also stays correct when inserted text contains '\n').
void place_cursor(Cursor &cursor, const document::Document &doc,
                  std::size_t byte) {
  const std::size_t line = doc.offset_to_line_col(byte).first;
  const std::size_t line_start_char =
      doc.byte_to_char(doc.line_col_to_offset(line, 0));
  cursor.set(line, doc.byte_to_char(byte) - line_start_char);
}

} // namespace

// -- Cursor -----------------------------------------------------------------

void Cursor::clamp(const document::Document &doc) {
  if (line_ >= doc.line_count())
    line_ = doc.line_count() - 1;
  const std::size_t len = line_chars(doc, line_);
  if (char_col_ > len)
    char_col_ = len;
}

void Cursor::move_left(const document::Document &doc) {
  if (char_col_ > 0) {
    --char_col_;
    return;
  }
  if (line_ > 0) {
    // wrap to the end of the previous line
    --line_;
    char_col_ = line_chars(doc, line_);
  }
}

void Cursor::move_right(const document::Document &doc) {
  if (char_col_ < line_chars(doc, line_)) {
    ++char_col_;
    return;
  }
  if (line_ + 1 < doc.line_count()) {
    // wrap to the start of the next line
    ++line_;
    char_col_ = 0;
  }
}

void Cursor::move_up(const document::Document &doc) {
  if (line_ == 0)
    return;
  --line_;
  clamp(doc); // keep the column if it fits, else stop at end of line
}

void Cursor::move_down(const document::Document &doc) {
  if (line_ + 1 >= doc.line_count())
    return;
  ++line_;
  clamp(doc);
}

void Cursor::move_home() { char_col_ = 0; }

void Cursor::move_end(const document::Document &doc) {
  char_col_ = line_chars(doc, line_);
}

std::size_t Cursor::byte_offset(const document::Document &doc) const {
  const std::size_t line_start = doc.line_col_to_offset(line_, 0);
  return doc.char_to_byte(doc.byte_to_char(line_start) + char_col_);
}

// -- Editor -----------------------------------------------------------------

Editor::Editor(document::Document &doc) : doc_(doc) {}

bool Editor::on_text_input(std::string_view text) {
  if (text.empty())
    return false;
  erase_selection(); // no-op without a selection
  const std::size_t byte = cursor_.byte_offset(doc_);
  doc_.insert(byte, text);
  place_cursor(cursor_, doc_, byte + text.size());
  collapse(); // the anchor must never outlive an edit
  return true;
}

bool Editor::on_click(std::size_t byte_offset, bool extend) {
  const auto before = selection_range();
  const std::size_t before_caret = cursor_.byte_offset(doc_);
  if (extend) {
    if (!selecting_) {
      selecting_ = true;
      anchor_ = cursor_; // start extending from where the caret is
    }
  } else {
    selecting_ = false;
  }
  place_cursor(cursor_, doc_, byte_offset);
  if (!selecting_)
    anchor_ = cursor_; // idle invariant: the anchor mirrors the caret
  // dedupe: same byte and same selection state = nothing observable
  return cursor_.byte_offset(doc_) != before_caret ||
         selection_range() != before;
}

bool Editor::on_double_click(std::size_t byte_offset) {
  const auto [line, col] = doc_.offset_to_line_col(byte_offset);
  const std::string text = doc_.line_at(line);
  if (text.empty())
    return on_click(byte_offset, false); // nothing to form a run from
  const std::size_t ls = doc_.byte_offset_of_line(line);
  std::size_t i = std::min(col, text.size() - 1);
  // start on a lead byte even if the offset fell mid-character
  while (i > 0 && (static_cast<unsigned char>(text[i]) & 0xC0) == 0x80)
    --i;
  const Char_class cls = classify(static_cast<unsigned char>(text[i]));
  std::size_t b = i;
  std::size_t e = i + 1;
  while (e < text.size() &&
         classify(static_cast<unsigned char>(text[e])) == cls)
    ++e;
  while (b > 0 && classify(static_cast<unsigned char>(text[b - 1])) == cls)
    --b;
  const std::size_t line_char0 = doc_.byte_to_char(ls);
  anchor_.set(line, doc_.byte_to_char(ls + b) - line_char0);
  place_cursor(cursor_, doc_, ls + e);
  selecting_ = true;
  return true;
}

bool Editor::on_triple_click(std::size_t byte_offset) {
  const auto [line, col] = doc_.offset_to_line_col(byte_offset);
  const std::size_t start = doc_.byte_offset_of_line(line);
  // include the trailing '\n' so deleting the selection removes the line
  const std::size_t next = line + 1 < doc_.line_count()
                               ? doc_.byte_offset_of_line(line + 1)
                               : doc_.byte_length();
  anchor_.set(line, 0);
  place_cursor(cursor_, doc_, next);
  selecting_ = true;
  return true;
}

bool Editor::on_key_action(Key_action key, bool extend) {
  // movements: shift extends (anchor fixed at the selection start), plain
  // moves collapse; mutations route through erase_selection
  const auto prepare_move = [&] {
    if (extend) {
      if (!selecting_) {
        selecting_ = true;
        anchor_ = cursor_;
      }
    } else {
      selecting_ = false;
    }
  };

  switch (key) {
  case Key_action::left:
    prepare_move();
    cursor_.move_left(doc_);
    return true;
  case Key_action::right:
    prepare_move();
    cursor_.move_right(doc_);
    return true;
  case Key_action::up:
    prepare_move();
    cursor_.move_up(doc_);
    return true;
  case Key_action::down:
    prepare_move();
    cursor_.move_down(doc_);
    return true;
  case Key_action::home:
    prepare_move();
    cursor_.move_home();
    return true;
  case Key_action::end:
    prepare_move();
    cursor_.move_end(doc_);
    return true;

  case Key_action::backspace: {
    if (erase_selection())
      return true;
    if (cursor_.char_col() > 0) {
      // erase the character before the cursor
      const std::size_t byte_end = cursor_.byte_offset(doc_);
      const std::size_t byte_start =
          doc_.char_to_byte(doc_.byte_to_char(byte_end) - 1);
      doc_.erase(byte_start, byte_end - byte_start);
      cursor_.move_left(doc_);
    } else if (cursor_.line() > 0) {
      // at line start: join with the previous line by erasing the '\n'
      const std::size_t line_start = doc_.line_col_to_offset(cursor_.line(), 0);
      const std::size_t prev_len = line_chars(doc_, cursor_.line() - 1);
      doc_.erase(line_start - 1, 1);
      cursor_.set(cursor_.line() - 1, prev_len); // rest at the junction
    }
    collapse();
    return true;
  }

  case Key_action::del: {
    if (erase_selection())
      return true;
    const std::size_t len = line_chars(doc_, cursor_.line());
    if (cursor_.char_col() < len) {
      // erase the character under the cursor
      const std::size_t byte_start = cursor_.byte_offset(doc_);
      const std::size_t byte_end =
          doc_.char_to_byte(doc_.byte_to_char(byte_start) + 1);
      doc_.erase(byte_start, byte_end - byte_start);
    } else if (cursor_.line() + 1 < doc_.line_count()) {
      // at end of line: join with the next line by erasing the '\n'
      doc_.erase(cursor_.byte_offset(doc_), 1);
    }
    collapse();
    return true;
  }

  case Key_action::enter:
    // a selection (if any) is replaced by the newline via the text path
    return on_text_input("\n");
  case Key_action::tab:
    // spaces for now; configurable tab stops arrive with the settings layer
    return on_text_input("    ");
  }
  return false;
}

void Editor::reset() {
  cursor_.set(0, 0);
  collapse();
}

// -- selection ---------------------------------------------------------------

bool Editor::has_selection() const {
  return selecting_ && anchor_.byte_offset(doc_) != cursor_.byte_offset(doc_);
}

std::pair<std::size_t, std::size_t> Editor::selection_range() const {
  const std::size_t a = anchor_.byte_offset(doc_);
  const std::size_t c = cursor_.byte_offset(doc_);
  if (!selecting_ || a == c)
    return {c, c};
  return a < c ? std::pair<std::size_t, std::size_t>{a, c}
               : std::pair<std::size_t, std::size_t>{c, a};
}

bool Editor::erase_selection() {
  if (!has_selection())
    return false;
  const auto [first, second] = selection_range();
  doc_.erase(first, second - first);
  place_cursor(cursor_, doc_, first);
  collapse();
  return true;
}

void Editor::collapse() {
  selecting_ = false;
  anchor_ = cursor_;
}

bool Editor::copy_selection(std::string &out) const {
  if (!has_selection())
    return false;
  const auto [first, second] = selection_range();
  out = doc_.text_in_range(first, second);
  return true;
}

bool Editor::cut_selection(std::string &out) {
  if (!copy_selection(out))
    return false;
  erase_selection();
  return true;
}

} // namespace otter::editor

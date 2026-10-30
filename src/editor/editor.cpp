#include "editor/editor.h"

#include <cstddef>
#include <string_view>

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

void Editor::reset() { cursor_.set(0, 0); }

bool Editor::on_text_input(std::string_view text) {
  if (text.empty())
    return false;
  const std::size_t byte = cursor_.byte_offset(doc_);
  doc_.insert(byte, text);
  place_cursor(cursor_, doc_, byte + text.size());
  return true;
}

bool Editor::on_click(std::size_t byte_offset) {
  place_cursor(cursor_, doc_, byte_offset);
  return true;
}

bool Editor::on_key_action(Key_action key) {
  switch (key) {
  case Key_action::left:
    cursor_.move_left(doc_);
    return true;
  case Key_action::right:
    cursor_.move_right(doc_);
    return true;
  case Key_action::up:
    cursor_.move_up(doc_);
    return true;
  case Key_action::down:
    cursor_.move_down(doc_);
    return true;
  case Key_action::home:
    cursor_.move_home();
    return true;
  case Key_action::end:
    cursor_.move_end(doc_);
    return true;

  case Key_action::backspace: {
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
    return true;
  }

  case Key_action::del: {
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
    return true;
  }

  case Key_action::enter: {
    const std::size_t byte = cursor_.byte_offset(doc_);
    doc_.insert(byte, "\n");
    place_cursor(cursor_, doc_, byte + 1); // start of the new line
    return true;
  }

  case Key_action::tab:
    // spaces for now; configurable tab stops arrive with the settings layer
    return on_text_input("    ");
  }
  return false;
}

} // namespace otter::editor

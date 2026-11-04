#include "editor/editor.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <string_view>
#include <utility>

#include "history/sha256.h"
#include "history/undo_journal.h"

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

// Byte span of a whole line [start, next line's start or doc end) — the
// shared geometry behind triple-click selection, dd and yy.
std::pair<std::size_t, std::size_t> line_span(const document::Document &doc,
                                              std::size_t line) {
  const std::size_t first = doc.byte_offset_of_line(line);
  const std::size_t last = line + 1 < doc.line_count()
                               ? doc.byte_offset_of_line(line + 1)
                               : doc.byte_length();
  return {first, last};
}

// The line's last CONTENT byte (its '\n' excluded) as a byte offset.
std::size_t line_end_of(const document::Document &doc, std::size_t line) {
  const auto [first, last] = line_span(doc, line);
  return line + 1 < doc.line_count() ? last - 1 : last;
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

// Word-motion variant of the classifier: a newline separates words rather
// than forming a symbol run with its neighbors.
Char_class motion_class(unsigned char c) {
  return c == '\n' ? Char_class::space : classify(c);
}

// Byte of the last char of the word run ending at or before `from`
// (vim e). Bytes past the doc end clamp to the last char.
std::size_t word_end_target(const document::Document &doc, std::size_t from) {
  const std::size_t len = doc.byte_length();
  if (len == 0)
    return 0;
  std::size_t b = std::min(from + 1, len); // e moves off the current char
  b = std::min(b, len);
  // skip separators ahead, then ride the word run to its last byte
  while (b < len && motion_class(static_cast<unsigned char>(doc.byte_at(b))) ==
                        Char_class::space)
    ++b;
  while (b + 1 < len &&
         motion_class(static_cast<unsigned char>(doc.byte_at(b + 1))) ==
             motion_class(static_cast<unsigned char>(doc.byte_at(b))))
    ++b;
  return std::min(b, len - 1);
}

// Byte of the line's first non-blank char (vim ^); col 0 when the line
// is all blank.
std::size_t line_smart_start_of(const document::Document &doc,
                                std::size_t line) {
  const std::size_t first = doc.byte_offset_of_line(line);
  const std::string text = doc.line_at(line);
  std::size_t col = 0;
  while (col < text.size() && (text[col] == ' ' || text[col] == '\t'))
    ++col;
  return first + col;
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

Editor::Editor(document::Document &doc) : doc_(doc) {
  // the memory journal cannot fail (no directory, no I/O)
  journal_ = std::move(*history::UndoJournal::open("", ""));
}

Editor::~Editor() = default;

Editor_state Editor::state() const {
  return {cursor_.line(), cursor_.char_col(), doc_.line_count()};
}

bool Editor::on_text_input(std::string_view text) {
  if (text.empty())
    return false;
  // a newline-carrying input (enter, multi-line paste) is its own undo
  // step; plain typing merges into the open group
  const bool breaks = text.find('\n') != std::string_view::npos;
  if (breaks)
    close_group();
  erase_selection(); // no-op without a selection
  const std::size_t byte = cursor_.byte_offset(doc_);
  record(true, byte, std::string(text));
  doc_.insert(byte, text);
  place_cursor(cursor_, doc_, byte + text.size());
  collapse(); // the anchor must never outlive an edit
  if (breaks)
    close_group();
  return true;
}

bool Editor::on_click(std::size_t byte_offset, bool extend) {
  close_group(); // pointer placements end the typing burst
  const auto before = selection_range();
  const std::size_t before_caret = cursor_.byte_offset(doc_);
  if (extend) {
    if (!selecting_) {
      selecting_ = true;
      anchor_ = cursor_; // start extending from where the caret is
    }
  } else {
    selecting_ = false;
    linewise_ = false; // a plain click starts a charwise (empty) mark
  }
  place_cursor(cursor_, doc_, byte_offset);
  if (!selecting_)
    anchor_ = cursor_; // idle invariant: the anchor mirrors the caret
  // dedupe: same byte and same selection state = nothing observable
  return cursor_.byte_offset(doc_) != before_caret ||
         selection_range() != before;
}

bool Editor::on_double_click(std::size_t byte_offset) {
  close_group(); // pointer placements end the typing burst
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
  linewise_ = false; // a word run is charwise, even after a line mark
  return true;
}

bool Editor::on_triple_click(std::size_t byte_offset) {
  close_group();
  const std::size_t line = doc_.offset_to_line_col(byte_offset).first;
  anchor_.set(line, 0); // the current line is marked whole
  // linewise rounding spans the anchor/caret LINES, so the caret parks on
  // this line's own end — placing it on the next line would double the
  // selection. The '\n' joins the range inside selection_range.
  place_cursor(cursor_, doc_, line_end_of(doc_, line));
  selecting_ = true;
  linewise_ = true; // triple = whole lines
  return true;
}

bool Editor::on_key_action(Key_action key, bool extend) {
  // movements: shift extends (anchor fixed at the selection start), plain
  // moves collapse; mutations route through erase_selection
  switch (key) {
  case Key_action::left:
    begin_move(extend);
    cursor_.move_left(doc_);
    return true;
  case Key_action::right:
    begin_move(extend);
    cursor_.move_right(doc_);
    return true;
  case Key_action::up:
    begin_move(extend);
    cursor_.move_up(doc_);
    return true;
  case Key_action::down:
    begin_move(extend);
    cursor_.move_down(doc_);
    return true;
  case Key_action::home:
    begin_move(extend);
    cursor_.move_home();
    return true;
  case Key_action::end:
    begin_move(extend);
    cursor_.move_end(doc_);
    return true;

  case Key_action::backspace: {
    close_group(); // deletions never merge with the typing burst
    if (erase_selection()) {
      close_group();
      return true;
    }
    if (cursor_.char_col() > 0) {
      // erase the character before the cursor
      const std::size_t byte_end = cursor_.byte_offset(doc_);
      const std::size_t byte_start =
          doc_.char_to_byte(doc_.byte_to_char(byte_end) - 1);
      record(false, byte_start, doc_.text_in_range(byte_start, byte_end));
      doc_.erase(byte_start, byte_end - byte_start);
      cursor_.move_left(doc_);
    } else if (cursor_.line() > 0) {
      // at line start: join with the previous line by erasing the '\n'
      const std::size_t line_start = doc_.line_col_to_offset(cursor_.line(), 0);
      const std::size_t prev_len = line_chars(doc_, cursor_.line() - 1);
      record(false, line_start - 1, "\n");
      doc_.erase(line_start - 1, 1);
      cursor_.set(cursor_.line() - 1, prev_len); // rest at the junction
    }
    collapse();
    close_group();
    return true;
  }

  case Key_action::del: {
    close_group();
    if (erase_selection()) {
      close_group();
      return true;
    }
    const std::size_t len = line_chars(doc_, cursor_.line());
    if (cursor_.char_col() < len) {
      // erase the character under the cursor
      const std::size_t byte_start = cursor_.byte_offset(doc_);
      const std::size_t byte_end =
          doc_.char_to_byte(doc_.byte_to_char(byte_start) + 1);
      record(false, byte_start, doc_.text_in_range(byte_start, byte_end));
      doc_.erase(byte_start, byte_end - byte_start);
    } else if (cursor_.line() + 1 < doc_.line_count()) {
      // at end of line: join with the next line by erasing the '\n'
      const std::size_t byte = cursor_.byte_offset(doc_);
      record(false, byte, "\n");
      doc_.erase(byte, 1);
    }
    collapse();
    close_group();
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
  // the old document's history must never apply to the new content; a
  // caller attaching a file journal does so after the load
  journal_ = std::move(*history::UndoJournal::open("", ""));
  group_ = Group{};
  pending_tag_.clear();
}

void Editor::mark_saved(std::string_view content_hash) {
  close_group(); // a half-typed burst must not straddle the mark
  if (!journal_)
    return;
  std::string computed;
  if (content_hash.empty()) {
    computed = history::sha256_hex(doc_.text_in_range(0, doc_.byte_length()));
    content_hash = computed;
  }
  (void)journal_->mark_saved(content_hash); // failures latch write_failed
}

bool Editor::at_saved_position() const {
  return journal_ && !group_.open &&
         journal_->head_seq() == journal_->base_seq();
}

bool Editor::history_write_failed() const {
  return journal_ && journal_->write_failed();
}

history::Result<void> Editor::discard_unsaved_history() {
  group_ = Group{}; // an uncommitted burst was never in the journal
  pending_tag_.clear();
  if (!journal_)
    return std::unexpected(
        history::Error{history::Error_code::no_path, {}, "no journal"});
  auto discarded = journal_->discard_unsaved();
  journal_->flush_buffers(); // the discard must survive an immediate crash
  return discarded;
}

history::Result<void> Editor::open_history(const std::string &dir,
                                           std::string_view content_hash) {
  if (dir.empty())
    return std::unexpected(
        history::Error{history::Error_code::directory, dir, "empty path"});
  auto journal = history::UndoJournal::open(dir, content_hash);
  if (!journal)
    return std::unexpected(journal.error());
  journal_ = std::move(*journal);
  group_ = Group{};
  // the file content is the base state; replay the tree forward to the
  // session head (unsaved edits and the undo position survive a crash).
  // A clean head (== base) leaves the caret at the load position.
  const bool moved = journal_->head_seq() != journal_->base_seq();
  if (auto restored = journal_->restore_to_head(doc_); !restored)
    return restored;
  if (moved) {
    const auto info = journal_->entry(journal_->head_seq());
    if (info) {
      place_cursor(cursor_, doc_, info->cursor_after);
      collapse();
    }
  }
  return {};
}

history::Result<void> Editor::relocate_history(const std::string &new_dir,
                                               std::string_view content_hash) {
  close_group(); // a save boundary ends the typing burst
  if (!journal_)
    return std::unexpected(
        history::Error{history::Error_code::no_path, new_dir, "no journal"});
  return journal_->move_to(new_dir, content_hash);
}

// -- modal command surface
// -----------------------------------------------------

void Editor::begin_move(bool extend) {
  close_group(); // moving ends the typing burst
  if (extend) {
    if (!selecting_) {
      selecting_ = true;
      anchor_ = cursor_;
    }
  } else {
    selecting_ = false;
    linewise_ = false; // a plain move drops the line mark's rounding
  }
}

// Motion epilogue shared by every byte-targeted move: selection prep,
// caret placement, and the idle anchor invariant in one place.
void Editor::move_to(std::size_t byte, bool extend) {
  begin_move(extend);
  place_cursor(cursor_, doc_, byte);
  if (!selecting_)
    anchor_ = cursor_;
}

std::size_t Editor::word_forward_target(std::size_t from) const {
  const std::size_t len = doc_.byte_length();
  std::size_t b = from;
  if (b >= len)
    return len;
  // skip the run we are inside (or on), then the separators behind it
  const Char_class start =
      motion_class(static_cast<unsigned char>(doc_.byte_at(b)));
  if (start != Char_class::space) {
    while (b < len &&
           motion_class(static_cast<unsigned char>(doc_.byte_at(b))) == start)
      ++b;
  }
  while (b < len && motion_class(static_cast<unsigned char>(doc_.byte_at(b))) ==
                        Char_class::space)
    ++b;
  return b;
}

bool Editor::move_word_forward(bool extend) {
  move_to(word_forward_target(cursor_.byte_offset(doc_)), extend);
  return true;
}

bool Editor::move_word_backward(bool extend) {
  begin_move(extend);
  std::size_t b = cursor_.byte_offset(doc_);
  if (b == 0)
    return true;
  --b;
  // standing after separators: skip back over them, then over the run
  if (motion_class(static_cast<unsigned char>(doc_.byte_at(b))) ==
      Char_class::space) {
    while (b > 0 && motion_class(static_cast<unsigned char>(doc_.byte_at(b))) ==
                        Char_class::space)
      --b;
  }
  const Char_class cls =
      motion_class(static_cast<unsigned char>(doc_.byte_at(b)));
  while (b > 0 &&
         motion_class(static_cast<unsigned char>(doc_.byte_at(b - 1))) == cls)
    --b;
  move_to(b, extend);
  return true;
}

bool Editor::move_word_end(bool extend) {
  move_to(word_end_target(doc_, cursor_.byte_offset(doc_)), extend);
  return true;
}

bool Editor::move_line_smart_start(bool extend) {
  move_to(line_smart_start_of(doc_, cursor_.line()), extend);
  return true;
}

bool Editor::paste_before(std::string_view text) {
  if (text.empty())
    return false;
  close_group();
  if (text.back() != '\n')
    return on_text_input(text); // char-wise: at the caret (before it)
  // line-wise: open a line ABOVE and paste; the caret rides its start
  const std::size_t at = doc_.byte_offset_of_line(cursor_.line());
  record(true, at, std::string(text));
  doc_.insert(at, text);
  place_cursor(cursor_, doc_, at);
  collapse();
  close_group();
  return true;
}

bool Editor::join_lines() {
  close_group();
  const std::size_t line = cursor_.line();
  if (line + 1 >= doc_.line_count())
    return false; // nothing below to join
  const std::size_t this_end = line_end_of(doc_, line);
  const std::size_t next_start = doc_.byte_offset_of_line(line + 1);
  const std::string next = doc_.line_at(line + 1);
  std::size_t blanks = 0;
  while (blanks < next.size() && (next[blanks] == ' ' || next[blanks] == '\t'))
    ++blanks;
  // one separating space unless this side already ends in blank or the
  // next line is blank (its indentation dies with the newline either way)
  std::string seam;
  const std::string this_line = doc_.line_at(line);
  const std::string next_body = next.substr(blanks);
  if (!next_body.empty() && !this_line.empty() && this_line.back() != ' ' &&
      this_line.back() != '\t')
    seam = " ";
  const std::size_t erase_from = this_end;
  const std::size_t erase_to = next_start + blanks;
  record(false, erase_from, doc_.text_in_range(erase_from, erase_to));
  doc_.erase(erase_from, erase_to - erase_from);
  if (!seam.empty()) {
    record(true, erase_from, seam);
    doc_.insert(erase_from, seam);
  }
  place_cursor(cursor_, doc_, erase_from + seam.size());
  collapse();
  close_group();
  return true;
}

bool Editor::select_char_backward() {
  close_group();
  linewise_ = false;
  const std::size_t byte = cursor_.byte_offset(doc_);
  const auto [line, col] = doc_.offset_to_line_col(byte);
  if (byte <= doc_.byte_offset_of_line(line))
    return false; // nothing behind on this line (Vim X at BOL)
  const std::size_t prev = doc_.char_to_byte(doc_.byte_to_char(byte) - 1);
  anchor_.set(line, doc_.byte_to_char(prev) -
                        doc_.byte_to_char(doc_.line_col_to_offset(line, 0)));
  place_cursor(cursor_, doc_, byte); // caret stays; anchor moves back
  selecting_ = true;
  return true;
}

bool Editor::move_doc_start(bool extend) {
  move_to(0, extend);
  return true;
}

bool Editor::move_doc_end(bool extend) {
  move_to(doc_.byte_length(), extend);
  return true;
}

bool Editor::delete_to_line_end() {
  close_group();
  if (erase_selection()) {
    close_group();
    return true;
  }
  const std::size_t byte = cursor_.byte_offset(doc_);
  const std::size_t line = doc_.offset_to_line_col(byte).first;
  const std::size_t line_end = line_end_of(doc_, line);
  if (byte < line_end) {
    record(false, byte, doc_.text_in_range(byte, line_end));
    doc_.erase(byte, line_end - byte);
  } else if (line + 1 < doc_.line_count()) {
    // at end of line: kill the newline, joining the next line
    record(false, byte, "\n");
    doc_.erase(byte, 1);
  }
  collapse();
  close_group();
  return true;
}

bool Editor::delete_line() {
  close_group();
  const std::size_t line = cursor_.line();
  const bool has_next = line + 1 < doc_.line_count();
  auto [first, last] = line_span(doc_, line);
  if (!has_next && line > 0)
    --first; // removing the final line also eats the preceding newline
  record(false, first, doc_.text_in_range(first, last));
  doc_.erase(first, last - first);
  if (has_next)
    place_cursor(cursor_, doc_, first); // the line below took its place
  else
    cursor_.clamp(doc_); // keep the column on the new last line
  collapse();
  close_group();
  return true;
}

bool Editor::delete_word_forward() {
  close_group();
  if (erase_selection()) {
    close_group();
    return true;
  }
  const std::size_t from = cursor_.byte_offset(doc_);
  const auto [line, col] = doc_.offset_to_line_col(from);
  const std::size_t line_end =
      doc_.byte_offset_of_line(line) + doc_.line_at(line).size();
  // dw stays on the line (Vim): clamp the word target to end-of-line
  const std::size_t to = std::min(word_forward_target(from), line_end);
  if (to > from) {
    record(false, from, doc_.text_in_range(from, to));
    doc_.erase(from, to - from);
  } else if (from == line_end && line + 1 < doc_.line_count()) {
    // nothing left on the line: join the next one
    record(false, from, "\n");
    doc_.erase(from, 1);
  }
  place_cursor(cursor_, doc_, from); // a join may have shifted the column
  collapse();
  close_group();
  return true;
}

std::string Editor::yank_line() {
  close_group(); // a copy is a cursor-adjacent action, not a typing burst
  const auto [first, last] = line_span(doc_, cursor_.line());
  return doc_.text_in_range(first, last);
}

bool Editor::paste(std::string_view text) {
  if (text.empty())
    return false; // nothing pasted: the typing burst keeps running
  close_group();  // the paste is its own undo step, never a typing merge
  pending_tag_ = "paste";
  const bool ok = on_text_input(text);
  pending_tag_.clear();
  close_group(); // ...and typing after it starts a fresh group
  return ok;
}

bool Editor::paste_after(std::string_view text) {
  if (text.empty())
    return false;
  close_group();
  if (text.back() != '\n')
    return on_text_input(text); // char-wise: replace selection at the caret
  // line-wise: open a line below and paste; the caret rides its start
  const std::size_t line = cursor_.line();
  const bool last_line = line + 1 >= doc_.line_count();
  const std::size_t at =
      last_line ? doc_.byte_length() : doc_.byte_offset_of_line(line + 1);
  // a final line without its '\n' would glue the paste onto it: open the
  // line first, then the text, in one recorded insert
  std::string payload(text);
  const bool needs_break =
      last_line && doc_.byte_offset_of_line(line) < doc_.byte_length();
  if (needs_break)
    payload.insert(0, "\n");
  record(true, at, payload);
  doc_.insert(at, payload);
  place_cursor(cursor_, doc_, at + (needs_break ? 1 : 0));
  collapse();
  close_group();
  return true;
}

bool Editor::delete_selection() {
  close_group();
  if (!erase_selection())
    return false;
  close_group();
  return true;
}

bool Editor::select_line() {
  close_group(); // marking ends the typing burst
  selecting_ = true;
  linewise_ = true;
  anchor_.set(cursor_.line(), 0); // the current line is marked whole
  return true;
}

bool Editor::select_char_forward() {
  close_group(); // marking ends the typing burst
  linewise_ = false;
  // mark [caret, next char) without crossing the newline
  const std::size_t byte = cursor_.byte_offset(doc_);
  const auto [line, col] = doc_.offset_to_line_col(byte);
  const std::size_t line_end = line_end_of(doc_, line);
  if (byte >= line_end)
    return false; // nothing ahead on this line (Vim x at EOL)
  const std::size_t next = doc_.char_to_byte(doc_.byte_to_char(byte) + 1);
  anchor_.set(line, doc_.byte_to_char(byte) -
                        doc_.byte_to_char(doc_.line_col_to_offset(line, 0)));
  place_cursor(cursor_, doc_, std::min(next, line_end));
  selecting_ = true;
  return true;
}

bool Editor::select_charwise() {
  linewise_ = false; // endpoints stay where they are
  return selecting_;
}

// -- selection ---------------------------------------------------------------

bool Editor::has_selection() const {
  if (!selecting_)
    return false;
  // a line mark always spans its line, even before the caret moves
  return linewise_ || anchor_.byte_offset(doc_) != cursor_.byte_offset(doc_);
}

std::pair<std::size_t, std::size_t> Editor::selection_range() const {
  if (!selecting_)
    return {cursor_.byte_offset(doc_), cursor_.byte_offset(doc_)};
  if (linewise_) {
    // whole lines from the anchor's line through the caret's line,
    // trailing newline included (Vd deletes the lines, Vy copies them).
    // Braced: the initializer_list overload returns values, while the
    // two-iterator minmax would return references to the line()
    // temporaries.
    const auto [lo, hi] = std::minmax({anchor_.line(), cursor_.line()});
    return {line_span(doc_, lo).first, line_span(doc_, hi).second};
  }
  const std::size_t a = anchor_.byte_offset(doc_);
  const std::size_t c = cursor_.byte_offset(doc_);
  return a < c ? std::pair<std::size_t, std::size_t>{a, c}
               : std::pair<std::size_t, std::size_t>{c, a};
}

bool Editor::erase_selection() {
  if (!has_selection())
    return false;
  const auto [first, second] = selection_range();
  // keep the removed text so undo can put it back
  record(false, first, doc_.text_in_range(first, second));
  doc_.erase(first, second - first);
  place_cursor(cursor_, doc_, first);
  collapse();
  return true;
}

void Editor::collapse() {
  selecting_ = false;
  linewise_ = false;
  anchor_ = cursor_;
}

std::optional<std::string> Editor::copy_selection() const {
  if (!has_selection())
    return std::nullopt;
  const auto [first, second] = selection_range();
  return doc_.text_in_range(first, second);
}

std::optional<std::string> Editor::cut_selection() {
  auto text = copy_selection();
  if (!text)
    return std::nullopt;
  close_group(); // a cut is one standalone undo step
  erase_selection();
  close_group();
  return text;
}

bool Editor::clear_selection() {
  if (!has_selection())
    return false;
  close_group(); // a pointer-adjacent action, not part of a typing burst
  collapse();
  return true;
}

// -- undo/redo ----------------------------------------------------------------

void Editor::record(bool inserted, std::size_t byte, std::string text) {
  if (!journal_)
    return;
  const std::uint64_t now = history::now_ms();
  // a long pause inside a burst starts a new undo step (the configured
  // merge window; 0 keeps the whole burst together)
  if (group_expired(now))
    close_group();
  if (!group_.open) {
    group_ = Group{};
    group_.txn.cursor_before =
        cursor_.byte_offset(doc_); // pre-edit by contract
    group_.txn.timestamp = now;
    group_.txn.tag =
        pending_tag_.empty() ? (inserted ? "typing" : "delete") : pending_tag_;
    pending_tag_.clear();
    group_.open = true;
  }
  history::Change change;
  change.offset = byte;
  if (inserted)
    change.ins_text = std::move(text);
  else
    change.del_text = std::move(text);
  group_.txn.changes.push_back(std::move(change));
}

bool Editor::group_expired(std::uint64_t now) const {
  return group_.open && merge_window_ms_ != 0 &&
         now - group_.txn.timestamp > merge_window_ms_;
}

void Editor::flush_idle_history(std::uint64_t now) {
  if (group_expired(now))
    close_group();
}

void Editor::close_group() {
  if (!group_.open)
    return;
  group_.open = false; // an open burst counts as away from the save point
  if (!journal_ || group_.txn.changes.empty()) {
    group_ = Group{};
    return;
  }
  group_.txn.cursor_after = cursor_.byte_offset(doc_);
  journal_->record(std::move(group_.txn)); // one WAL record per user action
  // the journal batches appends; a closed user action must still reach
  // the OS now (process-crash durability), without the cost of an fsync
  journal_->flush_buffers();
  group_ = Group{};
}

bool Editor::undo() {
  close_group();
  if (!journal_ || !journal_->can_undo())
    return false;
  const auto info = journal_->entry(journal_->head_seq());
  if (!journal_->undo(doc_))
    return false;
  journal_->flush_buffers(); // the head move is a user-visible state
  place_cursor(cursor_, doc_, info ? info->cursor_before : 0);
  collapse();
  return true;
}

bool Editor::redo() {
  close_group();
  if (!journal_ || !journal_->can_redo())
    return false;
  if (!journal_->redo(doc_))
    return false;
  journal_->flush_buffers();
  const auto info = journal_->entry(journal_->head_seq());
  place_cursor(cursor_, doc_, info ? info->cursor_after : doc_.byte_length());
  collapse();
  return true;
}

} // namespace otter::editor

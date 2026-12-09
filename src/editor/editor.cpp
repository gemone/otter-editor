#include "editor/editor.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdio>
#include <limits>
#include <string_view>
#include <utility>

#include "history/undo_journal.h"
#include "log/log.h"

namespace otter::editor {

const otter::log::Logger Editor::log_;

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
// the Document API speaks bytes; every hop between the two goes through the
// LOCAL line helpers (char_count_in_range / char_to_byte_on_line), so a
// streamed document never needs a global character prefix scan.
std::size_t line_chars(const document::Document &doc, std::size_t line) {
  return count_chars(doc.line_at(line));
}

// Byte span of a whole line [start, next line's start or doc end) — the
// shared geometry behind triple-click selection, dd and yy.
std::pair<std::size_t, std::size_t> line_span(const document::Document &doc,
                                              std::size_t line) {
  const std::size_t first = doc.byte_offset_of_line(line);
  const std::size_t last = doc.line_exists(line + 1)
                               ? doc.byte_offset_of_line(line + 1)
                               : doc.byte_length();
  return {first, last};
}

// The line's last CONTENT byte (its '\n' excluded) as a byte offset.
std::size_t line_end_of(const document::Document &doc, std::size_t line) {
  const auto [first, last] = line_span(doc, line);
  return doc.line_exists(line + 1) ? last - 1 : last;
}

bool is_continuation(unsigned char c) { return (c & 0xC0) == 0x80; }

// One snap invariant, two consumers: byte-authority placement (place_cursor)
// and click/selection callers (Editor::snap_boundary) share the exact
// clamp-to-length + leftward UTF-8 boundary walk.
std::size_t snap_to_boundary(const document::Document &doc, std::size_t byte) {
  const std::size_t length = doc.byte_length();
  byte = std::min(byte, length);
  while (byte > 0 && byte < length &&
         is_continuation(static_cast<unsigned char>(doc.byte_at(byte))))
    --byte;
  return byte;
}

// Place the cursor at a byte offset: clamp to the document, then snap left
// onto a UTF-8 character boundary. Byte-authority placement: no (line, col)
// conversion, no known-line clamp, no throw — a bulk edit or a jump cannot
// leave the caret on a nonexistent line because the caret never stores one.
// Idempotent on already-snapped bytes; apply_edits' write-back stays
// clamp-only on purpose (its remapped carets are exact, no snap).
void place_cursor(Cursor &cursor, const document::Document &doc,
                  std::size_t byte) {
  cursor.set_byte(snap_to_boundary(doc, byte));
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

// The line's leading blank run in characters (the indent unit: space and
// tab are one column each). Blanks are ASCII, so bytes and columns agree.
std::size_t leading_blanks(const document::Document &doc, std::size_t line) {
  const std::string text = doc.line_at(line);
  std::size_t n = 0;
  while (n < text.size() && (text[n] == ' ' || text[n] == '\t'))
    ++n;
  return n;
}

} // namespace

// -- Cursor -----------------------------------------------------------------

void Cursor::move_left(const document::Document &doc) {
  if (byte_ == 0)
    return;
  if (doc.byte_at(byte_ - 1) == '\n') {
    // at line start: wrap to the previous line's end-of-line position (the
    // byte holding its '\n') — the (line, col) era landed at
    // (line - 1, line_chars) there
    --byte_;
    return;
  }
  byte_ = doc.prev_char(byte_);
}

void Cursor::move_right(const document::Document &doc) {
  const std::size_t length = doc.byte_length();
  if (byte_ >= length)
    return;
  if (doc.byte_at(byte_) != '\n') {
    byte_ = doc.next_char(byte_); // at most onto the line's '\n'
    return;
  }
  ++byte_; // on a '\n': wrap to the next line's start
}

std::size_t Cursor::line(const document::Document &doc) const {
  // DERIVE-side clamp — the bulk-shrink window. Undo replay (and any other
  // direct rewrite that bypasses apply_edits: set_text, the editor-external
  // doc.erase) shrinks the document WITHOUT remapping carets, so a stored
  // byte legally sits past EOF between the shrink and the next re-clamp
  // (place_cursor when the replay drain completes, or the next edit's
  // remap). The deleted (line, col)-era known_line_count clamp guarded this
  // window lazily on every read; storage is bytes now, so the guard has to
  // live on the derive side. O(1): one byte_length() probe, no scan — and
  // it cannot mask apply_edits bugs, whose remapped bytes are always in
  // range; only the bulk-shrink window ever fires it.
  // Known follow-up (record-only): on a streamed document a beyond-frontier
  // placement can make the derivation FORWARD-SCAN the line index (the
  // session-restore clamp path reaches scan_through, document.cpp line_col
  // at :1367). The clamp bounds the byte but not that scan; unbounding it
  // is separate work.
  const std::size_t clamped = std::min(byte_, doc.byte_length());
  return doc.offset_to_line_col(clamped).first;
}

std::size_t Cursor::char_col(const document::Document &doc) const {
  const std::size_t clamped = std::min(byte_, doc.byte_length());
  const std::size_t line = doc.offset_to_line_col(clamped).first;
  const std::size_t line_start = doc.line_col_to_offset(line, 0);
  return doc.char_count_in_range(line_start, clamped);
}

// -- Selection --------------------------------------------------------------

bool Selection::empty(const document::Document &) const {
  return !selecting || (!linewise && anchor == caret);
}

std::pair<std::size_t, std::size_t>
Selection::range(const document::Document &doc) const {
  if (!selecting) {
    const std::size_t byte = caret.byte();
    return {byte, byte};
  }
  if (linewise) {
    // whole lines from the anchor's line through the caret's line,
    // trailing newline included (Vd deletes the lines, Vy copies them).
    // Braced: the initializer_list overload returns values, while the
    // two-iterator minmax would return references to the line()
    // temporaries.
    const auto [lo, hi] = std::minmax({anchor.line(doc), caret.line(doc)});
    return {line_span(doc, lo).first, line_span(doc, hi).second};
  }
  const std::size_t a = anchor.byte();
  const std::size_t c = caret.byte();
  return a < c ? std::pair<std::size_t, std::size_t>{a, c}
               : std::pair<std::size_t, std::size_t>{c, a};
}

// -- Editor -----------------------------------------------------------------

Editor::Editor(document::Document &doc) : doc_(doc) {
  // the memory journal cannot fail (no directory, no I/O)
  journal_ = std::move(*history::UndoJournal::open( // memory
      "", "", journal_payload_cache_bytes_));
}

Editor::~Editor() = default;

Editor::View_id Editor::create_view() {
  View_state next;
  next.selections = active_selections();
  views_.push_back(std::move(next));
  active_view_ = views_.size() - 1;
  return active_view_;
}

void Editor::ensure_view(View_id id) {
  while (views_.size() <= id) {
    View_state next;
    // A tab a pane shows for the first time starts that pane at the
    // buffer's home caret (slot 0), never at another pane's position.
    next.selections = views_.front().selections;
    views_.push_back(std::move(next));
  }
  // A slot id a closed pane left behind is a tombstone: the pane showing
  // the tab again starts at the home caret, never a dead view's state.
  if (views_[id].selections.empty())
    views_[id].selections = views_.front().selections;
}

void Editor::copy_view_state(View_id from, View_id to) {
  if (from >= views_.size())
    return;
  ensure_view(to);
  views_[to] = views_[from];
}

bool Editor::destroy_view(View_id id) {
  // Slot 0 is the buffer's home view; the engine always needs one set.
  if (id == 0 || id >= views_.size())
    return false;
  // The slot arena keeps the id stable: the entry becomes a tombstone (its
  // selections die) instead of shifting later ids onto other live panes.
  views_[id].selections.clear();
  if (active_view_ == id)
    active_view_ = 0;
  return true;
}

void Editor::set_active_view(View_id id) {
  if (id < views_.size())
    active_view_ = id;
}

std::span<const Selection> Editor::selections(View_id id) const {
  if (id >= views_.size())
    return {};
  return views_[id].selections;
}

const Cursor &Editor::cursor(View_id id) const {
  // Unknown/stale slots read as an empty selection set: the caret falls
  // back to byte 0, never to another view's caret (a stale pane must not
  // paint the active pane's position).
  static const Cursor kNoView{};
  if (id >= views_.size() || views_[id].selections.empty())
    return kNoView;
  return views_[id].selections.front().caret;
}

void Editor::adjust_inactive_views(const document::Change &change) {
  const std::size_t offset = change.byte_offset;
  const std::size_t old_len = change.old_len;
  const std::size_t new_len = change.new_len;
  const auto map_byte = [&](std::size_t byte) {
    if (byte <= offset)
      return byte; // before the edit (an insert AT the byte stays before it)
    if (old_len != 0 && byte < offset + old_len)
      return offset; // inside the replaced range: collapse to its start
    return static_cast<std::size_t>(static_cast<std::ptrdiff_t>(byte) +
                                    static_cast<std::ptrdiff_t>(new_len) -
                                    static_cast<std::ptrdiff_t>(old_len));
  };
  for (std::size_t i = 0; i < views_.size(); ++i) {
    if (i == active_view_)
      continue;
    for (Selection &sel : views_[i].selections) {
      sel.caret.set_byte(map_byte(sel.caret.byte()));
      sel.anchor.set_byte(map_byte(sel.anchor.byte()));
      // The vertical-motion memory survives in character units; leaves it.
    }
  }
}

Editor_state Editor::state() const {
  return {primary().caret.line(doc_), primary().caret.char_col(doc_),
          doc_.known_line_count(), doc_.line_index_complete(),
          active_selections().size()};
}

bool Editor::on_text_input(std::string_view text) {
  if (read_only_)
    return false;
  if (text.empty())
    return false;
  // a newline-carrying input (enter, multi-line paste) is its own undo
  // step; plain typing merges into the open group
  const bool breaks = text.find('\n') != std::string_view::npos;
  std::vector<Edit_intent> intents;
  intents.reserve(active_selections().size());
  for (std::size_t i = 0; i < active_selections().size(); ++i) {
    const auto [first, second] = active_selections()[i].range(doc_);
    Edit_intent intent;
    intent.index = i;
    intent.start = first;
    intent.del_len = second - first;
    intent.ins = std::string(text);
    intent.caret = first + text.size();
    intents.push_back(std::move(intent));
  }
  apply_edits(std::move(intents), "typing", !breaks);
  return true;
}

bool Editor::on_click(std::size_t byte_offset, bool extend) {
  close_group(); // pointer placements end the typing burst
  // Shift+click extends the primary selection but keeps the other cursors:
  // skipping drop_extras leaves them in place, and the anchor logic below
  // only ever touches the primary.
  if (!extend)
    drop_extras(); // a plain click starts over with one caret
  Selection &sel = primary();
  const auto before = sel.range(doc_);
  const std::size_t before_caret = sel.caret.byte();
  if (extend) {
    if (!sel.selecting) {
      sel.selecting = true;
      sel.anchor = sel.caret; // start extending from where the caret is
    }
  } else {
    sel.selecting = false;
    sel.linewise = false; // a plain click starts a charwise (empty) mark
  }
  place_cursor(sel.caret, doc_, snap_boundary(byte_offset));
  sel.desired_col = Selection::npos;
  if (!sel.selecting)
    sel.anchor = sel.caret; // idle invariant: the anchor mirrors the caret
  // dedupe: same byte and same selection state = nothing observable
  return sel.caret.byte() != before_caret || sel.range(doc_) != before;
}

bool Editor::on_double_click(std::size_t byte_offset) {
  close_group(); // pointer placements end the typing burst
  drop_extras();
  const auto [first, second] = word_span_at(byte_offset);
  if (second <= first)
    return on_click(byte_offset, false); // nothing to form a run from
  Selection &sel = primary();
  place_cursor(sel.anchor, doc_, first);
  place_cursor(sel.caret, doc_, second);
  sel.selecting = true;
  sel.linewise = false; // a word run is charwise, even after a line mark
  sel.desired_col = Selection::npos;
  return true;
}

bool Editor::on_triple_click(std::size_t byte_offset) {
  close_group();
  drop_extras();
  Selection &sel = primary();
  const std::size_t line =
      doc_.offset_to_line_col(snap_boundary(byte_offset)).first;
  sel.anchor.set_byte(doc_.byte_offset_of_line(line)); // the line is marked
                                                       // whole
  // linewise rounding spans the anchor/caret LINES, so the caret parks on
  // this line's own end — placing it on the next line would double the
  // selection. The '\n' joins the range inside range().
  place_cursor(sel.caret, doc_, line_end_of(doc_, line));
  sel.selecting = true;
  sel.linewise = true; // triple = whole lines
  sel.desired_col = Selection::npos;
  return true;
}

bool Editor::select_range(std::size_t first, std::size_t second) {
  if (first > second)
    std::swap(first, second);
  if (second > doc_.byte_length())
    second = doc_.byte_length();
  first = snap_boundary(first);
  second = snap_boundary(second);
  close_group();
  drop_extras();
  Selection &sel = primary();
  place_cursor(sel.anchor, doc_, first);
  place_cursor(sel.caret, doc_, second);
  sel.selecting = second > first;
  sel.linewise = false;
  sel.desired_col = Selection::npos;
  return true;
}

bool Editor::on_key_action(Key_action key, bool extend) {
  // movements: shift extends (anchor fixed at the selection start), plain
  // moves collapse; mutations route through apply_edits
  switch (key) {
  case Key_action::left:
  case Key_action::right: {
    close_group();
    const bool left = key == Key_action::left;
    for (Selection &sel : active_selections()) {
      begin_move(sel, extend);
      sel.desired_col = Selection::npos;
      if (left)
        sel.caret.move_left(doc_);
      else
        sel.caret.move_right(doc_);
      if (!sel.selecting)
        sel.anchor = sel.caret;
    }
    return true;
  }
  case Key_action::up:
  case Key_action::down: {
    close_group();
    const bool up = key == Key_action::up;
    for (Selection &sel : active_selections()) {
      begin_move(sel, extend);
      Cursor &c = sel.caret;
      const std::size_t line = c.line(doc_);
      if (up ? line == 0 : !doc_.line_exists(line + 1)) {
        if (!sel.selecting)
          sel.anchor = sel.caret;
        continue; // edge of the document: no move, column memory stays
      }
      const std::size_t target = line + (up ? -1 : 1);
      const std::size_t want = sel.desired_col == Selection::npos
                                   ? c.char_col(doc_)
                                   : sel.desired_col;
      sel.desired_col = want;
      // The wanted CHARACTER column maps onto the target line's bytes (the
      // clamp mirrors line_chars): the cursor stores the resulting BYTE.
      const std::size_t target_start = doc_.byte_offset_of_line(target);
      c.set_byte(doc_.char_to_byte_on_line(
          target_start, std::min(want, line_chars(doc_, target))));
      if (!sel.selecting)
        sel.anchor = sel.caret;
    }
    return true;
  }
  case Key_action::home: {
    close_group();
    for (Selection &sel : active_selections()) {
      begin_move(sel, extend);
      place_cursor(sel.caret, doc_,
                   doc_.byte_offset_of_line(sel.caret.line(doc_)));
      sel.desired_col = Selection::npos;
      if (!sel.selecting)
        sel.anchor = sel.caret;
    }
    return true;
  }
  case Key_action::end: {
    close_group();
    for (Selection &sel : active_selections()) {
      begin_move(sel, extend);
      const std::size_t line = sel.caret.line(doc_);
      place_cursor(sel.caret, doc_,
                   doc_.byte_offset_of_line(line) + doc_.line_at(line).size());
      sel.desired_col = Selection::npos;
      if (!sel.selecting)
        sel.anchor = sel.caret;
    }
    return true;
  }

  case Key_action::backspace: {
    if (read_only_)
      return false;
    std::vector<Edit_intent> intents;
    intents.reserve(active_selections().size());
    for (std::size_t i = 0; i < active_selections().size(); ++i) {
      const Selection &sel = active_selections()[i];
      Edit_intent intent;
      intent.index = i;
      const auto [first, second] = sel.range(doc_);
      if (second > first) {
        // the selection goes as a whole; the caret lands at its start
        intent.start = first;
        intent.del_len = second - first;
        intent.caret = first;
      } else {
        const std::size_t byte = sel.caret.byte();
        const std::size_t line = sel.caret.line(doc_);
        const std::size_t line_start = doc_.byte_offset_of_line(line);
        if (byte > line_start) {
          const std::size_t previous = doc_.prev_char(byte);
          intent.start = previous;
          intent.del_len = byte - previous;
          intent.caret = previous;
        } else if (line > 0) {
          // at line start: join with the previous line by erasing '\n'
          intent.start = line_start - 1;
          intent.del_len = 1;
          intent.caret = line_start - 1;
        } else {
          intent.start = byte; // nothing before: a no-op that still maps
          intent.caret = byte;
        }
      }
      intents.push_back(std::move(intent));
    }
    apply_edits(std::move(intents), "delete", false);
    return true;
  }

  case Key_action::del: {
    if (read_only_)
      return false;
    std::vector<Edit_intent> intents;
    intents.reserve(active_selections().size());
    for (std::size_t i = 0; i < active_selections().size(); ++i) {
      const Selection &sel = active_selections()[i];
      Edit_intent intent;
      intent.index = i;
      const auto [first, second] = sel.range(doc_);
      if (second > first) {
        intent.start = first;
        intent.del_len = second - first;
        intent.caret = first;
      } else {
        const std::size_t byte = sel.caret.byte();
        const std::size_t line = sel.caret.line(doc_);
        const std::size_t line_end =
            doc_.byte_offset_of_line(line) + doc_.line_at(line).size();
        if (byte < line_end) {
          // erase the character under the caret
          const std::size_t next = doc_.next_char(byte);
          intent.start = byte;
          intent.del_len = next - byte;
          intent.caret = byte;
        } else if (doc_.line_exists(line + 1)) {
          // at end of line: join with the next line by erasing '\n'
          intent.start = byte;
          intent.del_len = 1;
          intent.caret = byte;
        } else {
          intent.start = byte;
          intent.caret = byte;
        }
      }
      intents.push_back(std::move(intent));
    }
    apply_edits(std::move(intents), "delete", false);
    return true;
  }

  case Key_action::enter: {
    if (read_only_)
      return false;
    // (B3, ruling 7) auto-indent: the new line starts at the computed
    // columns. One text input call = one undo group; the caret lands
    // after the inserted blanks (the first non-blank position).
    const std::size_t line = primary().caret.line(doc_);
    const std::size_t prev = line == 0 ? 0 : line - 1;
    int columns = -1;
    if (indent_provider_)
      columns = indent_provider_(line, prev);
    if (columns < 0)
      columns = static_cast<int>(default_indent(line));
    const std::string text =
        "\n" + std::string(static_cast<std::size_t>(columns), ' ');
    // a selection (if any) is replaced by the newline via the text path
    return on_text_input(text);
  }
  case Key_action::tab: {
    if (read_only_)
      return false;
    // (B3, ruling 7) tab SETS the current line's indent to the computed
    // columns (pad or trim the leading blanks); typing spaces is gone.
    const std::size_t line = primary().caret.line(doc_);
    const std::size_t prev = line == 0 ? 0 : line - 1;
    int columns = -1;
    if (indent_provider_)
      columns = indent_provider_(line, prev);
    if (columns < 0)
      columns = static_cast<int>(default_indent(line));
    return set_line_indent(line, columns);
  }
  }
  return false;
}

std::size_t Editor::default_indent(std::size_t line) const {
  return line == 0 ? 0 : leading_blanks(doc_, line - 1);
}

bool Editor::set_line_indent(std::size_t line, int columns) {
  if (read_only_)
    return false;
  if (columns < 0 || !doc_.line_exists(line))
    return false;
  const std::size_t target = static_cast<std::size_t>(columns);
  const std::size_t line_start = doc_.byte_offset_of_line(line);
  const std::size_t old = leading_blanks(doc_, line);
  if (old == target)
    return false; // already there: no edit, no undo step
  Edit_intent intent;
  intent.index = 0; // the primary selection rides the change
  intent.start = line_start;
  intent.del_len = old;
  intent.ins = std::string(target, ' ');
  // The caret follows the blanks: inside or at their end it lands after
  // the new run; past them it shifts by the delta.
  const std::size_t caret_at = primary().caret.byte();
  intent.caret = caret_at <= line_start + old ? line_start + target
                                              : caret_at + target - old;
  apply_edits({std::move(intent)}, "indent", false);
  return true;
}

bool Editor::apply_replacements(std::vector<Text_replacement> rows,
                                std::string_view tag) {
  if (read_only_)
    return false;
  if (rows.empty())
    return false;
  // The batch must be ascending, in bounds and pairwise disjoint in the
  // pre-edit coordinates — a violation drops it whole (no partial apply).
  std::stable_sort(rows.begin(), rows.end(),
                   [](const Text_replacement &a, const Text_replacement &b) {
                     return a.start < b.start;
                   });
  std::size_t previous_finish = 0;
  for (const Text_replacement &row : rows) {
    if (row.finish < row.start || row.finish > doc_.byte_length())
      return false;
    if (row.start < previous_finish)
      return false; // overlaps the previous range
    previous_finish = row.finish;
  }
  close_group(); // the batch is its own undo step
  begin_record(tag);
  const std::size_t caret_before = primary().caret.byte();
  std::ptrdiff_t delta = 0;
  for (const Text_replacement &row : rows) {
    const std::size_t length = doc_.byte_length();
    const std::size_t at =
        std::min(static_cast<std::size_t>(
                     static_cast<std::ptrdiff_t>(row.start) + delta),
                 length);
    const std::size_t removed = std::min(row.finish - row.start, length - at);
    std::string deleted =
        removed != 0 ? doc_.text_in_range(at, at + removed) : std::string{};
    if (removed != 0)
      doc_.erase(at, removed);
    if (!row.text.empty())
      doc_.insert(at, row.text);
    push_change(at, std::move(deleted), row.text);
    delta += static_cast<std::ptrdiff_t>(row.text.size()) -
             static_cast<std::ptrdiff_t>(removed);
  }
  // The primary caret: before the next replaced range keeps its byte;
  // inside or at the start of one lands at that replacement's end; past
  // all of them rides the net shift. Extra selections collapse onto their
  // carets (a reformat invalidates their ranges).
  std::size_t mapped = static_cast<std::size_t>(
      static_cast<std::ptrdiff_t>(caret_before) + delta);
  std::ptrdiff_t shift = 0;
  for (const Text_replacement &row : rows) {
    if (caret_before < row.start) {
      mapped = static_cast<std::size_t>(
          static_cast<std::ptrdiff_t>(caret_before) + shift);
      break;
    }
    if (caret_before <= row.finish) {
      mapped = static_cast<std::size_t>(
          static_cast<std::ptrdiff_t>(row.start) + shift +
          static_cast<std::ptrdiff_t>(row.text.size()));
      break;
    }
    shift += static_cast<std::ptrdiff_t>(row.text.size()) -
             static_cast<std::ptrdiff_t>(row.finish - row.start);
  }
  const std::size_t length = doc_.byte_length();
  place_cursor(primary().caret, doc_, std::min(mapped, length));
  for (Selection &sel : active_selections())
    collapse(sel);
  dedupe_selections();
  close_group();
  return true;
}

void Editor::reset() {
  // The bytes are being replaced wholesale: every view's caret would name
  // stale positions, so every slot starts over (not just the active one).
  for (View_state &view : views_)
    view.selections.assign(1, Selection{});
  active_view_ = 0;
  stream_view_.reset();
  // the old document's history must never apply to the new content; a
  // caller attaching a file journal does so after the load
  journal_ = std::move(*history::UndoJournal::open( // memory
      "", "", journal_payload_cache_bytes_));
  group_ = Group{};
  pending_tag_.clear();
  typing_continues_ = false;
}

void Editor::mark_saved(std::string_view content_hash) {
  close_group(); // a half-typed burst must not straddle the mark
  if (!journal_)
    return;
  std::string computed;
  if (content_hash.empty()) {
    computed = history::document_hash(doc_);
    content_hash = computed;
  }
  (void)journal_->mark_saved(
      content_hash); // a worker failure latches degraded_ and rolls the
                     // in-memory anchor back to the last published one
}

void Editor::mark_saved(const history::Save_anchor &anchor,
                        std::optional<std::uint64_t> base_seq) {
  close_group();
  if (!journal_)
    return;
  if (base_seq)
    (void)journal_->mark_saved(anchor, *base_seq);
  else
    (void)journal_->mark_saved(anchor);
}

std::optional<std::uint64_t> Editor::save_point() const {
  if (!journal_)
    return std::nullopt;
  return journal_->head_seq();
}

bool Editor::at_saved_position() const {
  // Cross-thread read, unlocked by design: the save anchor moves at
  // mark_saved's enqueue and — on a FAILED save — is rolled back on the
  // journal's worker under the journal mutex (to published_view_, the
  // anchor the last committed manifest actually carries; the newest
  // queued save's success re-applies its own view, so memory converges to
  // the manifest). base_seq_ is a relaxed atomic — no torn reads, so this
  // compare is at worst one frame of stale dirty flag, and the poll
  // re-reads next frame. head_seq_ is UI-thread-owned (the worker reads
  // it only under the mutex for a threshold job's re-capture, clamped to
  // last_appended_seq_). The journal's other restored fields (strings)
  // are only read under the mutex at enqueue sites.
  return journal_ && !group_.open &&
         journal_->head_seq() == journal_->base_seq();
}

bool Editor::history_write_failed() const {
  return journal_ && journal_->write_failed();
}

bool Editor::history_degraded() const {
  return journal_ && journal_->degraded();
}

history::Result<void> Editor::discard_unsaved_history() {
  group_ = Group{}; // an uncommitted burst was never in the journal
  pending_tag_.clear();
  typing_continues_ = false;
  if (!journal_)
    return std::unexpected(
        history::Error{history::Error_code::no_path, {}, "no journal"});
  auto discarded = journal_->discard_unsaved();
  journal_->flush_buffers(); // the discard must survive an immediate crash
  return discarded;
}

history::Result<void>
Editor::adopt_journal(std::unique_ptr<history::UndoJournal> journal) {
  journal_ = std::move(journal);
  group_ = Group{};
  typing_continues_ = false;
  // the file content is the base state; replay the tree forward to the
  // session head (unsaved edits and the undo position survive a crash).
  // A clean head (== base) leaves the caret at the load position.
  const bool moved = journal_->head_seq() != journal_->base_seq();
  if (auto restored = journal_->restore_to_head(doc_); !restored)
    return restored;
  if (moved) {
    const auto info = journal_->entry(journal_->head_seq());
    if (info) {
      drop_extras();
      place_cursor(primary().caret, doc_, info->cursor_after);
      collapse(primary());
    }
  }
  return {};
}

history::Result<void> Editor::open_history(const std::string &dir,
                                           std::string_view content_hash) {
  if (dir.empty())
    return std::unexpected(
        history::Error{history::Error_code::directory, dir, "empty path"});
  auto journal = history::UndoJournal::open(dir, content_hash,
                                            journal_payload_cache_bytes_);
  if (!journal)
    return std::unexpected(journal.error());
  return adopt_journal(std::move(*journal));
}

history::Result<void>
Editor::open_history(const std::string &dir,
                     const history::Anchor_witness &witness) {
  if (dir.empty())
    return std::unexpected(
        history::Error{history::Error_code::directory, dir, "empty path"});
  auto journal =
      history::UndoJournal::open(dir, witness, journal_payload_cache_bytes_);
  if (!journal)
    return std::unexpected(journal.error());
  return adopt_journal(std::move(*journal));
}

history::Result<void> Editor::relocate_history(const std::string &new_dir,
                                               std::string_view content_hash) {
  close_group(); // a save boundary ends the typing burst
  if (!journal_)
    return std::unexpected(
        history::Error{history::Error_code::no_path, new_dir, "no journal"});
  return journal_->move_to(new_dir, content_hash);
}

history::Result<void>
Editor::relocate_history(const std::string &new_dir,
                         const history::Save_anchor &anchor,
                         std::optional<std::uint64_t> base_seq) {
  close_group();
  if (!journal_)
    return std::unexpected(
        history::Error{history::Error_code::no_path, new_dir, "no journal"});
  if (base_seq)
    return journal_->move_to(new_dir, anchor, *base_seq);
  return journal_->move_to(new_dir, anchor);
}

bool Editor::weak_base() const { return journal_ && journal_->weak_base(); }

bool Editor::anchor_discarded() const {
  return journal_ && journal_->anchor_discarded();
}

// -- multiple selections ----------------------------------------------------

bool Editor::add_selection(Selection sel) {
  const auto [first, second] = sel.range(doc_);
  for (const Selection &existing : active_selections()) {
    if (existing.caret == sel.caret)
      return false; // one caret per character
    const auto [start, end] = existing.range(doc_);
    // overlapping selections would double-apply edits; refuse them
    if (end > start && first < end && second > start)
      return false;
  }
  active_selections().push_back(std::move(sel));
  return true;
}

void Editor::dedupe_selections() {
  std::vector<Selection> unique;
  unique.reserve(active_selections().size());
  for (Selection &sel : active_selections()) {
    const bool duplicate =
        std::any_of(unique.begin(), unique.end(), [&sel](const Selection &u) {
          return u.caret == sel.caret;
        });
    if (!duplicate)
      unique.push_back(std::move(sel));
  }
  active_selections() = std::move(unique);
}

void Editor::drop_extras() {
  if (active_selections().size() > 1)
    active_selections().resize(1);
}

bool Editor::overlaps_any(std::size_t first, std::size_t second) const {
  for (const Selection &sel : active_selections()) {
    const auto [start, end] = sel.range(doc_);
    if (end > start && first < end && second > start)
      return true;
  }
  return false;
}

std::string Editor::word_at(std::size_t byte) const {
  const auto [first, second] = word_span_at(byte);
  if (second <= first)
    return {};
  return doc_.text_in_range(first, second);
}

bool Editor::replace_ranges(
    const std::vector<std::pair<std::size_t, std::size_t>> &ranges,
    std::string_view text, std::string_view tag) {
  if (read_only_)
    return false;
  if (ranges.empty() || !select_ranges(ranges))
    return false;
  std::vector<Edit_intent> intents;
  intents.reserve(active_selections().size());
  for (std::size_t i = 0; i < active_selections().size(); ++i) {
    const auto [first, second] = active_selections()[i].range(doc_);
    intents.push_back(
        Edit_intent{i, first, second - first, std::string(text), first});
  }
  apply_edits(std::move(intents), tag, /*mergeable=*/false);
  close_group();
  clear_extra_cursors();
  return true;
}

bool Editor::select_ranges(
    const std::vector<std::pair<std::size_t, std::size_t>> &ranges) {
  close_group();
  // Normalize first: the caller's order is not meaningful (search results
  // may arrive sorted, hand-built ranges may not), and the primary must be
  // the leftmost selection.
  std::vector<std::pair<std::size_t, std::size_t>> ordered;
  ordered.reserve(ranges.size());
  for (auto [first, second] : ranges) {
    if (first > second)
      std::swap(first, second);
    if (second > doc_.byte_length())
      continue;
    first = snap_boundary(first);
    second = snap_boundary(second);
    if (first != second)
      ordered.emplace_back(first, second);
  }
  std::sort(ordered.begin(), ordered.end());

  std::vector<Selection> built;
  built.reserve(ordered.size());
  std::size_t previous_end = 0;
  for (const auto &[first, second] : ordered) {
    if (first < previous_end)
      continue; // overlapping with the accepted previous range
    previous_end = second;
    Selection sel;
    place_cursor(sel.anchor, doc_, first);
    place_cursor(sel.caret, doc_, second);
    sel.selecting = true;
    sel.linewise = false;
    sel.desired_col = Selection::npos;
    built.push_back(std::move(sel));
  }
  if (built.empty())
    return false;
  active_selections() = std::move(built);
  return true;
}

bool Editor::add_cursor_at(std::size_t byte_offset) {
  close_group();
  Selection sel;
  place_cursor(sel.caret, doc_, snap_boundary(byte_offset));
  sel.anchor = sel.caret;
  return add_selection(std::move(sel));
}

bool Editor::add_cursor_above() {
  close_group();
  // Extend from the TOPMOST cursor: cloning the primary again would keep
  // proposing the same line and stop growing the set after one press.
  const Selection *edge = &primary();
  for (const Selection &sel : active_selections()) {
    if (sel.caret.line(doc_) < edge->caret.line(doc_))
      edge = &sel;
  }
  const std::size_t line = edge->caret.line(doc_);
  if (line == 0)
    return false;
  const std::size_t target = line - 1;
  Selection sel;
  sel.caret.set_byte(doc_.char_to_byte_on_line(
      doc_.byte_offset_of_line(target),
      std::min(edge->caret.char_col(doc_), line_chars(doc_, target))));
  if (edge->selecting) {
    const std::size_t anchor_line =
        edge->anchor.line(doc_) == 0 ? 0 : edge->anchor.line(doc_) - 1;
    sel.anchor.set_byte(doc_.char_to_byte_on_line(
        doc_.byte_offset_of_line(anchor_line),
        std::min(edge->anchor.char_col(doc_), line_chars(doc_, anchor_line))));
    sel.selecting = true;
    sel.linewise = edge->linewise;
  } else {
    sel.anchor = sel.caret;
  }
  return add_selection(std::move(sel));
}

bool Editor::add_cursor_below() {
  close_group();
  // Extend from the BOTTOMMOST cursor (the mirror of add_cursor_above).
  const Selection *edge = &primary();
  for (const Selection &sel : active_selections()) {
    if (sel.caret.line(doc_) > edge->caret.line(doc_))
      edge = &sel;
  }
  const std::size_t line = edge->caret.line(doc_);
  if (!doc_.line_exists(line + 1))
    return false;
  const std::size_t target = line + 1;
  Selection sel;
  sel.caret.set_byte(doc_.char_to_byte_on_line(
      doc_.byte_offset_of_line(target),
      std::min(edge->caret.char_col(doc_), line_chars(doc_, target))));
  if (edge->selecting) {
    const std::size_t anchor_line = edge->anchor.line(doc_) + 1;
    sel.anchor.set_byte(doc_.char_to_byte_on_line(
        doc_.byte_offset_of_line(anchor_line),
        std::min(edge->anchor.char_col(doc_), line_chars(doc_, anchor_line))));
    sel.selecting = true;
    sel.linewise = edge->linewise;
  } else {
    sel.anchor = sel.caret;
  }
  return add_selection(std::move(sel));
}

bool Editor::remove_last_cursor() {
  if (active_selections().size() <= 1)
    return false;
  close_group(); // a cursor-set change is a user action boundary
  active_selections().pop_back(); // additions append; the primary is index 0
  return true;
}

bool Editor::select_word_next() {
  close_group();
  // bare cursors turn into word selections first (each cursor's own word),
  // so add_cursor + Ctrl+Shift+D selects in every lane
  bool filled = false;
  for (Selection &sel : active_selections()) {
    if (!sel.empty(doc_))
      continue;
    const auto [first, second] = word_span_at(sel.caret.byte());
    if (second <= first)
      continue;
    place_cursor(sel.anchor, doc_, first);
    place_cursor(sel.caret, doc_, second);
    sel.selecting = true;
    sel.linewise = false;
    sel.desired_col = Selection::npos;
    filled = true;
  }
  if (filled) {
    dedupe_selections(); // two cursors inside one word collapse to one
    return true;
  }
  // everything is selected: extend the primary's word to the next match
  const Selection &p = primary();
  const auto [first, last] = p.range(doc_);
  const std::string word = doc_.text_in_range(first, last);
  if (word.empty())
    return false;
  std::size_t pos = doc_.find(word, last); // next occurrence
  if (pos == Selection::npos)
    pos = doc_.find(word, 0); // wrap
  while (pos != Selection::npos) {
    if (pos != first && !overlaps_any(pos, pos + word.size()))
      break;
    pos = doc_.find(word, pos + 1);
  }
  if (pos == Selection::npos)
    return false;
  Selection sel;
  place_cursor(sel.anchor, doc_, pos);
  place_cursor(sel.caret, doc_, pos + word.size());
  sel.selecting = true;
  return add_selection(std::move(sel));
}

bool Editor::clear_extra_cursors() {
  if (active_selections().size() <= 1)
    return false;
  close_group(); // a cursor-set change is a user action boundary
  drop_extras();
  return true;
}

// -- modal command surface
// -----------------------------------------------------

void Editor::begin_move(Selection &sel, bool extend) {
  if (extend) {
    if (!sel.selecting) {
      sel.selecting = true;
      sel.anchor = sel.caret;
    }
  } else {
    sel.selecting = false;
    sel.linewise = false; // a plain move drops the line mark's rounding
  }
}

// Motion epilogue shared by every byte-targeted move: selection prep,
// caret placement, and the idle anchor invariant in one place.
void Editor::move_to(Selection &sel, std::size_t byte, bool extend) {
  begin_move(sel, extend);
  place_cursor(sel.caret, doc_, byte);
  sel.desired_col = Selection::npos; // horizontal/explicit moves forget it
  if (!sel.selecting)
    sel.anchor = sel.caret;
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
  close_group();
  for (Selection &sel : active_selections())
    move_to(sel, word_forward_target(sel.caret.byte()), extend);
  return true;
}

bool Editor::move_word_backward(bool extend) {
  close_group();
  for (Selection &sel : active_selections()) {
    std::size_t b = sel.caret.byte();
    if (b > 0) {
      --b;
      // standing after separators: skip back over them, then over the run
      if (motion_class(static_cast<unsigned char>(doc_.byte_at(b))) ==
          Char_class::space) {
        while (b > 0 && motion_class(static_cast<unsigned char>(
                            doc_.byte_at(b))) == Char_class::space)
          --b;
      }
      const Char_class cls =
          motion_class(static_cast<unsigned char>(doc_.byte_at(b)));
      while (b > 0 && motion_class(static_cast<unsigned char>(
                          doc_.byte_at(b - 1))) == cls)
        --b;
    }
    move_to(sel, b, extend);
  }
  return true;
}

bool Editor::move_word_end(bool extend, bool inclusive) {
  close_group();
  for (Selection &sel : active_selections()) {
    std::size_t target = word_end_target(doc_, sel.caret.byte());
    if (inclusive && target < doc_.byte_length())
      target = doc_.next_char(target);
    move_to(sel, target, extend);
  }
  return true;
}

bool Editor::move_line_smart_start(bool extend) {
  close_group();
  for (Selection &sel : active_selections())
    move_to(sel, line_smart_start_of(doc_, sel.caret.line(doc_)), extend);
  return true;
}

bool Editor::paste_before(std::string_view text) {
  if (read_only_)
    return false;
  if (text.empty())
    return false;
  close_group();
  if (text.back() != '\n')
    return on_text_input(text); // char-wise: at the caret (before it)
  // line-wise: open a line ABOVE and paste; the caret rides its start
  std::vector<Edit_intent> intents;
  intents.reserve(active_selections().size());
  for (std::size_t i = 0; i < active_selections().size(); ++i) {
    Edit_intent intent;
    intent.index = i;
    intent.start =
        doc_.byte_offset_of_line(active_selections()[i].caret.line(doc_));
    intent.ins = std::string(text);
    intent.caret = intent.start;
    intents.push_back(std::move(intent));
  }
  apply_edits(std::move(intents), "paste", false);
  return true;
}

bool Editor::join_lines() {
  if (read_only_)
    return false;
  close_group();
  bool any = false;
  std::vector<Edit_intent> intents;
  intents.reserve(active_selections().size());
  for (std::size_t i = 0; i < active_selections().size(); ++i) {
    const Cursor &caret = active_selections()[i].caret;
    Edit_intent intent;
    intent.index = i;
    const std::size_t byte = caret.byte();
    intent.start = byte;
    intent.caret = byte;
    const std::size_t line = caret.line(doc_);
    if (doc_.line_exists(line + 1)) {
      const std::size_t this_end = line_end_of(doc_, line);
      const std::size_t next_start = doc_.byte_offset_of_line(line + 1);
      const std::string next = doc_.line_at(line + 1);
      std::size_t blanks = 0;
      while (blanks < next.size() &&
             (next[blanks] == ' ' || next[blanks] == '\t'))
        ++blanks;
      // one separating space unless this side already ends in blank or the
      // next line is blank (its indentation dies with the newline either way)
      std::string seam;
      const std::string this_line = doc_.line_at(line);
      if (!next.substr(blanks).empty() && !this_line.empty() &&
          this_line.back() != ' ' && this_line.back() != '\t')
        seam = " ";
      intent.start = this_end;
      intent.del_len = next_start + blanks - this_end;
      intent.ins = seam;
      intent.caret = this_end + seam.size();
      any = true;
    }
    intents.push_back(std::move(intent));
  }
  if (!any)
    return false; // nothing below any caret to join
  apply_edits(std::move(intents), "delete", false);
  return true;
}

bool Editor::select_char_backward() {
  close_group();
  bool any = false;
  for (Selection &sel : active_selections()) {
    sel.linewise = false;
    const std::size_t byte = sel.caret.byte();
    const std::size_t line = sel.caret.line(doc_);
    if (byte <= doc_.byte_offset_of_line(line))
      continue; // nothing behind on this line (Vim X at BOL)
    const std::size_t previous = doc_.prev_char(byte);
    place_cursor(sel.anchor, doc_, previous);
    sel.selecting = true;
    sel.desired_col = Selection::npos;
    any = true;
  }
  return any;
}

bool Editor::move_doc_start(bool extend) {
  close_group();
  for (Selection &sel : active_selections())
    move_to(sel, 0, extend);
  return true;
}

bool Editor::move_doc_end(bool extend) {
  close_group();
  if (!doc_.line_index_complete()) {
    // The index is still scanning (an edit storm interrupted it): jump to
    // the last line confirmed so far — the user's own rule, "go to the
    // line count known at load". Converting the true document end here
    // would force a synchronous scan of the unscanned remainder on the UI
    // thread (the sampled for_each_span stall).
    const std::size_t line = doc_.known_line_count() - 1;
    for (Selection &sel : active_selections()) {
      begin_move(sel, extend);
      sel.caret.set_byte(doc_.byte_offset_of_line(line));
      sel.desired_col = Selection::npos;
      if (!sel.selecting)
        sel.anchor = sel.caret;
    }
    return true;
  }
  for (Selection &sel : active_selections())
    move_to(sel, doc_.byte_length(), extend);
  return true;
}

bool Editor::delete_to_line_end() {
  if (read_only_)
    return false;
  std::vector<Edit_intent> intents;
  intents.reserve(active_selections().size());
  for (std::size_t i = 0; i < active_selections().size(); ++i) {
    const Selection &sel = active_selections()[i];
    Edit_intent intent;
    intent.index = i;
    const auto [first, second] = sel.range(doc_);
    if (second > first) {
      intent.start = first;
      intent.del_len = second - first;
      intent.caret = first;
    } else {
      const std::size_t byte = sel.caret.byte();
      const std::size_t line = sel.caret.line(doc_);
      const std::size_t line_end =
          doc_.byte_offset_of_line(line) + doc_.line_at(line).size();
      intent.start = byte;
      intent.caret = byte;
      if (byte < line_end) {
        intent.del_len = line_end - byte;
      } else if (doc_.line_exists(line + 1)) {
        intent.del_len = 1; // kill the newline, joining the next line
      }
    }
    intents.push_back(std::move(intent));
  }
  apply_edits(std::move(intents), "delete", false);
  return true;
}

bool Editor::delete_line() {
  if (read_only_)
    return false;
  std::vector<Edit_intent> intents;
  intents.reserve(active_selections().size());
  for (std::size_t i = 0; i < active_selections().size(); ++i) {
    const Selection &sel = active_selections()[i];
    const std::size_t line = sel.caret.line(doc_);
    const bool has_next = doc_.line_exists(line + 1);
    auto [first, last] = line_span(doc_, line);
    Edit_intent intent;
    intent.index = i;
    intent.start = first;
    intent.del_len = last - first;
    intent.caret = first;
    if (!has_next && line > 0) {
      // removing the final line also eats the preceding newline; the caret
      // keeps its column on the line that becomes last
      const std::size_t previous_start = doc_.byte_offset_of_line(line - 1);
      const std::size_t col =
          std::min(sel.caret.char_col(doc_), line_chars(doc_, line - 1));
      intent.start = first - 1;
      intent.del_len = last - intent.start;
      intent.caret = doc_.char_to_byte_on_line(previous_start, col);
    }
    intents.push_back(std::move(intent));
  }
  apply_edits(std::move(intents), "delete", false);
  return true;
}

bool Editor::delete_word_forward() {
  if (read_only_)
    return false;
  std::vector<Edit_intent> intents;
  intents.reserve(active_selections().size());
  for (std::size_t i = 0; i < active_selections().size(); ++i) {
    const Selection &sel = active_selections()[i];
    Edit_intent intent;
    intent.index = i;
    const auto [first, second] = sel.range(doc_);
    if (second > first) {
      intent.start = first;
      intent.del_len = second - first;
      intent.caret = first;
    } else {
      const std::size_t byte = sel.caret.byte();
      const std::size_t line = sel.caret.line(doc_);
      const std::size_t line_end =
          doc_.byte_offset_of_line(line) + doc_.line_at(line).size();
      // dw stays on the line (Vim): clamp the word target to end-of-line
      const std::size_t to = std::min(word_forward_target(byte), line_end);
      intent.start = byte;
      intent.caret = byte;
      if (to > byte)
        intent.del_len = to - byte;
      else if (byte == line_end && doc_.line_exists(line + 1))
        intent.del_len = 1; // nothing left on the line: join the next one
    }
    intents.push_back(std::move(intent));
  }
  apply_edits(std::move(intents), "delete", false);
  return true;
}

std::string Editor::yank_line() {
  close_group(); // a copy is a cursor-adjacent action, not a typing burst
  std::string out;
  for (std::size_t i = 0; i < active_selections().size(); ++i) {
    const auto [first, last] =
        line_span(doc_, active_selections()[i].caret.line(doc_));
    out += doc_.text_in_range(first, last);
    // the last line carries no '\n'; keep the yanked lines apart
    if (i + 1 < active_selections().size() &&
        (out.empty() || out.back() != '\n'))
      out += '\n';
  }
  write_yank_register(out, /*linewise=*/true);
  return out;
}

bool Editor::paste(std::string_view text) {
  if (read_only_)
    return false;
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
  if (read_only_)
    return false;
  if (text.empty())
    return false;
  close_group();
  if (text.back() != '\n')
    return on_text_input(text); // char-wise: replace selection at the caret
  // line-wise: open a line below and paste; the caret rides its start
  std::vector<Edit_intent> intents;
  intents.reserve(active_selections().size());
  for (std::size_t i = 0; i < active_selections().size(); ++i) {
    const std::size_t line = active_selections()[i].caret.line(doc_);
    const bool last_line = !doc_.line_exists(line + 1);
    const std::size_t at =
        last_line ? doc_.byte_length() : doc_.byte_offset_of_line(line + 1);
    // a final line without its '\n' would glue the paste onto it: open the
    // line first, then the text, in one recorded insert
    std::string payload(text);
    const bool needs_break =
        last_line && doc_.byte_offset_of_line(line) < doc_.byte_length();
    if (needs_break)
      payload.insert(0, "\n");
    Edit_intent intent;
    intent.index = i;
    intent.start = at;
    intent.ins = std::move(payload);
    intent.caret = at + (needs_break ? 1 : 0);
    intents.push_back(std::move(intent));
  }
  apply_edits(std::move(intents), "paste", false);
  return true;
}

bool Editor::delete_selection() {
  if (read_only_)
    return false;
  if (!has_selection())
    return false;
  std::vector<Edit_intent> intents;
  intents.reserve(active_selections().size());
  for (std::size_t i = 0; i < active_selections().size(); ++i) {
    const auto [first, second] = active_selections()[i].range(doc_);
    Edit_intent intent;
    intent.index = i;
    intent.start = first;
    intent.del_len = second - first;
    intent.caret = first;
    intents.push_back(std::move(intent));
  }
  apply_edits(std::move(intents), "delete", false);
  return true;
}

bool Editor::select_line() {
  close_group(); // marking ends the typing burst
  for (Selection &sel : active_selections()) {
    sel.selecting = true;
    sel.linewise = true;
    sel.anchor.set_byte(doc_.byte_offset_of_line(sel.caret.line(doc_)));
    sel.desired_col = Selection::npos;
  }
  return true;
}

bool Editor::select_char_forward() {
  close_group(); // marking ends the typing burst
  bool any = false;
  for (Selection &sel : active_selections()) {
    sel.linewise = false;
    const std::size_t byte = sel.caret.byte();
    const std::size_t line = sel.caret.line(doc_);
    const std::size_t line_end = line_end_of(doc_, line);
    if (byte >= line_end)
      continue; // nothing ahead on this line (Vim x at EOL)
    const std::size_t next = doc_.next_char(byte);
    place_cursor(sel.anchor, doc_, byte);
    place_cursor(sel.caret, doc_, std::min(next, line_end));
    sel.selecting = true;
    sel.desired_col = Selection::npos;
    any = true;
  }
  return any;
}

bool Editor::select_charwise() {
  for (Selection &sel : active_selections())
    sel.linewise = false; // endpoints stay where they are
  return std::any_of(active_selections().begin(), active_selections().end(),
                     [](const Selection &sel) { return sel.selecting; });
}

// -- selection ---------------------------------------------------------------

bool Editor::select_all() {
  close_group();
  drop_extras();
  if (doc_.byte_length() == 0)
    return false;
  Selection &p = primary();
  place_cursor(p.anchor, doc_, 0);
  place_cursor(p.caret, doc_, doc_.byte_length());
  p.selecting = true;
  p.linewise = false;
  p.desired_col = Selection::npos;
  return true;
}

bool Editor::has_selection() const {
  return std::any_of(active_selections().begin(), active_selections().end(),
                     [this](const Selection &sel) { return !sel.empty(doc_); });
}

std::pair<std::size_t, std::size_t> Editor::selection_range() const {
  return primary().range(doc_);
}

void Editor::collapse(Selection &sel) {
  sel.selecting = false;
  sel.linewise = false;
  sel.anchor = sel.caret;
  sel.desired_col = Selection::npos; // edits forget the wanted column
}

std::optional<std::string> Editor::copy_selection() const {
  std::string out;
  bool any = false;
  for (const Selection &sel : active_selections()) {
    const auto [first, second] = sel.range(doc_);
    if (second <= first)
      continue;
    if (any)
      out += '\n'; // one entry per selection, in cursor order
    out += doc_.text_in_range(first, second);
    any = true;
  }
  if (!any)
    return std::nullopt;
  return out;
}

std::optional<std::string> Editor::cut_selection() {
  if (read_only_)
    return std::nullopt; // a cut is an edit; the caller keeps the buffer
  auto text = copy_selection();
  if (!text)
    return std::nullopt;
  delete_selection(); // one standalone undo step (registers fill in the
                      // apply_edits "delete" hook below)
  return text;
}

// -- registers ---------------------------------------------------------------

constexpr std::uint64_t kProgressive_paste_min = 1u << 20; // 1 MiB
// Replays at or under this run synchronously (small edits stay instant).
constexpr std::uint64_t kSmall_replay_bytes = 1u << 20;

const history::Payload_ref kPending_ref{
    std::numeric_limits<std::uint64_t>::max(), 0};

const Editor::Register &Editor::unnamed_register() const {
  return registers_[0];
}

const std::array<Editor::Register, 12> &Editor::registers() const {
  return registers_;
}

void Editor::write_yank_register(std::string text, bool linewise) {
  // The yank register keeps the last copy; the unnamed register mirrors
  // whatever the paste commands should hand back next (yank or delete).
  const Register reg{{register_slot(std::move(text))}, linewise};
  registers_[1] = reg;
  registers_[0] = reg;
}

void Editor::write_delete_register_parts(std::vector<history::Text_slot> parts,
                                         bool linewise) {
  // Vim's split: a delete spanning lines shifts the numbered stack ("1
  // newest), a within-one-line delete lands in "-. Either way the unnamed
  // register mirrors the deleted parts so the next paste hands back what
  // went away — payload references for streamed runs, bytes for small
  // ones.
  const Register reg{std::move(parts), linewise};
  if (linewise) {
    for (std::size_t i = registers_.size() - 2; i > 2; --i)
      registers_[i] = std::move(registers_[i - 1]);
    registers_[2] = std::move(reg);
  } else {
    registers_[11] = std::move(reg);
  }
  registers_[0] = linewise ? registers_[2] : registers_[11];
}

history::Text_slot Editor::register_slot(std::string text) {
  // Large texts spill into the journal's payload store so the register
  // holds metadata; a failed store append keeps the bytes inline for the
  // session.
  if (journal_ != nullptr && journal_->payload_spill_available() &&
      text.size() > history::kInline_payload_max) {
    if (auto ref = journal_->append_payload(text))
      return *ref;
  }
  return history::Text_slot{std::move(text)};
}

bool Editor::clear_selection() {
  if (!has_selection())
    return false;
  close_group(); // a pointer-adjacent action, not part of a typing burst
  for (Selection &sel : active_selections())
    collapse(sel);
  return true;
}

void Editor::begin_record(std::string_view tag) {
  if (!journal_)
    return;
  const std::uint64_t now = history::now_ms();
  // A long pause inside a burst seals the WAL record (durability) but the
  // next typing group continues the same undo step; 0 keeps the whole
  // burst together.
  // A progressive paste keeps its group across frames: the 500 ms idle
  // seal would split one paste into several undo steps.
  if (group_expired(now) && group_.txn.tag != "paste")
    close_group(/*boundary=*/false);
  if (!group_.open) {
    group_ = Group{};
    group_.txn.cursor_before = primary().caret.byte(); // pre-edit by contract
    group_.txn.timestamp = now;
    std::string chosen = pending_tag_.empty() ? std::string(tag) : pending_tag_;
    if (chosen == "typing" && typing_continues_)
      chosen = "typing+"; // continuation of the previous typing run
    pending_tag_.clear();
    group_.txn.tag = std::move(chosen);
    group_.open = true;
  }
}

void Editor::push_change(std::size_t offset, std::string del, std::string ins) {
  if (!group_.open || (del.empty() && ins.empty()))
    return;
  history::Change change;
  change.offset = offset;
  change.del_text = std::move(del);
  change.ins_text = std::move(ins);
  group_.txn.changes.push_back(std::move(change));
}

void Editor::push_change_ref(std::size_t offset, history::Payload_ref del,
                             std::string ins) {
  if (!group_.open)
    return;
  history::Change change;
  change.offset = offset;
  change.del_text = std::move(del);
  change.ins_text = std::move(ins);
  group_.txn.changes.push_back(std::move(change));
}

std::string Editor::register_text(std::size_t index) const {
  std::string out;
  for (const history::Text_slot &slot : registers_[index].parts) {
    if (const std::string *text = inline_text(slot)) {
      out += *text;
      continue;
    }
    if (*history::payload_of(slot) == kPending_ref)
      continue; // a streaming job will fill this part; nothing to read yet
    const history::Payload_ref &ref = *history::payload_of(slot);
    out.reserve(out.size() + ref.length);
    if (auto got = journal_->read_payload(ref,
                                          [&](std::string_view chunk) {
                                            out += chunk;
                                            return true;
                                          });
        !got)
      log_.warning("register payload read failed: {}", got.error().detail);
  }
  return out;
}

bool Editor::paste_unnamed() { return begin_paste(/*linewise=*/false); }

bool Editor::paste_unnamed_after() { return begin_paste(/*linewise=*/true); }

bool Editor::begin_paste(bool linewise) {
  if (read_only_)
    return false;
  const Register &reg = registers_[0];
  if (reg.parts.empty())
    return false;
  // The bulk pipeline hosts ONE job at a time: a running paste or replay
  // owns it, so a second producer must refuse instead of interleaving.
  if (!bulk_.empty())
    return false;
  std::uint64_t total = 0;
  for (const history::Text_slot &slot : reg.parts)
    total += history::slot_length(slot);
  close_group();
  if (std::getenv("OTTER_DEBUG_EVENTS") != nullptr)
    fprintf(stderr,
            "[begin_paste] parts=%zu total=%ju linewise=%d pending=%d\n",
            reg.parts.size(), (uintmax_t)total, (int)linewise,
            (int)has_pending_edit_job());
  if (has_pending_edit_job())
    return false; // the register still holds unresolved sentinels
  if (total <= kProgressive_paste_min) {
    // small register: the existing streaming paths (bounded, quick)
    if (linewise) {
      const std::string text = register_text(0);
      return paste_after(text);
    }
    return paste_parts(linewise);
  }
  // -- progressive: the core Chunk_queue drains across frames, one undo
  // step at the end (rate limiting lives in the queue). Every selection
  // gets its own LANE, so a multi-cursor paste behaves like paste_after /
  // on_text_input did for small registers.
  if (paste_ != nullptr)
    return false; // a paste is already running
  struct Plan {
    std::size_t at = 0;  // pre-mutation insert point
    std::size_t del = 0; // replaced bytes (charwise)
    bool opener = false; // a "\n" opens the line at `at`
  };
  std::vector<Plan> plans;
  plans.reserve(active_selections().size());
  std::vector<std::size_t> plan_of_selection(active_selections().size());
  for (std::size_t i = 0; i < active_selections().size(); ++i) {
    Plan plan;
    if (linewise) {
      const std::size_t line = active_selections()[i].caret.line(doc_);
      const bool last_line = !doc_.line_exists(line + 1);
      plan.at =
          last_line ? doc_.byte_length() : doc_.byte_offset_of_line(line + 1);
      plan.opener =
          last_line && doc_.byte_offset_of_line(line) < doc_.byte_length();
    } else {
      const auto [first, second] = active_selections()[i].range(doc_);
      plan.at = first;
      plan.del = second - first;
    }
    plans.push_back(plan);
    plan_of_selection[i] = i;
  }
  // Dedupe identical insert points: the executors collapse them too.
  {
    std::vector<std::size_t> order(plans.size());
    for (std::size_t i = 0; i < order.size(); ++i)
      order[i] = i;
    std::stable_sort(order.begin(), order.end(),
                     [&](std::size_t a, std::size_t b) {
                       return plans[a].at < plans[b].at;
                     });
    std::vector<Plan> unique;
    std::vector<std::size_t> rep(plans.size());
    for (std::size_t idx : order) {
      const Plan &p = plans[idx];
      if (unique.empty() || unique.back().at != p.at ||
          unique.back().del != p.del || unique.back().opener != p.opener)
        unique.push_back(p);
      rep[idx] = unique.size() - 1;
    }
    for (std::size_t &v : plan_of_selection)
      v = rep[v];
    plans = std::move(unique);
  }
  // A large replaced range must be captured into payloads.bin BEFORE the
  // mutations erase it; the record then cites one ref per segment instead
  // of a multi-GiB heap string.
  std::vector<std::pair<std::size_t, std::size_t>> capture_ranges;
  bool any_big_del = false;
  for (const Plan &p : plans) {
    if (p.del == 0)
      continue;
    capture_ranges.emplace_back(p.at, p.del);
    if (p.del > kProgressive_paste_min)
      any_big_del = true;
  }
  bool captured = false;
  if (any_big_del && journal_ != nullptr &&
      journal_->payload_spill_available()) {
    if (paste_capture_ready_ && paste_capture_ranges_ == capture_ranges) {
      captured = true;
    } else {
      paste_capture_ready_ = false;
      paste_waiting_capture_ = true;
      paste_waiting_linewise_ = linewise;
      start_paste_capture(capture_ranges);
      return false; // editing is gated; the completion retries this paste
    }
  }
  // Read the replaced text (uncaptured, small) and the pre-edit positions
  // BEFORE any mutation shifts them.
  std::vector<std::string> sel_texts(plans.size());
  if (!captured) {
    for (std::size_t i = 0; i < plans.size(); ++i)
      if (plans[i].del != 0)
        sel_texts[i] =
            doc_.text_in_range(plans[i].at, plans[i].at + plans[i].del);
  }
  std::vector<std::size_t> caret_bytes(active_selections().size());
  std::vector<std::size_t> anchor_bytes(active_selections().size());
  for (std::size_t i = 0; i < active_selections().size(); ++i) {
    caret_bytes[i] = active_selections()[i].caret.byte();
    anchor_bytes[i] = active_selections()[i].anchor.byte();
  }
  paste_ = std::make_unique<Paste_state>();
  // The job belongs to the view that started it, not to whatever pane has
  // focus when a later slice lands.
  stream_view_ = active_view_;
  paste_->cursor_before =
      active_selections().empty() ? doc_.byte_length() : caret_bytes.front();
  // First-frame mutations, largest point first: a lower insert or erase
  // never invalidates a higher plan's point.
  for (std::size_t i = plans.size(); i-- > 0;) {
    if (plans[i].opener)
      doc_.insert(plans[i].at, "\n");
    else if (plans[i].del != 0)
      doc_.erase(plans[i].at, plans[i].del);
  }
  // Net mutation below a byte (openers add one, erases remove `del`).
  const auto shift_below = [&](std::size_t b) {
    std::int64_t shift = 0;
    for (const Plan &p : plans) {
      if (b >= p.at + p.del)
        shift += (p.opener ? 1 : 0) - static_cast<std::int64_t>(p.del);
      else
        break; // at/inside a mutated range: clamp to its start
    }
    return shift;
  };
  paste_->lanes.resize(plans.size());
  for (std::size_t i = 0; i < plans.size(); ++i) {
    Paste_state::Lane &lane = paste_->lanes[i];
    lane.base = static_cast<std::size_t>(
        static_cast<std::int64_t>(plans[i].at) + shift_below(plans[i].at) +
        (plans[i].opener ? 1 : 0));
    lane.del_len = plans[i].del;
    lane.opener = plans[i].opener;
  }
  paste_->lane_of_selection = std::move(plan_of_selection);
  paste_->sel_texts = std::move(sel_texts);
  paste_->captured = captured;
  if (captured) {
    paste_->capture_parts = paste_capture_parts_;
    paste_->capture_counts = paste_capture_counts_;
    paste_capture_parts_.clear();
    paste_capture_counts_.clear();
    paste_capture_ready_ = false;
  }
  // Relocate the selections through the same shift.
  for (std::size_t i = 0; i < active_selections().size(); ++i) {
    place_cursor(
        active_selections()[i].caret, doc_,
        static_cast<std::size_t>(static_cast<std::int64_t>(caret_bytes[i]) +
                                 shift_below(caret_bytes[i])));
    place_cursor(
        active_selections()[i].anchor, doc_,
        static_cast<std::size_t>(static_cast<std::int64_t>(anchor_bytes[i]) +
                                 shift_below(anchor_bytes[i])));
  }
  // Track every selection position incrementally from here on. The BYTE is
  // the authority; line/col ride along only for the lane math below.
  paste_->tracks.reserve(active_selections().size());
  for (const Selection &sel : active_selections()) {
    Paste_state::Selection_track track;
    track.caret.byte = sel.caret.byte();
    track.caret.line = sel.caret.line(doc_);
    track.caret.col = sel.caret.char_col(doc_);
    track.anchor.byte = sel.anchor.byte();
    track.anchor.line = sel.anchor.line(doc_);
    track.anchor.col = sel.anchor.char_col(doc_);
    paste_->tracks.push_back(track);
  }
  // Each lane's insert position, converted ONCE: the probe's derived views
  // name the (line, char col) the paste math needs.
  for (Paste_state::Lane &lane : paste_->lanes) {
    Cursor probe;
    place_cursor(probe, doc_, lane.base);
    lane.end_line = probe.line(doc_);
    lane.end_col = probe.char_col(doc_);
  }
  bulk_.reset(); // a fresh job: reseed the adaptive meter
  for (const history::Text_slot &slot : reg.parts) {
    paste_->record_parts.push_back(slot);
    bulk_.enqueue(slot);
  }
  advance_paste(); // the first slice lands this frame (≤100 ms first paint)
  return true;
}

void Editor::advance_paste() {
  if (read_only_ || paste_ == nullptr)
    return;
  Stream_view_guard view_guard(*this);
  const auto apply = [this](const Chunk_queue::Slice &piece) {
    const std::uint64_t before = bulk_.inserted();
    // Slice shape (newlines / chars / tail) and its bytes. A payload slice
    // is MAPPED (zero copy); inline slices view their source.
    const auto shape_of = [](std::string_view text) {
      const std::size_t nl =
          static_cast<std::size_t>(std::count(text.begin(), text.end(), '\n'));
      const std::size_t last_nl = text.rfind('\n');
      const std::string_view tail =
          last_nl == std::string_view::npos ? text : text.substr(last_nl + 1);
      const auto count_cp = [](std::string_view t) {
        std::size_t n = 0;
        for (const char c : t)
          if ((static_cast<unsigned char>(c) & 0xC0) != 0x80)
            ++n;
        return n;
      };
      const std::array<std::size_t, 3> out{nl, count_cp(text), count_cp(tail)};
      return out;
    };
    std::size_t newlines = 0;
    std::size_t total_chars = 0;
    std::size_t tail_chars = 0;
    std::shared_ptr<const platform::Mapped_file> mapping;
    document::Document::Mapped_scan info;
    bool have_mapping = false;
    std::string materialized; // defensive fallback for an unavailable map
    std::string_view source = piece.text;
    if (piece.is_payload) {
      if (journal_ != nullptr) {
        const auto mapped = journal_->payload_mapping();
        if (mapped && *mapped != nullptr) {
          mapping = *mapped;
          info = document::Document::scan_mapped(
              *mapping, piece.ref.offset + piece.source_offset, piece.take);
          newlines = info.newlines;
          total_chars = info.chars;
          tail_chars = info.chars_after_last;
          have_mapping = true;
        }
      }
      if (!have_mapping) {
        (void)journal_->read_payload_range(
            piece.ref.offset + piece.source_offset, piece.take,
            [&](std::string_view chunk) {
              materialized += chunk;
              return true;
            });
        source = materialized;
      }
    }
    if (!have_mapping) {
      const auto shape = shape_of(source);
      newlines = shape[0];
      total_chars = shape[1];
      tail_chars = shape[2];
    }
    const std::size_t lane_count = paste_->lanes.size();
    std::vector<std::size_t> ats(lane_count);
    std::vector<std::size_t> pre_line(lane_count);
    std::vector<std::size_t> pre_col(lane_count);
    for (std::size_t k = 0; k < lane_count; ++k) {
      // Lane k already holds its own `before` bytes plus one share per
      // lower lane (each landed below it).
      ats[k] = paste_->lanes[k].base + (k + 1) * before;
      pre_line[k] = paste_->lanes[k].end_line;
      pre_col[k] = paste_->lanes[k].end_col;
    }
    // Caret tracking: every selection follows the lane it started in.
    const std::size_t len = piece.take;
    const auto map = [&](Paste_state::Track &track, std::size_t at,
                         std::size_t ins_line, std::size_t ins_col) {
      if (track.byte < at)
        return;
      if (track.byte == at) {
        // at the insert point: land at its new end
        track.line = ins_line + newlines;
        track.col = newlines == 0 ? ins_col + total_chars : tail_chars;
        track.byte += len;
        return;
      }
      // strictly after the insert
      if (newlines == 0) {
        if (track.line == ins_line)
          track.col += total_chars;
      } else {
        if (track.line == ins_line)
          track.col = tail_chars + (track.col - ins_col);
        track.line += newlines;
      }
      track.byte += len;
    };
    // The user outranks the paste: if a selection no longer matches its
    // track (a click, a motion), re-anchor that track to the live position
    // instead of yanking the caret back to the paste point. Bytes compare
    // directly (the authority); a re-anchor re-derives line/col for the
    // lane math — once, for the overridden selection only.
    for (std::size_t i = 0;
         i < active_selections().size() && i < paste_->tracks.size(); ++i) {
      auto &track = paste_->tracks[i];
      if (active_selections()[i].caret.byte() != track.caret.byte) {
        track.caret.byte = active_selections()[i].caret.byte();
        track.caret.line = active_selections()[i].caret.line(doc_);
        track.caret.col = active_selections()[i].caret.char_col(doc_);
      }
      if (active_selections()[i].anchor.byte() != track.anchor.byte) {
        track.anchor.byte = active_selections()[i].anchor.byte();
        track.anchor.line = active_selections()[i].anchor.line(doc_);
        track.anchor.col = active_selections()[i].anchor.char_col(doc_);
      }
      const std::size_t k = paste_->lane_of_selection[i];
      map(track.caret, ats[k], pre_line[k], pre_col[k]);
      map(track.anchor, ats[k], pre_line[k], pre_col[k]);
    }
    for (std::size_t i = 0;
         i < active_selections().size() && i < paste_->tracks.size(); ++i) {
      active_selections()[i].caret.set_byte(paste_->tracks[i].caret.byte);
      active_selections()[i].anchor.set_byte(paste_->tracks[i].anchor.byte);
    }
    // Insert at every lane, HIGHEST first so the lower positions stay
    // valid while the slice is placed.
    for (std::size_t k = lane_count; k-- > 0;) {
      if (have_mapping) {
        doc_.insert_mapped(ats[k], mapping,
                           piece.ref.offset + piece.source_offset, piece.take,
                           pre_line[k], pre_col[k], info);
      } else {
        doc_.insert(ats[k], source, pre_line[k], pre_col[k]);
      }
      paste_->lanes[k].end_line = pre_line[k] + newlines;
      paste_->lanes[k].end_col =
          newlines == 0 ? pre_col[k] + total_chars : tail_chars;
    }
  };
  const bool more = bulk_.drain(apply);
  if (!more)
    finish_paste();
}

void Editor::finish_paste() {
  if (paste_ == nullptr)
    return;
  Stream_view_guard view_guard(*this);
  bool any_change = bulk_.inserted() != 0;
  for (const Paste_state::Lane &lane : paste_->lanes)
    any_change = any_change || lane.del_len != 0 || lane.opener;
  // One undo step assembled ONCE, citing the register's payload entries:
  // the pasted bytes are already in the store, so the record is
  // metadata-sized and closing costs nothing (no close-time spill).
  if (journal_ != nullptr && any_change) {
    history::Transaction txn;
    txn.cursor_before = paste_->cursor_before;
    txn.cursor_after = primary().caret.byte();
    txn.tag = "paste";
    txn.timestamp = history::now_ms();
    std::uint64_t parts_total = 0;
    for (const history::Text_slot &slot : paste_->record_parts)
      parts_total += history::slot_length(slot);
    // Lanes ASCENDING with a folded delta (the apply_edits convention):
    // forward replay lands lane by lane, and reverse replay undoes the
    // highest lane first, so only offsets ABOVE the pending changes move
    // and every stored offset stays exact in both directions.
    std::uint64_t delta = 0;
    std::size_t capture_cursor = 0; // captured range index
    std::size_t part_cursor = 0;    // flattened captured slot index
    for (std::size_t k = 0; k < paste_->lanes.size(); ++k) {
      const Paste_state::Lane &lane = paste_->lanes[k];
      const std::uint64_t at = lane.base + delta;
      if (lane.opener) {
        history::Change change;
        change.offset = static_cast<std::size_t>(at - 1);
        change.ins_text = std::string("\n");
        txn.changes.push_back(std::move(change));
      }
      if (lane.del_len != 0) {
        if (paste_->captured) {
          const std::size_t count = paste_->capture_counts[capture_cursor++];
          for (std::size_t j = 0; j < count; ++j) {
            history::Change change;
            change.offset = static_cast<std::size_t>(at);
            change.del_text = paste_->capture_parts[part_cursor++];
            txn.changes.push_back(std::move(change));
          }
        } else {
          history::Change change;
          change.offset = static_cast<std::size_t>(at);
          change.del_text = std::move(paste_->sel_texts[k]);
          txn.changes.push_back(std::move(change));
        }
      }
      std::uint64_t off = at;
      for (const history::Text_slot &slot : paste_->record_parts) {
        history::Change change;
        change.offset = static_cast<std::size_t>(off);
        change.ins_text = slot;
        txn.changes.push_back(std::move(change));
        off += history::slot_length(slot);
      }
      // `lane.base` already folds the first-frame mutations (openers and
      // erased selections) of every lane BELOW it, so the folded delta only
      // carries the pasted bytes of those lanes.
      delta += parts_total;
    }
    journal_->record(std::move(txn));
    journal_->flush_buffers();
  }
  paste_capture_parts_.clear();
  paste_capture_counts_.clear();
  paste_->capture_parts.clear();
  paste_->capture_counts.clear();
  paste_.reset();
  stream_view_.reset();
}

bool Editor::paste_parts(bool linewise) {
  if (read_only_)
    return false;
  // The small-register paths: line-wise materializes once (its
  // per-selection placement needs the whole payload), char-wise streams
  // the parts through on_text_input.
  if (linewise) {
    const std::string text = register_text(0);
    return paste_after(text);
  }
  const Register &reg = registers_[0];
  close_group();
  if (reg.parts.empty())
    return false;
  pending_tag_ = "paste";
  for (const history::Text_slot &slot : reg.parts) {
    if (const std::string *text = inline_text(slot)) {
      if (!text->empty())
        (void)on_text_input(*text);
      continue;
    }
    if (*history::payload_of(slot) == kPending_ref)
      continue; // a streaming job will fill this part
    const history::Payload_ref &ref = *history::payload_of(slot);
    auto got = journal_->read_payload(ref, [&](std::string_view chunk) {
      (void)on_text_input(chunk);
      return true;
    });
    if (!got)
      log_.warning("paste payload read failed: {}", got.error().detail);
  }
  pending_tag_.clear();
  close_group();
  return true;
}

int Editor::paste_percent() const {
  return paste_ == nullptr ? -1 : bulk_.percent();
}

std::uint64_t Editor::paste_pending() const {
  return paste_ == nullptr ? 0 : bulk_.pending();
}

std::uint64_t Editor::paste_total() const {
  return paste_ == nullptr ? 0 : bulk_.total();
}

std::optional<Editor::Pending_edit_info> Editor::pending_edit_info() const {
  if (pending_jobs_.empty())
    return std::nullopt;
  const Pending_edit_job &job = *pending_jobs_.front();
  // A streamed yank fills a register only; a paste capture streams the
  // replaced selection. Neither is a cut, so neither gets the completion.
  return Pending_edit_info{job.total, !job.register_only && !job.paste_capture};
}

std::uint64_t Editor::history_replay_bytes() const {
  // 0 when no replay owns the pipeline (the completion tracker samples the
  // byte total only while a job is active).
  return history_replay_active_ ? bulk_.total() : 0;
}

std::optional<std::string> Editor::yank_selection() {
  close_group(); // a copy is a cursor-adjacent action, not a typing burst
  // Per-selection ranges and total: the stream-or-inline decision needs
  // them before anything materializes.
  std::vector<std::pair<std::size_t, std::size_t>> ranges;
  std::uint64_t total = 0;
  for (const Selection &sel : active_selections()) {
    const auto [first, second] = sel.range(doc_);
    if (second > first) {
      ranges.emplace_back(first, second - first);
      total += second - first;
    }
  }
  const bool linewise =
      std::any_of(active_selections().begin(), active_selections().end(),
                  [](const Selection &sel) { return sel.linewise; });
  if (journal_ != nullptr && journal_->payload_spill_available() &&
      total > history::kInline_payload_max) {
    // Streamed yank: the snapshot + worker from the cut path, minus the
    // record — the completion fills the register parts.
    auto job = std::make_unique<Pending_edit_job>();
    job->register_only = true;
    job->snapshot = doc_.snapshot();
    for (const auto &[start, length] : ranges) {
      job->runs.push_back(Pending_run{start, length});
      job->total += length;
    }
    for (std::size_t i = 0; i < job->runs.size(); ++i)
      job->register_parts.push_back(history::Text_slot{kPending_ref});
    job->register_linewise = linewise;
    job->register_index = 1; // the yank register; unnamed mirrors it
    adopt_pending_job(std::move(job));
    return std::nullopt; // nothing to mirror (sync stays off for these)
  }
  auto text = copy_selection();
  if (!text)
    return std::nullopt;
  write_yank_register(std::move(*text), linewise);
  return copy_selection();
}

void Editor::write_yank_register_parts(std::vector<history::Text_slot> parts,
                                       bool linewise) {
  const Register reg{std::move(parts), linewise};
  registers_[1] = reg;
  registers_[0] = reg;
}

void Editor::apply_edits(std::vector<Edit_intent> intents, std::string_view tag,
                         bool mergeable) {
  // Defensive latch: every command funnel ends here, so no future entry
  // point can slip a mutation past the read-only buffer.
  if (read_only_)
    return;
  if (intents.empty())
    return;
  if (!mergeable)
    close_group();
  // Ascending order keeps every pending offset valid while the document
  // shifts: each intent's start refers to the pre-edit text, and `delta`
  // folds in the changes already made below it. The journal stores the
  // changes in this same (application) order.
  std::stable_sort(intents.begin(), intents.end(),
                   [](const Edit_intent &a, const Edit_intent &b) {
                     return a.start < b.start;
                   });
  // Overlapping edits collapse into one replacement of their union before
  // the shift math. Overlap is reachable: two carets on the same line both
  // marked linewise share the whole-line span, and a caret can sit inside
  // another selection. Applying such intents independently would shift the
  // later start by the earlier delta and erase the wrong bytes. Each intent
  // keeps its caret offset relative to its own start, so typing lands after
  // the inserted text while a linewise paste still lands at the run start.
  struct Run {
    std::size_t start = 0;
    std::size_t end = 0;
    std::string ins;
    std::vector<std::pair<std::size_t, std::ptrdiff_t>> carets; // index, rel
  };
  std::vector<Run> runs;
  runs.reserve(intents.size());
  for (Edit_intent &intent : intents) {
    const std::size_t end = intent.start + intent.del_len;
    const std::ptrdiff_t rel = static_cast<std::ptrdiff_t>(intent.caret) -
                               static_cast<std::ptrdiff_t>(intent.start);
    if (!runs.empty() && intent.start < runs.back().end) {
      Run &run = runs.back();
      run.end = std::max(run.end, end);
      // One action carries one inserted text; overlapping members agree by
      // construction (typing/paste pass the same string). If a future
      // per-cursor text API breaks that contract, keep the first and make
      // the breach observable instead of silently dropping text.
      if (run.ins.empty() && !intent.ins.empty()) {
        run.ins = std::move(intent.ins);
      } else if (!run.ins.empty() && !intent.ins.empty() &&
                 run.ins != intent.ins) {
        static bool warned = false;
        if (!warned) {
          warned = true;
          log_.warning(
              "[editor] overlapping edits carry different insert text; "
              "keeping the first");
        }
      }
      run.carets.emplace_back(intent.index, rel);
      continue;
    }
    Run run;
    run.start = intent.start;
    run.end = end;
    run.ins = std::move(intent.ins);
    run.carets.emplace_back(intent.index, rel);
    runs.push_back(std::move(run));
  }
  begin_record(tag);
  std::vector<std::size_t> carets(active_selections().size(), Selection::npos);
  // The register hook runs only for explicit deletes ("delete" tag); the
  // runs apply in ascending order, so the parts line up in document
  // order. Runs above the inline cap stream into the journal's payload
  // store BEHIND a worker: the UI thread mutates immediately (the
  // viewport reflects the edit in the same frame), the reference lands
  // in the change and the register as a SENTINEL, and the completion
  // handler rewrites the sentinels with the real references before the
  // record assembles. The snapshot is taken before the first mutation so
  // the worker reads the doomed bytes off the immutable copy.
  const bool registers_delete = tag == "delete";
  const bool spill_available =
      journal_ != nullptr && journal_->payload_spill_available();
  std::vector<history::Text_slot> deleted_parts;
  bool any_streamed = false;
  std::unique_ptr<Pending_edit_job> job;
  std::ptrdiff_t delta = 0;
  // Pre-pass: which runs stream, at what (delta-folded) offsets — the
  // snapshot must be captured before the first mutation.
  std::vector<Pending_run> pending_runs;
  if (registers_delete && spill_available) {
    std::ptrdiff_t walk = 0;
    for (const Run &run : runs) {
      const std::size_t run_at =
          static_cast<std::size_t>(std::max<std::ptrdiff_t>(
              static_cast<std::ptrdiff_t>(run.start) + walk, 0));
      const std::size_t run_removed = std::min<std::uint64_t>(
          run.end - run.start,
          doc_.byte_length() -
              std::min<std::size_t>(run_at, doc_.byte_length()));
      if (run_removed > history::kInline_payload_max)
        pending_runs.push_back(Pending_run{run.start, run.end - run.start});
      walk += static_cast<std::ptrdiff_t>(run.ins.size()) -
              static_cast<std::ptrdiff_t>(run_removed);
    }
    if (!pending_runs.empty()) {
      job = std::make_unique<Pending_edit_job>();
      job->runs = pending_runs;
      job->snapshot = doc_.snapshot();
      for (const Pending_run &run : job->runs)
        job->total += run.removed;
    }
  }
  for (Run &run : runs) {
    const std::size_t length = doc_.byte_length();
    const std::ptrdiff_t shifted =
        static_cast<std::ptrdiff_t>(run.start) + delta;
    const std::size_t at =
        shifted < 0 ? 0 : std::min(static_cast<std::size_t>(shifted), length);
    const std::size_t inserted = run.ins.size();
    const std::size_t removed = std::min(run.end - run.start, length - at);
    for (const auto &[index, rel] : run.carets) {
      const std::ptrdiff_t final =
          static_cast<std::ptrdiff_t>(run.start) + rel + delta;
      carets[index] = final < 0 ? 0 : static_cast<std::size_t>(final);
    }
    // Background path: sentinel change + sentinel register part; the
    // mutation lands this frame, the bytes stream behind the worker.
    if (registers_delete && removed > history::kInline_payload_max &&
        spill_available && job != nullptr) {
      any_streamed = true;
      history::Change sentinel;
      sentinel.offset = at;
      sentinel.del_text = kPending_ref;
      sentinel.ins_text = std::move(run.ins);
      group_.txn.changes.push_back(std::move(sentinel));
      deleted_parts.push_back(history::Text_slot{kPending_ref});
      if (removed != 0)
        doc_.erase(at, removed);
      if (inserted != 0)
        doc_.insert(at, run.ins);
      delta += static_cast<std::ptrdiff_t>(inserted) -
               static_cast<std::ptrdiff_t>(removed);
      continue;
    }
    std::string deleted;
    if (removed != 0) {
      deleted = doc_.text_in_range(at, at + removed);
      if (registers_delete) {
        // register parts COPY here; the string must survive for the
        // journal change below
        if (auto *tail = deleted_parts.empty()
                             ? nullptr
                             : std::get_if<std::string>(&deleted_parts.back()))
          tail->append(deleted); // merge adjacent inline runs
        else
          deleted_parts.push_back(history::Text_slot{deleted});
      }
    }
    if (removed != 0)
      doc_.erase(at, removed);
    if (inserted != 0)
      doc_.insert(at, run.ins);
    push_change(at, std::move(deleted), std::move(run.ins));
    delta += static_cast<std::ptrdiff_t>(inserted) -
             static_cast<std::ptrdiff_t>(removed);
  }
  if (registers_delete && !deleted_parts.empty()) {
    // a streamed run is treated as line-wise (conservative: huge deletes
    // are nearly always line-shaped; the exact scan would re-read the
    // payload), inline parts scan their own bytes
    const bool linewise =
        any_streamed ||
        std::any_of(deleted_parts.begin(), deleted_parts.end(),
                    [](const history::Text_slot &slot) {
                      const std::string *text = inline_text(slot);
                      return text != nullptr &&
                             text->find('\n') != std::string::npos;
                    });
    if (job != nullptr) {
      job->register_parts = deleted_parts; // copy: sentinels + small inlines
      job->register_linewise = linewise;
      job->register_index = linewise ? 2 : 11;
    }
    write_delete_register_parts(std::move(deleted_parts), linewise);
  }
  if (job != nullptr)
    adopt_pending_job(std::move(job));
  const std::size_t length = doc_.byte_length();
  for (std::size_t i = 0; i < active_selections().size(); ++i) {
    Selection &sel = active_selections()[i];
    const std::size_t at =
        carets[i] == Selection::npos ? sel.caret.byte() : carets[i];
    // clamp-only write-back (no boundary snap): the remap's carets are
    // exact — a snap here could silently move a legal position.
    sel.caret.set_byte(std::min(at, length));
    collapse(sel);
  }
  dedupe_selections();
  if (!mergeable)
    close_group();
}

bool Editor::group_expired(std::uint64_t now) const {
  return group_.open && merge_window_ms_ != 0 &&
         now - group_.txn.timestamp > merge_window_ms_;
}

void Editor::flush_idle_history(std::uint64_t now) {
  if (group_expired(now) && group_.txn.tag != "paste")
    close_group(/*boundary=*/false);
}

void Editor::end_typing_run() { close_group(/*boundary=*/true); }

void Editor::close_group(bool boundary) {
  // A real user action ends the typing run even when no group is open
  // (the last burst was already sealed by the idle tick).
  if (boundary)
    typing_continues_ = false;
  if (!group_.open)
    return;
  group_.open = false; // an open burst counts as away from the save point
  if (!journal_ || group_.txn.changes.empty()) {
    group_ = Group{};
    return;
  }
  const bool typing = group_.txn.tag == "typing" || group_.txn.tag == "typing+";
  group_.txn.cursor_after = primary().caret.byte();
  if (has_pending_edit_job()) {
    // A background job is still streaming the doomed bytes of an earlier
    // edit: this record must land AFTER that job's own record, so it
    // defers into the running job's bucket (H4) and the completion
    // handler records the bucket in order.
    pending_jobs_.front()->deferred.push_back(std::move(group_.txn));
  } else {
    journal_->record(std::move(group_.txn)); // one WAL record per user action
    // the journal batches appends; a closed user action must still reach
    // the OS now (process-crash durability), without the cost of an fsync
    journal_->flush_buffers();
  }
  typing_continues_ = !boundary && typing;
  group_ = Group{};
}

namespace {

// One history-replay step as a bulk source: the journal's resumable apply
// meters the bytes, and the head commit is deferred to finish() so a
// mid-replay tick leaves the journal's head untouched (the crash window).
// Owns its Replay BY VALUE and holds journal/doc references — never an
// Editor pointer — so a popped step can never dangle.
class Replay_step final : public Chunk_queue::Step {
public:
  Replay_step(history::UndoJournal &journal, document::Document &doc,
              history::UndoJournal::Replay replay)
      : journal_(journal), doc_(doc), replay_(std::move(replay)) {}

  std::uint64_t advance(std::uint64_t budget, bool &complete) override {
    const std::uint64_t before = replay_.done;
    complete = journal_.apply_step(replay_, doc_, budget);
    return replay_.done - before;
  }

  void finish() override {
    journal_.commit(replay_); // HEAD_MOVE lands only after the last byte
    journal_.flush_buffers();
  }

private:
  history::UndoJournal &journal_;
  document::Document &doc_;
  history::UndoJournal::Replay replay_;
};

} // namespace

bool Editor::undo() {
  // A read-only buffer never journals an edit; a journal attached before
  // the latch was set must not rewrite the bytes either.
  if (read_only_)
    return false;
  if (!bulk_.empty() || has_pending_edit_job()) {
    queued_undo_ = true;
    return false;
  }
  close_group();
  if (!journal_ || !journal_->can_undo())
    return false;
  // The idle WAL flush splits a typing run into adjacent records; undo
  // walks back over the whole run so one pause never costs two undos.
  std::uint64_t first = journal_->head_seq();
  auto info = journal_->entry(first);
  if (!info)
    return false;
  std::size_t steps = 1;
  while (info->tag == "typing+" && info->parent_seq != 0) {
    auto parent = journal_->entry(info->parent_seq);
    if (!parent || (parent->tag != "typing" && parent->tag != "typing+"))
      break;
    info = std::move(*parent);
    ++steps;
  }
  const std::size_t cursor_before = info->cursor_before;
  auto chain = journal_->prepare_undo_chain(steps);
  std::uint64_t total = 0;
  std::deque<history::UndoJournal::Replay> replays(chain.begin(), chain.end());
  for (const auto &replay : replays)
    total += replay.total;
  if (total <= kSmall_replay_bytes) {
    for (auto &replay : replays) {
      (void)journal_->apply_step(replay, doc_, UINT64_MAX);
      journal_->commit(replay);
    }
    journal_->flush_buffers();
    drop_extras();
    if (std::getenv("OTTER_DEBUG_EVENTS") != nullptr) {
      fprintf(stderr, "[undo-sync] steps=%zu cursor_before=%zu len=%zu\n",
              steps, cursor_before, doc_.byte_length());
      for (const auto &replay : replays)
        for (const auto &c : replay.txn.changes)
          fprintf(stderr, "  change off=%zu del=%zu ins=%zu\n", c.offset,
                  history::slot_length(c.del_text),
                  history::slot_length(c.ins_text));
    }
    place_cursor(primary().caret, doc_, cursor_before);
    collapse(primary());
    return true;
  }
  bulk_.reset();
  for (history::UndoJournal::Replay &replay : replays) {
    const std::uint64_t bytes = replay.total;
    bulk_.enqueue(
        std::make_unique<Replay_step>(*journal_, doc_, std::move(replay)),
        bytes);
  }
  history_replay_redo_ = false;
  history_cursor_before_ = cursor_before;
  history_replay_active_ = true;
  stream_view_ = active_view_;
  advance_history_replay();
  return true;
}

bool Editor::redo() {
  if (read_only_)
    return false;
  if (!bulk_.empty() || has_pending_edit_job()) {
    queued_redo_ = true;
    return false;
  }
  close_group();
  if (!journal_ || !journal_->can_redo())
    return false;
  auto chain = journal_->prepare_redo_chain();
  if (chain.empty())
    return false;
  std::uint64_t total = 0;
  for (const auto &replay : chain)
    total += replay.total;
  std::deque<history::UndoJournal::Replay> replays(chain.begin(), chain.end());
  const std::size_t cursor_after = replays.back().cursor_after;
  if (total <= kSmall_replay_bytes) {
    for (auto &replay : replays) {
      (void)journal_->apply_step(replay, doc_, UINT64_MAX);
      journal_->commit(replay);
    }
    journal_->flush_buffers();
    drop_extras();
    place_cursor(primary().caret, doc_, cursor_after);
    collapse(primary());
    return true;
  }
  bulk_.reset();
  for (history::UndoJournal::Replay &replay : replays) {
    const std::uint64_t bytes = replay.total;
    bulk_.enqueue(
        std::make_unique<Replay_step>(*journal_, doc_, std::move(replay)),
        bytes);
  }
  history_cursor_after_ = cursor_after;
  history_replay_redo_ = true;
  history_replay_active_ = true;
  stream_view_ = active_view_;
  advance_history_replay();
  return true;
}

std::string Editor::debug_memory() const {
  const auto st = doc_.rope_stats();
  char buf[512];
  std::snprintf(
      buf, sizeof buf,
      "doc=%.1fMiB nodes=%zu depth=%zu leaves(mapped=%zu %.1fMiB, heap=%zu "
      "%.1fMiB cap=%.1fMiB) sels=%zu",
      doc_.byte_length() / 1048576.0, st.nodes, st.max_depth, st.mapped_leaves,
      st.mapped_bytes / 1048576.0, st.heap_leaves, st.heap_bytes / 1048576.0,
      st.heap_capacity / 1048576.0, active_selections().size());
  std::string out = buf;
  if (journal_) {
    std::snprintf(buf, sizeof buf, " journal(entries=%zu payload=%.1fMiB)",
                  journal_->entry_count(),
                  journal_->payload_bytes() / 1048576.0);
    out += buf;
  }
  const Register &reg = unnamed_register();
  std::uint64_t reg_bytes = 0;
  for (const auto &part : reg.parts)
    reg_bytes += history::slot_length(part);
  std::snprintf(buf, sizeof buf, " register(parts=%zu %.1fMiB)",
                reg.parts.size(), reg_bytes / 1048576.0);
  out += buf;
  if (paste_) {
    std::size_t replaced = 0;
    for (const std::string &text : paste_->sel_texts)
      replaced += text.size();
    std::snprintf(
        buf, sizeof buf,
        " paste(pending=%.1fMiB sel_text=%.1fMiB parts=%zu lanes=%zu)",
        bulk_.pending() / 1048576.0, replaced / 1048576.0,
        paste_->record_parts.size(), paste_->lanes.size());
    out += buf;
  }
  return out;
}

int Editor::history_replay_percent() const {
  if (!history_replay_active_)
    return -1;
  return bulk_.percent();
}

void Editor::advance_history_replay() {
  if (!history_replay_active_)
    return;
  Stream_view_guard view_guard(*this);
  // One frame through the shared bulk meter: the same ~12 ms work slot and
  // adaptive budget the paste uses. Insert sources never appear here, so
  // the sink stays empty; each Replay_step's finish() commits its head.
  const bool more = bulk_.drain([](const Chunk_queue::Slice &) {});
  if (more)
    return;
  history_replay_active_ = false;
  // completion: the same post-steps a synchronous undo runs
  drop_extras();
  if (history_replay_redo_)
    place_cursor(primary().caret, doc_, history_cursor_after_);
  else
    place_cursor(primary().caret, doc_, history_cursor_before_);
  // The shrink window is over: converge the ANCHOR too. place_cursor above
  // re-clamps the caret; the anchor kept its pre-replay byte and may sit
  // past the shrunken EOF (the derive-side clamp in Cursor::line/char_col
  // carries the frames in between; this closes the window for storage).
  place_cursor(primary().anchor, doc_, primary().anchor.byte());
  collapse(primary());
  stream_view_.reset();
}

// -- helpers -----------------------------------------------------------------

// -- background streaming jobs -----------------------------------------------

void Editor::adopt_pending_job(std::unique_ptr<Pending_edit_job> job) {
  const bool was_empty = pending_jobs_.empty();
  pending_jobs_.push_back(std::move(job));
  if (was_empty)
    start_pending_worker(*pending_jobs_.front()); // only the front job runs
}

void Editor::start_paste_capture(
    const std::vector<std::pair<std::size_t, std::size_t>> &ranges) {
  auto job = std::make_unique<Pending_edit_job>();
  job->paste_capture = true;
  job->snapshot = doc_.snapshot();
  paste_capture_ranges_.clear();
  for (const auto &[start, len] : ranges) {
    if (len == 0)
      continue;
    job->runs.push_back(Pending_run{start, len});
    job->total += len;
    job->register_parts.push_back(history::Text_slot{kPending_ref});
    paste_capture_ranges_.emplace_back(start, len);
  }
  job->register_linewise = false;
  job->register_index = 0; // completion consumes the parts directly
  paste_capture_ready_ = false;
  paste_capture_parts_.clear();
  paste_capture_counts_.clear();
  adopt_pending_job(std::move(job));
}

void Editor::start_pending_worker(Pending_edit_job &job) {
  auto *raw = &job;
  auto *journal = journal_.get();
  job.thread = std::jthread([raw, journal](std::stop_token stop) {
    // Only store + snapshot access here: no Document, no Editor. The
    // journal pointer reaches the store through reserve/write_window,
    // whose per-call locks make those crossings safe (a window write
    // pins the store for microseconds, never for a whole run).
    try {
      std::vector<std::vector<history::Payload_ref>> refs(raw->runs.size());
      for (std::size_t i = 0; i < raw->runs.size(); ++i) {
        std::uint64_t done = 0;
        while (done < raw->runs[i].removed) {
          if (stop.stop_requested())
            throw std::runtime_error("cancelled");
          const std::uint64_t seg =
              std::min<std::uint64_t>(raw->runs[i].removed - done, 1u << 30);
          const std::uint64_t base =
              static_cast<std::uint64_t>(raw->runs[i].start) + done;
          auto ref = journal->reserve_payload(seg);
          if (!ref)
            throw std::runtime_error(ref.error().detail);
          refs[i].push_back(*ref);
          // Window writes take the store lock briefly each; readers and
          // register spills interleave freely between windows.
          std::uint64_t wdone = 0;
          while (wdone < seg) {
            if (stop.stop_requested())
              throw std::runtime_error("cancelled");
            constexpr std::uint64_t kWindow = 1u << 20;
            const std::uint64_t take = std::min(kWindow, seg - wdone);
            std::string window;
            // window offset is SEGMENT-LOCAL: `done` counts finished
            // segments, `wdone` this segment's written bytes
            (void)document::for_each_snapshot_bytes(raw->snapshot, base + wdone,
                                                    base + wdone + take,
                                                    [&](std::string_view w) {
                                                      window += w;
                                                      return true;
                                                    });
            if (auto put =
                    journal->write_payload_window(ref->offset + wdone, window);
                !put)
              throw std::runtime_error(put.error().detail);
            done += take;
            wdone += take;
            raw->progress.fetch_add(take, std::memory_order_relaxed);
          }
        }
      }
      std::lock_guard<std::mutex> guard(raw->outcome_mutex);
      raw->refs = std::move(refs);
      raw->failed = false;
    } catch (const std::exception &error) {
      std::lock_guard<std::mutex> guard(raw->outcome_mutex);
      raw->failed = true;
      log_.warning("background stream failed: {}", error.what());
    }
    raw->done.store(true, std::memory_order_release);
  });
}

void Editor::service_pending_edits() {
  while (!pending_jobs_.empty() && pending_jobs_.front()->done.load()) {
    Pending_edit_job &job = *pending_jobs_.front();
    if (job.thread.joinable())
      job.thread.join();
    std::vector<std::vector<history::Payload_ref>> refs;
    bool failed = false;
    {
      std::lock_guard<std::mutex> guard(job.outcome_mutex);
      refs = std::move(job.refs);
      failed = job.failed;
    }
    // Expand sentinels: each sentinel change grows into one change per
    // ref (same offsets — forward replay erases at the same point twice,
    // reverse replay re-inserts in reverse order, both restore the exact
    // bytes). The run cursor walks discovery order; register parts get
    // the same sequential treatment.
    std::size_t run_cursor = 0;
    for (history::Transaction &txn : job.deferred) {
      for (std::size_t i = 0; i < txn.changes.size();) {
        const auto *pending = history::payload_of(txn.changes[i].del_text);
        if (pending == nullptr || !(*pending == kPending_ref)) {
          ++i;
          continue;
        }
        const Pending_run &run = job.runs[run_cursor++];
        txn.changes.erase(txn.changes.begin() + static_cast<long>(i));
        std::size_t inserted_count = 0;
        if (failed) {
          // inline fallback: the snapshot still holds the bytes
          std::string text;
          (void)document::for_each_snapshot_bytes(job.snapshot, run.start,
                                                  run.start + run.removed,
                                                  [&](std::string_view w) {
                                                    text += w;
                                                    return true;
                                                  });
          history::Change change;
          change.offset = run.start; // snapshot coords = the doc's offsets
          change.del_text = std::move(text);
          txn.changes.insert(txn.changes.begin() + static_cast<long>(i),
                             std::move(change));
          inserted_count = 1;
        } else {
          for (const history::Payload_ref &ref : refs[run_cursor - 1]) {
            history::Change change;
            change.offset = run.start; // pre-edit offset; replay-safe
            change.del_text = ref;
            txn.changes.insert(txn.changes.begin() +
                                   static_cast<long>(i + inserted_count),
                               std::move(change));
            ++inserted_count;
          }
        }
        i += inserted_count;
      }
    }
    // Rewrite the register's sentinel parts with the real references.
    std::size_t part_cursor = 0;
    const auto resolve_parts = [&](std::vector<history::Text_slot> &parts) {
      std::vector<history::Text_slot> out;
      out.reserve(parts.size() + 8);
      std::size_t cursor = 0;
      for (history::Text_slot &slot : parts) {
        const auto *pending = history::payload_of(slot);
        if (pending == nullptr || !(*pending == kPending_ref)) {
          out.push_back(std::move(slot));
          continue;
        }
        if (failed) {
          std::string text;
          const Pending_run &run = job.runs[cursor];
          (void)document::for_each_snapshot_bytes(job.snapshot, run.start,
                                                  run.start + run.removed,
                                                  [&](std::string_view w) {
                                                    text += w;
                                                    return true;
                                                  });
          out.push_back(std::move(text));
        } else {
          for (const history::Payload_ref &ref : refs[cursor])
            out.push_back(history::Text_slot{ref});
        }
        ++cursor;
      }
      parts = std::move(out);
    };
    if (job.paste_capture) {
      // Resolve per captured range so the lane boundaries stay known.
      std::vector<history::Text_slot> flat;
      std::vector<std::size_t> counts;
      for (std::size_t r = 0; r < job.runs.size(); ++r) {
        std::size_t n = 0;
        if (failed) {
          std::string text;
          const Pending_run &run = job.runs[r];
          (void)document::for_each_snapshot_bytes(job.snapshot, run.start,
                                                  run.start + run.removed,
                                                  [&](std::string_view w) {
                                                    text += w;
                                                    return true;
                                                  });
          flat.push_back(std::move(text));
          n = 1;
        } else {
          for (const history::Payload_ref &ref : refs[r]) {
            flat.push_back(history::Text_slot{ref});
            ++n;
          }
        }
        counts.push_back(n);
      }
      paste_capture_parts_ = std::move(flat);
      paste_capture_counts_ = std::move(counts);
      paste_capture_ready_ = true;
    } else if (job.register_only) {
      // A streamed YANK: the worker produced the references and the
      // registers were left empty for it. Install them now (this is the
      // only place they can land — nothing else calls
      // write_yank_register_parts, so a >1 MiB copy used to paste nothing).
      std::vector<history::Text_slot> parts = std::move(job.register_parts);
      resolve_parts(parts);
      write_yank_register_parts(std::move(parts), job.register_linewise);
    } else {
      resolve_parts(registers_[job.register_index].parts);
      resolve_parts(registers_[0].parts);
    }
    const bool retry_paste = job.paste_capture && paste_waiting_capture_;
    // Record the bucket in order: the cut's own record first, then every
    // txn sealed while the job ran.
    for (history::Transaction &txn : job.deferred)
      (void)journal_->record(std::move(txn));
    journal_->flush_buffers();
    pending_jobs_.pop_front();
    if (!pending_jobs_.empty() && !pending_jobs_.front()->thread.joinable())
      start_pending_worker(*pending_jobs_.front());
    if (retry_paste) {
      paste_waiting_capture_ = false;
      const bool lw = paste_waiting_linewise_;
      paste_waiting_linewise_ = false;
      (void)begin_paste(lw); // the capture is ready: the paste proceeds
    }
  }
  // Queued history ops run once the queue is fully drained.
  if (pending_jobs_.empty()) {
    if (queued_undo_) {
      queued_undo_ = false;
      (void)undo();
    }
    if (queued_redo_) {
      queued_redo_ = false;
      (void)redo();
    }
  }
}

void Editor::stop_pending_edits() {
  while (!pending_jobs_.empty()) {
    Pending_edit_job &job = *pending_jobs_.front();
    if (job.thread.joinable()) {
      job.thread.request_stop();
      job.thread.join();
    }
    pending_jobs_.pop_front();
  }
  queued_undo_ = queued_redo_ = false;
}

void Editor::wait_pending_edits() {
  while (has_pending_edit_job()) {
    service_pending_edits();
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  service_pending_edits(); // run queued undo/redo at the end
}

int Editor::pending_edit_percent() const {
  if (pending_jobs_.empty())
    return -1;
  const Pending_edit_job &job = *pending_jobs_.front();
  if (job.total == 0)
    return 100;
  const auto progress = job.progress.load(std::memory_order_relaxed);
  return static_cast<int>(
      std::min<std::uint64_t>(100, progress * 100 / job.total));
}

std::size_t Editor::snap_boundary(std::size_t byte) const {
  return snap_to_boundary(doc_, byte);
}

std::pair<std::size_t, std::size_t>
Editor::word_span_at(std::size_t byte) const {
  // A line can be gigabytes long: materialize only a bounded window around
  // the clicked byte and stop the run at the window's newline boundaries.
  // For a normal line the window covers the whole line and the result is
  // identical to scanning line_at().
  constexpr std::size_t kWindow = 4096;
  const std::size_t length = doc_.byte_length();
  if (length == 0)
    return {byte, byte};
  const std::size_t at = std::min(byte, length);
  const std::size_t start = at > kWindow ? at - kWindow : 0;
  const std::size_t end = std::min(length, at + kWindow);
  const std::string text = doc_.text_in_range(start, end);
  if (text.empty())
    return {byte, byte};
  // A click at EOF after a trailing newline lands on the empty last line:
  // there is no run to build. Clamping onto the '\n' would walk back into
  // the previous line's last word, so return an empty span instead.
  if (at == length && text.back() == '\n')
    return {length, length};
  // Position inside the window; the historical col clamp puts a byte at
  // EOF onto the last byte.
  std::size_t i = std::min(at - start, text.size() - 1);
  // Clip the run to the line containing the byte (the window can include
  // the neighboring lines; '\n' is not part of a word run).
  std::size_t line_start = i;
  while (line_start > 0 && text[line_start - 1] != '\n')
    --line_start;
  std::size_t line_end = i;
  while (line_end < text.size() && text[line_end] != '\n')
    ++line_end;
  if (line_start == line_end)
    return {start + i, start + i}; // empty line: no run
  if (i >= line_end)
    i = line_end - 1; // the '\n' position belongs to this line's last char
  // start on a lead byte even if the offset fell mid-character
  while (i > line_start && is_continuation(static_cast<unsigned char>(text[i])))
    --i;
  const Char_class cls = classify(static_cast<unsigned char>(text[i]));
  std::size_t b = i;
  std::size_t e = i + 1;
  while (e < line_end && classify(static_cast<unsigned char>(text[e])) == cls)
    ++e;
  while (b > line_start &&
         classify(static_cast<unsigned char>(text[b - 1])) == cls)
    --b;
  return {start + b, start + e};
}

} // namespace otter::editor

// Cursor/editing layer on top of otter::document.

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "document/document.h"
#include "history/error.h"
#include "history/transaction.h"

namespace otter::history {
class UndoJournal;
}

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

// Editor snapshot for display surfaces (status bar now, the Lua facade
// later): caret position plus the document shape. Extending this means
// adding fields, not new accessors.
struct Editor_state {
  std::size_t cursor_line = 0;
  std::size_t cursor_char_col = 0;
  std::size_t line_count = 1;
};

class Editor {
public:
  explicit Editor(document::Document &doc);
  ~Editor();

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

  // -- modal command surface -------------------------------------------------
  // The primitives behind the keymap's default bindings (w/b, gg/G, dd,
  // ctrl-k, ...). Motions take extend like on_key_action; mutations are
  // standalone undo groups.

  // Vim w/b/e: word starts, and word ends (the char BEFORE the next
  // separator run). Word runs follow the double-click classifier;
  // newlines count as separators.
  bool move_word_forward(bool extend = false);
  bool move_word_backward(bool extend = false);
  bool move_word_end(bool extend = false);
  bool move_doc_start(bool extend = false);
  bool move_doc_end(bool extend = false);

  // ^: first non-blank of the line (col 0 on an all-blank line).
  bool move_line_smart_start(bool extend = false);
  // P: paste char-wise before the caret / line-wise a line above
  // (the mirror of paste_after; line-wise text still rides its start).
  bool paste_before(std::string_view text);
  // Paste at the caret as one standalone undo step (the clipboard
  // command): trailing newlines are ordinary characters here, unlike
  // paste_before/paste_after which read them as line-wise text.
  bool paste(std::string_view text);
  // J: join the next line into this one (the newline and its leading
  // blanks go; one space separates the halves unless one side ends/starts
  // with blank). A final-line join is a no-op.
  bool join_lines();
  // X's mark: the char before the caret, no wrap past column 0.
  bool select_char_backward();

  // Ctrl-k: delete to end of line; at end of line, join the next line.
  bool delete_to_line_end();
  // dd: remove the whole line including its newline.
  bool delete_line();
  // dw: delete to the next word start, stopping at end of line.
  bool delete_word_forward();
  // yy: the whole line (with its newline unless it is the last). Always
  // yields text: every line, including an empty one, is yankable.
  std::string yank_line();
  // p: paste at the caret, or below the current line for line-wise text
  // (anything ending in '\n'); the caret lands at the paste's start.
  bool paste_after(std::string_view text);
  // d/c on a selection: remove it (the mode exit is the command's job).
  bool delete_selection();

  // -- selection shape -------------------------------------------------------
  // Mark the current line (visual V): the anchor pins to the line start
  // and selection_range rounds to whole lines until select_charwise.
  bool select_line();
  // Mark the character at the caret (no wrap at end of line; a no-op
  // when there is nothing ahead on the line).
  bool select_char_forward();
  // Back to character-wise rounding (visual v), keeping the endpoints.
  bool select_charwise();

  // -- selection ------------------------------------------------------------

  bool has_selection() const;

  // Byte range [first, second) of the selection, ordered; the caret
  // position twice when nothing is selected.
  std::pair<std::size_t, std::size_t> selection_range() const;

  // The selected text; nullopt when nothing is selected.
  std::optional<std::string> copy_selection() const;
  // Copy, then remove the selection (the caret lands at its start);
  // nullopt when nothing is selected.
  std::optional<std::string> cut_selection();
  // Drop the selection, keep the caret where it is (Esc's clear action).
  bool clear_selection();

  // -- undo/redo ------------------------------------------------------------
  // One undo step = one user action: consecutive typing merges into a
  // single step (an IME/keyboard burst), while enter, backspace, del,
  // cut and any cursor move start fresh steps. Undo/redo collapse the
  // selection and restore the caret (selections do not survive undo).
  // False when there is nothing to undo/redo.
  bool undo();
  bool redo();

  // -- save point -----------------------------------------------------------
  // Undo/redo that walks back to where the file was saved leaves the
  // content equal to disk; the raw modified flag cannot see that. The
  // journal remembers the node whose state was saved: at_saved_position
  // is true when the current node is exactly it.
  // content_hash is the SHA-256 of the bytes just written; empty means
  // compute it from the document (tests and non-save paths).
  void mark_saved(std::string_view content_hash = {});
  // Const on purpose: closing the open group here would fragment typing
  // bursts (the title bar polls this every frame). An open group always
  // counts as "away from the save point".
  bool at_saved_position() const;
  // The journal hit a write error (disk full, device error): undo keeps
  // working in memory for this session, but nothing new is durable.
  bool history_write_failed() const;

  // quit_forget: drop the uncommitted burst and move the journal head back
  // to the save point so a reopen does not replay the abandoned edits. The
  // document bytes are left untouched — call only when discarding them.
  history::Result<void> discard_unsaved_history();

  // -- persistent history ---------------------------------------------------
  // Attach the on-disk journal for a file (after reset() + loading its
  // content). The content hash validates that the stored history belongs
  // to exactly these bytes; a valid journal then replays its head state
  // over the loaded base (unsaved edits from the last session). An error
  // keeps the in-memory journal (locked / unusable directory).
  history::Result<void> open_history(const std::string &dir,
                                     std::string_view content_hash);
  // Save-as moved the buffer to a new path: move the journal with it.
  // A memory journal (untitled buffer) migrates its history to disk.
  history::Result<void> relocate_history(const std::string &new_dir,
                                         std::string_view content_hash);
  // Typing bursts older than this become separate undo steps (0 keeps
  // each burst whole). The Lua history knob wires here.
  void set_merge_window_ms(std::uint64_t ms) { merge_window_ms_ = ms; }
  // The frame loop's durability tick: seal an open burst once the merge
  // window has passed. The same split record() applies on the next edit,
  // just not waiting for that edit, so a process crash cannot outrun the
  // WAL record. A window of 0 (whole-burst mode) opts out.
  void flush_idle_history(std::uint64_t now = history::now_ms());

  document::Document &document() { return doc_; }
  const document::Document &document() const { return doc_; }
  const Cursor &cursor() const { return cursor_; }

  // Display snapshot (cursor line/col and line count; 1-based rendering
  // is the caller's job).
  Editor_state state() const;

private:
  // Shared motion prologue: end the typing burst, and either extend the
  // selection (anchor fixed) or collapse it.
  void begin_move(bool extend);
  // Motion epilogue shared by byte-targeted moves: selection prep, caret
  // placement, and the idle anchor invariant in one place.
  void move_to(std::size_t byte, bool extend);
  // Byte of the next word start at or after `from` (move_word_forward's
  // target); never past byte_length().
  std::size_t word_forward_target(std::size_t from) const;
  // Remove the selection and place the caret at its start; false when
  // nothing is selected. Every mutating action funnels through here.
  bool erase_selection();
  // Selection off, anchor back at the caret. Called after EVERY edit: an
  // anchor must never survive the edit that shifted the text under it
  // (line/col coordinates go stale, and an empty-but-active selection
  // counts too).
  void collapse();

  // -- undo history ---------------------------------------------------------
  // One user action, accumulated in RAM and handed to the journal as ONE
  // record at close: the WAL itself stays append-only.
  struct Group {
    history::Transaction txn;
    bool open = false;
  };
  void record(bool inserted, std::size_t byte, std::string text);
  // The merge-window predicate shared by record() and the idle tick, so
  // the two close points can never drift apart.
  bool group_expired(std::uint64_t now) const;
  // Seal the open group (movements, clicks, undo, save) and write it to
  // the journal as one undo step.
  void close_group();

  document::Document &doc_;
  Cursor cursor_;
  Cursor anchor_ = cursor_; // selection start; mirrors the caret when idle
  bool selecting_ = false;
  bool linewise_ = false; // selection rounds to whole lines (visual V)
  std::unique_ptr<history::UndoJournal> journal_;
  Group group_;
  std::uint64_t merge_window_ms_ = 500;
  std::string pending_tag_; // "paste": the next group opens under it
};

} // namespace otter::editor

// Cursor/editing layer on top of otter::document.

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "document/document.h"
#include "editor/chunk_queue.h"
#include "editor/rate_limiter.h"
#include "history/anchor.h"
#include "history/error.h"
#include "history/transaction.h"
#include "history/undo_journal.h"

namespace otter::log {
class Logger;
}

namespace otter::history {
class UndoJournal;
}

namespace otter::editor {

// The caret is a BYTE offset: the stored value is the authority and every
// (line, column) view is derived from the document on demand. Storage never
// goes stale — a bulk edit or a jump cannot leave the cursor on a line that
// no longer exists (the (line, col) era clamped and could throw); placement
// clamps instead. Derived views pay the same bounded per-line walk the
// (line, col) storage paid on every byte conversion.
class Cursor {
public:
  Cursor() = default;
  explicit Cursor(std::size_t byte) : byte_(byte) {}

  // The stored position. Unclamped on purpose: placement (place_cursor)
  // clamps against the document, storage does not.
  std::size_t byte() const { return byte_; }
  void set_byte(std::size_t byte) { byte_ = byte; }

  // Derived views (the document converts the byte). O(log n) through the
  // rope's per-leaf aggregates; the column additionally walks the line's
  // bytes (the same bounded walk the old storage paid on every conversion).
  std::size_t line(const document::Document &doc) const;
  std::size_t char_col(const document::Document &doc) const;

  // One character left/right, wrapping across line boundaries.
  void move_left(const document::Document &doc);
  void move_right(const document::Document &doc);

  bool operator==(const Cursor &) const = default;

private:
  std::size_t byte_ = 0;
};

// One caret plus its selection anchor. `caret` is the active end (where
// the caret is drawn); `anchor` is where the selection started and mirrors
// the caret while nothing is selected. `linewise` rounds the range to
// whole lines without moving the endpoints (visual V).
struct Selection {
  static constexpr std::size_t npos = static_cast<std::size_t>(-1);

  Cursor caret;
  Cursor anchor;
  bool selecting = false;
  bool linewise = false;
  // Vertical-motion column memory (CHARACTER column). Horizontal moves,
  // clicks and edits clear it; up/down keep it so a trip through a short
  // line does not forget the wanted column. Its application writes the
  // clamped target as a byte (char_to_byte_on_line of the target line).
  std::size_t desired_col = npos;

  // True when nothing is selected: no live anchor, or an empty charwise
  // mark. A linewise mark is never empty (it always spans its line).
  bool empty(const document::Document &doc) const;
  // Selection byte range [first, second), ordered; the caret twice when
  // nothing is selected. Linewise rounds to whole lines including '\n'.
  std::pair<std::size_t, std::size_t>
  range(const document::Document &doc) const;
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

// (B3, ruling 7) The indent ask-point: answers enter's new-line indent and
// tab's target columns. Returns the indent in columns; negative = no
// opinion (the built-in default copies the previous line's leading
// blanks). Lines are 0-based, `prev_line` is `line - 1` (0 on line 0).
using Indent_provider =
    std::function<int(std::size_t line, std::size_t prev_line)>;

// One external replacement row (the format-before-save slot's batch):
// replace the pre-edit byte range [start, finish) with `text`.
struct Text_replacement {
  std::size_t start = 0;
  std::size_t finish = 0;
  std::string text;
};

// Editor snapshot for display surfaces (status bar now, the Lua facade
// later): caret position plus the document shape. Extending this means
// adding fields, not new accessors.
struct Editor_state {
  std::size_t cursor_line = 0;
  std::size_t cursor_char_col = 0;
  // Known line count; exact only once line_count_complete (a streamed
  // document discovers lines on demand).
  std::size_t line_count = 1;
  bool line_count_complete = true;
  std::size_t cursor_count = 1;
};

class Editor {
  static const otter::log::Logger log_;

public:
  explicit Editor(document::Document &doc);
  ~Editor();

  bool on_text_input(std::string_view text);
  // extend = shift held: the caret moves but the anchor stays (or becomes
  // the old caret when nothing was selected); plain moves collapse the
  // selection.
  bool on_key_action(Key_action key, bool extend = false);

  // -- read-only latch (phase 18, V3a) --------------------------------------
  // Per Editor (one per Tab), so two panes showing the same buffer share it.
  // Every mutating entry point returns false (cut_selection returns nullopt)
  // without touching the bytes, throwing or posting a notice — the caller
  // decides the UX. Motions, selections, search, yank and scroll keep
  // working, and toggling the latch off restores editing.
  void set_read_only(bool on) { read_only_ = on; }
  bool read_only() const { return read_only_; }

  // Place the caret at a byte offset (mouse click). extend = shift+click:
  // the caret moves and the existing anchor is kept (or is armed at the old
  // caret when nothing was selected). A plain click drops extra cursors.
  // The offset derives from pixel geometry the app computed; a byte past
  // byte_length() is fine — placement clamps to the document and snaps onto
  // a UTF-8 boundary (the tests exercise 9999/999999 deliberately).
  bool on_click(std::size_t byte_offset, bool extend = false);
  // Select the word run around the byte (double click).
  bool on_double_click(std::size_t byte_offset);
  // Select the whole line including its trailing newline (triple click).
  bool on_triple_click(std::size_t byte_offset);
  // Select [first, second) as the one primary selection (extra cursors
  // dropped); first == second is a plain caret placement. Used by LSP
  // jumps and completion insertion.
  bool select_range(std::size_t first, std::size_t second);

  // Drop all cursor state (document replaced).
  void reset();

  // -- multiple selections ---------------------------------------------------
  // Every selection owns a caret and an anchor; index 0 is the primary
  // (the one the viewport follows). Mutations apply to all of them as ONE
  // undo step.

  // Alt+click: add a caret at the byte offset (no selection).
  bool add_cursor_at(std::size_t byte_offset);
  // Ctrl+Alt+Down: clone the bottommost caret (or selection) one line
  // further, keeping the column. Repeated presses keep growing the set
  // downward. add_cursor_above is the mirror (available for rebinding).
  bool add_cursor_above();
  bool add_cursor_below();
  // Ctrl+Alt+Up's default: retract the most recently added cursor (stack
  // semantics), so the pair grows and shrinks the same set.
  bool remove_last_cursor();
  // Ctrl+Shift+D (VS Code's Ctrl+D is taken by delete-char here): select
  // the word under the caret; pressed again, add the next occurrence of
  // the selected text (wrapping) as a new selection.
  bool select_word_next();
  // Replace the whole selection set with [first, second) ranges (search
  // select mode). Empty/out-of-range rows are skipped, overlapping rows are
  // refused (the first one wins), and the primary is the leftmost range.
  // Not an edit: no undo group is opened.
  bool
  select_ranges(const std::vector<std::pair<std::size_t, std::size_t>> &ranges);

  // Drop every cursor but the primary.
  bool clear_extra_cursors();

  // Rename-style multi-range replacement: one identical text over N
  // pre-edit ranges (ascending), applied as ONE undo record. Ranges are
  // installed as the temporary selection set first, so invalid/overlapping
  // rows are refused exactly like select_ranges; the carets that would
  // have multiplied collapse before the call returns (only the primary
  // survives, at its range start). Returns false when nothing was edited.
  bool
  replace_ranges(const std::vector<std::pair<std::size_t, std::size_t>> &ranges,
                 std::string_view text, std::string_view tag);

  // The word run around a byte as text (the double-click classifier decides
  // boundaries; rename prefills from it). Empty on a separator byte.
  std::string word_at(std::size_t byte) const;

  // -- modal command surface -------------------------------------------------
  // The primitives behind the keymap's default bindings (w/b, gg/G, dd,
  // ctrl-k, ...). Motions take extend like on_key_action; mutations are
  // standalone undo groups.

  // Vim w/b/e: word starts, and word ends (the char BEFORE the next
  // separator run). Word runs follow the double-click classifier;
  // newlines count as separators.
  bool move_word_forward(bool extend = false);
  bool move_word_backward(bool extend = false);
  // inclusive moves the target one character past the word's last byte
  // (Vim's ce/cw selection; a newline is never included).
  bool move_word_end(bool extend = false, bool inclusive = false);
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
  // (B3, ruling 7) Set the line's leading blanks to exactly `columns`
  // space characters (pad or trim in one non-mergeable undo group). The
  // caret rides: inside/at the end of the old blanks it lands after the
  // new blanks, past them it shifts by the delta. False when the line is
  // absent or already at `columns` (negative columns are a no-op too).
  bool set_line_indent(std::size_t line, int columns);
  // External batch replacement (the format-before-save slot): every row
  // replaces its pre-edit range [start, finish) with `text`, all rows in
  // ONE non-mergeable undo group under `tag`. Rows must be in bounds and
  // pairwise disjoint; out-of-bounds, overlapping or empty batches are
  // dropped whole (no partial application). The primary caret keeps its
  // byte (shift-mapped, landing at a replaced range's end when inside
  // one); other selections collapse onto their carets.
  bool apply_replacements(std::vector<Text_replacement> rows,
                          std::string_view tag);
  // X's mark: the char before the caret, no wrap past column 0.
  bool select_char_backward();

  // Ctrl-k: delete to end of line; at end of line, join the next line.
  bool delete_to_line_end();
  // dd: remove the whole line including its newline.
  bool delete_line();
  // dw: delete to the next word start, stopping at end of line.
  bool delete_word_forward();
  // yy: the whole line (with its newline unless it is the last), per
  // selection, joined by '\n'. Always yields text: every line, including
  // an empty one, is yankable.
  std::string yank_line();
  // p: paste at the caret, or below the current line for a line-wise
  // register (anything ending in '\n'); the caret lands at the paste's
  // start.
  bool paste_after(std::string_view text);

  // -- registers (session-level, vim-shaped) ---------------------------------
  // The paste commands read the unnamed register, not the system
  // clipboard: copy/yank fill it and "0, multi-line deletes shift into
  // "1-"9, within-one-line deletes land in "-. Registers are session
  // state — undo and redo never touch them.
  struct Register {
    // The text in document order: inline parts and payloads.bin
    // references interleaved. A streamed delete stores its doomed bytes
    // straight into the journal's payload store (one entry shared by the
    // undo record and this register), so a multi-GiB cut never exists as
    // a string — here or anywhere else.
    std::vector<history::Text_slot> parts;
    bool linewise = false;
  };
  // The register the paste commands read.
  const Register &unnamed_register() const;
  // The register's text, materialized on demand (transient either way;
  // the register itself never grows).
  std::string register_text(std::size_t index) const;
  // The paste commands: parts stream into the document chunk by chunk,
  // so pasting a spilled register never materializes it whole. Registers
  // above 1 MiB paste PROGRESSIVELY: each frame inserts a bounded slice
  // (advance_paste) until the register drains, one undo step at the end.
  bool paste_unnamed();
  bool paste_unnamed_after();
  // The small-register paths and the progressive starter (internal).
  bool begin_paste(bool linewise);
  bool paste_parts(bool linewise);
  // True while a progressive paste is inserting (buffer input queues).
  bool paste_active() const { return paste_ != nullptr; }
  int paste_percent() const;
  // Bytes still queued (the status prompt shows the backlog).
  std::uint64_t paste_pending() const;
  // Total bytes the running paste will insert (0 when none). The completion
  // toast reports the whole job, not the backlog left after the first slice.
  std::uint64_t paste_total() const;
  // Insert the next slice (the App calls this once per frame).
  void advance_paste();
  // Drop an in-flight paste (the inserted bytes stay; the group closes).
  void finish_paste();
  // Every register (index 0 unnamed, 1 the yank register, 2..10 the
  // numbered deletes "1-"9, 11 the small-delete register), for
  // introspection and the future :reg surface.
  const std::array<Register, 12> &registers() const;
  // Copy the live selections into the registers (unnamed + "0) and return
  // the joined text (nullopt with nothing selected) so the caller can
  // mirror it to the system clipboard.
  std::optional<std::string> yank_selection();
  // Write the yank/unnamed registers from ordered parts (the streamed
  // yank path).
  void write_yank_register_parts(std::vector<history::Text_slot> parts,
                                 bool linewise);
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

  // Mark the whole document (one seamless selection).
  bool select_all();

  bool has_selection() const;
  // Byte range of the PRIMARY selection (the drawing code walks
  // selections() for all of them).
  std::pair<std::size_t, std::size_t> selection_range() const;

  // The selected text; one entry per non-empty selection joined by '\n'
  // (document order). Nullopt when nothing is selected.
  std::optional<std::string> copy_selection() const;
  // Copy, then remove every selection (each caret lands at its start);
  // nullopt when nothing is selected.
  std::optional<std::string> cut_selection();
  // Drop every selection, keep the carets where they are (Esc's clear
  // action). Extra cursors stay — clear_extra_cursors drops those.
  bool clear_selection();

  // -- undo/redo ------------------------------------------------------------
  // One undo step = one user action: consecutive typing merges into a
  // single step (an IME/keyboard burst), while enter, backspace, del,
  // cut and any cursor move start fresh steps. Undo/redo drop extra
  // cursors and collapse the primary selection (selections do not survive
  // undo). False when there is nothing to undo/redo.
  bool undo();
  bool redo();

  // -- save point -----------------------------------------------------------
  // Undo/redo that walks back to where the file was saved leaves the
  // content equal to disk; the raw modified flag cannot see that. The
  // journal remembers the node whose state was saved: at_saved_position
  // is true when the current node is exactly it.
  // content_hash is an opaque digest of the bytes just written; empty means
  // compute the BLAKE3 from the document (tests and non-save paths).
  void mark_saved(std::string_view content_hash = {});
  // Async save: the anchor belongs to the snapshot taken at `save_point()`
  // (edits may have landed while the worker wrote); nullopt = current head.
  void mark_saved(const history::Save_anchor &anchor,
                  std::optional<std::uint64_t> base_seq);
  // The journal head at the moment of the snapshot (nullopt = no journal).
  std::optional<std::uint64_t> save_point() const;
  // Const on purpose: closing the open group here would fragment typing
  // bursts (the title bar polls this every frame). An open group always
  // counts as "away from the save point".
  bool at_saved_position() const;
  // The journal hit a write error (disk full, device error): undo keeps
  // working in memory for this session, but nothing new is durable.
  bool history_write_failed() const;
  // A checkpoint/anchor write failed while the WAL stayed appendable.
  bool history_degraded() const;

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
  // Layered variant: metadata first, block hashes only when it differs.
  history::Result<void> open_history(const std::string &dir,
                                     const history::Anchor_witness &witness);
  // Save-as moved the buffer to a new path: move the journal with it.
  // A memory journal (untitled buffer) migrates its history to disk.
  history::Result<void> relocate_history(const std::string &new_dir,
                                         std::string_view content_hash);
  history::Result<void> relocate_history(const std::string &new_dir,
                                         const history::Save_anchor &anchor,
                                         std::optional<std::uint64_t> base_seq);
  // The last opened journal needed Layer 2 / lost its anchor (diagnostics).
  bool weak_base() const;
  bool anchor_discarded() const;
  // Typing bursts older than this become separate undo steps (0 keeps
  // each burst whole). The Lua history knob wires here.
  void set_merge_window_ms(std::uint64_t ms) { merge_window_ms_ = ms; }
  // The frame loop's durability tick: seal an open burst once the merge
  // window has passed. The same split record() applies on the next edit,
  // just not waiting for that edit, so a process crash cannot outrun the
  // WAL record. A window of 0 (whole-burst mode) opts out.
  void flush_idle_history(std::uint64_t now = history::now_ms());
  // A mode/state switch is a user-action boundary: the next typing burst
  // must be its own undo step even when the previous one was sealed only
  // by the idle tick (which deliberately keeps the run alive).
  void end_typing_run();

  // (B3, ruling 7) Install the indent ask-point (the App wires the Lua
  // slot here). Absent or negative answer = the built-in default: copy
  // the previous line's leading blanks (nothing above line 0 or an empty
  // line above means 0).
  void set_indent_provider(Indent_provider fn) {
    indent_provider_ = std::move(fn);
  }

  document::Document &document() { return doc_; }
  const document::Document &document() const { return doc_; }
  // The primary caret of the ACTIVE view (index 0).
  const Cursor &cursor() const { return active_selections().front().caret; }
  // Every selection of the active view, primary first.
  std::span<const Selection> selections() const { return active_selections(); }
  std::size_t cursor_count() const { return active_selections().size(); }

  // -- per-view cursor state (stage-16 foundation) -------------------------
  // A view is one pane's viewport. Each owns its caret/selection set; the
  // buffer-level engine (journal, registers, pending jobs) is shared and
  // always operates on the ACTIVE view. Slot 0 is the default/single-pane
  // view. Slot ids are STABLE: destroy_view leaves a tombstone (its entry
  // stays, emptied) so later ids never shift onto other live panes, and
  // ensure_view refills a tombstone when a new pane reuses the id.
  using View_id = std::size_t;
  std::size_t view_count() const { return views_.size(); }
  // A new view inherits the active view's selections (a split starts at
  // the current caret) and becomes active.
  View_id create_view();
  // Make sure slot `id` exists (a pane showing this tab for the first time,
  // or refilling a tombstone a closed pane left): a missing or tombstoned
  // slot is filled from slot 0. Does NOT change the active slot.
  void ensure_view(View_id id);
  // Copy one slot's state onto another (a split whose pane reuses a slot
  // id must not resurrect the dead pane's caret). `to` is created if
  // missing; `from` must exist.
  void copy_view_state(View_id from, View_id to);
  // Slot 0 cannot be destroyed (every buffer keeps a home view); destroying
  // the active slot falls back to slot 0 and leaves a tombstone — later ids
  // never shift.
  bool destroy_view(View_id id);
  // Out-of-range ids are ignored (the active view stays).
  void set_active_view(View_id id);
  View_id active_view() const { return active_view_; }
  // Read-only selections of another slot; empty for an unknown id (the
  // renderer's non-focused panes read their own slot through this).
  std::span<const Selection> selections(View_id id) const;
  // Caret of another slot; the byte-0 default for an unknown/stale id
  // (matching the empty selections set, never another view's caret).
  const Cursor &cursor(View_id id) const;
  // Shift every INACTIVE view's carets/anchors across one document change
  // (stage 16 §6.2: a second pane showing the same buffer keeps its cursor
  // coherent while another pane edits). The active slot is already updated
  // by the edit path; this never touches it.
  void adjust_inactive_views(const document::Change &change);

  // Display snapshot (cursor line/col, line count and cursor count;
  // 1-based rendering is the caller's job).
  Editor_state state() const;

private:
  // One selection's contribution to a multi-cursor edit, in PRE-edit
  // coordinates. `caret` is the caret byte this edit leaves behind,
  // expressed locally (before the shift earlier edits cause). `index`
  // ties the intent back to its selection. Every intent of one action must
  // carry the same `ins` text: overlapping intents merge into a single
  // union replacement (apply_edits reports a contract breach if they
  // differ instead of silently dropping text).
  struct Edit_intent {
    std::size_t index = 0;
    std::size_t start = 0;
    std::size_t del_len = 0;
    std::string ins;
    std::size_t caret = 0;
  };

  // One view's caret/selection set. Pixels, wrap and line caches live in
  // the UI view (Editor_view/Display_map); this table holds the part the
  // editing engine owns.
  struct View_state {
    std::vector<Selection> selections{Selection{}};
  };
  std::vector<Selection> &active_selections() {
    return views_[active_view_].selections;
  }
  const std::vector<Selection> &active_selections() const {
    return views_[active_view_].selections;
  }
  Selection &primary() { return active_selections().front(); }
  const Selection &primary() const { return active_selections().front(); }

  // Install an opened journal and replay it to its head state.
  history::Result<void>
  adopt_journal(std::unique_ptr<history::UndoJournal> journal);

  // Shared motion prologue: either arm the selection (anchor fixed) or
  // collapse it. The caller closes the typing group once for all cursors.
  void begin_move(Selection &sel, bool extend);
  // Motion epilogue for one selection: caret placement and the idle
  // anchor invariant in one place. Clears the column memory.
  void move_to(Selection &sel, std::size_t byte, bool extend);
  // Drop the anchor but keep the caret, clearing the column memory.
  void collapse(Selection &sel);
  // Byte of the next word start at or after `from` (move_word_forward's
  // target); never past byte_length().
  std::size_t word_forward_target(std::size_t from) const;
  // Word run [first, second) around a byte (double click / Ctrl+D).
  std::pair<std::size_t, std::size_t> word_span_at(std::size_t byte) const;
  // Snap a byte offset to a UTF-8 character boundary (leftwards).
  std::size_t snap_boundary(std::size_t byte) const;
  // Add a selection unless a caret already sits on the same character.
  bool add_selection(Selection sel);
  // Drop selections whose carets converged (after an edit).
  void dedupe_selections();
  // Drop everything past the primary (clicks, undo).
  void drop_extras();
  // True when [first, second) touches any non-empty selection.
  bool overlaps_any(std::size_t first, std::size_t second) const;

  // -- multi-cursor editing -------------------------------------------------
  // Apply one logical edit across every selection: intents are ordered by
  // pre-edit offset, the document shifts by a running delta, and the
  // journal sees the changes in application (ascending) order. Every
  // selection must have an intent (an identity intent when the operation
  // is a no-op there) so its caret rides the shifts of the others.
  // mergeable is the undo grouping (typing merges, the rest is sealed).
  void apply_edits(std::vector<Edit_intent> intents, std::string_view tag,
                   bool mergeable);
  // Open the undo group for an edit (cursor_before is read PRE-edit).
  void begin_record(std::string_view tag);
  void push_change(std::size_t offset, std::string del, std::string ins);

  // -- undo history ---------------------------------------------------------
  // One user action, accumulated in RAM and handed to the journal as ONE
  // record at close: the WAL itself stays append-only.
  struct Group {
    history::Transaction txn;
    bool open = false;
  };
  // The merge-window predicate shared by record() and the idle tick, so
  // the two close points can never drift apart.
  bool group_expired(std::uint64_t now) const;
  // The built-in indent answer: the previous line's leading blank run in
  // characters (line 0 and a blank line above both mean 0).
  std::size_t default_indent(std::size_t line) const;
  // Seal the open group and write it to the journal as one record.
  // boundary=false is the idle WAL flush (or a merge-window expiry): the
  // next typing group continues the same user-visible undo step. A real
  // boundary (motion, click, non-typing edit, undo) ends the run.
  void close_group(bool boundary = true);

  document::Document &doc_;
  // One selection set per view; active_view_ is the slot commands and
  // edits act on. At least slot 0, and every entry stays non-empty.
  std::vector<View_state> views_{View_state{}};
  View_id active_view_ = 0;
  // A progressive paste or history replay writes THIS view. Focus may move
  // to another pane of the same buffer while the job streams; the guards
  // switch active_view_ for the duration of each advance/finish and restore
  // the focused slot afterwards.
  std::optional<View_id> stream_view_;
  struct Stream_view_guard {
    Editor &editor;
    View_id saved;
    explicit Stream_view_guard(Editor &e) : editor(e), saved(e.active_view_) {
      if (e.stream_view_)
        e.active_view_ = *e.stream_view_;
    }
    ~Stream_view_guard() { editor.active_view_ = saved; }
    Stream_view_guard(const Stream_view_guard &) = delete;
    Stream_view_guard &operator=(const Stream_view_guard &) = delete;
  };
  // Vim-shaped register set: unnamed, "0, "1-"9, "- (session state).
  std::array<Register, 12> registers_;
  // Register writers (the apply_edits "delete" hook calls the second
  // with the per-run parts: inline strings and payload references, in
  // document order). Yank keeps a single part.
  void write_yank_register(std::string text, bool linewise);
  void write_delete_register_parts(std::vector<history::Text_slot> parts,
                                   bool linewise);
  history::Text_slot register_slot(std::string text);
  // Record a change whose delete side is already a payload reference
  // (the streaming-cut path); the bytes streamed into the store ARE the
  // undo record's delete side.
  void push_change_ref(std::size_t offset, history::Payload_ref del,
                       std::string ins);

public:
  // The bytes-bounded read LRU the undo journal uses for spilled change
  // texts. Beyond the member (journals opened later inherit it through
  // open_history/load_file), an already-running journal re-bounds in
  // place: otter.option.history_cache_bytes is callable mid-session, and
  // a bound frozen at open would make that option advisory-only.
  void set_journal_payload_cache_bytes(std::size_t bytes) {
    journal_payload_cache_bytes_ = bytes;
    if (journal_)
      journal_->set_payload_cache_bytes(bytes);
  }

  // -- progressive undo/redo (the paste's idle-slot flow, reused) --------
  // A large replay becomes a queued job: advance_history_replay() moves a
  // bounded byte budget per idle tick (each tick leaves a consistent
  // document, so normal frames render between ticks), input queues while
  // it runs, and the head commits once the last step lands.
  bool history_replay_active() const { return history_replay_active_; }

  // Debug (OTTER_DEBUG_MEM): one line of live-memory shaping — the rope
  // tree, the journal, the register and any in-flight paste.
  std::string debug_memory() const;
  int history_replay_percent() const;
  bool history_replay_redo() const { return history_replay_redo_; }
  // Bytes the current replay chain will move (sum of Replay::total; 0 when
  // none). Read-only: the completion toast samples it once per job.
  std::uint64_t history_replay_bytes() const;
  void advance_history_replay();

  // -- background streaming (huge deletes/cuts, big yanks) ------------------
  // A doomed byte range whose bytes stream to the payload store behind a
  // worker thread (see Pending_edit_job).
  struct Pending_run {
    std::size_t start = 0; // PRE-EDIT document offset (snapshot coords)
    std::uint64_t removed = 0;
  };
  struct Pending_edit_job {
    std::vector<Pending_run> runs;        // document order
    document::Document_snapshot snapshot; // the doomed bytes, immutable
    std::uint64_t total = 0;              // bytes to stream
    std::atomic<std::size_t> progress{0};
    // The worker's outcome: per-run refs (a >1GiB run splits into several
    // same-offset refs) or a failure flag (the completion handler then
    // inlines from the snapshot).
    std::mutex outcome_mutex;
    std::vector<std::vector<history::Payload_ref>> refs;
    bool failed = false;
    std::atomic<bool> done{false};
    // The register parts this job sentinelled (rewritten on completion)
    // and which numbered slot they landed in.
    std::vector<history::Text_slot> register_parts;
    bool register_linewise = false;
    std::size_t register_index = 0;
    // Transactions sealed while this job ran: they record AFTER the job's
    // own record so the journal's order matches the document's.
    std::vector<history::Transaction> deferred;
    // A yank job streams a selection's bytes and fills the register only:
    // nothing records, nothing mutates.
    bool register_only = false;
    // Paste over a large selection: the replaced range streams into the
    // store first; completion hands the parts to the paste (no heap copy).
    bool paste_capture = false;
    std::jthread thread; // declared last: joins first-out
  };
  // True while a huge delete streams in the background (the record assembles
  // on completion; undo/redo queue until then).
  bool has_pending_edit_job() const { return !pending_jobs_.empty(); }
  // One frame's view of the front streaming job: its byte total and whether
  // its completion is a CUT (not a streamed yank or paste capture). nullopt
  // when no job is pending; the App's completion tracker samples it once per
  // visible job.
  struct Pending_edit_info {
    std::uint64_t total = 0;
    bool completes_as_cut = false;
  };
  std::optional<Pending_edit_info> pending_edit_info() const;
  int pending_edit_percent() const;
  // Drain finished jobs (assemble records on the UI thread); the App calls
  // this every frame.
  void service_pending_edits();
  // Quit path: stop workers and inline whatever did not finish (records
  // dropped — process-exit semantics the crash window covers anyway).
  void stop_pending_edits();
  // Blocks until every pending job drained (tests, quit-forget paths).
  void wait_pending_edits();
  std::unique_ptr<history::UndoJournal> journal_;
  // The one bulk pipeline: paste insert sources OR history replay steps
  // (mutually exclusive — one job owns it at a time). Its adaptive meter is
  // shared by both, so a 2 GiB undo drains at the safe frame limit instead
  // of a hard-coded 1 MiB per tick.
  Chunk_queue bulk_;
  bool history_replay_active_ = false;
  bool history_replay_redo_ = false;
  std::size_t history_cursor_before_ = 0;
  std::size_t history_cursor_after_ = 0;
  // The payload-cache budget handed to journals opened later.
  std::size_t journal_payload_cache_bytes_ = 32u << 20;
  // Background streaming jobs; only the front one runs its thread. Records
  // sealed while a job runs defer into that job's bucket (H4).
  // unique_ptr: the struct holds atomics (non-movable) and the pointer
  // keeps element addresses stable while a job runs.
  std::deque<std::unique_ptr<Pending_edit_job>> pending_jobs_;
  // Progressive paste state: the shared Chunk_queue (bulk_) meters the
  // bytes; this wrapper owns the placement (fixed insert point, the replaced
  // selection's del side, the optional line opener) and the record
  // assembly at completion.
  struct Paste_state {
    std::vector<history::Text_slot> record_parts; // for the completion txn
    std::uint64_t cursor_before = 0;
    // One LANE per DISTINCT insert point (cursors on the same line/offset
    // collapse, exactly as apply_edits collapses them). Slices land at
    // EVERY lane, highest lane first, so the remaining positions stay
    // valid while one is placed.
    struct Lane {
      std::size_t base = 0;    // insert point, final coordinates
      std::size_t del_len = 0; // bytes this lane replaces (charwise)
      bool opener = false;     // a "\n" opens the line at base - 1
      std::size_t end_line = 0;
      std::size_t end_col = 0;
    };
    std::vector<Lane> lanes;
    std::vector<std::size_t> lane_of_selection; // selection -> lane index
    // Per-lane erase side for the record: captured refs (counts per lane)
    // or the materialized text of a small replaced range.
    std::vector<history::Text_slot> capture_parts;
    std::vector<std::size_t> capture_counts;
    std::vector<std::string> sel_texts;
    bool captured = false; // the del sides are payload refs, not text
    // Incremental (byte, line, column) tracking: per-slice caret mapping
    // is pure arithmetic (newline count + UTF-8 tail count of the slice),
    // never a byte<->line/col conversion — those are O(distance) scans on
    // mapped leaves and dominated a 2 GiB paste (measured 310 ms/slice).
    struct Track {
      std::size_t byte = 0;
      std::size_t line = 0;
      std::size_t col = 0;
    };
    struct Selection_track {
      Track caret;
      Track anchor;
    };
    std::vector<Selection_track> tracks;
  };
  std::unique_ptr<Paste_state> paste_;
  // Replaced-selection capture for the paste (see start_paste_capture).
  std::vector<history::Text_slot> paste_capture_parts_;
  std::vector<std::size_t> paste_capture_counts_; // refs per captured range
  std::vector<std::pair<std::size_t, std::size_t>> paste_capture_ranges_;
  bool paste_capture_ready_ = false;
  // A paste asked for a capture: retry it when the job completes (the
  // command itself is not queued anywhere — the Editor owns the retry).
  bool paste_waiting_capture_ = false;
  bool paste_waiting_linewise_ = false;
  bool queued_undo_ = false;
  bool queued_redo_ = false;
  void adopt_pending_job(std::unique_ptr<Pending_edit_job> job);
  void start_pending_worker(Pending_edit_job &job);
  // Stream [first, second) into the payload store for a paste that replaces
  // a large selection; `begin_paste` then cites the refs instead of
  // materializing the range into paste_->sel_text.
  void start_paste_capture(
      const std::vector<std::pair<std::size_t, std::size_t>> &ranges);
  Group group_;
  std::uint64_t merge_window_ms_ = 500;
  std::string pending_tag_; // "paste": the next group opens under it
  // The previous group was a typing burst sealed only for WAL durability,
  // so the next typing group joins the same undo step (tag "typing+").
  bool typing_continues_ = false;
  // The indent ask-point (ruling 7); null = the built-in default.
  Indent_provider indent_provider_;
  // The per-buffer read-only latch. Every mutation funnel checks it; the
  // commands keep returning false rather than silently no-oping.
  bool read_only_ = false;
};

} // namespace otter::editor

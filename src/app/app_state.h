// App's implementation state types, split out of app.h. Every type
// here is storage the App owns (background jobs, overlay surfaces,
// geometry); the class aliases them inside itself, so member
// declarations and method signatures keep the App:: spelling.
//
// Nothing in this header calls into App: these are plain aggregates
// plus the few helpers' state, which is what lets app.h stay a class
// declaration instead of a second implementation file.

#pragma once

#include "app/line_edit.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "app/notifications.h"
#include "app/tab.h"
#include "command/command.h"
#include "editor/regex.h"
#include "editor/search_engine.h"
#include "file/browser.h"
#include "file/file.h"
#include "file/fuzzy.h"
#include "file/watcher.h"
#include "history/anchor.h"
#include "lsp/completion.h"
#include "lsp/features.h"
#include "lsp/position.h"
#include "render/markdown.h"
#include "render/segment.h"
#include "ui/layout.h"

namespace otter::app {

// One fixed action slot on a modal card. A Lua-provided action carries a
// generation-tagged `lua_ref` that resolves through ScriptEngine::actions()
// (a sol handle in the App would outlive a Lua reload/rollback,
// docs/notifications.md §5).
struct Popup_action {
  std::string label;
  std::string key;           // one printable; letters lowercase; "" = slot
  std::function<void()> run; // must not throw (like every command handler)
  std::uint64_t lua_ref = 0; // 0 = C++ callback
  // Keeps every existing 2-field brace-init compiling:
  // Popup_action{"Retry save", [] {}}.
  Popup_action() = default;
  Popup_action(std::string l, std::function<void()> r)
      : label(std::move(l)), run(std::move(r)) {}
};
// Where a floating card anchors inside the content band. Nine anchors; the
// default (top-center) reproduces the pre-configuration geometry. `pointer`
// is the internal tenth: the drawer clamps the card around the stashed
// pointer (the context menu); otter.message.configure keeps its nine
// parseable names, so a config can never ask for it.
enum class Popup_anchor {
  top_left,
  top_center,
  top_right,
  center_left,
  center,
  center_right,
  bottom_left,
  bottom_center,
  bottom_right,
  pointer,
};

namespace detail {

// One generic picker panel (the container M-x-style surfaces drive): a
// query line, the filtered rows and the highlighted selection. The panel
// is content-agnostic -- `refill` rebuilds `rows` from the query (M-x:
// the command search; the font panel: the family scan), `accept` runs the
// highlighted row and returns false to keep the panel open. Row widths
// are measured once per refill, exactly like the palette's.
struct List_panel {
  Line_edit query;
  struct Row {
    std::uint64_t id = 0; // the caller's key (a command id, a font index)
    std::string label;
    float label_width = 0.0f;
  };
  std::vector<Row> rows;
  std::size_t selected = 0;
  std::function<void(List_panel &)> refill;
  // Accept runs the highlighted row. It fires AFTER the panel state exits
  // (the palette's exit-before-run contract), so the hook receives only
  // the row -- the container itself is already reset.
  std::function<bool(const Row &)> accept;
};

// The search session (D5b): query, options, engine state, debounces and
// highlight bookkeeping. Fourteen data members App used to expose (thirteen
// of them public) collapse into one value; the accessor surface (the Lua
// knobs and the tests) stays functions.
struct Search_session {
  // Sticky options + the match-loop timeout (otter.search.set_timeout).
  bool whole_word = false;
  bool regex = false;
  std::uint32_t timeout_ms = 100;
  // The scan's last problem, its notice pre-built at write time.
  mutable std::optional<std::string> problem;
  // The active query (set = engaged). Case sensitivity is DERIVED (smart
  // case), so only the query text is state worth keeping.
  std::optional<std::string> query;
  // The caret when the search prompt opened: incremental matches and the
  // submitted jump both start here.
  std::size_t origin = 0;
  // The background scan: the UI thread feeds immutable chunk windows, the
  // pool scans them, results publish progressively. The feed schedule starts
  // at the search origin and wraps -- vim's "search from here outward". The
  // document is never copied whole: a 2 GiB buffer costs at most one chunk
  // of materialization per frame.
  editor::Search_engine engine;
  editor::Search_engine::Snapshot scan;
  // Schedule position (forward half from the origin's chunk, then wrap).
  std::size_t feed = 0;
  // A query change selects the nearest match as soon as results land.
  // Enter and a mode toggle restart at once; n/N never reads the stale
  // offsets (it sweeps from the caret instead).
  std::optional<std::chrono::steady_clock::time_point> rescan_due;
  std::uint32_t rescan_delay_ms = 300;
  // Debounced query edits: the tick runs the query when the deadline lands.
  // Enter submits immediately and drops the deadline.
  std::uint32_t debounce_ms = 150;
  std::optional<std::chrono::steady_clock::time_point> debounce_due;
  // Match highlights repaint when new results land or the query changes.
  bool highlights_dirty = true;
};

// One in-flight LSP request (D6): the server id lives here so the
// issue/retire ceremony stops being seven hand-rolled triples. Retire
// BEFORE issuing -- a server sees $/cancelRequest for the old id first,
// and an in-between response for the old id can never clear the new
// issue's slot.
struct Request_slot {
  bool active() const { return id != 0; }
  // Issue on this slot: adopt the new server request id (an internal
  // cancel keeps a caller that forgot to retire safe).
  template <class Client> void issue(Client &client, std::uint64_t new_id) {
    if (id != 0)
      client.cancel(id);
    id = new_id;
  }
  // Cancel what is in flight and empty the slot; a null client or an
  // idle slot is a no-op (the Esc/close paths).
  template <class Client> void retire(Client *client) {
    if (client == nullptr || id == 0)
      return;
    client->cancel(id);
    id = 0;
  }
  // The response landed and was judged current: the id names nothing.
  void clear() { id = 0; }

  std::uint64_t id = 0;
};


// LRU stamp (a not-yet-stamped dir counts as touched `now`, ties by
// traversal order), keeps the newest `cap`, and diffs against the
// registration set: add = kept but unregistered, evict = registered
// dirs that are no longer kept (collapsed, rooted away or over the cap).
// Stamps only RANK here: a cap eviction keeps its stamp, so a repeated
// reconcile with unchanged inputs is stable instead of rotating.
struct Tree_watch_diff {
  std::vector<std::string> add;
  std::vector<std::string> evict;
};

// Past kMatch_cap the stored list ends, but n/N must still reach the
// remaining matches: this job sweeps one window per service tick from
// the caret outward (wrapping once) and stops on the first hit.
struct Search_nav_job {
  bool active = false;
  bool forward = true;
  bool wrapped = false;
  std::size_t from = 0; // the caret byte at the press
  std::size_t cursor =
      0;                 // the next window's start (forward) / end (backward)
  std::size_t swept = 0; // bytes evaluated since the press
  // The boundary rule the job was started with: scanning with the LIVE
  // flag would silently change which matches the sweep accepts.
  bool whole_word = false;
  editor::Regex_program program; // compiled once from the query
};

// Streaming replace-all for documents too large (or too match-dense) for
// one batch: windows are replaced in document order across ticks, each
// window's edits are one undo step (a single record cannot hold a
// gigabyte of deleted text), input is queued like during a paste, and
// Esc stops after the current batch. It re-finds the matches itself, so
// the kMatch_cap list cannot limit coverage.
struct Replace_all_job {
  bool active = false;
  std::string replacement;
  bool regex = false;
  bool whole_word =
      false; // captured with the program: the live flag may toggle
  bool expandable = false; // regex with capture groups (\0..\9)
  editor::Regex_program program;
  std::size_t cursor = 0; // next document byte (post-edit coordinates)
  std::size_t replaced = 0;
  std::size_t batches = 0;
};

// Per-tab LSP landing: the feature requests (hover, completion,
// definition) capture the requesting tab's identity and document revision
// when they leave, and the response lands only on that tab with those
// exact bytes — directly when it is still the active tab, otherwise as a
// Tab::Lsp_latch that switch-in promotes (activate_tab). This replaces
// the old App-level document_generation_ counter, which dropped every
// response the moment the user switched tabs while a request was in
// flight.
struct Lsp_stamp {
  std::uint64_t tab_id = 0;
  std::uint64_t revision = 0;
};

// Derived window geometry: the status bar's top edge plus the visible
// leaves in paint order. Recomputed each loop iteration, before events,
// so clicks and rendering share one geometry. The per-panel rectangles
// live on the panels themselves (Panel::rect); this list only fixes IDs
// to a paint order.
struct Layout {
  float status_top = 0.0f; // status bar's top y
  // Visible leaves from the layout tree, in paint order (first painted
  // first). Hidden panels are absent and get an empty rect.
  std::vector<ui::Panel_rect> panels;
  // 1px seams between adjacent visible panels, derived by the same
  // placement pass that produced `panels` (so they cannot drift apart).
  std::vector<ui::Rect> separators;
};

// Background save: the document is snapshotted on this thread, a worker
// writes + hashes it. The buffer stays editable; open/save/quit wait.
struct Save_outcome {
  file::Result<std::string> written; // aside path (Windows) or error
  std::vector<history::Block_digest> blocks;
};

struct Save_job {
  // The tab the snapshot came from: the completion routes back to it even
  // when another tab is active by the time the worker finishes.
  Tab *owner = nullptr;
  std::size_t total = 0;
  std::string path;
  bool save_as = false;
  std::optional<std::uint64_t> token; // journal head at snapshot time
  std::uint64_t revision = 0;         // Document::revision() at snapshot
  std::atomic<std::size_t> progress{0};
  std::mutex mutex;
  std::optional<Save_outcome> outcome; // guarded by mutex
  int last_percent = -1;               // main thread only
  // Declared last: its destructor joins the worker before the fields
  // above it are destroyed.
  std::jthread thread;
};

struct Pending_watch_event {
  file::Watch_event event;
  std::uint64_t due_ms = 0;
};

// Tree watches: expanded file-tree directories re-list themselves when
// their contents change on disk. tree_pending_ is the App-owned trailing
// debounce (dir key -> due time and whether the event named the dir
// itself); tree_watched_ is the active registration set; tree_touch_stamps_
// holds the LRU stamps, deliberately separate from the registrations so a
// cap eviction keeps its stamp instead of rotating the set. The tree root
// is PINNED: it never competes for the cap (kMaxTreeWatchDirs bounds the
// non-root dirs only), so the always-watching root cannot be the first
// cap casualty.
struct Tree_pending_refresh {
  std::uint64_t due_ms = 0;
  bool dir_deleted = false; // the event named the watched dir itself
};

// What a pending dialog answer means once it arrives.
enum class Dialog_intent { none, open, save_as };

// One row per selection: the anchor/caret BYTE offsets + shape flags —
// integers only, no per-frame rope walks (the caret stores its byte).
struct Selection_sig {
  std::size_t anchor_byte;
  std::size_t caret_byte;
  bool linewise;
  bool selecting;
  bool operator==(const Selection_sig &) const = default;
};

// M-x echo line: the mx state's data, owned here and wired into the
// state's hooks. caret is a byte offset into query (UTF-8 aware).
struct Mx {
  Line_edit query;
  // filtered candidates with their name widths, measured ONCE at
  // refilter (names are immutable; per-redraw shaping was the waste).
  // Candidates hold CommandIds, resolved through commands_.get() at
  // use — a command unregistered while the palette is open renders
  // inert instead of leaving a dangling Command pointer in the panel.
  struct Hit {
    command::CommandId id;
    float name_width;
  };
  std::vector<Hit> filtered;
  std::size_t selected = 0;
};

// -- prompt / popup dialogs ----------------------------------------------
// Both reuse the M-x machinery: a keymap::state::State with the redirect
// text policy ("prompt" edits a line, "popup" is the yes/no modal card).
// One redirect state owns the keyboard ahead of every panel layer, so the
// dialog stays typable while a non-editor panel holds focus. The two STATE
// NAMES keep the keymaps minimal; this storage is shared by every redirect
// surface.
//
// Lifecycle: submit/dismiss move the data out BEFORE switch_state_back(),
// so the state's on_exit only routes the cancel/no callback for a dialog
// that is still open (Esc, C-g, a focus click).
struct Prompt {
  std::string title;
  Line_edit line; // the edited text + caret; the change hook (below) arms
                  // the search prompt's live-search debounce
  std::function<void(const std::string &)> submit;
  // Called after every buffer edit (typing, backspace, kill). The search
  // prompt uses it to arm the live-search debounce; other prompts leave
  // it empty.
  std::function<void(const std::string &)> change;
  std::function<void()> cancel;
  // Search-history recall (newest first). index 0 is the draft the user
  // was typing; history[0] is the newest saved entry.
  std::vector<std::string> history;
  std::size_t history_index = 0;
  std::string draft;
};

// A floating card. Its storage is a deque: the front is the live popup,
// the rest wait behind it (at most one is drawn/keyed at a time). Only a
// modal front takes the keyboard; a non-modal front draws only.
struct Popup {
  std::string title;
  std::string body;
  Severity severity = Severity::info;
  bool modal = false;
  // Where this card draws: message cards take the configured anchor;
  // confirm cards keep top-center.
  Popup_anchor anchor = Popup_anchor::top_center;
  // This card must not supersede a live prompt/M-x/picker (async failures
  // must not kill a half-typed command line); it queues instead.
  bool defer_while_redirect = false;
  // The context menu's dismissal rule: any press either runs the hit row
  // (the card's own hit-test below) or dismisses the card — a press away
  // never falls through to the surface underneath. Confirm cards leave it
  // false and keep today's fall-through press behavior.
  bool dismiss_on_press_away = false;
  // The context menu's draw origin: the pointer position captured AT OPEN
  // (open_context_menu stashes it here), NOT the live pointer — motion
  // after open must never move the card. The drawer clamps the point into
  // the content band; the nine configured anchors ignore the fields.
  float anchor_x = 0.0f;
  float anchor_y = 0.0f;
  bool default_yes = false; // Enter picks "yes"
  std::function<void()> yes;
  std::function<void()> no;
  // Fixed action slots (action cards are always modal). `no` never runs an
  // action; the accept path runs the highlighted row.
  std::vector<Popup_action> actions;
  // The highlighted row of an action card: an ABSOLUTE index into actions.
  // Enter/y and the dynamic-key path run this row; next/prev wrap it.
  std::size_t action_selected = 0;
  // The confirm hint (action cards derive theirs per frame from the
  // highlighted label and the action count).
  std::string hint;
  // Body parsed once at open_popup (the body is static while the card lives).
  // Stored bytes stay plain; drawing interprets the runs as Markdown.
  std::vector<render::Markdown_line> markdown;
};

// -- fuzzy file finder ----------------------------------------------------
// A third redirect surface: the "fuzzy" state owns typing (like M-x and the
// prompt), the popup draws a query line plus the ranked paths. Opening it
// supersedes an open prompt or modal popup (and vice versa), so only one
// redirect surface ever owns the keyboard.
struct Fuzzy_popup {
  Line_edit query;
  std::vector<file::Fuzzy_match> results;
  std::size_t selected = 0;
  std::filesystem::path root;   // root the results belong to
  std::uint64_t index_seen = 0; // index_ready() at the last refilter
  // The state active before the finder opened ("" = none). Accept exits to
  // THIS state, captured at open: load_file runs mode/open hooks that may
  // switch states, and switch_back() would then return into an emptied
  // "fuzzy" surface instead of the state the user actually came from.
  std::string return_state;
};

// -- internal file manager (C-x C-f / C-x C-d / workspace switch) --------
// Browses the whole filesystem: the Browser model owns the directory
// listing, `visible` is the filtered view the popup draws/navigates and
// typing edits `filter` at `caret` (fuzzy subsequence on names). The mode
// picks what the listing offers: files+directories (open a file),
// directories only (open a directory) or the workspace chooser.
enum class Browser_mode : std::uint8_t {
  open_file,
  open_directory,
  choose_workspace,
};

struct Browser_popup {
  file::Browser model;
  std::vector<const file::Browser_entry *> visible;
  std::size_t selected = 0;
  Line_edit filter;
  std::string return_state;
  Browser_mode mode = Browser_mode::open_file;
};

// LSP UI: completion and hover are App-drawn panels (no generic popup
// layer yet). While completion is open it owns Up/Down/Enter/Esc.
struct Lsp_completion_panel {
  std::vector<lsp::CompletionItem> items;
  std::size_t selected = 0;
  std::size_t anchor = 0; // byte offset the chosen text replaces from
};

struct Hover_panel {
  std::string text;
  // The same content parsed into styled runs (Markdown from LSP docs and
  // diagnostics). Empty only when `text` is empty.
  std::vector<render::Markdown_line> markdown;
  float x = -1.0f; // < 0: place next to the caret (keyboard request)
  float y = -1.0f;
};

// Signature help: a hover-shaped box that survives typing (unlike the hover
// tooltip, which any key dismisses): it refreshes on trigger characters and
// clears on Esc or an empty response.
struct Signature_panel {
  std::string text;
};

// The code-action picker (Ctrl+.): a scrollable list modeled on the
// completion panel — Up/Down move, Enter applies, Esc closes, any other key
// closes and keeps its normal meaning. `revision` is the document revision
// the edits were resolved against; a drifted buffer drops the action.
struct Code_action_panel {
  std::vector<lsp::Code_action> items;
  std::size_t selected = 0;
  std::uint64_t revision = 0;
};

// A cross-file jump is deferred out of the LSP response callback (which
// runs while the manager iterates its clients) to service_timers.
struct Pending_jump {
  std::string path;
  lsp::Position position;
  // True when this jump IS a nav_back/nav_forward step: the destination
  // must not be recorded as a fresh timeline entry.
  bool via_nav = false;
};

// The references band (grr): a quickfix-style list over the LSP hits.
// App-owned, not tab-owned — it survives tab switches (jumping between
// hits), and closes on Esc, a superseding surface, or a revision drift
// of the requesting document.
struct Refs_band {
  // The requesting tab's identity + revision at request time: the drift
  // judge is the same lsp_stamp_tab predicate every other LSP feature uses.
  Lsp_stamp stamp;
  // gR reuses this surface: in rename mode the rows are every occurrence
  // the WorkspaceEdit rewrites, Enter applies (references_accept
  // dispatches), and the peek shows the selected occurrence with the new
  // name spliced in — the list, peek and pointer behave exactly like grr.
  enum class Mode : std::uint8_t { references, rename };
  Mode mode = Mode::references;
  std::vector<lsp::Ref_location> refs;
  std::vector<std::string> rows; // "relpath:line  text" labels
  // Per-row syntax coloring for the snippet tail of the label (parallel
  // to rows; empty segments = draw the row plain).
  struct Row_style {
    std::vector<render::Segment> segments;
    std::size_t from = 0;
    std::size_t to = 0;
    std::size_t snippet_at = 0; // byte offset in rows[i] of the snippet
  };
  std::vector<Row_style> row_styles;
  // Rows gain their snippet + colors incrementally (a couple per service
  // tick): filling must never read disk or parse for the whole list in
  // one frame.
  std::size_t enrich_cursor = 0;
  std::size_t selected = 0;
  std::uint64_t revision = 0; // requesting doc's revision at open
  std::string request_uri;    // same-file detection at jump time
  // A pending band opens the moment grr is pressed ("searching...")
  // and takes its rows when the response lands; Esc while pending
  // invalidates the in-flight response through the generation.
  bool pending = false;
  // Rename payload: the edits Enter applies, the new and old names the
  // header and the peek show, and the distinct-file count for the header.
  std::vector<lsp::File_edits> edits;
  std::string rename_to;
  std::string rename_from;
  std::size_t file_count = 0;
};

// The peek window for the selected hit: the target file's lines around
// the hit, floating above the band while the selection moves. Visual
// only: Enter performs the real jump.
struct Refs_peek {
  std::string title;              // the selected row's label
  std::vector<std::string> lines; // the +-4-line window
  std::size_t highlight = 0;      // index of the hit line inside lines
  // Syntax-colored draw segments for the whole window (doc offsets are
  // window-relative) and each line's byte range inside it: the preview
  // colors come from a scratch parse of just these lines, so targets in
  // unopened files get highlighting too.
  std::vector<render::Segment> segments;
  std::vector<std::pair<std::size_t, std::size_t>> line_ranges;
  // Rename mode: byte range of the new name inside the highlighted line
  // (drawn green) — shows where on the line the change lands.
  bool has_hit = false;
  std::size_t hit_from = 0;
  std::size_t hit_to = 0;
};

// One rename's complete undo record: open tabs revert through their own
// journals (the recorded revisions pin validity), tabless files carry
// their full pre and post content. A plain undo/redo consumes the txn
// before the per-tab history; any mismatch falls back to normal history.
struct Rename_txn {
  struct Part {
    std::string path;
    bool open_tab = false;
    std::uint64_t tab_id = 0;
    std::uint64_t revision = 0; // the tab's revision for the CURRENT side
    std::string pre_content;    // tabless files: the restore record
    std::string post_content;   // tabless files: the forward record
  };
  std::vector<Part> parts;
  bool applied = true; // true: the rename is in place (undo reverts it)
};

} // namespace detail

} // namespace otter::app

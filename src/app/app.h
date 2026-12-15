// Application shell: owns the SDL lifetime, the window and the backend.

#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "app/app_state.h"
#include "app/macro.h"
#include "app/notifications.h"
#include "app/tab.h"
#include <array>
#include "app/pane_tabs.h"
#include "document/property.h"
#include "command/command.h"
#include "document/document.h"
#include "editor/editor.h"
#include "editor/regex.h"
#include "editor/search.h"
#include "editor/search_engine.h"
#include "editor/viewport.h"
#include "file/browser.h"
#include "file/file.h"
#include "file/fuzzy.h"
#include "file/tree.h"
#include "file/watcher.h"
#include "git/patch.h"
#include "history/anchor.h"
#include "history/nav_entry.h"
#include "platform/file_lock.h"
#include "platform/file_stat_cache.h"
#include "history/navigable_timeline.h"
#include "history/recency_log.h"
#include "history/recent_file.h"
#include "history/replace_pair.h"
#include "keymap/keymap.h"
#include "keymap/state.h"
#include "lsp/completion.h"
#include "lsp/lsp_manager.h"
#include "lsp/position.h"
#include "render/render.h"
#include "render/segment.h"
#include "render/theme.h"
#include "script/result.h"
#include "sdl/sdl.h"
#include "syntax/syntax.h"
#include "ui/focus_manager.h"
#include "ui/icons.h"
#include "ui/layout.h"
#include "ui/scrollbar.h"
#include "ui/dashboard_view.h"
#include "ui/git_view.h"
#include "ui/plugin_view.h"
#include "ui/tab_bar.h"

namespace otter::log {
class Logger;
}

namespace otter::render {
class Backend;
}

namespace otter::script {
class ScriptEngine;
// The tab-strip row the App produces for both the Lua info rows and the
// tabbar.render ask (defined in script/script.h; App returns it by
// value, so the definition is only needed where App's methods are
// defined).
struct Tabbar_material;
} // namespace otter::script

namespace otter::app {
struct Session_data;
} // namespace otter::app

namespace otter::ui {
class Dashboard_view;
class Editor_view;
class File_tree_view;
class Git_view;
class Output_view;
struct Filetree_row;
} // namespace otter::ui

namespace otter::terminal {
class Terminal_view;
} // namespace otter::terminal

namespace otter::git {
class Client;
class Log_cache;
class State_cache;
enum class Accept_side : std::uint8_t;
enum class Overwrite_op : std::uint8_t;
enum class Worktree_add_mode;
struct Branch_slot;
struct Branch_status;
struct Blob_slot;
struct Commit_detail;
struct Diff_slot;
struct Editor_slot;
struct Git_slot;
struct Git_request;
struct Remote_slot;
struct Stash_patch_slot;
struct Stash_slot;
struct Tag_slot;
struct Worktree_slot;
} // namespace otter::git

namespace otter::platform {
class Mapped_file;
}

namespace otter::app {

// The git panel tab's stable identity. The Lua tab_order permutes the strip
// without changing what a tab means; the active tab is tracked by kind, so a
// reorder never retargets it (G18-EXT4).
enum class Git_tab_kind : std::uint8_t {
  status,
  branches,
  tags,
  remotes,
  history,
  stash,
  worktrees
};

// The docking side `otter.git.panel.position` selected. `docked_position`
// records the value the current tree was built with, so a config change while
// the panel is shown re-docks it on the next show.
enum class Git_panel_position : std::uint8_t { left, right, bottom };

// The client size the shell opens (and the headless tests drive). One source
// of truth: a test targeting the overlay scrollbar strips derives its pointer
// position from these, so changing the window size does not silently aim at
// the wrong pixel.
inline constexpr int kWindowWidth = 1280;
inline constexpr int kWindowHeight = 720;
// Status bar strip height. The content area ends here; the headless layout
// helpers also use it to derive the fallback bounds before a window exists.
inline constexpr float kStatusBarHeight = 24.0f;

// The C++ default panel tree: file sidebar 1 / main column 4, and within the
// main column the editor 3 / output 1 (the editor keeps 75% of the main
// column while output is visible). The sidebar leaf is VISIBLE by default
// (the editor keeps 80% of the content width); callers that need a full-width
// editor hide it through set_panel_visible (the Lua otter.panel API). A hidden
// leaf reserves no space, so with the default-hidden output the editor fills
// the whole main column.
ui::Layout_node make_default_panel_layout();

// A Lua-provided action: `ref` resolves through ScriptEngine::actions().
struct Script_action {
  std::string label;
  std::string key;
  std::uint64_t ref = 0;
};

// Spans covering every marker LINE of the conflict regions in `doc`, with
// face "diag.error" (one span per marker line, the label included, CR/LF
// excluded). Derived from the parsed regions, so a divider or an RST
// underline is never painted. The scan reads the document's chunk views
// (no whole-buffer copy); the App caches the result per tab revision and
// clips it to each pane's visible window.
std::vector<document::PropertySpan>
merge_marker_spans(const document::Document &doc);

// Fixed slots per card; extras are dropped with a log line.
inline constexpr std::size_t kPopupActionSlots = 9;
// Rows visible at once: a taller card scrolls one row at a time.
inline constexpr std::size_t kPopupActionVisible = 3;

// Pure byte-pinned helpers used to build a card's row and hint strings (and
// by the tests). `popup_action_row(0, "Retry save") == "[1] Retry save"`.
std::string popup_action_row(std::size_t slot, std::string_view label);
// `popup_action_key_rows("r", "Retry save") == "[r] Retry save"`. A DISTINCT
// name on purpose: an overload taking std::string_view would make
// popup_action_row(0, "x") ambiguous (0 is a null-pointer constant).
std::string popup_action_key_rows(std::string_view key, std::string_view label);
// Exactly one action keeps the OLD bytes ("Enter: <label>  Esc dismiss");
// two or more get the navigation hint. Overload, not a defaulted argument.
// `popup_action_hint("Retry save") == "Enter: Retry save  Esc dismiss"`.
std::string popup_action_hint(std::string_view label);
std::string popup_action_hint(std::string_view label, std::size_t count);
// The visible window: `scroll` chosen so `selected` is inside
// [scroll, scroll + visible); `rows` are the rendered lines including the
// pinned "↑ more" / "↓ more" indicators. Pure; the flags let the drawer
// paint indicators and rows separately instead of reverse-mapping indexes.
struct Action_window {
  std::size_t scroll = 0;
  std::size_t visible = 0;
  bool more_above = false;
  bool more_below = false;
  std::vector<std::string> rows;
};
Action_window popup_action_window(std::span<const Popup_action> actions,
                                  std::size_t selected);

// The API/Lua spelling ("top-left", "center", "bottom-right", ...).
std::optional<Popup_anchor> parse_popup_anchor(std::string_view name);
std::string_view popup_anchor_name(Popup_anchor anchor);
// The card's top-left corner for a card of `panel_w` x `panel_h` inside
// [kMargin, content_bottom] (the status bar's top edge). Pure and pinned by
// the tests; the drawer only paints at the returned origin.
struct Popup_origin {
  float x = 0.0f;
  float y = 0.0f;
};
Popup_origin popup_origin_at(Popup_anchor anchor, float win_w,
                             float content_bottom, float panel_w,
                             float panel_h);

// The write-behind throttle for the persisted UI state (one instance per
// subsystem: the linear histories, the session file): mark on every
// mutation, due() gates the 1 s service-tick flush, commit after the write.
// Small and in-App on purpose: the persisted files are App-level concerns
// (they span tabs, recent files, commands...), and the semantics (1 s
// debounce from the LAST write) match what both subsystems already
// implement — mark() never moves last_ms, so the first flush happens one
// full window after the change, and commit() stamps the clock the caller
// passes so test seams can inject time.
struct Throttle {
  bool dirty = false;
  std::uint64_t last_ms = 0;
  void mark() { dirty = true; }
  bool due(std::uint64_t now, std::uint64_t min_ms) const {
    return dirty && now - last_ms >= min_ms;
  }
  void commit(std::uint64_t now) {
    dirty = false;
    last_ms = now;
  }
};

// Where a tab came from. The per-tab opened hook fires only for the user's
// explicit open/new: the startup seed, a last-close refill and the session
// restore's replay are not user activity (one policy body, note_tab_opened).
enum class Tab_origin { startup, user_open, user_new, refill, restore };

class App {
  struct Editor_pane; // pane record, defined with the view state below
  static const otter::log::Logger log_;

public:
  // Implementation state aggregates live in app/app_state.h (split out
  // of this header); the aliases preserve every App:: spelling.
  App();
  ~App();

  App(const App &) = delete;
  App &operator=(const App &) = delete;
  App(App &&) = delete;
  App &operator=(App &&) = delete;

  int run();

  // The event loop's exit latch: true once a quit got through the
  // save/busy/streaming deferrals and the on_before_quit veto (the run loop
  // stops on it; tests read it).
  bool quit_requested() const { return quit_requested_; }

  // One idle iteration of the event loop: when no event is waiting and no
  // quit was requested, it runs one paste/replay slice or the queued-input
  // replay; it always samples the bulk jobs for completion toasts. run()
  // calls this every iteration, so the test seam IS the production path.
  // Returns true when the frame changed.
  bool pump_idle(bool event_waiting = false);

  // Test seam: one synchronous frame for the frame-between tests
  // (replaces the After_menu_frame helper thread, which read
  // popups_.size()/backend_ from a second thread — formally a data
  // race). Must be called AFTER run() has returned successfully:
  // run()'s window_ and backend_ persist as members, so drawing and the
  // pointer hit tests keep working — a second run() does NOT
  // (quit_requested_ never resets), and a pre-run call (or one after a
  // FAILED startup) null-derefs window_/backend_: update_geometry and
  // draw use them unconditionally.
  //
  // Why pump-only is safe: run()'s per-iteration body is
  //   wait → update_geometry → dialog poll → drain → service_timers →
  //   pump_idle → reap → layout fix → draw-if-dirty,
  // and the seam replays that body minus the wait: update_geometry, the
  // SAME handle_event/sync_text_input drain over sdl::poll, service_timers
  // and one pump_idle pass (both are no-ops in the context-menu tests: no
  // armed search debounce, no paste/replay, no busy jobs — kept so the
  // frame stays a faithful loop iteration), the reap, the layout fix, and
  // an UNCONDITIONAL draw — run() draws only when dirty and skips the draw
  // once quit latches, so a card opened by run()'s final (quit-skipped)
  // iteration gets its frame here (never via the session-save dirty side
  // effect). Intentionally skipped: run()'s dialog_.poll() (no async
  // file dialog exists in these tests), the bulk-paste draw throttle
  // (no bulk work in these tests), the
  // drain's break on quit_requested_ (run() already latched it; a quit
  // event drained here still lands through handle_event), and run()'s
  // per-frame try/catch (an error aborts the test, which is what a test
  // wants). One SDL wrinkle the seam handles: run()'s final wait() queues
  // a poll sentinel that the quit break skips consuming — SDL dequeues it
  // only with the NEXT poll call, which then reports "no event" — so the
  // drain primes with one poll and re-polls when the first answer is empty.
  void pump_frame_for_test();
  // The service half of a frame, drivable before run() ever starts (the
  // loop's own call site is quit-gated, so a test that queues a deferred
  // jump and then quits would never drain it).
  void service_frame_for_test() { static_cast<void>(service_timers()); }
  // Same seam with the redraw signal exposed: the git display tests assert
  // that the tick which installs a new snapshot returns dirty.
  bool service_timers_for_test() { return service_timers(); }

  // Open-or-switch: a file already open in a tab switches to it; otherwise
  // the file opens in a NEW tab (an untitled, clean active tab is a
  // placeholder the file takes the place of). Opening never discards the
  // active buffer (that guard belongs to closing a tab), and the active
  // tab's cut job or save keeps running on its own buffer — so the only
  // failure modes are an unreadable file and a streaming edit (below) on
  // the ACTIVE tab.
  bool load_file(const std::string &path);

  // Open `text` as a named, generated buffer in a NEW tab of the focused
  // editor pane and make it active. The buffer has no path, so it gets no
  // undo journal, file watcher, recent-files record, session row, LSP
  // <path> binding or streaming path; `name` is its synthetic display
  // title. read_only must be true for generated buffers in V3 (the
  // parameter exists so V4 can open an editable result buffer through the
  // same seam). The user's current tab is never consumed.
  bool open_buffer_text(std::string name, std::string text, bool read_only);

  // The per-buffer read-only latch, resolved through the document's owning
  // tab. The Lua doc-write bindings (otter.buffer.insert/erase and the doc
  // usertype) consult this so a generated buffer cannot be edited through
  // the script surface; an unknown document is not read-only.
  bool document_read_only(const document::Document &doc) const;

  // -- tabs (stage 14) -----------------------------------------------------
  // Every tab keeps its own cursor, scroll, selection, undo journal and
  // view state; switching rebinds the shared surfaces (editor body, syntax
  // parse, LSP panels) to the new active buffer in O(1).
  std::size_t tab_count() const {
    Editor_pane *pane = focused_editor_pane();
    return pane != nullptr ? pane->tabs.size() : tabs_.size();
  }
  std::size_t active_tab_index() const {
    Editor_pane *pane = focused_editor_pane();
    return pane != nullptr ? pane->tabs.active : 0;
  }
  // The focused editor tab's monotonic id (0 without a tab). Test seam: a
  // rebuilt generated tab gets a fresh id even when the surrounding counts
  // look unchanged.
  std::uint64_t active_tab_id() const {
    Editor_pane *pane = focused_editor_pane();
    return pane != nullptr && pane->tab() != nullptr ? pane->tab()->id : 0;
  }
  // The tab holding `path`, or null. Compared by file identity, so a
  // relative path, a symlink or an 8.3 alias still finds the tab.
  Tab *find_tab_by_path(const std::string &path) const;
  // By monotonic identity (the style of find_tab_by_path): the id lookup
  // is the only sound way to re-find a background tab from an async LSP
  // response callback, where a captured Tab* could dangle (a close ran
  // between request and response) or name a recycled address.
  Tab *find_tab_by_id(std::uint64_t id) const;
  // False for an out-of-range or already-active index, or while a streaming
  // edit (a progressive paste, a replay, the input queued behind a paste)
  // runs on the ACTIVE editor: its queued keys must never reach another
  // buffer. A cut job or a save on either tab is no obstacle — each keeps
  // acting on its own buffer.
  bool switch_tab(std::size_t index);
  // Close one tab. Refused when the tab has unsaved edits (stage 14 wires
  // the Save / Don't save / Cancel card in front) or a busy save/edit job.
  // Closing the active tab activates its neighbor; closing the last tab
  // opens a fresh untitled one, so the list never empties.
  bool close_tab(std::size_t index);
  // The pane whose tab strip sits under the point (positional wheel over
  // the strip), or null.
  Editor_pane *strip_at(float x, float y);
  // Any tab with unsaved work (the quit guard; the status bar's dot tracks
  // the ACTIVE tab through doc_dirty()).
  bool any_tab_dirty() const;
  // Per-tab state behind the active one (tests and the Lua tab info read
  // these; the active tab's own accessors above answer for it). A bad
  // index throws: silently answering for tab 0 would hide the caller's bug.
  const document::Document &tab_document(std::size_t index) const;
  // Mutable form for the park/resume tests: a background tab's edit must
  // land between park and resume, and no production path does that (cut
  // mutations land in the cut frame; the watcher adopt resolves after the
  // switch-in resume), so the test drives the revision bump itself. Same
  // bad-index contract as the const form.
  document::Document &tab_document_mutable(std::size_t index);
  bool tab_dirty(std::size_t index) const;
  // The tab's latched external change (none / modified / deleted). The
  // status-install re-check and the watcher write the same latch; tests read
  // it to prove a background tab noticed a rewrite it never switched to.
  Tab::External_change tab_external_change(std::size_t index) const;
  // A cut streams into the tab's document, or its save is being written.
  bool tab_busy(std::size_t index) const;
  // Test seams over the single syntax engine: the parse counter proves a
  // switch-back neither reopens nor folds (parse_count unchanged), and
  // syntax_spans forwards the live highlight_spans (non-const: the engine's
  // span memoization mutates).
  std::uint64_t syntax_parse_count() const { return syntax_.parse_count(); }
  std::vector<syntax::Span> syntax_spans(std::size_t from, std::size_t to) {
    return syntax_.highlight_spans(from, to);
  }
  // The tab's path ("" for an untitled tab), and its caret as a 1-based
  // (line, char_col) pair. The Lua tab-info rows and the tests read these
  // for BACKGROUND tabs; the active tab's own accessors (session_path(),
  // the editor's cursor) answer for it too. A bad index throws, the same
  // contract as tab_document.
  std::string tab_path(std::size_t index) const;
  std::pair<std::size_t, std::size_t> tab_cursor(std::size_t index) const;
  // The one tab-strip row (spec §5.2/§7): built fresh from tabs_ at every
  // use and feeding BOTH surfaces — the Lua info rows (the binder
  // converts it into the Lua table) and the tabbar.render ask's tab_info
  // — so the two shapes cannot drift. Public like the other per-tab
  // accessors; the binder and the label ask read it.
  script::Tabbar_material tabbar_material(std::size_t index) const;
  // The tab strip's data, one item per open tab: rebuilt from tabs_ on
  // every use (draw and the press handler share it) and public because
  // the tabbar.render ask lives here — the label slot's answer and the
  // bar's click geometry can never disagree about a label, and tests read
  // the final labels straight off it.
  std::vector<ui::Tab_bar_item> tab_bar_items() const;
  // The same strip data for one pane's own tab list (each split pane draws
  // its own bar).
  std::vector<ui::Tab_bar_item> tab_bar_items(const Editor_pane &pane) const;
  // The tab bar (stage 14 F3). A tab's title is the basename of its session
  // path, "Untitled" when there is none (no Untitled-N numbering: the strip
  // order IS the identity). tab_status_text is the status bar's passive
  // segment for the ACTIVE tab: "<name>[ •] <i+1>/<n>" (1-based; the bullet
  // marks unsaved bytes), pure so tests read it without a frame.
  std::string tab_display_name(std::size_t index) const;
  std::string tab_status_text() const;

  // -- tab commands (stage 14 F2) ------------------------------------------
  // What the keys and M-x run: a thin layer over the machinery above, so
  // the command surface and the direct seams cannot drift.
  // Cycle the tab list (wraps). One tab: a silent no-op (switch_tab's
  // streaming-edit refusal still reports through its own notice).
  void tab_next();
  void tab_prev();
  // A fresh untitled tab becomes active; the outgoing one keeps its state
  // parked behind it. Refused mid-streaming-edit (the queued keys must
  // never reach another buffer) — false there, true on the append; the
  // otter.tab.new_untitled binding reports the refusal as its false.
  bool tab_new();
  // close_tab on the ACTIVE tab: busy refuses, dirty opens the
  // Save/Don't save/Cancel card, clean closes.
  void tab_close();
  // load_file the most recently closed tab's path (the entry is consumed
  // even when the file has vanished — repeated reopen walks back to older
  // entries). False = nothing to reopen or the open refused.
  bool tab_reopen();
  // The reopen list. Test seam (the commands never read it): RecencyLog
  // stores oldest-first, so items().back() is the newest close.
  const history::RecencyLog<std::string> &recently_closed() const {
    return recently_closed_;
  }

  // -- open-document watching (test seams) --------------------------------
  // The watcher services events from the main loop, but the policy is a
  // pure function of (event, monotonic time) so tests can drive it without
  // real I/O. handle_watch_event applies self-write suppression and queues
  // the event through the 150 ms trailing debounce; watch_events_due drains
  // due entries through the policy and returns whether a redraw is due.
  void handle_watch_event(const file::Watch_event &event, std::uint64_t now_ms);
  // The multi-instance guard: called once from the constructor after the
  // workspace root is known. The first instance takes the workspace's
  // exclusive writer lock; a second one (same data dir, same root) is
  // read-only.
  void acquire_workspace_lock();
  bool watch_events_due(std::uint64_t now_ms);
  // Reconcile the watcher's directory registrations with the file tree's
  // expanded directories (root included; expanded-under-collapsed excluded
  // — invisible state gets no watch). Runs only after a tree mutation (the
  // Tree::generation gate) and creates the backend itself, so browse-only
  // sessions watch too. Test seam, mirroring handle_watch_event:
  // production calls it from the timer block, before the watcher poll.
  void sync_tree_watches();

  static detail::Tree_watch_diff
  tree_watch_reconcile(std::vector<std::string> wanted,
                       const std::set<std::string> &registered,
                       const std::map<std::string, std::uint64_t> &stamps,
                       std::uint64_t now, std::size_t cap);
  // Test seam: the active watcher backend (null until the first tree sync
  // or document open created it). Read-only: tests assert registration
  // state through watching().
  const file::File_watcher *watcher() const { return watcher_.get(); }
  // Record a completed save for self-write suppression (events for this
  // path inside the 500 ms window are ignored).
  void note_save_for_watch(const std::string &path, std::uint64_t now_ms);
  // The session's path ("" after the open file was deleted on disk).
  const std::string &session_path() const { return tab().session.path(); }

  // -- git status wiring (phase 18) ---------------------------------------
  // The client/cache pair is null under OTTER_NO_GIT (the headless suites)
  // and non-null otherwise. Tests read the kernel state through these; the
  // status bar and tree marks read the derived state below.
  git::Client *git_client() { return git_client_.get(); }
  const git::Client *git_client() const { return git_client_.get(); }
  git::State_cache *git_cache() { return git_cache_.get(); }
  const git::State_cache *git_cache() const { return git_cache_.get(); }
  // The commit page/detail cache behind the History tab (null under
  // OTTER_NO_GIT, like the client/status cache pair).
  git::Log_cache *git_log_cache() { return git_log_cache_.get(); }
  const git::Log_cache *git_log_cache() const { return git_log_cache_.get(); }
  // The History page scope changed (otter.git.set_history_all or the
  // history.all config): drop the cached pages, forget the "more" marker,
  // clear the visible rows so the old scope cannot stay selectable, and
  // refetch/repaint when the History tab is visible. Main thread only.
  void git_history_mode_changed();
  // Completed discoveries observed by the service seam (test seam: settles
  // the "did the constructor path reach install" question without sleeps).
  std::uint64_t git_install_count() const { return git_install_count_; }
  // EXT26 test seams: every SETTLED status read (whether or not it installed
  // a new snapshot) and every stat the install-time re-check performed. The
  // pair proves the install_seq gate actually skips the stat sweep on an
  // identical poll.
  std::size_t git_status_settles_for_test() const {
    return git_status_settles_;
  }
  std::size_t stale_recheck_stats_for_test() const {
    return stale_recheck_stats_;
  }
  // Async otter.git jobs (run_async / typed wrappers) still pending dispatch:
  // the plugin's chained completion callbacks (commit -> after-state capture
  // -> undo record) keep this non-empty until the whole flow has settled.
  std::size_t git_pending_jobs_for_test() const { return git_pending_.size(); }
  // Drive the re-check directly (the save-in-flight skip needs the job still
  // held, which a full service tick would already have completed). Same
  // contract as the install-path call.
  void recheck_stale_tabs_for_test() { recheck_stale_tabs(); }

  // -- otter.git transport (G-K9) -----------------------------------------
  // The App owns the pending-job table (plain slot/generation/cancel state,
  // no sol); the binder registers the Lua callback with the engine and
  // calls these. Completions dispatch from service_git_jobs() on the main
  // thread. Each runner returns false when the job was refused (no kernel,
  // no bound repository, shutting down, or a null slot).
  //
  // EXT27's kernel gate for every write transport: true (and a "Read-only
  // instance" warning posted) when another instance owns this workspace's
  // writer lock, so the caller must refuse before evaluating any
  // request_*. Reads never call it; git_run_argv consults it only for argv
  // that is not a classified read.
  bool git_refuse_read_only();
  bool git_run_argv(std::uint64_t job_id, std::vector<std::string> args);
  bool git_run_shell(std::uint64_t job_id, std::string command_line);
  // The typed write transports (G-V2c-2) behind the otter.git.stash_* and
  // otter.git.worktree_* bindings: each submits the matching kernel write
  // against the bound root and stores its slot for the service drain. False
  // when the request was refused (no kernel/root, shutting down) and no
  // callback is coming.
  bool git_stash_pop(std::uint64_t job_id, std::size_t index);
  bool git_stash_apply(std::uint64_t job_id, std::size_t index);
  bool git_stash_drop(std::uint64_t job_id, std::size_t index);
  // git reset --soft|--hard <oid> (G-L5's undo/redo transport).
  bool git_reset(std::uint64_t job_id, std::string oid, bool hard);
  // G-L3 smart checkout/merge transports. A non-mutating verdict (0 clean,
  // 1 would_overwrite with a NUL path list in `out`, 2 worktree_elsewhere
  // with the worktree path), a stash push, the sequential save-all batch and
  // the per-tab edit lock. Each returns false when refused (no kernel/root,
  // shutting down, or a save-all batch already running).
  bool git_would_overwrite(std::uint64_t job_id, std::string target,
                           git::Overwrite_op op);
  bool git_stash_push(std::uint64_t job_id, std::string message);
  bool git_save_all_dirty(std::uint64_t job_id);
  bool git_set_edit_lock(bool on);
  // `mode` picks the branch outcome: existing_branch checks out `branch`,
  // new_branch creates it at HEAD, detached ignores it. Each submits against
  // the bound root; the kernel validates the branch name. Prune only drops
  // admin records whose directories are gone.
  bool git_worktree_add(std::uint64_t job_id, std::filesystem::path path,
                        std::string branch, git::Worktree_add_mode mode);
  // `force` overrides the kernel's dirty/unpushed refusal; the confirmation
  // is an owner/Lua policy, the client only carries the flag.
  bool git_worktree_remove(std::uint64_t job_id, std::filesystem::path path,
                           bool force);
  bool git_worktree_lock(std::uint64_t job_id, std::filesystem::path path);
  bool git_worktree_unlock(std::uint64_t job_id, std::filesystem::path path);
  // Move the linked worktree at `from` to `to`; a reversible write with no
  // confirmation card. Repair reconnects admin data after a manual move, so
  // its path is required (an empty one is refused here). Both submit against
  // the bound root and store the slot for the service drain.
  bool git_worktree_move(std::uint64_t job_id, std::filesystem::path from,
                         std::filesystem::path to);
  bool git_worktree_repair(std::uint64_t job_id, std::filesystem::path path);
  bool git_worktree_prune(std::uint64_t job_id);
  // The typed tag and remote writes behind the otter.git.tag_* and
  // otter.git.remote_* bindings: each submits the matching kernel write
  // against the bound root and stores its slot for the service drain. The
  // kernel validates the name/URL before any process starts.
  bool git_tag_create(std::uint64_t job_id, std::string name);
  bool git_tag_delete(std::uint64_t job_id, std::string name);
  bool git_remote_add(std::uint64_t job_id, std::string name, std::string url);
  bool git_remote_remove(std::uint64_t job_id, std::string name);
  // The local branch writes behind the otter.git.branch_* bindings. Create
  // checks the new branch out (`git checkout -b`); delete is `git branch -d`
  // (or -D when force); rename is `git branch -m`. The kernel validates every
  // name before any process starts.
  bool git_branch_create(std::uint64_t job_id, std::string name);
  bool git_branch_delete(std::uint64_t job_id, std::string name, bool force);
  bool git_branch_rename(std::uint64_t job_id, std::string from,
                         std::string to);
  // Network transports behind the otter.git.fetch/pull/push bindings. Each
  // submits the matching kernel request (network lane) against the bound
  // root; an empty remote means git's default. Pull takes no remote and runs
  // `git pull --no-edit`.
  bool git_fetch(std::uint64_t job_id, std::string remote);
  bool git_pull(std::uint64_t job_id);
  bool git_push(std::uint64_t job_id, std::string remote);
  // Stores one typed request beside the raw jobs. A synchronously rejected
  // write (a failed slot with id 0) is still stored so its error reaches the
  // Lua callback; a null slot (shutting down) returns false.
  bool git_submit_typed(std::uint64_t job_id, git::Git_request request);
  // Marks the entry cancel-requested (its callback already left the engine
  // registry); true iff the job was pending. The process is not killed.
  bool git_cancel_job(std::uint64_t job_id);
  // Main-thread frame seam: settles finished jobs into engine callbacks.
  void service_git_jobs();
  // Interactive GIT_EDITOR (G-K10) behind otter.git.commit_editor(cb): starts
  // `git commit` with the kernel's editor helper and opens its message.txt as
  // an editable path-backed tab. The completion delivers the kernel's result
  // through the same Git_jobs callback registry as service_git_jobs. Returns
  // false when the request was refused (no kernel/root/cache, shutting down,
  // or a null slot); no callback is then coming. Main thread only.
  bool git_commit_editor(std::uint64_t job_id);
  // Main-thread frame seam: watches pending editor sessions, opens the message
  // tab once the helper publishes its request, writes accept/reject markers
  // when the tab dies, and drains finished slots into the Lua callbacks.
  void service_git_editor();
  // Test seams: how many editor sessions are live, and the hard deadline the
  // next git_commit_editor hands to the kernel (nullopt restores the default).
  std::size_t git_editor_sessions_for_test() const {
    return git_editor_sessions_.size();
  }
  void set_git_editor_timeout_for_test(std::chrono::milliseconds timeout) {
    git_editor_timeout_override_ = timeout;
  }
  void clear_git_editor_timeout_for_test() {
    git_editor_timeout_override_.reset();
  }
  // The active caret's 1-based line (the {{line}} custom-command token).
  std::size_t current_cursor_line() const;
  // Fills the §七 operation flags from the per-worktree git dir (a display
  // hint; the probe can race a concurrent git write).
  void git_fill_operation_flags(git::Branch_status &branch) const;

  // -- git status presentation (phase 18, V1b) -----------------------------
  // The status bar's branch label and the tree's mark table, both derived
  // from the cache snapshot on the service tick. `git_display_updates`
  // counts the ticks that actually changed them (the redraw signal).
  const std::string &git_branch_text() const { return git_branch_text_; }
  // The mark for a tree node path (0 = none). The row's own normalized path
  // hits the map directly; a differing spelling takes the lexical fallback.
  char git_mark_at(const std::filesystem::path &path) const;
  std::uint64_t git_display_updates() const { return git_display_updates_; }
  // The branch text the last drawn frame painted (empty = the segment was
  // hidden or fitted away). Tests assert the segment without pixel access.
  const std::string &drawn_git_branch() const { return drawn_git_branch_; }

  // -- diff split view (phase 18, V3b) ------------------------------------
  // Main thread. Opens (or re-focuses) a two-pane row split showing the diff
  // of `path` for `range`. The unified diff and both side texts are fetched
  // asynchronously on the service tick (service_diff_jobs); this call only
  // validates and queues. False with a status notice when the request cannot
  // start (no repository, commit_range without both revisions, a refused
  // split).
  bool open_diff(std::string path, git::Diff_range range, std::string a = {},
                 std::string b = {});
  // The untracked-file form: `git diff` has no index side for a file git
  // does not know, so the pair is built from an empty temp file against the
  // worktree path (--no-index, exit 1 is a difference).
  bool open_diff_untracked(std::string path);
  // Test seam: how many live diff pairs the App records (dead sides are
  // pruned first).
  std::size_t diff_pair_count();
  // Test seam: run the sync pass a scroll command runs after moving a view.
  void after_view_scroll_for_test() { after_view_scroll(); }

  // -- git panel (phase 18, V2a; config G18-EXT4) --------------------------
  // Shows and focuses the git panel; a second call on the focused visible
  // panel hides it (the terminal toggle's shape). The panel is a lazily
  // created singleton, docked per otter.git.panel.position on first show;
  // the default startup layout never changes.
  bool git_panel_toggle();
  ui::Git_view *git_panel_view() const { return git_panel_; }
  // The active tab's strip index under the current tab_order. The view
  // paints the same index; both move together on a switch and a reorder
  // keeps the active KIND while this index follows it.
  std::size_t git_panel_active_tab() const { return git_panel_active_slot(); }
  // Test seam: whether the conflict-collapse edge currently holds the panel
  // at the minimum ratio.
  bool git_panel_conflict_collapsed() const {
    return git_panel_conflict_collapsed_;
  }
  // Diagnostics: how many typed Branches/Tags/Remotes/Stash/Worktree reads
  // were ever queued (the install-refresh tests assert the visible tab
  // refetched).
  std::uint64_t git_panel_branch_loads() const {
    return git_panel_branch_loads_;
  }
  // Test seam: typed list reads still in flight. A failing read settles
  // asynchronously on the worker; tests wait for it instead of guessing a
  // wall-clock span (spawn time differs by platform).
  std::size_t git_panel_pending_loads_for_test() const {
    return git_panel_loads_.size();
  }
  std::uint64_t git_panel_tag_loads() const { return git_panel_tag_loads_; }
  std::uint64_t git_panel_remote_loads() const {
    return git_panel_remote_loads_;
  }
  std::uint64_t git_panel_stash_loads() const {
    return git_panel_stash_loads_;
  }
  std::uint64_t git_panel_worktree_loads() const {
    return git_panel_worktree_loads_;
  }
  // Test seam only: replace every ref-list TTL (Branches/Tags/Remotes/Stash/
  // Worktrees) with one span so a case can expire them without sleeping.
  // `git_panel_clear_list_ttl_for_test()` restores the production table
  // (30/30/30/10/5 s); production code never calls either.
  void git_panel_set_list_ttl_for_test(std::chrono::milliseconds ttl) {
    git_panel_list_ttl_override_ = ttl;
  }
  void git_panel_clear_list_ttl_for_test() {
    git_panel_list_ttl_override_.reset();
    git_panel_list_clock_offset_ = std::chrono::milliseconds::zero();
  }
  // Test seam: advance the ref-list clock without sleeping, so a case can
  // show a per-kind timestamp growing stale while another kind just installed.
  void git_panel_advance_list_clock_for_test(std::chrono::milliseconds delta) {
    git_panel_list_clock_offset_ += delta;
  }
  // Asks the cache for a refetch without clearing the visible snapshot: the
  // panel keeps its rows until the new install lands (mark_dirty, then
  // ensure_fresh). True when a refetch was submitted; false with no bound
  // repository or when a status job is already in flight (mark_dirty latches
  // the request, so the poll after that job refetches).
  bool git_refresh_status();
  // Test seam only (production code never calls this): drop every git watch
  // so a test proves a snapshot/panel advance came from an explicit
  // refresh_status(), not the .git watcher. Watches are re-registered only
  // on a repository root change (git_sync_watches).
  void git_clear_watches_for_test() { git_clear_watches(); }
  // Test seam only: drop one open-document watch so a later on-disk delete
  // never reaches the tab (the loaded buffer keeps its path and edits).
  void unwatch_key_for_test(const std::filesystem::path &path);
  // The focused panel's git view, or null. The shared list vocabulary
  // (list_next/list_prev/...) routes here before the file tree.
  ui::Git_view *focused_git_view() const;

  // Opens the redirect text prompt with `title`; Enter calls on_submit with
  // the typed line (possibly empty), Esc/cancel calls on_cancel when set.
  // Returns whether the prompt opened or was queued: a cancel hook that
  // opens another prompt runs inside the state switch, where opening one
  // directly would leave it under a non-prompt state — such an open parks
  // in pending_prompt_ and the service tick shows it once the switch ends.
  bool open_text_prompt(std::string title, std::string initial,
                        std::function<void(const std::string &)> on_submit,
                        std::function<void()> on_cancel = {});
  // Drops a queued prompt's callbacks while the owning Lua state can still
  // free them (the reload sweep calls this before lua_.reset()).
  void clear_pending_prompt();

  // Text state (status display and tests read through these).
  document::Document &document() { return tab().doc; }
  editor::Editor &editor() { return tab().editor; }
  // The active editor view's line cache (out-of-line: app.h must not pull
  // ui/editor_view.h).
  editor::Viewport &viewport();
  // The PRIMARY editor body (the pane that anchors the shell; with splits
  // the focused pane's body is active_editor_view()/editor_panel_at()).
  // Tests and the shell query its scrollbar hit test and geometry. It owns
  // no document state of its own.
  ui::Editor_view &editor_panel() { return *editor_view_; }
  // Apply a view configuration change to EVERY pane's view: the Lua knobs
  // and the toggle commands address the same set, so the two entry paths
  // cannot drift (new panes inherit the primary body's config at creation).
  void for_each_pane_view(const std::function<void(ui::Editor_view &)> &fn);
  // How many editor panes the split view currently shows (test seam).
  std::size_t editor_pane_count() const { return editor_panes_.size(); }
  // One pane's body by registration order (test seam / future Lua).
  ui::Editor_view &editor_panel_at(std::size_t index) {
    return *editor_panes_.at(index)->view;
  }
  // Total parked per-pane scroll anchors across all panes (test seam): the
  // per-tab maps must shed entries when their tab dies — ids are never
  // reused, so residue here grows without bound.
  std::size_t parked_anchor_count() const;
  // Move a tab between panes (the drag-and-drop model): `index` is
  // pane-relative in the FOCUSED pane; `at` is the destination insertion
  // index (clamped). Moving into the same pane reorders it.
  // Drag-to-edge split: split the focused pane and move `tab` into the new
  // pane (public for the drag tests; the drop path calls it after arming).
  void split_with_tab(Tab *tab, ui::Split_direction direction, bool new_first);
  bool move_tab_to_pane(std::size_t index, std::string_view target_pane,
                        std::size_t at);
  // The file sidebar's model (the content widget is a view over it). Tests and
  // the future Lua binding re-root it; set_root reads the top level
  // immediately and a missing/unreadable path leaves the tree empty.
  file::Tree &file_tree() { return file_tree_; }
  void set_file_tree_root(const std::filesystem::path &path);

  // Script-facing panel lifecycle: create instantiates a built-in-kind
  // widget under a NEW id; the panel starts unplaced (empty rect) until
  // otter.layout.set names it. Only script-created panels are destroyable —
  // the built-in three carry App wiring (activate callback, output sink,
  // editor state). "editor"/"output" are singletons.
  bool create_panel(const std::string &id, const std::string &kind);
  bool destroy_panel(const std::string &id);
  // The ids otter.panel.create minted (destroy_panel's allow-list). The
  // rollback sweep reads it to diff the live script-created set against a
  // snapshot's.
  const std::vector<std::string> &created_panels() const {
    return created_panels_;
  }
  // Panels parked by destroy_panel and not yet reaped (test seam: the pile
  // drains at the frame seam — run()/pump_frame_for_test — so a production
  // frame never observes it).
  std::size_t pending_grave_count() const { return panel_graveyard_.size(); }
  // Tree-driven activation: opens the file but keeps the tree focused.
  bool open_from_file_tree(const std::filesystem::path &path);
  // Best-effort canonicalization: the raw spelling on any failure (recent
  // history stores and compares with the same contract).
  std::string canon_path_or_same(const std::string &path);

  // -- terminal (stage 15) ---------------------------------------------------
  // The built-in terminal panel is hidden and LAZILY started: no shell runs
  // until the first open. These are also the Lua surface
  // (otter.terminal.open/close/running/send/spawn).
  bool terminal_open();
  // (Re)creates the offscreen frame target at the current output size; false
  // when the backend cannot render offscreen (direct path stays in use).
  bool ensure_frame_target();
  bool terminal_close();
  bool terminal_running();
  bool terminal_send(std::string_view text);
  bool terminal_spawn(const std::string &shell, const std::string &working_dir);

  // -- workspace -----------------------------------------------------------
  // The workspace is the "current directory" every file operation starts
  // from (C-x C-f / the file manager / otter.workspace). It is deliberately
  // separate from the file tree root: otter.filetree.set_root re-points the
  // tree locally without moving the workspace, while set_workspace validates
  // the directory and re-roots the tree (the workspace view) as well.
  const std::filesystem::path &workspace_root() const {
    return workspace_root_;
  }
  // True when another instance owns this workspace's writer lock: the
  // session, navigation and recent-file stores stay untouched, and the
  // status bar names the state. Undo already degrades per file (its journal
  // lock falls back to memory).
  bool read_only() const { return read_only_; }
  // Narrow UTF-8 form; empty when no workspace or an unrepresentable path.
  std::string workspace_root_string() const;
  bool set_workspace(const std::filesystem::path &dir);
  // Open the chooser; browsing is Enter, committing is Ctrl-Enter. Also the
  // body behind otter.workspace.switch and the C-x C-p binding.
  void workspace_switch();

  // -- session persistence (v2 JSON) ---------------------------------------
  // The open tabs with their cursor/selection/scroll, at
  // config_dir()/workspaces/<sha256 of the canonical workspace root>.json
  // (session.h). One file per workspace, so two windows on different roots
  // never overwrite each other.
  // Immediate atomic write; false = I/O failure (logged) or the feature
  // gate. The gate (OTTER_NO_SESSION) is the headless tests' escape hatch:
  // every suite that constructs App through headless_app_env gets
  // OTTER_NO_SESSION=1 plus pinned data dirs, so no suite but session_test
  // (which pins its own OTTER_CONFIG_DIR and opts out) can reach the
  // developer's real config dir.
  bool save_session();
  // Read + open + clamp. Env-gated (OTTER_NO_SESSION). Called from main()
  // after construction and before its argv open — the placement rationale
  // (why not the constructor) is the constructor's comment. Returns the
  // restored tab count (0 = the gate, a missing/corrupt file, or no row
  // produced a tab): otter.session.restore reports `restored > 0`, and
  // "true when it ran" would be false on every early return.
  std::size_t restore_session();
  // The apply half of restore_session (see app_history.cpp): the fresh-state
  // assumption is the caller's job — the dashboard's in-place restore tears
  // down to the same fresh state first. Returns the restored tab count.
  std::size_t apply_session_data(const Session_data &session);
  // The startup dashboard (the body lives in app_history.cpp): every launch
  // lands on it instead of auto-restoring a session; resume is explicit.
  // Skipped when sessions are off, an argv file is given, or
  // OTTER_NO_DASHBOARD is set (tests). Registers the panel lazily so the
  // default (no-dashboard) path stays byte-identical.
  void enter_dashboard(bool argv_file);
  // True while the startup dashboard owns the window (no workspace
  // engaged). Gates session saves (M4): a quit flush must not overwrite a
  // workspace's session file with the dashboard layout.
  bool dashboard_active() const { return dashboard_active_; }
  // The dashboard's in-place resume (app_history.cpp): parse any
  // workspace's session file and apply it in place — teardown to the fresh
  // shape, switch the workspace root, apply layout+tabs. Dirty tabs block
  // behind a modal decision; busy tabs, vetoes and bad files refuse with a
  // status notice.
  bool apply_workspace_session(const std::string &session_path);
  // Dashboard row plumbing (app_history.cpp): the resume list rebuilds from
  // the session enumeration + recency; activation routes by row action
  // (workspace resume / recent file / user config). exit_dashboard_to_default
  // swaps the default tree back in and re-engages the startup workspace.
  void rebuild_dashboard_rows();
  // The welcome logo (OTTER_RESOURCE_DIR, then the executable dir): missing
  // is fine, the view keeps the plain title.
  void load_dashboard_logo();
  void dashboard_activate_row(const ui::Dashboard_view::Row &row);
  void exit_dashboard_to_default();
  // The plugin manager (phase 20, WP6): a C++-created panel over the
  // catalog. open_plugin_manager leaves the dashboard, creates/focuses the
  // singleton panel and rebuilds its rows; close restores the default
  // layout. reload_plugins() runs the wholesale reload and reopens the
  // manager when it was open (the reload sweeps App-created panels back to
  // the baseline). plugin_activate_row toggles a plugin row (persisting
  // plugins.json) or trusts the workspace on the synthetic trust row.
  void open_plugin_manager();
  void close_plugin_manager();
  void rebuild_plugin_rows();
  void plugin_activate_row(const ui::Plugin_view::Row &row);
  // Manager install/remove (phase 20 follow-up): install asks for a local
  // directory or .lua path (an existing destination offers a replace
  // confirmation), remove deletes the installed copy of the selected user
  // plugin after a confirmation card. Both request the deferred reload.
  void plugin_install_prompt();
  void plugin_install_path(const std::string &source, bool overwrite);
  void plugin_remove_selected();
  void reload_plugins();
  // The deferred reload's panel hand-off: service_timers runs it after
  // ScriptEngine::tick() consumed the request, so a reload is never
  // synchronous under a Lua call stack.
  void finish_deferred_reload();
  ui::Plugin_view *plugin_view() { return plugin_view_; }
  // The manager's highlighted row id (empty when the manager is closed or
  // nothing is selectable): captured before a reload sweep so the reopened
  // manager keeps the highlight.
  std::string plugin_selected_id() const;
  // Workspace plugins (WP7): the startup/switch trust card and its action.
  // maybe_prompt_workspace_trust() prompts once per canonical root per
  // session when the root holds untrusted candidates; trust_workspace_plugins
  // records the decision and reloads when the root is the active workspace.
  void maybe_prompt_workspace_trust();
  bool trust_workspace_plugins(const std::string &root);
  // Called at the end of set_workspace: notice + (when untrusted candidates
  // exist) the trust card. Never reloads by itself — Plugins: Reload is the
  // explicit apply path; records from the old root already carry `stale`.
  void notify_workspace_changed();
  // The discard across EVERY tab (quit_forget's helper, now also the
  // dashboard's "Discard and resume" card choice): dropping unsaved bytes is
  // an explicit decision, never a silent one.
  void discard_all_unsaved();
  // Throttled dirty mark: open/switch/rename/workspace call this; the 1 s
  // flush rides the service tick (cursor-only motion does NOT mark — quit's
  // immediate flush captures the final state anyway).
  void note_session_change();
  // Remove this workspace's session file. Gated on the session feature
  // like every entry point; false = the gate, an unrepresentable path, or
  // the remove failing. True when the file is gone (a file that never
  // existed is gone too). otter.session.clear's body.
  bool clear_session();
  // Time-injected flush seam (the service tick passes history::now_ms()).
  // True when a write happened.
  bool service_session_save(std::uint64_t now_ms);
  // The path this workspace's session file lives at (test seam).
  std::string session_file_path() const;

  // -- search / replace ----------------------------------------------------
  // The query is the only persistent state; matches are recomputed from the
  // live document on every navigation/replacement, so an edit can never
  // leave stale byte ranges behind.
  // The search session (D5b): query, options, scan engine, debounces and
  // highlight bookkeeping -- one value where thirteen public data members
  // used to be. The accessors below stay the surface.
  detail::Search_session search_;
  // Clipboard mirroring for explicit copies/cuts (default off; paste reads
  // the unnamed register regardless).
  bool clipboard_sync_ = false;
  std::size_t clipboard_max_bytes_ = 8u << 20; // 8 MiB cap on mirrored text
  std::size_t history_cache_bytes_ = 32u << 20;

  std::string last_search_query_;
  std::string last_replace_text_;
  // A query change selects the nearest match as soon as results land.
  bool search_jump_pending_ = false;
  // Whether the landing writes the nav-timeline pair: a submitted '/' is a
  // jump; incremental typing and option toggles are plain motion.
  bool search_jump_record_ = false;
  // A replace-all submitted while the scan was still running: it waits for
  // the scan to finish (so "replace all" really means all known matches),
  // shows "Waiting for search...", and Esc cancels it.
  std::optional<std::string> pending_replace_all_;

  detail::Search_nav_job nav_job_;

  detail::Replace_all_job replace_all_job_;
  bool replace_all_active() const { return replace_all_job_.active; }
  // A document change marks the results STALE instead of re-scanning the
  // whole document: a burst of typing would otherwise restart the scan once
  // per keystroke (a 2 GiB file pays a full pass each time). A non-empty
  // deadline IS the stale predicate — the rescan runs when it expires.
  // Reset the scan's results and pending jumps but KEEP the query (a
  // restart), and the full "no results, no query" reset every path that
  // drops the search must run.
  void reset_scan_state();
  void drop_search_results();
  // The viewport-highlight scan recompiles the query on every refresh (each
  // edit frame, each scroll). Compilation is pure — the pattern's flags are
  // the only inputs — so the program is cached until the query or the regex
  // mode changes (whole-word is a scan-time filter, not a compile option).
  // The compiled highlight program together with the query it was built
  // from — one optional instead of a cache key kept in sync by hand.
  struct Cached_highlight {
    std::string query;
    bool regex = false;
    editor::Regex_program program;
  };
  std::optional<Cached_highlight> highlight_cache_;
  // Live search debounce: typing arms a deadline instead of scanning per
  // keystroke; the service tick (or the post-event check) runs the query
  // when it expires. Enter submits immediately and drops the deadline.
  void service_search_debounce();
  void start_replace_all(std::string replacement);
  void service_replace_all();
  void cancel_replace_all();
  // Esc's first job: a queued replace-all, a running replace or a running
  // nav search is cancelled with its summary notice. True when one was.
  bool cancel_streaming_jobs();
  void service_search_nav();
  void cancel_search_nav();
  // (Re)start the background scan for the active query from the caret.
  void restart_search_scan();
  // One frame's worth of the search pipeline: feed chunks, publish
  // results, land a pending jump.
  void service_search();
  void toggle_whole_word_search();
  void toggle_regex_search();
  // Surface a compile error / timeout in the status line; true when one was
  // reported (callers then stop: there is no reliable match list).
  bool note_search_problem();
  // Drop the active search and its incremental cache (the current match
  // selection is left alone; Esc/selection clearing is a separate action).
  void clear_search();
  void notify_prompt_change();
  void open_search_prompt();
  // Search/replace prompt titles carry the sticky whole-word state: without
  // a visible marker a leftover "on" filters every later query silently.
  std::string search_prompt_title(std::string_view base) const;
  void apply_search(std::string query);
  void search_move(bool forward);
  void search_select_all();
  void open_replace_prompt(bool all);
  void replace_current(bool all, std::string replacement);
  // Memoized match computation: returns the live cache's list (compute on
  // query/mode change; the change listener invalidates on edit). Callers
  // that mutate the document must COPY before editing.
  const std::vector<editor::Search_match> &search_matches() const;
  // Capture spans for the current match list (valid after search_matches()
  // filled the cache; empty outside regex mode with capturing groups).
  const std::vector<editor::Regex_captures> &search_captures() const;
  // Regex-mode replacement templates: \0..\9 expand to the capture spans,
  // \\ is a literal backslash, unknown escapes stay as written. `captures`
  // is null (or lacks a slot) when the search had no captures — the escape
  // then stays literal text. Literal-mode callers pass nullptr.
  std::string expand_replacement(const editor::Regex_captures *captures,
                                 const std::string &template_text) const;
  // The shared tail of every search command (matches -> problem notice ->
  // locate -> select -> result line). False when nothing was selected.
  bool locate_and_select_match(std::size_t from, bool forward,
                               bool record_jump = false);
  // Push the current match set into the view (sync at mutations; the draw
  // path only serves the dirty flag for doc edits on huge files).
  void refresh_search_highlights();
  // Literal search scans the document in bounded windows (with one query
  // length of context on each side) so a multi-GB buffer never materializes
  // as one string on the input thread. Regex keeps the single-copy path:
  // PCRE2 sees the whole subject, so anchors and lookarounds stay correct.
  std::vector<editor::Search_match> literal_search_matches() const;
  void select_search_match(const editor::Search_match &match);
  void note_search_result(std::size_t index, std::size_t count);
  // Push the current caret into the navigation timeline (before a jump).
  void record_nav_point();
  void record_nav_point_at(std::size_t byte);

  // -- history (otter.history) ---------------------------------------------
  // Read-only views for the Lua binder; mutations go through the
  // commands or the clear/set helpers below.
  const history::NavigableTimeline<history::NavEntry> &
  navigation_history() const {
    return nav_;
  }
  const history::RecencyLog<history::RecentFile> &recent_files() const {
    return recent_;
  }
  const history::RecencyLog<std::string> &command_history() const {
    return command_history_;
  }
  const history::RecencyLog<std::string> &search_history() const {
    return search_history_;
  }
  const history::RecencyLog<history::ReplacePair> &replace_history() const {
    return replace_history_;
  }
  void clear_navigation_history();
  void clear_recent_files();
  void clear_command_history();
  void clear_search_history();
  void clear_replace_history();
  void set_navigation_max_size(std::size_t size);
  void set_recent_max_size(std::size_t size);
  void set_command_max_size(std::size_t size);
  void set_search_max_size(std::size_t size);
  // True while a file-tree click is running its activation: the file opens
  // into the editor but the TREE keeps the keyboard (VS Code-style click).
  bool tree_click_open_ = false;
  void set_search_timeout_ms(std::uint32_t milliseconds);
  std::uint32_t search_timeout_ms() const { return search_.timeout_ms; }

  // -- clipboard sync (otter.option) ------------------------------------------
  // The editor's registers are the paste source; the system clipboard only
  // mirrors explicit copies/cuts when clipboard_sync is on (default off —
  // a 128 MiB cut once blew up SDL's UTF-16 conversion into 2.88 GiB).
  bool clipboard_sync() const { return clipboard_sync_; }
  void set_clipboard_sync(bool enabled) { clipboard_sync_ = enabled; }
  std::size_t clipboard_max_bytes() const { return clipboard_max_bytes_; }
  void set_clipboard_max_bytes(std::size_t bytes) {
    clipboard_max_bytes_ = bytes;
  }
  // The undo journal's payload-cache budget (applied to journals opened
  // after the change, through every tab's Editor; a tab opened later gets
  // it through wire_tab).
  std::size_t history_cache_bytes() const { return history_cache_bytes_; }
  void set_history_cache_bytes(std::size_t bytes) {
    history_cache_bytes_ = bytes;
    for (const auto &t : tabs_)
      t->editor.set_journal_payload_cache_bytes(bytes);
  }

  void set_regex_search(bool enabled);
  // Live-search debounce in milliseconds (0 scans on the same event; tests
  // and Lua use it). Enter submits immediately and bypasses the deadline.
  void set_search_debounce_ms(std::uint32_t milliseconds) {
    search_.debounce_ms = milliseconds;
  }
  std::uint32_t search_debounce_ms() const { return search_.debounce_ms; }
  // Idle delay before an edit's stale search results are re-scanned (0
  // rescans on the next service tick; tests use it).
  void set_search_rescan_delay_ms(std::uint32_t milliseconds) {
    search_.rescan_delay_ms = milliseconds;
  }
  std::uint32_t search_rescan_delay_ms() const {
    return search_.rescan_delay_ms;
  }
  bool search_results_stale() const { return search_.rescan_due.has_value(); }
  bool regex_search() const { return search_.regex; }
  void set_replace_max_size(std::size_t size);
  // Open recent entry `index` (0 = newest) through the normal
  // unsaved-changes guard; false for a missing entry or a failed open.
  bool open_recent(std::size_t index);

  // -- file operations (tree prompt handlers + otter.file) -----------------
  // The shared operation bodies: each refreshes the tree (and selects what it
  // produced), keeps the session plus watcher coherent when they touched the
  // open document, and returns false with file::message in the status notice
  // on failure. No prompting — the Lua caller owns its own UX.
  bool apply_file_new(const std::filesystem::path &target, bool directory);
  bool apply_file_rename(const std::filesystem::path &old_path,
                         const std::filesystem::path &new_path);
  bool apply_file_delete(const std::filesystem::path &target);
  bool apply_file_copy(const std::filesystem::path &source,
                       const std::filesystem::path &destination);
  bool apply_file_move(const std::filesystem::path &source,
                       const std::filesystem::path &destination);
  // The output log content (otter.output's target). append_output is the
  // public write path: it appends and, the first time output appears while the
  // panel is hidden, shows the panel without stealing focus.
  ui::Output_view &output_panel();
  void append_output(std::string line);
  // The file sidebar content (otter.filetree's target). The model above is the
  // data; this is the widget the Lua binding drives (reveal, expand, icons).
  ui::File_tree_view *file_tree_panel() { return file_tree_view_; }
  const ui::File_tree_view *file_tree_panel() const { return file_tree_view_; }
  // The ACTIVE tab's registered key (absolute, normalized) — the tests'
  // single-path seam; "" when it has no path, is not registered, or the
  // platform has no watcher.
  std::string watched_path() const;
  // Open a FILE path through the session's unsaved/IO guard and hand the
  // keyboard to the editor on success. The tree panel's activate callback and
  // otter.filetree.open share this one body.
  bool open_path(const std::filesystem::path &path);
  // The panel registry: focus cycling and panel key layers. Exposed so tests
  // and the shell can show/hide panels without a friend declaration.
  ui::Focus_manager &focus_manager() { return focus_manager_; }
  // Show/hide a panel through the App so focus stays consistent: hiding the
  // focused panel moves focus to the next visible one (and the change hook
  // re-syncs SDL text input). Returns false for an unknown id. The shell,
  // tests and the view-control bindings use this instead of poking
  // Panel::set_visible directly, so no caller can leave focus on a hidden
  // panel. Inline because the visibility bookkeeping is cheap and the view
  // binders call it without needing a friend declaration.
  // Switch the UI font at runtime (otter.font.set): the backend rebuilds
  // around the file -- the factory owns the fallback chain and the text
  // pipeline, so a between-frames swap is the one seam every renderer
  // strategy shares. False = the open failed (the current font keeps).
  bool apply_font(const std::string &path);
  // The M-x font panel's backing surface (the default font_panel plugin
  // opens it): the system font families in a selectable redirect state.
  void open_font_picker();
  // The fuzzy finder's accept hook (fires after the popup state exits):
  // opens the row's root-relative path and unwinds to the captured state.
  void fuzzy_accept_selected(const std::string &relative);
  bool set_panel_visible(std::string_view id, bool visible) {

    ui::Panel *panel = focus_manager_.find(id);
    if (panel == nullptr)
      return false;
    if (panel->visible() == visible)
      return true;
    panel->set_visible(visible);
    // A hide drops the rect immediately: until the geometry pass recomputes,
    // the panel is not on screen, so a pointer hit must not land on its stale
    // slot (a hide and a click can share one event drain).
    if (!visible)
      panel->set_rect({});
    // Visibility is a Focus_manager-private concern: hiding the FOCUSED panel
    // has to move focus (and fire the change hook) in one step. Showing a
    // panel never steals focus.
    if (!visible && focus_manager_.focus() == panel)
      focus_manager_.sync_focus_after_visibility_change();
    // A mid-event toggle happens after this frame's geometry pass: re-derive
    // the rectangles now (so a Lua query sees the new split) and flag the
    // run loop for the full metrics pass before the next draw.
    layout_dirty_ = true;
    recompute_layout_rects();
    return true;
  }

  // -- panel layout (otter.layout) ------------------------------------------
  // The tree the App drives. otter.layout.set replaces it wholesale and the
  // helpers keep the derived rectangles coherent; a failed parse never
  // reaches here.
  ui::Layout_node &panel_layout() { return panel_layout_; }
  const ui::Layout_node &panel_layout() const { return panel_layout_; }

  // Replace the tree (the caller validated every leaf), re-derive the rects
  // immediately when the geometry is known, and keep focus untouched. Any
  // live seam drag ends first: its hit points into the tree being replaced,
  // so no layout swap — otter.layout.set included — can move the tree under
  // a drag.
  void set_panel_layout(ui::Layout_node layout) {
    end_seam_drag();
    panel_layout_ = std::move(layout);
    // An App-wired lazily docked panel the new tree omits must not stay
    // "placed": a visible panel with no leaf would accept focus with an
    // empty rect and the toggle would never re-dock it.
    if (git_panel_ != nullptr && !panel_layout_.contains_leaf("git")) {
      git_panel_placed_ = false;
      if (ui::Panel *panel = focus_manager_.find("git"))
        panel->set_visible(false);
    }
    layout_dirty_ = true;
    recompute_layout_rects();
  }

  // Resize one leaf's share of its direct parent (the Layout_node contract;
  // false for an unknown id or a ratio outside the allowed band).
  bool resize_panel(std::string_view id, float ratio) {
    if (!panel_layout_.set_panel_ratio(id, ratio))
      return false;
    layout_dirty_ = true;
    recompute_layout_rects();
    return true;
  }

  // Current rects in focus-cycle order (every registered panel; a hidden one
  // carries an empty rect). This is the data behind otter.layout.panels().
  std::vector<ui::Panel_rect> panel_rects() const {
    std::vector<ui::Panel_rect> out;
    out.reserve(focus_manager_.all_panels().size());
    for (ui::Panel *panel : focus_manager_.all_panels())
      out.push_back(ui::Panel_rect{std::string(panel->id()), panel->rect()});
    return out;
  }

  // IME composition text currently drawn at the primary caret (empty when
  // no composition is active); it never enters the document. The cursor is
  // its byte offset (the hidden char->byte conversion, observable here).
  const std::string &preedit() const { return preedit_; }
  std::size_t preedit_cursor() const { return preedit_cursor_; }
  // Keymap state (tests bind/switch through these).
  command::CommandRegistry &commands() { return commands_; }
  keymap::Keymap &base_keymap() { return base_keymap_; }
  keymap::state::StateRegistry &states() { return states_; }
  // Language server manager (tests read diagnostics through it).
  lsp::LspManager &lsp() { return lsp_; }
  // LSP popup state, so tests can assert the request -> panel pipeline
  // without a window.
  bool completion_popup_open() const { return completion_panel_.has_value(); }
  std::size_t completion_popup_size() const {
    return completion_panel_ ? completion_panel_->items.size() : 0;
  }
  bool completion_has_item(std::string_view text) const;
  bool hover_popup_open() const { return hover_panel_.has_value(); }
  std::string hover_popup_text() const {
    return hover_panel_ ? hover_panel_->text : std::string{};
  }
  bool signature_popup_open() const { return signature_panel_.has_value(); }
  std::string signature_popup_text() const {
    return signature_panel_ ? signature_panel_->text : std::string{};
  }
  bool code_action_popup_open() const { return code_action_panel_.has_value(); }
  std::size_t code_action_popup_size() const {
    return code_action_panel_ ? code_action_panel_->items.size() : 0;
  }

  // -- script-facing LSP editing surface (otter.lsp.*) ----------------------
  // Fire-and-forget: the responses land through the normal latch/landing
  // path, so a script call is exactly a keypress with no return value.
  void lsp_rename_named(std::string new_name);
  void lsp_format_selection_or_document();
  void lsp_code_actions();
  void lsp_signature_help();
  // -- script-facing macro surface (otter.macro.*) --------------------------
  void macro_start_recording(std::string name);
  void macro_stop_recording();
  bool macro_play(std::string name, std::size_t repeat);
  std::vector<std::string> macro_names() const;
  void macro_clear();
  bool macro_recording() const;

  // The judge inputs of the active tab: its identity plus the exact bytes
  // (Document::revision()) the request was made on.
  detail::Lsp_stamp lsp_stamp() const;
  // The tab a stamp names, when it is alive AND still holds the exact bytes
  // (same Document::revision()) the request was made on; null otherwise. A
  // null here drops the response.
  Tab *lsp_stamp_tab(const detail::Lsp_stamp &s) const;
  // Route a parsed feature response to its requesting tab: the active tab
  // lands it through the shared body (run_lsp_landing), a background tab
  // latches it for switch-in promotion. The latch's revision field is
  // stamped here from the response's own judge inputs. Public so the
  // landing judge/latch unit tests can inject responses without a server.
  void land_lsp_response(Tab::Lsp_latch latch, const detail::Lsp_stamp &stamp);
  // The references band's actions (public like the landing seam above: the
  // band's unit tests drive the list without a window; the key layer is
  // covered by the binding rows).
  void references_move(int delta);
  void references_click(); // a band press selects the row under the pointer
  void references_accept();
  void references_close();
  // Fuzzy finder popup state (tests assert the redirect + ranking pipeline
  // without a window). The finder itself is exposed so tests can seed an
  // index and poll index_ready().
  bool fuzzy_popup_open() const { return fuzzy_.has_value(); }
  std::size_t fuzzy_popup_size() const {
    return fuzzy_ ? fuzzy_->panel.rows.size() : 0;
  }
  bool list_panel_open() const { return list_panel_.has_value(); }
  std::size_t list_panel_rows() const {
    return list_panel_ ? list_panel_->rows.size() : 0;
  }
  std::string list_panel_query() const {
    return list_panel_ ? list_panel_->query.buffer : std::string{};
  }
  std::string fuzzy_popup_query() const {
    return fuzzy_ ? fuzzy_->panel.query.buffer : std::string{};
  }
  std::string fuzzy_popup_selected_path() const {
    if (!fuzzy_ || fuzzy_->panel.selected >= fuzzy_->panel.rows.size())
      return {};
    return fuzzy_->panel.rows[fuzzy_->panel.selected].label;
  }
  file::Fuzzy_finder &fuzzy_finder() { return fuzzy_finder_; }
  // The internal file manager (C-x C-f / C-x C-d). The listing model is
  // public for tests; the popup state asserts the redirect + navigation.
  bool browser_popup_open() const { return browser_.has_value(); }
  std::string browser_dir() const;
  std::string browser_selected() const;
  std::size_t browser_visible_size() const;
  // The references band (grr): list state without a window.
  bool references_band_open() const { return references_band_.has_value(); }
  std::size_t references_band_size() const {
    return references_band_ ? references_band_->refs.size() : 0;
  }
  std::size_t references_band_selected() const {
    return references_band_ ? references_band_->selected : 0;
  }
  bool references_peek_open() const { return references_peek_.has_value(); }
  std::string references_peek_title() const {
    return references_peek_ ? references_peek_->title : std::string{};
  }
  std::size_t references_peek_highlight() const {
    return references_peek_ ? references_peek_->highlight : 0;
  }
  std::string references_peek_line(std::size_t index) const {
    return references_peek_ && index < references_peek_->lines.size()
               ? references_peek_->lines[index]
               : std::string{};
  }
  std::size_t references_peek_segment_count() const {
    return references_peek_ ? references_peek_->segments.size() : 0;
  }
  std::string references_band_row(std::size_t index) const {
    return references_band_ && index < references_band_->rows.size()
               ? references_band_->rows[index]
               : std::string{};
  }
  // The statusline the last drawn frame used (empty = the built-in
  // segments drew). Tests assert the slot's fit/truncation through it.
  const std::string &drawn_statusline() const { return drawn_statusline_; }

  // The script engine (null only when its initialize failed and Lua is
  // absent this session).
  script::ScriptEngine *script() { return script_.get(); }

  // Lua configuration: run an init.lua against the live keymaps. A broken
  // script is an error (logged, keymaps rolled back); a missing file is a
  // quiet success. The result is for callers that need it — failure is
  // already logged and rolled back here. Both delegate to the script
  // engine's per-file loader.
  script::Result<void> load_config(const std::string &path);
  // A plugin .lua (same contract as load_config). Plugins ship next to
  // the executable and load BEFORE the user config, so init.lua can
  // override anything they define.
  script::Result<void> load_plugin(const std::string &path);

  // Config-facing knobs (also handy for tests).
  void set_which_key(bool enabled, std::uint32_t delay_ms) {
    which_key_enabled_ = enabled;
    which_key_delay_ms_ = delay_ms;
  }
  void set_mx_max_visible(std::size_t n) { mx_max_visible_ = n; }
  // Files at least this large open through the streaming (mmap) path.
  // Lowering it is the test seam for exercising the streaming flow on small
  // fixtures; the production default is 1 MiB.
  void set_stream_threshold(std::uintmax_t bytes) { stream_threshold_ = bytes; }

  // The transient status-bar warning lane (blocked close, I/O errors, a
  // failed runtime grammar compile — the script engine forwards through
  // its notice channel). Drawn centered in the free span until the next
  // open/save clears it.
  // A one-off notice goes through the message centre (info, 3 s) so it
  // expires instead of sitting on the status line until the next event.
  void show_status_notice(std::string text) {
    notifications_.post(Severity::info, std::move(text),
                        Message_options{.duration_ms = 3000});
  }
  // Post through the centre with an explicit level (errors are sticky by
  // default: a failed save must not vanish on its own). Returns the message
  // id so a caller can dismiss exactly this message later (e.g. a retry).
  std::uint64_t post_message(Severity severity, std::string text,
                             Message_options options = {}) {
    return notifications_.post(severity, std::move(text), std::move(options));
  }
  // The visible message, else the live status text (tests assert operation
  // failures through this).
  std::string status_notice() const {
    if (const Message *message = notifications_.current())
      return message->text;
    return status_notice_;
  }
  // Mutable accessor for tests that advance the message clock (burst window
  // and countdown) directly instead of sleeping. Production code reads the
  // const overload and posts through App's own helpers.
  Notifications &notifications() { return notifications_; }
  const Notifications &notifications() const { return notifications_; }
  // Lua bridge (otter.message.*).
  std::uint64_t post_lua_message(Severity severity, std::string text,
                                 Message_options options) {
    return notifications_.post(severity, std::move(text), std::move(options));
  }
  // Record a Lua message in the history ring (no toast lane) and open its
  // action card. Returns the history id.
  std::uint64_t post_lua_action_message(Severity severity, std::string text,
                                        Message_options options,
                                        std::vector<Script_action> actions);
  bool dismiss_lua_message(std::uint64_t id) {
    return notifications_.dismiss(id);
  }
  // The open prompt's title, empty when no prompt is up (popups live in
  // their own queue; tests read the search prompt's badges through it).
  std::string prompt_title() const {
    return prompt_ ? prompt_->title : std::string();
  }
  // The open prompt's current line, empty when no prompt is up. The commit
  // flow seeds it from otter.git.config.commit.template, and this reader is
  // the only inspector for that wiring (title alone cannot tell a template
  // from an empty draft).
  std::string prompt_text() const {
    return prompt_ ? prompt_->line.buffer : std::string();
  }
  // Debug (OTTER_DEBUG_MEM): RSS + allocator + rope/journal/register shapes.
  void debug_memory_dump(const char *when) const;
  // Hand freed pages back after a bulk phase (pasting / undo replay / save):
  // glibc retains them in its arenas, and a 4M-node rope churn leaves GBs
  // behind even though nothing is live.
  static void trim_heap();
  using Mx_filter = std::function<std::vector<const command::Command *>(
      const std::string &, std::vector<const command::Command *>)>;
  void set_mx_filter(Mx_filter f) { mx_filter_ = std::move(f); }

  // Re-apply the theme (the startup application; the path a future
  // runtime theme switch would take too) and fire on_theme_changed along
  // the focused mode stack (null-safe: no engine, no hook). Public so
  // tests can re-apply after registering a hook.
  void apply_theme();

  // The owner a pending sequence lives in, resolved the way the
  // dispatcher and the which-key panel resolve it (tests assert the B2
  // owner memory through it; the panel reads the same source). Null =
  // no pending sequence anywhere.
  const keymap::Keymap *pending_owner() const;

  // -- modal popup surface (tests drive the queue directly) -----------------
  // Queue a modal card (title + body + yes/no; Enter takes default_yes)
  // through the same surface the file-delete confirmation uses. At most one
  // popup is live (the front); the rest wait and become live in order.
  // `severity` colours the title (the delete confirmation uses warn).
  void open_modal_popup(std::string title, std::string body, bool default_yes,
                        std::function<void()> yes, std::function<void()> no,
                        Severity severity = Severity::info);
  // Queue an ACTION card (always modal; up to kPopupActionSlots slots, extras
  // dropped with a log line). Key semantics live in docs/notifications.md
  // §3b; an action card queued behind a live prompt/M-x/picker waits for that
  // surface instead of superseding it.
  void open_action_popup(std::string title, std::string body,
                         std::vector<Popup_action> actions,
                         Severity severity = Severity::info);
  // The file-tree context menu: an action card anchored at the stashed
  // pointer that dismisses on any press away from its rows. Title is the
  // pressed row's name; body stays empty. Modal (the popup state owns the
  // keyboard: Esc dismisses, up/down/1-9 run rows).
  void open_context_menu(std::string title, std::vector<Popup_action> actions);
  // Run slot `index` (0-based) of the live card's actions. Out of range (or
  // no live action) is a no-op: the card stays.
  void popup_run_action(std::size_t index);
  // Sweep cards whose Lua refs no longer resolve (reload / rollback). The
  // quiet form drops them without posting the two "Action unavailable"
  // warnings (the loader's detection probe runs file bodies whose side
  // effects always roll back, so announcing there would be noise).
  void prune_script_actions(bool announce = true);
  // Test seam: the highlighted row of the live card (0 when none).
  std::size_t popup_selected_action() const;
  // Action slots on the live card (test seam: production input goes through
  // popup_run_action).
  std::size_t popup_action_count() const;
  // Test seam: the live card's action labels in slot order (empty when no
  // card or no actions).
  std::vector<std::string> popup_action_labels() const;
  // Queue a non-modal card (title + body). It joins the same queue but never
  // takes the keyboard: no state switch, no dimming, no IME/focus move. It
  // stays until Esc or a click dismisses it; a modal queued behind it waits
  // and then takes over. Used by the toast's click-through detail surface.
  void open_nonmodal_popup(std::string title, std::string body,
                           Severity severity = Severity::info);
  // The live (front) popup is modal.
  bool popup_modal_active() const;
  // Where popup cards anchor (otter.message.configure). Message cards
  // (history/detail/action) default to the top-right; confirm cards keep the
  // centred default. Default top-right.
  Popup_anchor popup_anchor() const { return popup_anchor_; }
  void set_popup_anchor(Popup_anchor anchor) { popup_anchor_ = anchor; }
  // Test seam: the anchor the live card draws at (the configured message
  // anchor when no card is up).
  Popup_anchor popup_front_anchor() const {
    return popups_.empty() ? popup_anchor_ : popups_.front().anchor;
  }
  // Test seam: the live card's title ("" when none).
  const std::string &popup_front_title() const {
    static const std::string empty;
    return popups_.empty() ? empty : popups_.front().title;
  }
  // Test seam: the live card's body/detail ("" when none).
  const std::string &popup_front_body() const {
    static const std::string empty;
    return popups_.empty() ? empty : popups_.front().body;
  }
  // Test seam: place the stashed pointer (the press path stores it; the
  // context-menu command reads it). Coordinates are window pixels, the
  // same coordinates the event handler stashes.
  void set_pointer(float x, float y) {
    pointer_x_ = x;
    pointer_y_ = y;
  }
  // Test seam: the render backend's line height — the measure every popup
  // card row band and tree row is laid out with (0 with no backend). The
  // context-menu tests compute the drawn row band from it instead of
  // hardcoding a font metric.
  float line_height() const {
    return backend_ != nullptr ? backend_->line_height() : 0.0f;
  }
  // The list-row capacity above the status bar (the band panels' clamp):
  // a tiled/short window gets a shorter list instead of a band over the
  // whole editor.
  std::size_t panel_row_capacity(float line_h, std::size_t chrome_rows) const;
  // The visual budget on top of capacity: a band never grows past a third
  // of the space above the status bar. Twelve fixed rows is half of a
  // half-screen tile — "the panel took the window" is exactly what this
  // prevents on small tiles; a tall window still gets the full row caps.
  std::size_t panel_row_budget(float line_h, std::size_t chrome_rows) const;
  // Give the keyboard to the front queued modal when the "popup" state is
  // not already active (the promotion is identical on every path: answer,
  // deferred exit, service tick).
  void promote_queued_popup();
  std::size_t popup_count() const { return popups_.size(); }
  // Resolve the live popup: true runs yes, false runs no, then the next
  // queued modal becomes live.
  void popup_dismiss(bool accepted);
  // Script rollback support: while set, leaving a state does not decline the
  // live popup. restore_snapshot exits the active state BEFORE putting the
  // script data back; an App-owned card must survive that exit (it is pruned
  // afterwards if its Lua refs vanished).
  void set_popup_exit_guard(bool guard) { popup_dismissing_ = guard; }

private:
  void handle_event(const sdl::Event &event);
  // Queues a mergeable hook (ruling 4: no arguments, at most once per
  // frame — the engine's tick fires the queued set). Null-safe: a
  // session without Lua queues nothing.
  void queue_script_hook(std::string_view name);
  // Fire one hook along the focused document's canonical mode stack
  // (ruling 5) through the engine's emit_hook (the loader's `on`
  // triggers evaluate first). Null-safe: a session without Lua emits
  // nothing. Returns the dispatcher's boolean-false stop signal. The
  // argument shapes vary per hook (none, strings, counts); the one
  // file-local variadic template in app.cpp covers them all, so a new
  // shape never needs a new member overload.
  void draw();
  // The live job badges, in draw order (save, cut, replay, paste). One
  // sampler feeds the status lane and its Lua-slot width reservation, so the
  // two can never disagree (docs/notifications.md §1: progress is status
  // text, never a queued message).
  std::vector<std::string> sample_progress() const;
  // Post the completion toasts for the three bulk jobs, sampled on EVERY
  // tab's editor and tracker: a paste >= 1 MiB posts `Pasted <N MiB>` (a
  // small paste shows no badge and posts none), a cut >= 1 MiB posts
  // `Cut <N MiB>` (a streamed yank / paste capture never toasts), and a
  // replay that stayed live >= 500 ms posts `Redid/Undid <size>` (a
  // metadata-only chain stays silent).
  void sample_completions();
  // Queue work runs ONLY in idle time (no event waiting): one paste or
  // replay slice, or the queued-input replay. pump_idle() calls this.
  bool idle_services();
  // Severity colours resolve the message.* theme keys, falling back to the
  // pre-theme palette (docs/notifications.md §6).
  render::Color message_color(Severity severity) const;
  void update_geometry();
  // Height of the band that must reserve space above the status bar instead
  // of covering the editor. Only the fuzzy popup has one: the prompt line
  // lives in the status row itself and a modal popup draws its own card.
  float band_height() const;
  // Re-derive layout_.panels and every panel's rect from the current tree and
  // visibility (hidden panels get an empty rect so a stale slot is never
  // clickable). update_geometry sets the content bounds first and then runs
  // the metrics pass; the layout helpers call it between frames so a Lua
  // query observes the new split immediately.
  void recompute_layout_rects() {
    // Before the first geometry pass (no window yet) the client size is not
    // known; derive the rects from the shell's nominal size so a Lua query
    // still observes the split. The run loop overwrites both with the real
    // window size on its first pass.
    float width = layout_width_;
    float height = layout_.status_top;
    if (width <= 0.0f) {
      width = static_cast<float>(kWindowWidth);
      height = static_cast<float>(kWindowHeight) - kStatusBarHeight;
    }
    // A band (the fuzzy popup) reserves space instead of covering the
    // editor's last rows: the content area shrinks to end where it begins.
    const float band = band_height();
    const ui::Rect bounds{0.0f, 0.0f, width,
                          height > band ? height - band : 0.0f};
    const ui::Layout_node::Visible visible = visible_panels();
    layout_bounds_ = bounds;
    for (ui::Panel *panel : focus_manager_.all_panels())
      panel->set_rect({});
    panel_layout_.compute_panels(bounds, visible, layout_.panels);
    // Same call site as the rects: clicks, Lua queries and paint all read one
    // geometry, so a mid-frame visibility/ratio change can never leave a seam
    // through empty space.
    panel_layout_.separators(bounds, visible, layout_.separators);
    for (const ui::Panel_rect &entry : layout_.panels)
      if (ui::Panel *panel = focus_manager_.find(entry.id))
        panel->set_rect(entry.rect);
  }
  // The topmost visible panel whose rect contains the point, or nullptr.
  // Iterates the layout's paint-ordered list in reverse (last painted is
  // topmost), so overlapping panels resolve exactly as they render.
  ui::Panel *panel_at(float x, float y) const;
  // The content-band panel under a press point (the band guard, the x
  // clamp and panel_at — the prefix both press paths share), or nullptr
  // outside the band or in a layout gap.
  ui::Panel *hit_panel(float x, float y);
  // The focus move a press performs before the panel under the pointer
  // takes it (identical for left and right): the editor container gets the
  // keyboard back; any other panel yields the echo line first and disarms
  // the stale drag state. The per-button follow-ups (on_mouse_press for a
  // non-editor, tab-strip/scrollbar/caret for the editor) stay at the call
  // sites.
  void focus_hit_panel(ui::Panel *hit);
  // Drops any in-progress scrollbar drag (off-bar press, pointer leave, and
  // the scrollbar_release command).
  void end_scrollbar_drag();
  // Advance the block selection drag to the pointer: the rect re-materializes
  // as plain per-line selections through Editor::select_ranges (not an edit,
  // no undo group).
  void block_drag_to(float x, float y);
  // End the block selection drag: commit keeps the materialized block (or
  // adds a cursor at the anchor when nothing materialized), cancel drops the
  // preview marks. No-op when no drag is armed.
  void end_block_drag(bool commit);
  // Pixel position -> byte offset of the caret position under it (the
  // shared math behind clicks, double/triple picks and drag motion).
  std::size_t byte_at(float x, float y);

  // -- key dispatch --------------------------------------------------------
  // Register every built-in command, then the state skeletons, then load
  // the default bindings table. Invalid rows (unknown state/command)
  // are skipped with a log line, never fatal.
  void setup_keymap();
  // The dispatch chain (ruling 5's order, batch B): the structural
  // guards, the on_key_press hook, the pending owner's continuation, the
  // active state, the mode layers (minors first) and base; an unbound
  // first key may load a pending plugin through its `keys` trigger (the
  // same key re-dispatches once with triggers disabled); unbound keys
  // fall to the text-input policy and the on_key_unhandled hook.
  void dispatch_key(const key::Key &k, bool evaluate_triggers = true);
  // True when a live modal action card owns the keyboard and `k` is a
  // printable that equals one of its declared keys. Runs that row.
  bool handle_action_card_key(const key::Key &k);
  // Move the live card's highlight by `delta` (wrapping); no-op on a card
  // with at most one action.
  void move_action_selection(int delta);
  // The text-input policy chain (insert/swallow/redirect), shared by the
  // event path and the progressive-paste replay.
  void handle_text_input(const std::string &text);
  // Buffer input queues while a progressive paste inserts; replayed in
  // order when it finishes. Editing commands queue; motions/view/focus
  // run live. last_key_/pending_seq_ capture the full chord for the
  // queued entry so the replay reproduces it.
  std::deque<std::variant<key::Key, std::string>> paste_queue_;
  // Bulk paste redraw throttle: every slice marks dirty, but the software
  // rasterizer cannot afford a full window at that rate — the badge and
  // the view update at ~10 fps while the queue gets the freed time.
  std::chrono::steady_clock::time_point last_bulk_draw_{};
  // Frame pacing: a dirty loop may not draw more often than this budget
  // (default 120 Hz; OTTER_FRAME_HZ overrides). A burst that keeps
  // re-dirtying the loop — bulk-job progress, wheel auto-repeat, a fast
  // typist — coalesces into one frame per budget instead of one fully
  // repainted window per iteration. `frame_pending_` survives the
  // iteration and clamps the next wait so the deferred frame lands on
  // time rather than after an idle 250 ms.
  unsigned frame_hz_ = 120;
  bool frame_hz_explicit_ = false;
  std::chrono::steady_clock::time_point next_frame_due_{};
  bool frame_pending_ = false;
  // Shape maintenance throttle: its depth probe walks every node, so it
  // must never run per idle tick (a replay's 1 MiB sub-edits re-arm it).
  std::chrono::steady_clock::time_point last_shape_check_{};
  // Round-robin cursor for that pass: one tab per tick.
  std::size_t shape_tab_ = 0;
  key::Key last_key_;
  std::vector<key::Key> pending_seq_;
  // True while an unmatched printable's text_input lands in the document
  // (no state, or an insert-policy state); swallow and redirect policies
  // already own their text.
  bool text_would_insert() const;
  // A non-editor panel owns the keyboard (and the echo line does not):
  // printable keys never reach the document and SDL text input/IME is off.
  bool panel_owns_keyboard() const;
  // The focused panel that owns the keyboard, or nullptr when the editor is
  // focused, nothing is focused, or the echo line holds the keyboard.
  ui::Panel *keyboard_panel() const;
  // The focused panel when it is the file tree (the list commands' guard),
  // else nullptr: every list command no-ops outside the sidebar.
  ui::File_tree_view *focused_file_tree() const;
  // Feed one dispatch layer with the shared prefix/match/pending semantics.
  // The owner names record which registry a pending sequence must re-resolve
  // through. True when the layer consumed the key, false on not_found so the
  // next layer can try.
  bool feed_layer(const key::Key &k, keymap::Keymap &layer,
                  std::string_view owner_mode = {},
                  std::string_view owner_state = {},
                  std::string_view owner_panel = {});
  // Run a command: execute + post-hooks (pending consistency, view).
  void execute(command::CommandId id);
  // The keymap a pending sequence lives in (nullptr = stale source).
  keymap::Keymap *pending_keymap();
  // The live layer a recorded pending owner re-resolves to, or nullptr when
  // its mode/state/panel no longer names the same object or the sequence has
  // ended. Shared by pending_keymap() and pending_owner().
  const keymap::Keymap *resolved_pending_owner() const;
  // Command bodies lifted out of setup_keymap's lambdas (D2): the table
  // names these; each body carries its behavior notes in its TU.
  void quit_forget();
  void cancel();
  void open_mx();
  void prompt_submit();
  void open_filetree_menu();
  void open_git_menu();
  void begin_block_select();
  void open_recent_other();
  void cancel_pending();
  // Pending timeout + which-key visibility; true when something changed
  // and a redraw is due.
  bool service_timers();
  // Quit with the unsaved-changes guard (window X and the quit command).
  void request_quit();
  // An edit the ACTIVE editor streams frame by frame (a progressive paste,
  // a history replay, the input queued behind a paste): opening a file,
  // switching and closing the ACTIVE tab refuse while one runs, so its
  // queued keys never reach another buffer.
  bool active_streaming_edit() const;
  // True when the buffer differs from what was last saved: the raw
  // modified flag AND the editor's undo save point (undoing back to the
  // on-disk content clears this, unlike the flag alone).
  bool doc_dirty();
  // A redirect (echo-line) state owns the keyboard right now: input,
  // wheel, clicks and the viewport all route around it.
  bool echo_active() const;

  // -- command handlers ----------------------------------------------------
  // Bind name -> lambda over the active tab's editor/viewport, dialog_
  // etc. The void overload wraps the common "cannot fail" handler; the
  // Handler overload carries a failure value up to execute().
  void add_command(std::string name, std::string description,
                   std::string category, std::function<void()> handler);
  void add_command(std::string name, std::string description,
                   std::string category, command::Handler handler);
  // Return to the previous modal state / leave the active one; a vanished
  // state or a failing hook is logged, never fatal (a broken script can
  // remove it).
  void switch_state_back();
  void switch_state_off();

  // File flows: open goes through the session, save writes the document
  // back atomically. Failures land in the status bar, not dialogs.
  void save_file();
  void save_file_as(const std::string &path);
  // Register `path` with the watcher (one registration per open tab; a
  // save-as or a rename on disk moves it under the new name through
  // rewatch_path). Lazily creates the backend on the first successful
  // open; a platform without a watcher simply keeps watcher_ null. The
  // watcher's own registration table is the record of what is watched.
  void watch_path(const std::string &path);
  // Move a registration to a new name (save-as, rename on disk): the old
  // key's queued events go with it.
  void rewatch_path(const std::string &old_path, const std::string &new_path);
  // Drop one registration and its queued events.
  void unwatch_key(const std::string &key);
  // The tab's file vanished (the watcher said so, or the tree deleted it):
  // drop the registration and the name, so a later save asks for one
  // instead of recreating the file.
  void forget_path(Tab &t);
  // The policy for one debounced event; true when the UI changed. Events
  // for a background tab only latch Tab::external_change.
  bool apply_watch_event(const file::Watch_event &event);
  // The tree-watch policy for one debounced dir event: a child event
  // re-lists the dir when it is still a materialized expanded directory
  // (a collapse between event and apply wins — drop, don't fight); a
  // deleted/renamed event for the dir itself drops the registration and
  // queues the parent's refresh through the same debounce (a full
  // refresh() when nothing watches the parent).
  bool apply_tree_watch(const std::string &key, bool dir_deleted,
                        std::uint64_t now_ms);
  // The materialized expanded dir node for `key` (the root qualifies: it is
  // always expanded though excluded from visible()), or null when the node
  // is gone from the tree, collapsed, or no longer a directory.
  const file::TreeNode *watched_tree_node(const std::string &key) const;
  // Drop every tree watch (registrations, LRU stamps and queued
  // refreshes): the root changed, so the watched set described the old
  // tree.
  void clear_tree_watches();

  // -- git wiring helpers (app_git.cpp) ------------------------------------
  // Called at the END of set_workspace (after the tree watches dropped): a
  // no-op under OTTER_NO_GIT; otherwise submits a discovery for the new root
  // and drops the previous repository binding immediately so the stale
  // snapshot never paints during the switch.
  void git_bind_workspace();
  // Installs a settled discovery into the cache (and its .git watches) when
  // the repository root changed. True iff it re-bound.
  bool git_apply_repo();
  // True when status is consumed right now: a bound repository outside the
  // startup dashboard. Both the status bar and the tree marks read it.
  bool git_status_wanted() const;
  // Re-derive the branch label and the mark table from the installed
  // snapshot. Cheap early-out until something invalidated the display
  // (a rebind, an install, a workspace/tree-root move). True iff the
  // derived state changed and a redraw is due.
  bool git_update_display();
  // Install (active) or drop (inactive) the mark lookup on every live file
  // tree panel: called when the active state flips and by the panel
  // installer so a later panel inherits the provider.
  void git_sync_marks_provider();
  void git_apply_marks(ui::File_tree_view &view);
  // Lazy-create/reuse the watcher backend (document, tree and git watches
  // share one backend).
  file::File_watcher *ensure_watcher();
  // The repository's common git dir: a linked worktree's git dir names it in
  // `commondir`; otherwise the git dir itself. Empty outside a repository.
  std::filesystem::path git_common_dir() const;
  // Drop and re-register the invalidation targets: `.git/index`, `HEAD`, and
  // the `refs/heads` / `refs/remotes` directories under the common dir.
  void git_sync_watches();
  // Unregister every git watch and forget the record.
  void git_clear_watches();
  // What a disk change means for the ACTIVE buffer, shared by the live
  // event and the switch-in replay: a deletion, or a change under a dirty
  // buffer, only announces itself (true: the UI changed); a clean buffer
  // wants the adoption.
  bool announce_change(Tab::External_change kind);
  // The tab whose file the watcher's `key` names (the key IS the identity
  // a registration was made under).
  Tab *find_tab_by_key(const std::string &key) const;

  // -- tabs: the open/switch/close machinery --------------------------------
  // Read `path` the way an open does: a mapping for a streamed file, else
  // heap bytes with `session` adopting the path. Nothing live is touched,
  // and a failure posts "Open failed — …". Exactly one of `content` (then
  // non-empty only for a non-empty file) and `mapped` is set.
  // `loaded_stat` is captured at-or-before the bytes: a rewrite racing the
  // read must look older than what was consumed, so the next status install
  // errs toward a stale notice instead of missing the change.
  bool read_for_open(const std::string &path, file::File_session &session,
                     std::string &content,
                     std::shared_ptr<const platform::Mapped_file> &mapped,
                     std::optional<platform::File_stat> &loaded_stat);
  // Open `path` in a NEW tab and make it active (an untitled, clean active
  // tab is a placeholder the file takes the place of). The read happens
  // first so a failure leaves the tab list untouched.
  bool open_tab(const std::string &path);
  // Add a tab and make it active. The constructor's first tab, a new
  // file's tab and the fresh tab after closing the last one all come
  // through here. The opened hook does NOT fire here — open_tab emits after
  // its buffer swap and open_fresh_tab after its rebind, so a handler
  // always sees the new tab's focused doc; the same policy body
  // (note_tab_opened) suppresses the startup seed, a refill and the
  // restore's replay.
  Tab &append_tab();
  // Adopt `content` (heap) or `mapped` (streaming) as the ACTIVE tab's
  // buffer — exactly one carries data — and run the open wiring: journal,
  // syntax, LSP, script open flow, hooks, watch, title. For a buffer being
  // replaced (the placeholder, a reload) the close side runs for the
  // outgoing body first; a brand-new tab's document was never opened, so
  // both close calls are no-ops there.
  void finish_buffer_swap(const std::string &path, std::string content,
                          std::shared_ptr<const platform::Mapped_file> mapped,
                          std::optional<platform::File_stat> loaded_stat);
  // Open the single syntax parse for `t`'s buffer (the extension picks the
  // grammar; streamed documents parse only a viewport window).
  void open_syntax_for(Tab &t, bool park_outgoing = false);
  // The ACTIVE buffer's transient surfaces: search, replace-all, the LSP
  // panels and every in-flight request (they answer for the old buffer).
  // Dropped before a buffer swap and before a switch alike.
  void drop_buffer_surfaces();
  // The outgoing tab keeps its scroll anchor, and leaving it ends its
  // typing run (a switch is an explicit action, like a click or an undo).
  void park_active_tab();
  // The shared tab-destruction tail: watcher + reopen entry (gated), the
  // buffer-identity close, the syntax window cache, the parked scroll
  // anchors (tab ids are never reused), the live parse when this tab owned
  // it, and the registry erase. Every path that destroys a Tab funnels
  // through here so a future per-tab resource cannot be missed in one copy.
  void destroy_tab_entry(Tab &tab, bool record_recently_closed,
                         bool close_live_parse, bool remove_registry);
  // -- interactive GIT_EDITOR (G-K10, app side) ---------------------------
  struct Git_editor_session;
  // Open the session's message.txt as a new editable tab in the focused
  // editor pane and record the tab->job mapping. False when the read fails;
  // the caller then rejects the kernel request.
  bool open_git_editor_message(Git_editor_session &session,
                               std::uint64_t job_id);
  // Called from destroy_tab_entry for a dying editor tab: accept when the
  // buffer was saved and still matches its revision, reject otherwise.
  void finish_git_editor_tab(Tab &tab);
  // service_save tells the pending session that its tab reached the saved
  // revision; only a later destruction then counts as an accept.
  void note_git_editor_saved(std::uint64_t tab_id);
  // True while a tab belongs to an editor session (editing or awaiting a
  // deferred forced close). Keeps these tabs out of the reopen list, the
  // session file and the smart-checkout edit lock.
  bool is_git_editor_tab(std::uint64_t tab_id) const;
  // Make tab `index` active: the active-tab surfaces drop and rebind to
  // tab(), then a latched external change resolves, then a latched LSP
  // response promotes (judged post-resolve, so a watcher reload wins over
  // a latched response). Out-of-range is a no-op; the caller parks the
  // outgoing tab first (it may already be gone when close_tab calls this).
  void activate_tab(std::size_t index);
  // A background tab's latched LSP response, promoting at switch-in.
  // Contract: t is tab() (activate_tab runs it after the surfaces rebind —
  // the landing bodies write App's active-buffer panels). Always exactly
  // once: the latch clears before the landing runs, so a landing that
  // replaces the buffer cannot re-enter. Judged by the CURRENT revision
  // against the latch's request-time revision; stale drops silently.
  void promote_lsp_landing(Tab &t);
  // The three landing bodies (hover/completion/definition), moved verbatim
  // from the old generation-gated response callbacks. Runs for the ACTIVE
  // tab only — tab() is the landing target on both routes (land checked it;
  // promote runs after activate_tab rebound the surfaces).
  void run_lsp_landing(const Tab::Lsp_latch &latch);
  // The shared half of every activation (switch, close, fresh tab): the
  // editor body, the syntax parse, the script focus, the watch mirror and
  // the title all move to tab().
  void rebind_active_surfaces();
  // Resolve the ACTIVE tab's latched external change (the live watcher
  // policy, replayed). False when there is none, or when the adopt has to
  // wait for the tab's own save or an edit: the latch then stays for the
  // service tick.
  bool resolve_external_change();
  // Re-check every open document against the metadata it was loaded/saved
  // with, on a real git status install (install_seq advanced). A rewrite no
  // watcher event named (a checkout, a stash pop, an external tool) latches
  // the existing stale notice here. This path never reloads: resolution stays
  // with the watcher's switch-in flow, so dirty/streaming/edit-locked buffers
  // keep their bytes.
  void recheck_stale_tabs();
  // The active buffer cannot be re-read in place right now: an edit job,
  // the tab's own save or a streaming edit is working on it.
  bool reload_blocked() const;
  // True while a background save writes `t`'s snapshot: its buffer must
  // not be re-read or closed until the completion lands.
  bool save_in_flight_for(const Tab &t) const;
  // A clean ACTIVE tab adopts the disk content silently (the buffer is
  // re-read in place, a full identity reset) and the caret goes back where
  // it was when the position still exists — the watcher's modified policy,
  // shared by the live path and the switch-in replay. Callers gate on
  // reload_blocked(); false keeps the buffer (the read failed and said so).
  bool adopt_external_content(const std::string &path);
  // Per-buffer wiring every tab gets at creation (the constructor's first
  // tab and each later one): the indent ask-point and the document change
  // listener. The listener names its own tab by address — a background
  // tab's edit (a cut job finishing) must not route through the active-tab
  // accessors.
  void wire_tab(Tab &t);
  // Any tab with a cut job in flight (the quit gates wait for them all:
  // each keeps writing into its own journal).
  bool any_tab_busy() const;
  // Any tab's journal stopped writing to disk (one notice per session).
  bool any_history_broken() const;
  // Locate a tab by its monotonic id. Never by address: a pointer captured
  // across a hook (or a card answer) may be dead, and a recycled allocation
  // must not mis-target the replacer.
  std::optional<std::size_t> index_of_tab(std::uint64_t id) const;
  // The one opened-hook policy: the restore replays its opens silently (the
  // batch hook covers them) and non-user origins are not "opened" at all;
  // only a user's explicit open/new fires the per-tab hook.
  void note_tab_opened(Tab_origin origin, std::string_view path);
  // The buffer-identity close side shared by finish_buffer_swap (a replaced
  // buffer) and teardown_tab (a closed tab): the LSP session closes and
  // every Lua-held doc object goes inert before the bytes are replaced or
  // the tab's objects die.
  void close_document(document::Document &doc);
  // The teardown half of close_tab: unwatch + recently-closed recording,
  // the lsp/script close side, the erase and the neighbour activation.
  // Guards stay in close_tab, so both the direct seam and the confirmed
  // close (which re-validated its own guards at card time) share one body.
  bool teardown_tab(std::uint64_t tab_id);
  // A close cannot touch this tab yet: the ACTIVE tab adds its streaming
  // edit (a paste or replay drives the shared surfaces) to a background
  // tab's cut job or save. The refusal notice is the caller's (all the
  // close paths say the same thing, other guards say different things).
  bool close_blocked(std::size_t index) const;
  // Id-based variant for answers that outlive focus (the close card's
  // Don't save): the streaming gate applies only when the FOCUSED pane
  // shows the tab; a background pane's copy has no stream to drain.
  bool close_blocked_by_id(std::uint64_t tab_id) const;
  // The active editor streams an edit (a progressive paste, a history
  // replay, or the input queued behind one): leaving the buffer would
  // replay its queued keys into the next one, so the open family refuses.
  // Each caller places the guard where its own flow needs it — tab_reopen
  // before it consumes the reopen entry, tab_new never routes through
  // load_file. True = the caller must not proceed.
  bool refuse_if_streaming();
  // The Save/Don't save/Cancel card in front of a dirty close.
  void open_close_confirm(Tab &t);
  // The shared activate-before-save validation of the two actions that
  // start a save outside save_file (the retry card and the close card's
  // Save answer): the tab must not be busy — and no other save may own the
  // slot, refused BEFORE the switch so a refusal never changes the active
  // tab — and, because start_save snapshots the ACTIVE tab, the owner is
  // switched to first. The caller resolves the dead-tab case first (the
  // retry dismisses its error, the card answer is inert) and hands the
  // index in — one index_of_tab walk per action, no second lookup on the
  // retry path. False = do not start_save; refusals post their own notice.
  bool activate_for_save(std::size_t index);
  // The same validation keyed by tab id: the owner pane is resolved from
  // the id and focused before its tab activates (a card answered after the
  // focus moved must not activate a tab of the WRONG pane).
  bool activate_for_save_by_id(std::uint64_t tab_id);
  // The last tab's teardown and tab_new share one shape: a fresh untitled
  // tab takes over and every surface rebinds to it.
  void open_fresh_tab(Tab_origin origin);
  // Save lands first, then the close: the confirmed intent lives on the
  // tab (Tab::close_after_save) and service_save consumes it once the
  // write's outcome is known. Don't save closes now. The card actions take
  // the tab's monotonic id (captured before the popup opens): a recycled
  // address must never mis-target a later tab.
  void close_confirm_save(std::uint64_t owner_id);
  void close_confirm_discard(std::uint64_t owner_id);

  bool start_save(const std::string &path, bool save_as);
  // Poll the worker; true when the job finished (success or failure).
  bool service_save();
  // The smart checkout/merge save-all batch: one dirty path-backed tab at a
  // time through activate_for_save_by_id + start_save; completion (or the
  // abort path) settles the queued otter.git job. True when it progressed.
  bool service_save_all();
  void stop_save();
  int save_percent() const;
  // A successful write: anchor the journal, or persist a RAM journal that
  // was deferred because a streamed file could not be hashed at open.
  // True when a failed attach already posted the completion's undo-history
  // warning (the plain "Saved" toast then stays silent).
  bool finish_save_history(Tab &owner, const history::Save_anchor &anchor,
                           std::optional<std::uint64_t> token);
  void note_history_error(const std::optional<history::Error> &error);
  // Remove a Windows aside file once the old mapping has been released.
  void try_remove_aside();
  void update_title();
  // Mirror the active state's text-input policy onto SDL: modal states that
  // swallow the alphabet must also stop the IME from seeing keys.
  void sync_text_input();
  // IME composition: stored for drawing only (never part of the document).
  // start/length are UTF-8 character offsets inside `text` (SDL3's unit).
  void set_preedit(std::string_view text, std::size_t start,
                   std::size_t length);
  void clear_preedit();

  detail::Layout layout_;
  // Set when panel visibility changes mid-frame (after update_geometry ran);
  // the run loop recomputes the rects before the next draw so a toggle never
  // paints one frame of stale geometry.
  bool layout_dirty_ = false;
  // The content width the last geometry pass used. The inline layout helpers
  // re-derive rectangles between frames without reaching the window.
  float layout_width_ = 0.0f;

  // The panel tree App drives: the value of make_default_panel_layout() (the
  // sidebar is visible by default there). Named apart from `layout_`, the
  // derived geometry above.
  ui::Layout_node panel_layout_ = make_default_panel_layout();
  // ids created through otter.panel.create; only these are destroyable.
  std::vector<std::string> created_panels_;
  // Content bounds and the seam a press grabbed. The hit stores a pointer
  // into panel_layout_, so the two tree mutations end the drag BEFORE they
  // mutate: set_panel_layout (the tree swap) and destroy_panel
  // (remove_leaf + collapse) each call end_seam_drag() first.
  ui::Rect layout_bounds_{};
  ui::Layout_node::Seam_hit seam_drag_{};
  bool seam_dragging_ = false;
  void drag_seam(float x, float y);
  void end_seam_drag();
  ui::Layout_node::Visible visible_panels();

  // Open-document watcher (null until the first successful open, or on a
  // platform without one). Its registration table is the record of every
  // open tab's file (one registration each); pending_watch_ is the
  // App-owned trailing debounce (path key -> last event + due time).
  std::unique_ptr<file::File_watcher> watcher_;

  // Git status wiring (phase 18). The client is declared BEFORE both
  // caches: each cache holds a non-owning Client reference and a worker may
  // still be finishing when the cache is destroyed, so the client's
  // executor must outlive them (~App resets the caches first).
  std::unique_ptr<git::Client> git_client_;
  std::unique_ptr<git::State_cache> git_cache_;
  std::unique_ptr<git::Log_cache> git_log_cache_;
  // Registration record for the repository's invalidation targets
  // (.git/index, HEAD, refs/heads, refs/remotes); the watcher backend owns
  // the actual registrations.
  std::set<std::string> git_watched_;
  // Settled discoveries the service seam installed.
  std::uint64_t git_install_count_ = 0;
  // EXT26: settled status reads and install-time re-check stats (test seams;
  // the settle counter lets the identical-poll test wait for a real settle
  // instead of a submission).
  std::size_t git_status_settles_ = 0;
  std::size_t stale_recheck_stats_ = 0;
  // Derived display state (V1b): the status bar label and the tree mark
  // table. Both are rebuilt only when `git_display_stale_` is set (a rebind,
  // an install, a workspace/tree-root move); the mark provider reads the map
  // live, so content changes need no re-install.
  std::string git_branch_text_;
  std::map<std::filesystem::path, char> git_marks_;
  bool git_display_stale_ = true;
  bool git_marks_active_ = false;
  std::uint64_t git_display_updates_ = 0;
  // The cache generation the derived display was built from: a bump (bind or
  // invalidate) marks the display stale even when no install follows.
  std::uint64_t git_display_generation_ = 0;
  // Pending otter.git jobs (G-K9): the worker's slot, the cache generation
  // the job was submitted under (a workspace move cancels it), and the
  // explicit-cancel latch (erased without a callback). Plain state: no sol
  // type reaches the App; service_git_jobs() drains it on the main thread.
  struct Git_pending_job {
    std::shared_ptr<git::Git_slot> slot;
    std::uint64_t generation = 0;
    bool cancel_requested = false;
  };
  std::map<std::uint64_t, Git_pending_job> git_pending_;
  // Interactive GIT_EDITOR sessions (G-K10): one entry per
  // otter.git.commit_editor job. `slot` is the kernel's session record,
  // `dir` its session directory (published once the request is seen),
  // `generation` invalidates the job on a workspace move, and `tab_id` ties
  // the message tab to this session. `saved` latches a successful save at
  // the snapshotted revision; only destruction after it accepts. The tab
  // map is tab id -> job id (erased before markers are written), and
  // `close_pending_` holds tabs the session wants force-closed but which
  // may still have a cut job or save running.
  struct Git_editor_session {
    enum class Phase { waiting_request, editing, accepting, cancelling };
    Phase phase = Phase::waiting_request;
    std::shared_ptr<git::Editor_slot> slot;
    std::filesystem::path dir;
    std::uint64_t generation = 0;
    std::uint64_t tab_id = 0;
    bool saved = false;
    // True once this job's result was handed to the Lua registry. A
    // workspace-move delivery happens while the worker may still be queued:
    // the session stays until the slot settles so a late request can still
    // be answered, but it must not deliver a second result.
    bool delivered = false;
    // True once session.git got an accept/reject marker. The workspace-move
    // window can publish `request` after the first cancel tick, so the
    // generation branch retries until a marker is written.
    bool answered = false;
  };
  std::map<std::uint64_t, Git_editor_session> git_editor_sessions_;
  std::map<std::uint64_t, std::uint64_t> git_editor_tab_job_;
  std::set<std::uint64_t> git_editor_close_pending_;
  std::optional<std::chrono::milliseconds> git_editor_timeout_override_;
  // G-L3 edit lock: every tab's Editor::read_only is latched on for the
  // stash/operation window and restored by id. A tab opened while locked
  // (not in the prior list) becomes editable again on release unless it is
  // a generated (pathless) read-only buffer.
  bool git_edit_lock_ = false;
  std::vector<std::pair<std::uint64_t, bool>> git_edit_lock_prior_;

  // -- diff view pipeline (app_diff.cpp, V3b) ------------------------------
  // One pair of generated side tabs and the panes that show them. `diff`
  // rides along because sync scrolling maps through its hunks; the record
  // lives until either tab dies (prune) or the workspace generation moves.
  struct Diff_pair {
    std::uint64_t left_tab = 0;
    std::uint64_t right_tab = 0;
    std::string left_pane;
    std::string right_pane;
    std::string path;
    git::Diff_range range = git::Diff_range::worktree_vs_index;
    std::string a;
    std::string b;
    // The cache generation the pair was built under: a workspace switch
    // makes the pair stale (its bytes name the old repository), so reuse
    // and sync never treat it as the current repository's view.
    std::uint64_t generation = 0;
    bool untracked = false;
    // EXT19: the pair compares the index against an open UNSAVED buffer (the
    // `worktree` label still names the new side). `buffer_key` identifies the
    // exact snapshot bytes, so a later edit's build replaces this pair.
    bool from_buffer = false;
    std::uint64_t buffer_key = 0;
    git::File_diff diff;
  };
  // One in-flight open_diff: the first-stage diff request, then up to two
  // side fetches (the old side by `git show`, the new side by show or a
  // direct worktree read). Every stage settles on the main thread.
  struct Diff_build {
    std::uint64_t id = 0;
    std::string path;
    git::Diff_range range = git::Diff_range::worktree_vs_index;
    std::string a;
    std::string b;
    std::uint64_t generation = 0;
    // True for the untracked form: stage one diffs an empty temp file
    // against the path; the temp is removed when the diff settles.
    bool untracked = false;
    // Every caller-owned temp file this build wrote (the untracked empty
    // side; the buffer snapshot and the index blob for EXT19). Removed on
    // every failure path, on settle and on shutdown.
    std::vector<std::string> temp_paths;
    // EXT19: the buffer form reads the index blob first, writes it beside the
    // snapshot, then diffs the two temps. `buffer_key` names the snapshot;
    // `index_text`/`buffer_text` become the pair's two sides without a
    // second read.
    bool from_buffer = false;
    std::uint64_t buffer_key = 0;
    std::shared_ptr<git::Blob_slot> blob_slot;
    bool blob_settled = false;
    std::string index_text;
    std::string buffer_text;
    std::shared_ptr<git::Diff_slot> diff_slot;
    bool diff_settled = false;
    std::shared_ptr<git::Git_slot> old_slot;
    std::shared_ptr<git::Git_slot> new_slot;
    bool old_ready = false;
    bool new_ready = false;
    std::string old_text;
    std::string new_text;
    std::string old_path;
    std::string new_path;
    git::File_diff diff;
  };
  std::vector<Diff_build> diff_builds_;
  std::vector<Diff_pair> diff_pairs_;
  // The pane the last diff build put its right side in: a rebuild after a
  // side closed reuses it instead of nesting another split (repeated
  // open/close cycles would otherwise hit the pane/depth caps). The id
  // stays valid until the user closes that pane (split ids are never
  // reused).
  std::string diff_right_pane_;
  std::uint64_t next_diff_id_ = 1;
  // -- git panel (app_git_panel.cpp, V2a/V2b-1/V2b-2) ----------------------
  // The panel is a seven-tab strip over one view: Status derives from the
  // cache snapshot, Branches/Tags/Remotes/Stash/Worktrees are typed client
  // reads, and History is driven through Log_cache. Each tab keeps its
  // material here; the view always shows the active tab's rows.
  struct Git_panel_tabs {
    // Display labels in strip order (parallel to `order`; index slot i paints
    // names[i] and loads the material of order[i]).
    std::vector<std::string> names;
    // The configured display order of the seven kinds. Replaces the former
    // fixed 0..6 constants: every meaning-bearing branch keys the KIND, only
    // the view slot follows this vector.
    std::vector<Git_tab_kind> order = {Git_tab_kind::status,
                                       Git_tab_kind::branches,
                                       Git_tab_kind::tags,
                                       Git_tab_kind::remotes,
                                       Git_tab_kind::history,
                                       Git_tab_kind::stash,
                                       Git_tab_kind::worktrees};
    // The active tab's identity (never a slot): a tab_order change recomputes
    // the slot beside it and the active tab stays the same tab.
    Git_tab_kind active = Git_tab_kind::status;
    std::vector<ui::Git_view::Row> status_rows;
    std::vector<ui::Git_view::Row> branch_rows;
    std::vector<ui::Git_view::Row> tag_rows;
    std::vector<ui::Git_view::Row> remote_rows;
    std::vector<ui::Git_view::Row> history_rows;
    std::vector<ui::Git_view::Row> stash_rows;
    std::vector<ui::Git_view::Row> worktree_rows;
    std::string status_empty;
    // History's empty text derives from Log_cache (cold vs an empty page);
    // the other tabs use loaded flags like the V2b-1 ref lists.
    std::string history_empty;
    bool branches_loaded = false;
    bool tags_loaded = false;
    bool remotes_loaded = false;
    bool stashes_loaded = false;
    bool worktrees_loaded = false;
    // EXT21: when each list last installed successfully. An activation
    // reloads a loaded list only once its per-kind TTL has elapsed; an
    // install/.git event still clears the matching `*_loaded` flag, so
    // invalidation wins over an unexpired TTL. The timestamps are read only
    // while the flag is set.
    std::chrono::steady_clock::time_point branches_loaded_at{};
    std::chrono::steady_clock::time_point tags_loaded_at{};
    std::chrono::steady_clock::time_point remotes_loaded_at{};
    std::chrono::steady_clock::time_point stashes_loaded_at{};
    std::chrono::steady_clock::time_point worktrees_loaded_at{};
    // True when the accumulated History pages report a next page.
    bool history_has_more = false;
  };
  // One in-flight typed read (at most one per tab kind). The worker settles
  // the slot; service_git_panel_loads() installs or drops it on the main
  // thread under the cache generation guard. The variant holds the slot kind
  // named by `kind`.
  struct Git_panel_load {
    enum class Kind : std::uint8_t {
      branches,
      tags,
      remotes,
      stashes,
      worktrees
    };
    using Slot = std::variant<std::shared_ptr<git::Branch_slot>,
                              std::shared_ptr<git::Tag_slot>,
                              std::shared_ptr<git::Remote_slot>,
                              std::shared_ptr<git::Stash_slot>,
                              std::shared_ptr<git::Worktree_slot>>;
    Kind kind = Kind::branches;
    std::uint64_t generation = 0;
    Slot slot;
    // An install saw this read in flight: settle, then read again (the
    // in-flight result may predate the change the install reported).
    bool again = false;
  };
  // The lazily created panel's view (null until the first toggle), the cache
  // install sequence its Status rows were built from, and the workspace
  // generation the tab material belongs to. `git_panel_placed_` records that
  // a dock leaf exists: a position change tears the old leaf down and the
  // next show docks again, so this is a restorable state, not a one-time
  // split latch.
  ui::Git_view *git_panel_ = nullptr;
  Git_panel_tabs git_panel_tabs_;
  std::vector<Git_panel_load> git_panel_loads_;
  std::uint64_t git_panel_seq_ = 0;
  std::uint64_t git_panel_events_ = 0;
  std::uint64_t git_panel_generation_ = 0;
  std::uint64_t git_panel_branch_loads_ = 0;
  std::uint64_t git_panel_tag_loads_ = 0;
  std::uint64_t git_panel_remote_loads_ = 0;
  std::uint64_t git_panel_stash_loads_ = 0;
  std::uint64_t git_panel_worktree_loads_ = 0;
  // One log line per five seconds for the ref reads: a persistently broken
  // repository must not warn on every retry.
  std::optional<std::chrono::steady_clock::time_point> git_panel_failure_log_;
  // EXT21 test seam: when set, replaces every ref-list TTL. Null in
  // production, where the PRD table in app_git_panel.cpp applies.
  std::optional<std::chrono::milliseconds> git_panel_list_ttl_override_;
  // EXT21 test seam: shifts the ref-list clock so a stale per-kind timestamp
  // can be demonstrated without sleeping. Zero in production.
  std::chrono::milliseconds git_panel_list_clock_offset_{0};
  // The ref-list clock: real time plus the test offset. Used both when an
  // install records its timestamp and when expiry is evaluated, so a test can
  // space installs apart deterministically.
  std::chrono::steady_clock::time_point git_panel_list_now() const {
    return std::chrono::steady_clock::now() + git_panel_list_clock_offset_;
  }
  bool git_panel_placed_ = false;
  // One-time latch: the first apply selects otter.git.panel.default_tab (or
  // its fallback); later applies keep the user's tab unless the config
  // disabled it.
  bool git_panel_default_tab_applied_ = false;
  // The docking side the current tree was built with. A position config
  // change while the panel is shown re-docks on the next show.
  Git_panel_position git_panel_docked_position_ = Git_panel_position::left;
  // The last config snapshot the show path applied (collapse is read from
  // here; position and tab_order took effect when it was read).
  bool git_panel_collapse_on_conflict_ = true;
  // Conflict-collapse state (only the unmerged edge toggles it): the ratio
  // the panel held before collapsing, restored when no unmerged row remains.
  bool git_panel_conflict_collapsed_ = false;
  float git_panel_restore_ratio_ = 0.0f;
  // The commit whose detail an Enter asked for before the read settled: the
  // poll opens its generated buffer once the detail installs.
  std::optional<std::string> git_pending_commit_oid_;
  // One in-flight stash patch read: the ref names the row Enter pressed, the
  // generation guards a workspace move, and the slot is polled here (never
  // by Client::poll). Reset on a generation change and on panel destruction
  // so a late settle cannot open a buffer for the previous workspace.
  struct Stash_patch_pending {
    std::string ref;
    std::uint64_t generation = 0;
    std::shared_ptr<git::Stash_patch_slot> slot;
  };
  std::optional<Stash_patch_pending> git_stash_patch_;
  // The status install sequence the Log_cache pages belong to. Watched on the
  // service tick so a commit made while the panel is destroyed still retires
  // the pages.
  std::uint64_t git_log_cache_seq_ = 0;
  // Re-read otter.git.panel and rebuild the strip order/names beside it.
  // tabs_enabled filters the seven kinds; the first apply selects
  // default_tab, later applies keep the active KIND unless the config
  // disabled it. The show path calls it; a null engine leaves the defaults.
  void apply_git_panel_config();
  // Dock the (unplaced) panel on `position`, keeping the editor tree intact.
  void dock_git_panel(Git_panel_position position);
  // The active kind's index in the configured order (0 when absent).
  std::size_t git_panel_active_slot() const;
  // Edge-triggered conflict collapse: an unmerged Status snapshot while the
  // panel is visible shrinks the panel to kMinRatio (remembering the prior
  // share); the first snapshot without unmerged restores it. A live seam
  // drag defers both, and the collapsed edge never re-fires on its own.
  // True when the layout changed.
  bool sync_git_panel_conflict_collapse();
  // True when the material was rebuilt (the service tick redraws). Also
  // watches the cache generation (a workspace switch drops the ref lists).
  bool git_panel_sync();
  // Drain settled typed reads beside the diff jobs. True when a tab's
  // material changed.
  bool service_git_panel_loads();
  // Drain Log_cache and, for the visible History tab, rebuild its rows; open
  // a pending commit detail once it installs. True when the display changed.
  bool service_git_panel_history();
  void rebuild_git_panel_rows();
  // Rebuild the accumulated History rows from the cached pages (the last
  // list stays until a page installs, so an invalidation does not blank the
  // tab). Sets history_empty and history_has_more.
  void rebuild_git_panel_history_rows();
  // Append the next History page when the list bottom is reached.
  void git_panel_history_more();
  // Open (or focus) the generated read-only buffer for one commit detail.
  void open_commit_detail(const git::Commit_detail &detail);
  // Open the commit detail for `oid`: a cached detail opens at once; else a
  // read is queued and the pending oid parks until the service tick opens it.
  // Returns false for an empty oid, a missing cache, or a declined read.
  bool git_panel_request_commit(const std::string &oid);
  // Drain the in-flight stash patch read: a settled slot opens the generated
  // read-only buffer, or reports the failure. True when the state changed.
  bool service_git_stash_patch();
  // Open (or focus) the generated read-only buffer for one stash patch,
  // titled "<ref> (stash)".
  void open_stash_patch(const std::string &ref, std::string text);
  // Clear either stash-loading notice ("Loading stash…" or the refusal that
  // a different read was still in flight) once the read is no longer.
  void clear_stash_loading_notice();
  // Find a tab by its display name and make it active; false when absent.
  bool focus_tab_named(const std::string &name);
  void git_panel_activate(const ui::Git_view::Row &row);
  // Run the selected row's activation path on a copy (the git_panel_open
  // command): the same body Enter uses, without re-deriving the range/detail
  // logic. A header or missing panel is a no-op.
  void git_panel_open_selected();
  // Tab switching: wrap around, paint the active index, push that tab's
  // rows, and queue its read when it has not loaded yet.
  void git_panel_next_tab();
  void git_panel_prev_tab();
  void git_panel_switch_tab(std::size_t index);
  void git_panel_push_active_rows();
  // Queue the active ref list's read when it is not loaded or its TTL
  // elapsed. `loaded_only` is the per-tick TTL path: it never starts a
  // never-loaded list (activation/show does that), so a failing first read
  // cannot be retried at frame rate.
  void git_panel_request_active_load(bool loaded_only = false);
  bool git_panel_request_branches();
  bool git_panel_request_tags();
  bool git_panel_request_remotes();
  bool git_panel_request_stashes();
  bool git_panel_request_worktrees();
  // Install-triggered refetches for the visible ref tab: queue, or latch a
  // re-request on the in-flight read.
  void git_panel_refetch_branches();
  void git_panel_refetch_tags();
  void git_panel_refetch_remotes();
  void git_panel_refetch_stashes();
  void git_panel_refetch_worktrees();
  // One warning per five seconds for the typed ref reads.
  void note_git_panel_failure(std::string_view what, const std::string &error);
  // Drain finished diff jobs (beside service_git_jobs on the service tick).
  // True when a stage advanced (the service tick redraws).
  bool service_diff_jobs();
  // The one open_diff body (the public forms only choose the stage-one
  // request: a range diff or the untracked no-index form).
  bool open_diff_impl(std::string path, git::Diff_range range, std::string a,
                      std::string b, bool untracked);
  // EXT19: try the buffer-vs-index pair for an open, dirty document at
  // `path` (repository-relative). False means no dirty buffer or the build
  // could not start; the caller then takes the normal disk diff.
  bool open_buffer_diff(std::string path);
  // Retire every pair/build for `path`'s worktree_vs_index view (side tabs
  // torn down, temps removed) so a new buffer key never stacks a stale pane.
  // `buffer_only` limits the sweep to EXT19's buffer-generated records, which
  // is what an explicit disk request supersedes.
  void retire_buffer_diff(const std::string &path, bool buffer_only = false);
  // Remove the temp files of every queued diff build (App shutdown).
  void clear_diff_temp_files();
  // Queue both side fetches for a settled diff (the show argv or the
  // worktree read). False means a status notice was set and the build must
  // be dropped.
  bool start_diff_side_fetches(Diff_build &build);
  // Build the row split and its two generated tabs, then record the pair.
  // False means the split or a side-tab open was refused (notice set).
  bool build_diff_pair(Diff_build &build);
  // Focus an existing pair's two panes (true when both tabs and panes are
  // still alive); false leaves the record to the caller.
  bool reuse_diff_pair(const Diff_pair &pair);
  // Drop records whose side tabs no longer exist.
  void prune_diff_pairs();
  // Mirror the focused pane's anchor through a live pair (true = handled).
  bool sync_diff_scroll();

  // -- merge view (app_merge.cpp, G-V4) ------------------------------------
  // The shared body behind merge_accept_ours/theirs/both: the region under
  // the caret is replaced in one undo group; when the buffer no longer
  // carries markers and its path is an unmerged row, the file is staged.
  void merge_accept(git::Accept_side side);
  // Queue `git add -- <path>` for a resolved conflict file. The caller
  // saves the buffer first; the snapshot's unmerged row is the gate.
  void queue_merge_stage(std::string path);
  // Drain settled stage jobs beside service_diff_jobs. True when a stage
  // settled or was dropped (the service tick may redraw).
  bool service_merge_stages();
  struct Merge_stage_job {
    std::shared_ptr<git::Git_slot> slot;
    std::filesystem::path root; // the workspace the add belongs to
    std::string path;
  };
  std::vector<Merge_stage_job> merge_stages_;
  // Resolved paths waiting for their save to land before `git add` runs
  // (the disk must carry the resolved bytes, not the marker file). A
  // vector: two tabs can resolve before either save completes.
  std::vector<std::string> merge_stage_after_save_;
  // True when the tab's file is one of the snapshot's unmerged rows (the
  // marker-paint gate; the path conversion lives beside queue_merge_stage).
  bool merge_tab_conflicted(const Tab &tab) const;

  std::map<std::string, detail::Pending_watch_event> pending_watch_;

  static constexpr std::size_t kMaxTreeWatchDirs = 64;
  std::map<std::string, detail::Tree_pending_refresh> tree_pending_;
  std::set<std::string> tree_watched_;
  std::map<std::string, std::uint64_t> tree_touch_stamps_;
  // Last Tree::generation the reconcile saw: the gate that keeps the
  // per-frame sync_tree_watches a no-op between tree mutations.
  std::uint64_t tree_watch_generation_ = 0;
  // Self-write suppression: the saved path and the monotonic time the
  // save completed. Events for it inside kWatchSelfWriteMs are our own.
  std::string last_save_path_;
  std::uint64_t last_save_ms_ = 0;
  bool watch_degraded_seen_ = false;
  // Throttles polling-backend polls to kWatchPollMs (native backends are
  // drained every iteration).
  std::uint64_t last_watch_poll_ms_ = 0;
  // At or above this size the file opens as a mapped streaming skeleton.
  // 1 MiB keeps the 1/2/4 MiB experience on one line: the heap read+copy
  // path costs ~17-27 ms while the mapped path opens in microseconds.
  std::uintmax_t stream_threshold_ = 1ull * 1024 * 1024;
  // Windows: a mapped target renamed aside during save; removed once the
  // old mapping is gone (load/close).
  std::string deferred_unlink_;
  // In-flight background save (null when idle); quit waits for it.
  std::unique_ptr<detail::Save_job> save_;
  // G-L3's sequential save-all batch (the otter.git.save_all_dirty transport):
  // one dirty path-backed tab at a time, settled through the git-job
  // callback registry. The generation is the cache's at submission (a
  // workspace move settles it cancelled); started_tab is restored best
  // effort after the queue drains; failed_path is the abort reason.
  struct Save_all_job {
    std::uint64_t callback_id = 0;
    std::vector<std::uint64_t> queue;
    std::uint64_t generation = 0;
    std::uint64_t started_tab = 0;
    std::string failed_path;
  };
  std::optional<Save_all_job> save_all_;
  // Set by a failed save in service_save, cleared by the next start_save: a
  // batch that sees it aborts instead of saving the remaining tabs.
  std::string last_save_failed_path_;
  bool quit_after_save_ = false;
  // quit_forget arrived while saving: discard after the anchor lands (the
  // discard must move the journal to the snapshot seq, not the old base).
  bool quit_forget_after_save_ = false;
  // quit_forget asked while an edit job/paste still runs: discard then quit
  // once it drains (the same finish-then-retry hook as request_quit).
  bool quit_forget_pending_ = false;
  sdl::File_dialog dialog_;

  detail::Dialog_intent dialog_intent_ = detail::Dialog_intent::none;
  // Title text tracks the modified flag's EDGES (SDL_SetWindowTitle on
  // every frame can flicker); true here means "title shows the dot".
  bool title_dirty_ = false;
  // Whether SDL text input (and thus IME composition) is currently on.
  bool text_input_on_ = false;
  // Active IME composition (drawn inline at the primary caret).
  std::string preedit_;
  std::size_t preedit_cursor_ = 0;  // byte offset into preedit_
  std::size_t preedit_sel_end_ = 0; // byte end of the composed selection
  // Transient status-bar warning (unsaved-changes close block, I/O
  // errors); cleared by a successful open/save.
  // The live status text (search progress, mode lines). One-off events go
  // through notifications_ instead; draw() lets the message win the slot.
  std::string status_notice_;
  Notifications notifications_;
  // The toast lane's drawn rect from the last frame (empty without a toast):
  // a press inside it opens the detail card, or just dismisses the toast.
  ui::Rect toast_rect_;
  // The statusline string the last frame actually drew (empty when the
  // built-in segments drew): the fitted slot answer, so tests can assert
  // the ruling-9 fit/truncation without pixel access.
  std::string drawn_statusline_;
  // The branch segment the last drawn frame painted (empty = hidden, fitted
  // away, or the Lua slot/dashboard owned the row).
  std::string drawn_git_branch_;
  // One "history is not durable" notice per session (the journal's
  // write_failed latch stays set once tripped).
  bool history_error_noted_ = false;

  // Last event timestamp (SDL ticks): the background line scan only runs
  // after a quiet period.
  std::uint32_t last_event_ms_ = 0;
  // Wheel accumulation: high-precision devices deliver fractional
  // wheel_y; whole lines scroll, the remainder persists across events
  // (never clear it between events or slow trackpad scrolls stall).
  float pending_scroll_ = 0.0f;
  // Mergeable hook edges (ruling 4: argument-less, once per frame —
  // App::draw queues, the engine's tick fires). Each keeps the previous
  // frame's value to detect change.
  std::pair<std::size_t, std::size_t> last_visible_range_{
      static_cast<std::size_t>(-1), static_cast<std::size_t>(-1)};

  std::vector<detail::Selection_sig> last_selection_sig_;
  // Byte under the last pointer gesture. Mouse bindings are keymap
  // entries (<mouse-left>, ctrl-<mouse-left>, <mouse-drag>, ...) whose
  // commands read this instead of taking an argument.
  std::size_t mouse_byte_ = 0;
  // True when the press that began the current pointer gesture held Shift.
  // Motion events carry no modifier bits, so the drag path reads this to
  // decide whether a fresh drag extends or starts over with one caret.
  bool press_extend_ = false;
  // Block (rectangular) selection gesture, alt+shift+click+drag. Motion
  // events carry no modifier bits, so the armed state is App-owned (the
  // scrollbar axis precedent). The anchor is the pressed line + absolute
  // display column — pixels would drift if the view scrolled mid-drag —
  // and block_anchor_byte_ serves the release's zero-size collapse.
  bool block_drag_ = false;
  std::size_t block_anchor_byte_ = 0;
  std::size_t block_anchor_line_ = 0;
  std::uint32_t block_anchor_col_ = 0;
  // True once a motion tick materialized at least one row; a drag that ends
  // with nothing materialized collapses to a plain cursor add at the anchor.
  bool block_drag_hit_ = false;
  // Scrollbar drag state: the pointer the bar commands read (a press stores
  // it, motion refreshes it). App owns and routes the axis below; the panel
  // mirrors it for drawing.
  float pointer_x_ = 0.0f;
  float pointer_y_ = 0.0f;
  // Active bar axis (none when no drag): the bar commands read and write it,
  // and motion routes on it.
  ui::Scroll_axis dragging_axis_ = ui::Scroll_axis::none;

  // -- keymap state --------------------------------------------------------
  // The script engine: owns the Lua state, the registries and the
  // loader. Declared FIRST among the Lua-owning members so it is
  // destroyed LAST: command handlers and state hooks capture sol
  // functions whose destructors still touch lua_State.
  std::unique_ptr<script::ScriptEngine> script_;
  command::CommandRegistry commands_;
  keymap::Keymap base_keymap_;
  keymap::state::StateRegistry states_;
  std::uint32_t pending_since_ = 0;
  // The B2 owner memory: the keymap a pending sequence lives in (the
  // first layer whose feed started one). The dispatcher's continuation
  // and the which-key panel both read it; cancel_pending clears it. The
  // companion names guard the mode and state cases: a re-registered
  // mode, otter.state.remove, an overriding re-registration and the
  // reload sweep all replace or destroy the owning object, so the NAME
  // re-resolves and invalidates a stale pointer (see pending_keymap).
  keymap::Keymap *pending_owner_ = nullptr;
  std::string pending_owner_mode_;
  std::string pending_owner_state_;
  // Panel owner: the id of the panel whose key layer started the pending
  // sequence ("" when the owner is base or another non-panel layer). Like
  // the mode/state names, it re-resolves by id so a replaced layer is
  // invalidated instead of leaving a dangling pointer.
  std::string pending_owner_panel_;
  // One-shot: the next text_input dies because its key_down was consumed
  // by the keymap layer (a sequence that matched or died, or a bound bare
  // printable). Real SDL pairs every printable press with a text_input —
  // the key died with the sequence, its text dies too.
  bool swallow_next_text_ = false;
  // That text is a macOS Option-chord composition ("≈"): it must survive a
  // text-input ON transition caused by the same key (opening M-x from a
  // text-less NORMAL state), where an ordinary printable's stale guard
  // would eat the first real IME commit instead.
  bool swallow_composed_ = false;
  void arm_swallow(const key::Key &k);
  bool which_key_enabled_ = true;
  std::uint32_t which_key_delay_ms_ = 300;
  bool which_key_visible_ = false;
  bool quit_requested_ = false;

  detail::List_panel mx_panel_; // the palette: the command search as content
  // wheel pager command ids, resolved at setup (get() re-checks liveness)

  void draw_mx_panel(float line_h);
  // The modal popup card: title, body lines and the action hint, in the
  // palette's centred frame. Only the live (front) modal popup draws.
  void draw_popup(float line_h);
  void draw_which_key(float line_h);
  std::size_t mx_max_visible_ = 8;
  Mx_filter mx_filter_;

  std::optional<detail::Prompt> prompt_;
  // A prompt requested from inside a state's on_exit (a cancel hook opening
  // another prompt): the outer switch would overwrite the new state, so it
  // waits for the service tick.
  std::optional<detail::Prompt> pending_prompt_;
  bool prompt_cancel_in_flight_ = false;
  std::deque<detail::Popup> popups_;
  // otter.message.configure({popup_position=...}); message cards share it.
  Popup_anchor popup_anchor_ = Popup_anchor::top_right;
  // The non-modal card's own focus layer: its keys win while the card is the
  // front, everything else falls through to the editor/mode (a card is a
  // focus level, not a keyboard grab). Modal cards use the "popup" state.
  keymap::Keymap message_card_keymap_;
  // The front card's drawn rect from the last frame (empty with no popup):
  // a press inside a non-modal card closes it.
  ui::Rect popup_rect_;
  // Set when a popup is dismissed from inside the state's own on_exit:
  // re-entering "popup" there would switch states mid-transition, so the
  // next key dispatch (or the service tick) promotes the queued card.
  bool popup_promote_pending_ = false;
  // Set while popup_dismiss() itself leaves the "popup" state, so the
  // state's on_exit does not decline the next queued popup by mistake.
  bool popup_dismissing_ = false;

  std::optional<detail::Fuzzy_popup> fuzzy_;
  // The index model. Declared next to file_tree_ so the destructor can stop
  // its worker alongside the other background jobs.
  file::Fuzzy_finder fuzzy_finder_;

  std::optional<detail::Browser_popup> browser_;
  // The file manager's type icons: the built-in ui::Icon_map defaults (the
  // same classification the file tree ships), resolved through the theme
  // per frame. otter.filetree.set_icons stays tree-scoped.
  ui::Icon_map browser_icons_;
  std::optional<detail::List_panel> list_panel_;
  // The picker surfaces' exit targets, captured at open: the container's
  // accept hook fires after the popup state exits (its storage reset), so
  // the unwind state has to live somewhere that survives the exit.
  std::string fuzzy_return_state_;
  std::filesystem::path fuzzy_open_root_; // the finder's root at open
  std::string browser_return_state_;
  void open_browser(const std::filesystem::path &dir, detail::Browser_mode mode);
  void browser_refilter();
  void browser_enter();
  void browser_up();
  void browser_backspace();
  void browser_choose();
  void draw_browser(float line_h);
  void draw_fontsel(float line_h);
  // The workspace, or the process cwd when none is set (never empty).
  std::filesystem::path workspace_start() const;
  std::filesystem::path workspace_root_;
  // The workspace writer lock (a second instance degrades to read-only) and
  // its flag. The lock file lives under the data dir, keyed like the
  // session file, and is released with the App.
  platform::File_lock workspace_lock_;
  bool read_only_ = false;
  void open_fuzzy();
  void fuzzy_refilter();
  void fuzzy_accept_selected();
  // The full-width band above the status bar: query line + up to 10 rows.
  void draw_fuzzy(float line_h);

  // The redirect openers (prompt, popup, fuzzy, browser, M-x) share one
  // supersede+enter body: supersede_redirects kills the other surfaces
  // (an outgoing prompt's cancel routes exactly once), the caller installs
  // its storage, enter_redirect clears the emptied surface's state and
  // gives the target the keyboard. False = the target refused (logged).
  // The container of whichever picker surface owns the keyboard: the
  // generic panel_* rows dispatch through this -- one command set, four
  // contents (M-x, the font panel, fuzzy, the file browser).
  detail::List_panel *panel_of_active_state();
  void supersede_redirects();
  bool enter_redirect(std::string_view target);
  bool open_prompt(detail::Prompt prompt);
  // Queue a popup. A modal one switches to the "popup" state when it becomes
  // the live front; a non-modal one never touches the keyboard. The other
  // redirect surfaces are superseded the same way open_prompt supersedes
  // them, but an already-live popup is NOT: a new popup waits behind it (at
  // most one popup is live). A non-modal front keeps the slot even when a
  // modal is queued behind it.
  void open_popup(detail::Popup popup);
  // Build a card's shared chrome (title/body/severity/modal).
  detail::Popup make_card(std::string title, std::string body, Severity severity,
                  bool modal);
  // Move the live (front) popup out of the queue and, if it owns the "popup"
  // state, leave that state BEFORE its callback runs.
  detail::Popup take_front_popup();
  // Decline the live popup and drop it (used by the state's on_exit: the
  // registry has already left "popup").
  void dismiss_top_popup();
  // Run one action of an outgoing card: a Lua ref resolves through the
  // engine (a stale ref is never called), else the C++ callback runs. Shared
  // by popup_run_action and popup_dismiss so exactly-once still holds.
  void run_action(const detail::Popup &outgoing, std::size_t index);
  // The clamped highlighted row of `card` (0 for a card without actions).
  static std::size_t selected_action(const detail::Popup &card);
  // The context menu's press contract (both buttons route through here):
  // true when a live dismiss_on_press_away card consumed the press — a
  // press on one of its rows runs the row, every other press dismisses the
  // card and stops here (no fall-through, no reopen on the same press).
  bool consume_press_away_card(float x, float y);
  // The absolute action index under a window point on the live card's row
  // band (popup_rect_ plus the pure popup_action_window layout), or nullopt
  // when the point misses the band (title, hint, away). `x` participates
  // through the card-rect containment; within the band, only y picks the
  // row.
  std::optional<std::size_t> popup_row_at(float x, float y) const;
  // A context menu's wrapped callbacks are one-shot: erase their
  // ActionRegistry rows when the card leaves the deque, whatever closed it
  // (run, dismiss, prune). Non-menu cards keep their rows (a message card's
  // rows survive to be re-run).
  void erase_menu_rows(const detail::Popup &card);
  // Decline and drop every queued popup (a different redirect surface is
  // taking the keyboard). Each no callback runs once.
  void discard_popups();
  // One keyboard-owning redirect surface (M-x, prompt, popup, fuzzy, browser)
  // may be open at a time. Opening a new one supersedes the old; clear the old
  // state FIRST so switch_to() records "" as its return target. Otherwise
  // switch_state_back() would later re-enter the emptied surface and its Esc
  // would ping-pong between the two.
  void clear_superseded_redirect(std::string_view target);
  // One chrome grey for every 1px seam and band edge: resolves panel.separator
  // (kSeparator when a theme omits it) so the surfaces cannot drift apart.
  render::Color separator_color() const;
  // One chrome vocabulary for every redirect surface (fuzzy/browser bands,
  // cards, the M-x panel, prompts, the edit line): resolves the shared
  // "overlay.<key>" name so the surfaces cannot drift apart. A theme that
  // omits a key keeps the pre-theme constant.
  render::Color overlay_chrome(std::string_view key, render::Color fallback) const;
  // Shared full-width band scaffold above the status bar: fill plus the top
  // separator. Returns the band's top y, clamped into the viewport.
  float draw_band(float height);
  // Shared one-line editable field: `prefix` then `text` with the IME preedit
  // spliced at the byte-offset caret, plus the caret bar and text-input area
  // anchored at that offset. Used by the prompt and the fuzzy query line.
  void draw_edit_line(float x, float y, float line_h, std::string_view prefix,
                      std::string_view text, std::size_t caret);

  // -- file operations (tree panel commands) -------------------------------
  // The default target is the focused tree selection, else the open document.
  // The prompt is prefilled from that target: the base directory for a new
  // entry, the current name to rename, the current path to copy/move.
  void start_file_new(bool directory);
  void start_file_rename();
  void start_file_delete();
  void start_file_copy(bool move);
  // The focused tree's selected path, else the open document's path.
  std::optional<std::filesystem::path> file_selection() const;
  // Every tab whose buffer names `path` (by file identity, see
  // find_tab_by_path), so a rename/move/delete on disk carries all of them
  // along — a background tab just as well as the active one. Callers
  // compute it BEFORE touching the disk: the compare needs the file.
  std::vector<Tab *> tabs_holding(const std::filesystem::path &path) const;
  // A rename/move on disk: every tab in `holders` adopts `new_text` and the
  // registration under `old_path` moves with it. True when the ACTIVE tab
  // was among them (the title and status line follow).
  bool tabs_follow_rename(const std::vector<Tab *> &holders,
                          const std::filesystem::path &old_path,
                          const std::string &new_text);
  // rename and move are one operation on disk (file::rename) with two
  // success messages; the open tabs follow either way.
  bool rename_on_disk(const std::filesystem::path &from,
                      const std::filesystem::path &to, const char *verb);
  // The directory an operation applies in: the selected directory itself, the
  // selected file's parent, the open document's parent, or the tree root.
  // Null when there is neither a selection, a document nor a valid tree root.
  std::optional<std::filesystem::path> file_base_dir() const;
  // Resolve a prompt buffer against `base`: an absolute path is taken as-is,
  // a relative one is joined to the base. Empty buffer -> empty optional.
  static std::optional<std::filesystem::path>
  resolve_typed_path(const std::filesystem::path &base,
                     const std::string &typed);
  // Refresh the tree (whole-tree; a create/rename/delete can touch any
  // expanded node) and select the path an operation produced.
  void refresh_tree_after_operation(const std::filesystem::path &select);

  // SDL starts with the App (the event queue exists before run() so tests
  // can push synthetic events ahead of it); the window and backend are
  // created in run(). A failed SDL init is kept here and reported by run(),
  // so construction itself never throws.
  std::unique_ptr<sdl::Instance> sdl_;
  std::optional<sdl::Error> sdl_startup_error_;
  std::unique_ptr<sdl::Window> window_;
  // Declared after window_: the backend borrows the renderer owned by
  // Window and must be destroyed before it.
  std::unique_ptr<render::Backend> backend_;
  // Incremental frame composition (render/Backend target). While the
  // terminal is visible the frame is composed in an offscreen target, so a
  // frame caused ONLY by terminal output repaints just the terminal rect and
  // leaves every other panel's pixels untouched. Other layouts keep drawing
  // straight to the window: the target costs one texture copy per frame and
  // only pays for itself when a frame's dirty region is small.
  std::unique_ptr<render::Target> frame_target_;
  int frame_target_w_ = 0;
  int frame_target_h_ = 0;
  // Set by the run loop when this frame's only dirty source is terminal
  // output (see the event drain); consume-once, reset before each draw.
  bool frame_terminal_only_ = false;
  // The open buffers. Declared before the view state: panels/views borrow
  // the active tab's objects, so the tabs must outlive focus_manager_'s
  // panels (declared later, destroyed first). The first tab exists from the
  // constructor on; the list never empties (closing the last tab opens a
  // fresh untitled one).
  std::vector<std::unique_ptr<Tab>> tabs_;
  // The tab strip's layout: computed on demand — draw() and the press
  // handler each rebuild it from the pane's tabs right before they use it,
  // so no member holds frame-to-event geometry that a resize or a close
  // landing between draw and press could make stale (a stale positional
  // index would name a different tab). The items half is public (see its
  // own comment).
  // The editor panel rect minus the tab strip: the one rect the body draws
  // and maps bytes in, so render and update_metrics cannot drift.
  // Closed FILE tabs in the watch_key form (load_file accepts it directly).
  // RecencyLog keeps the oldest entry first, the newest at the back, and
  // its dedupe is GLOBAL: any re-close moves the path to the newest slot,
  // so reopen never sees a duplicate path. Capped at 10; session-scoped
  // (no persistence); untitled never recorded.
  history::RecencyLog<std::string> recently_closed_{10};
  // The FOCUSED pane's active tab. Before the first pane exists (the
  // constructor's initial buffer) the registry's first tab stands in.
  Tab &tab() {
    Editor_pane *pane = focused_editor_pane();
    if (pane != nullptr && pane->tab() != nullptr)
      return *pane->tab();
    return *tabs_.front();
  }
  const Tab &tab() const {
    Editor_pane *pane = focused_editor_pane();
    if (pane != nullptr && pane->tab() != nullptr)
      return *pane->tab();
    return *tabs_.front();
  }
  // File metadata cache for the tree (one batched stat pass per listing)
  // and the watcher/save invalidation seam. Declared BEFORE file_tree_ so
  // it outlives the tree that borrows it.
  platform::File_stat_cache stat_cache_;
  // The sidebar model. Declared BEFORE the panel registry: the registered
  // file tree panel borrows it, so the panel (destroyed with focus_manager_
  // first) never outlives the tree.
  file::Tree file_tree_;
  // The view layer owns the editor body and the file-tree/output content;
  // each is hosted by a registered Panel owned by focus_manager_. Declared
  // AFTER the state they reference (the tabs, file_tree_) so the
  // panels (and their widgets) are destroyed first. The container pointers
  // drive slot operations (rect/visibility/focus); the view pointers are the
  // content APIs above, resolved once at construction.
  ui::Focus_manager focus_manager_;
  // destroy_panel never destroys inside a Lua callback: unregister_panel's
  // moved-out owner parks in this graveyard and the frame seam clears it
  // (reap_dead_panels, called from run() after pump_idle and from
  // pump_frame_for_test before layout/draw — both outside every Lua entry
  // point). Invariant: destruction runs no Lua — the Panel and view
  // destructors do not re-enter script, so a bulk clear at the frame seam is
  // safe right after pump_idle's queue work. A future view dtor that grows
  // Lua teardown breaks this invariant and must defer its own teardown or
  // move the reap.
  // Declared after focus_manager_: parked panels borrow the same state the
  // live registry's panels borrow (the active tab's objects, file_tree_), so
  // the grave must die before the registry does (reverse declaration order).
  std::vector<std::unique_ptr<ui::Panel>> panel_graveyard_;
  // The graveyard's only drain; see panel_graveyard_ for the invariant.
  void reap_dead_panels();
  // -- editor panes (C-w s / C-w v split view) ------------------------------
  // One visible editor body. The Panel owns the widget; the pane record is
  // App's routing handle (focus -> tab, focus -> view slot, per-tab scroll).
  struct Editor_pane {
    std::string id;                 // panel id ("editor", "editor-2", ...)
    ui::Panel *container = nullptr; // owned by focus_manager_
    ui::Editor_view *view = nullptr;
    editor::Editor::View_id view_slot = 0; // slot in the shown buffer
    // Stable pane number for per-pane caches (the syntax window cache keys
    // on (pane_no, tab id): two panes of one buffer scroll independently
    // and must not thrash one entry).
    std::uint64_t pane_no = 0;
    // This pane's tab list (stage 16: every pane owns one). A Tab* names a
    // buffer in the global registry; the same buffer may appear in several
    // panes, each with its own active entry.
    Pane_tabs tabs;
  // The strip's manual scroll window (0 = follow the active tab). A wheel
  // over the strip sets it; switching tabs resets it (reveal the target).
  std::size_t strip_first = 0;
    // The pane's saved anchor per tab (a split that survives switches).
    std::unordered_map<std::uint64_t, editor::Visual_row> scroll_by_tab;
    // First painted line of the current search-highlight ranges; the draw
    // pass marks the highlights dirty when a pane scrolls away from it.
    std::size_t search_highlight_first_line = static_cast<std::size_t>(-1);
    Tab *tab() const { return tabs.empty() ? nullptr : tabs.entries[tabs.active]; }
  };
  std::vector<std::unique_ptr<Editor_pane>> editor_panes_;
  // The pane that owns the keyboard/last had it (focus may sit on a
  // non-editor panel; editor commands then still target this pane).
  Editor_pane *focused_pane_ = nullptr;
  // The pane that received the current pointer gesture (drag/press mapping
  // must not follow the pointer into a different pane).
  Editor_pane *mouse_pane_ = nullptr;
  // The body a scrollbar gesture started on (drag/release must stay there).
  ui::Editor_view *scrollbar_view_ = nullptr;
  // Split-created ids are never reused: "editor-2", "editor-3", ...
  std::uint32_t next_editor_pane_serial_ = 2;
  // Stable pane numbers for the per-pane syntax cache.
  std::uint64_t next_pane_no_ = 0;
  // Editor view slots: closed panes return their id to the free list, so
  // per-tab slot entries stay bounded by the pane cap instead of growing
  // with every split/close cycle. A reused id starts as a tombstone and
  // refills from the split parent (copy_view_state) or slot 0 (ensure_view).
  editor::Editor::View_id next_view_slot_ = 1;
  std::vector<editor::Editor::View_id> free_view_slots_;

  Editor_pane *pane_for_panel(ui::Panel *panel) const;
  Editor_pane *pane_at(float x, float y) const;
  // The pane tab index naming `tab_id` in the focused pane (or any pane when
  // the focused one does not hold it).
  std::optional<std::size_t> pane_index_of_tab(std::uint64_t tab_id) const;
  // The pane currently listing `tab_id` (id-based: card answers and async
  // completions outlive focus moves, and a pane-relative index only
  // addresses the focused pane's list).
  Editor_pane *pane_for_tab(std::uint64_t tab_id) const;
  Editor_pane *focused_editor_pane() const;
  Editor_pane &primary_pane() const;
  ui::Editor_view &active_editor_view();
  // Rebind every pane to `tab()` (attach + view-slot ensure).
  void rebind_editor_panes(bool force = false);
  // Save every pane's anchor under the outgoing tab's id.
  void park_editor_panes();
  // Focus moved: remember the pane and make its view slot the editor's
  // active one (commands and text input target it), moving the single live
  // syntax parse when the pane shows another buffer.
  void sync_editor_focus();
  // The slot-only half: used by the tab rebind, which owns the one syntax
  // reopen itself (calling the full sync there would parse twice).
  void sync_focused_pane_slot();
  void split_editor_pane(ui::Split_direction direction, bool new_first = false);
  // Closed panes return their view slot to the free list (bounds the
  // per-tab slot arena); fresh panes take the next unused id.
  editor::Editor::View_id allocate_pane_view_slot();
  // Drop every pane's cached syntax spans for `tab_id` (the per-pane cache
  // keys on (pane_no, tab id)).
  void invalidate_syntax_cache(std::uint64_t tab_id);
  // Tab drag state: armed on a strip press, dragging after the motion
  // threshold, resolved on release (reorder / cross-pane move / edge split).
  struct Tab_drag {
    bool armed = false;
    bool dragging = false;
    std::uint64_t tab_id = 0;
    float press_x = 0.0f;
    float press_y = 0.0f;
    // The pane whose strip armed the drag: release and preview resolve the
    // SOURCE from this id, not from wherever keyboard focus sits mid-drag.
    std::string pane_id;
  };
  Tab_drag tab_drag_;
  // ViewportGroup (optional): mirror the focused pane's scroll anchor onto
  // every other visible pane showing the SAME buffer.
  bool viewport_sync_ = false;
  // True while draw() runs: render-phase Lua (tabbar.render, visible rules)
  // must not close panes/tabs — the draw loops hold raw pane/tab pointers.
  // Closes funnel through close_focused_editor_pane/teardown_tab, which
  // refuse while this latch is set.
  bool render_phase_ = false;
  // True when `what` may not run because a frame is drawing: the render
  // loops hold raw pane/tab pointers, so render-phase Lua must not mutate
  // the pane set. Sets the status notice ("Cannot <what> while the frame
  // is drawing") and returns true; callers just return.
  bool blocked_in_render(const char *what);
  // Env debug switches, read once at construction (the hot dispatch paths
  // must not pay a getenv per call).
  bool debug_events_ = false;
  bool debug_input_ = false;
  bool debug_mem_ = false;
  bool no_frame_target_ = false;
  // Draw-scratch state reused every frame (zero prep allocations): the
  // visible panes' spans and their per-frame property trees, indexed by
  // position in the span list — the 16-pane cap bounds both arrays.
  static constexpr std::size_t kMaxEditorPanes = 16;
  // Per-frame property trees reused across frames (indexed by the span
  // position in draw's local span array — the pane cap bounds both).
  std::array<document::PropertyIntervalTree, kMaxEditorPanes>
      property_scratch_;
  void sync_viewport_group();
  void after_view_scroll() {
    // A live diff pair owns its two panes: the mapped anchor wins over the
    // generic same-buffer mirror (the sides are different buffers anyway).
    if (sync_diff_scroll())
      return;
    if (viewport_sync_)
      sync_viewport_group();
  }
  // Where a live tab drag would land (reorder / move / edge split) and the
  // region to preview while the pointer is over it.
  struct Tab_drop_target {
    enum class Kind {
      none,
      reorder,
      move,
      split_left,
      split_right,
      split_up,
      split_down
    };
    Kind kind = Kind::none;
    Editor_pane *pane = nullptr;
    ui::Rect preview;
    std::size_t index = 0; // reorder insertion (original list)
  };
  Tab_drop_target tab_drop_target_at(float x, float y) const;
  void draw_tab_drop_preview(render::Backend &backend);
  void drop_tab_drag(float x, float y);
  // Register an extra editor pane for session restore (no layout placement —
  // the restored layout tree names it). `slot` is the pane's view slot.
  Editor_pane *create_editor_pane(const std::string &id,
                                  editor::Editor::View_id slot);
  // Shared construction tail: view + primary-body config + panel + record.
  // Returns nullptr when panel registration fails; the caller rolls back its
  // own split/seed bookkeeping (layout leaf, view slot).
  Editor_pane *build_editor_pane(const std::string &id,
                                 editor::Editor::View_id slot,
                                 document::Document &doc,
                                 editor::Editor &editor);
  // Copy the primary body's five view configuration knobs onto a new pane's
  // view (single source, so split- and restore-created panes cannot drift).
  void clone_view_config(ui::Editor_view &dst);
  // An emptied pane either refills (primary / last pane) or closes. Both
  // drag-out paths and teardown route through this seam so the primary is
  // never left without a tab.
  void refill_or_close_emptied_pane(Editor_pane &pane);
  void close_focused_editor_pane();
  // The dashboard-resume teardown: back to the constructor's shape — one
  // primary pane, one clean untitled tab, the default layout and panel
  // visibility. Closes run through the public seam (hooks + per-tab cleanup
  // fire); false when a hook vetoed a close (the resume aborts).
  bool teardown_to_fresh_state();
  void focus_next_editor_pane();
  enum class Pane_focus_dir { left, right, up, down };
  // Spatial focus: the nearest pane whose centre lies in `dir` from the
  // focused pane's centre (cross-axis distance weighted, so a pane straight
  // left beats a closer diagonal one).
  void focus_editor_pane_dir(Pane_focus_dir dir);
  ui::Rect editor_body_rect(const Editor_pane &pane) const;
  ui::Tab_bar_geometry tab_bar_geometry(const Editor_pane &pane) const;

  ui::Panel *editor_container_ = nullptr;
  ui::Panel *file_tree_container_ = nullptr;
  ui::Panel *output_container_ = nullptr;
  ui::Panel *terminal_container_ = nullptr;
  ui::Editor_view *editor_view_ = nullptr;
  // The startup dashboard's view (owned by its Panel; null until
  // enter_dashboard). create_panel is the only construction point, so the
  // pointer survives a rollback destroy/recreate cycle.
  ui::Dashboard_view *dashboard_ = nullptr;
  // The plugin manager's view (owned by its Panel; null until the panel is
  // created). create_panel and destroy_panel are the only writers, so the
  // pointer cannot outlive a rollback/reload sweep.
  ui::Plugin_view *plugin_view_ = nullptr;
  // Row id to re-select when the deferred reload reopens the manager (an
  // install/remove/reload captures the highlight before tick sweeps panels).
  std::string plugin_reselect_id_;
  // Canonical roots the trust card already showed for, once per session.
  std::set<std::string> prompted_trust_roots_;
  // The deferred plugin reload's reopen intent (captured before tick
  // destroys the panels).
  bool reload_reopen_manager_ = false;
  bool reload_reopen_dashboard_ = false;
  ui::File_tree_view *file_tree_view_ = nullptr;
  ui::Output_view *output_view_ = nullptr;
  terminal::Terminal_view *terminal_view_ = nullptr;
  // One-shot auto-reveal latch. Output arriving while the log has never been
  // shown reveals it; after that (or after any user toggle) new lines must not
  // undo an explicit hide.
  bool output_auto_shown_ = false;
  syntax::Syntax_engine syntax_;
  // The tab whose buffer the single live syntax parse currently belongs to;
  // focus moves between panes with different buffers park/reopen through it.
  Tab *syntax_tab_ = nullptr;
  // Per-buffer memo of the visible window's syntax spans (theme-independent,
  // so the per-frame style pass can reuse them without touching the engine).
  struct Syntax_cache_key {
    std::uint64_t pane_no;
    std::uint64_t tab_id;
    bool operator==(const Syntax_cache_key &) const = default;
  };
  struct Syntax_cache_key_hash {
    std::size_t operator()(const Syntax_cache_key &k) const noexcept {
      return static_cast<std::size_t>(k.pane_no * 0x9E3779B97F4A7C15ull ^
                                      k.tab_id);
    }
  };
  struct Syntax_window_cache {
    std::uint64_t revision = 0;
    std::size_t first_byte = 0;
    std::size_t last_byte = 0;
    std::size_t visible_rows = 0;
    std::vector<syntax::Span> spans;
  };
  std::unordered_map<Syntax_cache_key, Syntax_window_cache,
                     Syntax_cache_key_hash>
      syntax_cache_;
  // Language servers: opened documents are synced on every edit and the
  // main loop polls for diagnostics.
  lsp::LspManager lsp_;
  // The executable directory (sdl::base_path, "" when the platform
  // cannot report it): where the built-in assets ship — the Lua
  // language server's types library and the loader's builtin_dir both
  // resolve through it.
  std::string builtin_base_;

  std::optional<detail::Lsp_completion_panel> completion_panel_;

  std::optional<detail::Hover_panel> hover_panel_;
  std::optional<detail::Signature_panel> signature_panel_;
  std::optional<detail::Code_action_panel> code_action_panel_;
  detail::Request_slot completion_request_;
  detail::Request_slot hover_request_;
  detail::Request_slot references_request_;
  detail::Request_slot rename_request_;
  detail::Request_slot format_request_;
  detail::Request_slot code_action_request_;
  detail::Request_slot signature_request_;
  // Macro recording/playback. Recording happens at handle_event's raw
  // boundary; playback re-dispatches through the normal key/text paths from
  // idle_services and the event drain (bounded events per slice so a long
  // macro cannot stall a frame).
  static constexpr std::size_t kMacro_tick_events = 10;
  Macro_book macro_book_;
  std::vector<Macro_event> macro_playback_;
  std::size_t macro_playback_index_ = 0;
  std::size_t macro_playback_repeat_ = 0; // remaining repeats (>0 while live)
  std::string macro_playback_name_;
  bool macro_playing_ = false;
  // An async LSP response changed UI state: the next service_timers asks
  // for a redraw.
  bool lsp_ui_dirty_ = false;
  // Mouse hover: bare motion only updates these; service_timers fires the
  // request after 300 ms of stillness over a new byte.
  bool mouse_present_ = false;
  std::uint32_t last_mouse_move_ms_ = 0;
  std::size_t last_hover_byte_ = static_cast<std::size_t>(-1);
  float hover_x_ = 0.0f;
  float hover_y_ = 0.0f;

  std::optional<detail::Pending_jump> pending_jump_;

  std::optional<detail::Refs_band> references_band_;

  std::optional<detail::Refs_peek> references_peek_;
  void refresh_references_peek();
  void draw_references_peek(float line_h);
  // Navigation history is the only timeline (back/forward); recent files
  // and command names are recency logs. All three persist through
  // history/linear_history.h and are loaded on the first run().
  history::NavigableTimeline<history::NavEntry> nav_{200};
  history::RecencyLog<history::RecentFile> recent_{50};
  history::RecencyLog<std::string> command_history_{100};
  history::RecencyLog<std::string> search_history_{50};
  history::RecencyLog<history::ReplacePair> replace_history_{50};
  bool linear_history_loaded_ = false;
  // Linear-history saves are debounced (1 s, input events must not pay for
  // fsync+rename); the run loop flushes, and run() flushes before exit.
  Throttle linear_history_throttle_;
  // The session file rides the same 1 s debounce: a dirty mark per
  // open/switch/rename/workspace change, a flush per service tick.
  Throttle session_throttle_;
  // Evaluated once at construction: the process environment is stable
  // during a session, and "" counts as unset per the platform env
  // contract (so a POSIX-only OTTER_NO_SESSION="" stays enabled).
  bool session_enabled_ = true;
  // The startup dashboard owns the window (see dashboard_active()).
  bool dashboard_active_ = false;
  // True inside restore_session's open pass: the restore's opens are not
  // user activity, so note_recent_file must not flood recent.json with
  // them. The per-tab opened hook stays quiet with it (on_session_restored
  // covers the batch).
  bool restoring_session_ = false;
  // True while close_tab's on_before_tab_close ask is on the stack: a
  // handler calling otter.tab.close would otherwise re-enter the ask for
  // every target (a veto answering a veto). The honest semantics: the
  // flag suppresses nested ASKS only — frame safety against a handler
  // that closed tabs mid-ask comes from close_tab's post-ask
  // re-validation (id-based re-location, see Tab::id), never from this
  // flag.
  bool tab_close_ask_active_ = false;
  // Monotonic tab ids, stamped in append_tab (Tab::id).
  std::uint64_t next_tab_id_ = 0;
  // The tab currently inside its on_tab_closed emission (see
  // teardown_tab: the hook fires while the tab is still listed, per
  // "after the confirmation, before the actual close"). A handler
  // closing THAT SAME tab through the hook would recurse
  // teardown → hook → teardown forever; close_tab refuses it quietly.
  // One pointer, not a set: only the closing tab's own re-entry is
  // refused, a handler closing a different tab still nests cleanly.
  const Tab *tab_closing_ = nullptr;
  // One tabbar.render ask, flattened out of tab_bar_items' loop: builds
  // the 9-field row via tabbar_material and replaces item.name ONLY on a
  // non-empty answer (the caller re-measures the width from the final
  // text). Assumes the slot exists and the frame budget scope is live
  // (both are the loop's job).
  void label_for(std::size_t index, ui::Tab_bar_item &item,
                 const std::vector<std::string> &mode_stack) const;

  // -- filetree.render asks -------------------------------------------------
  // The three closures the file tree's render loop arms per pass (the
  // File_tree_view stays script-agnostic, mirroring set_activate):
  // begin probes the slot registry (one name-only scan — zero Lua work
  // and zero allocations when nothing registered filetree.render), opens
  // ONE frame-wide budget scope for the whole pass and hoists one
  // focused-mode-stack copy; end closes the scope; decorate asks one row
  // (nullopt = keep the built-in name — no slot answer, or the frame
  // budget spent, so the remaining rows keep their built-in names).
  // Installed at both File_tree_view construction sites (the sidebar and
  // otter.panel.create's instance).
  bool filetree_asks_begin();
  void filetree_asks_end();
  std::optional<std::string> filetree_decorate(const ui::Filetree_row &row);
  // One installer for the two File_tree_view construction sites (the
  // sidebar and otter.panel.create's instance): the both-sites rule is
  // structural, a third construction site cannot forget the asks.
  void install_filetree_asks(ui::File_tree_view &view);
  // The per-pass scratch the closures share (tab_bar_items' mode_stack
  // local cannot span closures, so it lives on the App).
  bool filetree_asks_live_ = false;
  std::vector<std::string> filetree_mode_stack_;
  void flush_linear_history();
  // The one session-write body; `now_ms` is the stamp the throttle commits
  // (the service seam passes the injected clock, the immediate paths pass
  // history::now_ms() — one clock per write, never mixed).
  bool write_session_file(std::uint64_t now_ms);
  void load_linear_history();
  void note_recent_file(const std::string &path);
  void apply_nav_point(const history::NavEntry &point, bool via_nav);
  void nav_back();
  void nav_forward();
  void lsp_request_completion();
  void lsp_goto_definition();
  void lsp_find_references();
  void lsp_rename(std::string new_name, std::string old_name);
  void lsp_request_format();
  void lsp_request_code_actions();
  void lsp_request_signature_help(bool announce = false);
  void lsp_confirm_code_action();
  void apply_code_action(const lsp::Code_action &action);
  void macro_toggle_recording();
  void macro_play_last();
  void macro_repeat_last();
  // One slice of playback: at most kMacro_tick_events events.
  bool macro_tick();
  void macro_stop_playback();
  // The raw key/text recording hooks (handle_event's boundary only: replay
  // and paste-queue re-dispatch must not record again).
  void macro_record_key(const key::Key &k);
  void macro_record_text(const std::string &text);
  void request_rename_prompt();
  void replace_smart();
  void open_references_band(std::vector<lsp::Ref_location> refs,
                            std::string request_uri, bool pending = false);
  void fill_references_band(std::vector<lsp::Ref_location> refs,
                            std::string request_uri);
  void rebuild_refs_rows();
  void enrich_ref_rows(std::size_t budget);
  std::vector<render::Segment> syntax_segments(std::string_view text,
                                               std::string_view lang);
  // The +-4-line window around a hit (open tab slice, disk fallback) plus
  // the hit line's index inside it. Feeds both the peek and the row tails.
  bool build_ref_window(const lsp::Ref_location &ref,
                        std::vector<std::string> &lines,
                        std::size_t &highlight);
  // Draws a byte window of `segments` at (x, y); returns the x it ended at
  // so a caller can stitch plain (highlighted) text between windows.
  float draw_segments(float x, float y,
                      const std::vector<render::Segment> &segments,
                      std::size_t from, std::size_t to, render::Color base);
  std::uint64_t references_pending_gen_ = 0;
  void draw_references_band(float line_h);
  // Applies the WorkspaceEdit; every edit's current text must equal
  // `old_name` or that file is skipped (a drifted buffer never gets a
  // silently partial rewrite). Files that were rewritten are recorded as
  // one transaction.
  // True when at least one file was rewritten; false when the batch was
  // empty, stale, or rejected whole.
  bool apply_workspace_edits(const std::vector<lsp::File_edits> &files,
                             std::string_view old_name,
                             bool code_action = false);
  // gR confirms on the references surface (mode=rename): the rows ARE the
  // occurrences, the peek shows the new name in place, Enter applies.
  void open_rename_confirm(std::vector<lsp::File_edits> edits,
                           std::string new_name, std::string old_name,
                           std::uint64_t revision);
  void rename_apply();
  void rename_cancel();
  // Builds the band storage and enters the references state (superseding
  // any other open surface). Shared by the grr fill and the gR confirm.
  void enter_references_band(detail::Refs_band band);

  // Rename records stack LIFO: only the newest may be consumed, and only
  // from the side it describes, so two renames in a row still undo in
  // order. Beyond the cap the oldest record is dropped (its open-tab parts
  // remain undoable one tab at a time through their own journals).
  std::deque<detail::Rename_txn> rename_txns_;
  // Returns true when the txn handled the undo (forward=false) or redo
  // (forward=true) in full; false leaves the command to the tab history.
  bool consume_rename_txn(bool forward);
  void jump_to_lsp_location(const std::string &request_uri,
                            const std::string &target_uri, lsp::Position start,
                            lsp::Position end);
  void lsp_request_hover();
  // K: show the diagnostic covering the caret (or the cursor line), and
  // fall back to hover when the line is clean.
  void lsp_hover_or_diagnostic();
  void request_hover_at(std::size_t byte, float x, float y);
  void lsp_confirm_completion();
  // Every App-owned LSP surface (they belong to the old buffer/redirect):
  // one call so a new surface cannot forget one.
  void close_lsp_panels();
  bool handle_lsp_popup_key(const key::Key &k);
  void draw_lsp_panels(float line_h);
  std::size_t completion_prefix_start() const;
  void service_pending_jump();
  // Theme is loaded once at startup; switching it later only re-applies the
  // style table and capture map.
  render::ThemeDef theme_;
  render::Applied_theme applied_theme_;
};

} // namespace otter::app

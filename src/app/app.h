// Application shell: owns the SDL lifetime, the window and the backend.

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "command/command.h"
#include "document/document.h"
#include "editor/editor.h"
#include "editor/viewport.h"
#include "file/file.h"
#include "history/anchor.h"
#include "keymap/keymap.h"
#include "keymap/state.h"
#include "lsp/completion.h"
#include "lsp/lsp_manager.h"
#include "lsp/position.h"
#include "render/theme.h"
#include "script/result.h"
#include "sdl/sdl.h"
#include "syntax/syntax.h"

namespace otter::log {
class Logger;
}

namespace otter::render {
class Backend;
}

namespace otter::script {
class ScriptEngine;
}

namespace otter::app {

class App {
  static const otter::log::Logger log_;

public:
  App();
  ~App();

  App(const App &) = delete;
  App &operator=(const App &) = delete;
  App(App &&) = delete;
  App &operator=(App &&) = delete;

  int run();

  // Replace the document with a file's bytes (the demo seed is skipped
  // when the document is non-empty). False + notice when unsaved changes
  // would be discarded or the file is unreadable.
  bool load_file(const std::string &path);

  // Text state (status display and tests read through these).
  document::Document &document() { return doc_; }
  editor::Editor &editor() { return editor_; }
  editor::Viewport &viewport() { return viewport_; }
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
  void show_status_notice(std::string text) {
    status_notice_ = std::move(text);
  }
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

private:
  // Window layout: the content area (gutter + text) between the top
  // margin and the status bar. Recomputed each loop iteration, before
  // events, so clicks and rendering share one geometry.
  struct Layout {
    float gutter_width = 0.0f; // line-number gutter, [0, gutter_width)
    float content_top = 0.0f;  // first text row's y
    float content_bottom = 0.0f;
    float status_top = 0.0f; // status bar's top y
    float text_left = 0.0f;  // first text column's x (gutter + margin)
  };

  void handle_event(const sdl::Event &event);
  // Queues a mergeable hook (ruling 4: no arguments, at most once per
  // frame — the engine's tick fires the queued set). Null-safe: a
  // session without Lua queues nothing.
  void queue_script_hook(std::string_view name);
  // Fire one hook along the focused document's canonical mode stack
  // (ruling 5) through the engine's emit_hook (the loader's `on`
  // triggers evaluate first). Null-safe: a session without Lua emits
  // nothing. Returns the dispatcher's boolean-false stop signal. The
  // two overloads are every shape B2 emits: argument-less and one
  // string argument (the path hooks).
  bool emit_script_hook(std::string_view name);
  bool emit_script_hook(std::string_view name, const std::string &arg);
  void draw();
  void update_geometry();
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
  // True while an unmatched printable's text_input lands in the document
  // (no state, or an insert-policy state); swallow and redirect policies
  // already own their text.
  bool text_would_insert() const;
  // Run a command: execute + post-hooks (pending consistency, view).
  void execute(command::CommandId id);
  // The keymap a pending sequence lives in (nullptr = stale source).
  keymap::Keymap *pending_keymap();
  void cancel_pending();
  // Pending timeout + which-key visibility; true when something changed
  // and a redraw is due.
  bool service_timers();
  // Quit with the unsaved-changes guard (window X and the quit command).
  void request_quit();
  // True when the buffer differs from what was last saved: the raw
  // modified flag AND the editor's undo save point (undoing back to the
  // on-disk content clears this, unlike the flag alone).
  bool doc_dirty();
  // A redirect (echo-line) state owns the keyboard right now: input,
  // wheel, clicks and the viewport all route around it.
  bool echo_active() const;

  // -- command handlers ----------------------------------------------------
  // Bind name -> lambda over editor_/viewport_/dialog_ etc. The void
  // overload wraps the common "cannot fail" handler; the Handler overload
  // carries a failure value up to execute().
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
  // Background save: the document is snapshotted on this thread, a worker
  // writes + hashes it. The buffer stays editable; open/save/quit wait.
  struct Save_outcome {
    file::Result<std::string> written; // aside path (Windows) or error
    std::vector<history::Block_digest> blocks;
  };
  struct Save_job {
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
  bool start_save(const std::string &path, bool save_as);
  // Poll the worker; true when the job finished (success or failure).
  bool service_save();
  void stop_save();
  int save_percent() const;
  // A successful write: anchor the journal, or persist a RAM journal that
  // was deferred because a streamed file could not be hashed at open.
  void finish_save_history(const history::Save_anchor &anchor,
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

  Layout layout_;
  // Lines the gutter can number with its current digit count; grows only
  // (crossing 9->10, 99->100 widens it once, it never narrows back).
  std::size_t gutter_capacity_ = 9;

  file::File_session session_;
  // At or above this size the file opens as a mapped streaming skeleton.
  // 1 MiB keeps the 1/2/4 MiB experience on one line: the heap read+copy
  // path costs ~17-27 ms while the mapped path opens in microseconds.
  std::uintmax_t stream_threshold_ = 1ull * 1024 * 1024;
  // A streamed open with no existing journal uses the RAM journal and
  // attaches it to this directory on the first save (hashing a huge file at
  // open would defeat the streaming startup).
  std::string history_deferred_dir_;
  // Windows: a mapped target renamed aside during save; removed once the
  // old mapping is gone (load/close).
  std::string deferred_unlink_;
  // In-flight background save (null when idle); quit waits for it.
  std::unique_ptr<Save_job> save_;
  bool quit_after_save_ = false;
  // quit_forget arrived while saving: discard after the anchor lands (the
  // discard must move the journal to the snapshot seq, not the old base).
  bool quit_forget_after_save_ = false;
  sdl::File_dialog dialog_;
  // What a pending dialog answer means once it arrives.
  enum class Dialog_intent { none, open, save_as };
  Dialog_intent dialog_intent_ = Dialog_intent::none;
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
  std::string status_notice_;
  // The statusline string the last frame actually drew (empty when the
  // built-in segments drew): the fitted slot answer, so tests can assert
  // the ruling-9 fit/truncation without pixel access.
  std::string drawn_statusline_;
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
  // Caret prefix-width cache: valid while the caret sits at the same
  // (line, byte) pair.
  std::size_t caret_line_ = static_cast<std::size_t>(-1);
  std::size_t caret_byte_ = 0;
  float caret_width_ = 0.0f;
  // Mergeable hook edges (ruling 4: argument-less, once per frame —
  // App::draw queues, the engine's tick fires). Each keeps the previous
  // frame's value to detect change.
  std::pair<std::size_t, std::size_t> last_visible_range_{
      static_cast<std::size_t>(-1), static_cast<std::size_t>(-1)};
  // One row per selection: anchor (line, char_col) + caret (line,
  // char_col) + shape flags — integers only, no per-frame rope walks.
  struct Selection_sig {
    std::size_t anchor_line;
    std::size_t anchor_col;
    std::size_t caret_line;
    std::size_t caret_col;
    bool linewise;
    bool selecting;
    bool operator==(const Selection_sig &) const = default;
  };
  std::vector<Selection_sig> last_selection_sig_;
  // Byte under the last pointer gesture. Mouse bindings are keymap
  // entries (<mouse-left>, ctrl-<mouse-left>, <mouse-drag>, ...) whose
  // commands read this instead of taking an argument.
  std::size_t mouse_byte_ = 0;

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
  // One-shot: the next text_input dies because its key_down was consumed
  // by the keymap layer (a sequence that matched or died, or a bound bare
  // printable). Real SDL pairs every printable press with a text_input —
  // the key died with the sequence, its text dies too.
  bool swallow_next_text_ = false;
  bool which_key_enabled_ = true;
  std::uint32_t which_key_delay_ms_ = 300;
  bool which_key_visible_ = false;
  bool quit_requested_ = false;
  // M-x echo line: the mx state's data, owned here and wired into the
  // state's hooks. caret is a byte offset into query (UTF-8 aware).
  struct Mx {
    std::string query;
    std::size_t caret = 0;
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
  } mx_;
  // wheel pager command ids, resolved at setup (get() re-checks liveness)
  command::CommandId mx_pager_[2] = {0, 0};
  void draw_mx_panel(float line_h);
  void draw_which_key(float line_h);
  std::size_t mx_max_visible_ = 8;
  Mx_filter mx_filter_;
  void mx_refilter();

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
  // Text state; doc_ must outlive editor_ (which holds a reference to it).
  document::Document doc_;
  editor::Editor editor_{doc_};
  editor::Viewport viewport_{doc_};
  syntax::Syntax_engine syntax_;
  // Language servers: opened documents are synced on every edit and the
  // main loop polls for diagnostics.
  lsp::LspManager lsp_;
  // The executable directory (sdl::base_path, "" when the platform
  // cannot report it): where the built-in assets ship — the Lua
  // language server's --doc pointer and the loader's builtin_dir both
  // resolve through it.
  std::string builtin_base_;
  // LSP UI: completion and hover are App-drawn panels (no generic popup
  // layer yet). While completion is open it owns Up/Down/Enter/Esc.
  struct Lsp_completion_panel {
    std::vector<lsp::CompletionItem> items;
    std::size_t selected = 0;
    std::size_t anchor = 0; // byte offset the chosen text replaces from
  };
  std::optional<Lsp_completion_panel> completion_panel_;
  struct Hover_panel {
    std::string text;
    float x = -1.0f; // < 0: place next to the caret (keyboard request)
    float y = -1.0f;
  };
  std::optional<Hover_panel> hover_panel_;
  std::uint64_t completion_request_ = 0;
  std::uint64_t hover_request_ = 0;
  // Bumped whenever the buffer is replaced. Async LSP responses carry the
  // generation they were requested for; a stale one is dropped instead of
  // landing in the new document with an anchor from the old one.
  std::uint64_t document_generation_ = 0;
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
  // A cross-file jump is deferred out of the LSP response callback (which
  // runs while the manager iterates its clients) to service_timers.
  struct Pending_jump {
    std::string path;
    lsp::Position position;
  };
  std::optional<Pending_jump> pending_jump_;
  struct Nav_point {
    std::string path;
    lsp::Position position;
  };
  std::vector<Nav_point> nav_back_;
  void lsp_nav_back();
  void lsp_request_completion();
  void lsp_goto_definition();
  void lsp_request_hover();
  // K: show the diagnostic covering the caret (or the cursor line), and
  // fall back to hover when the line is clean.
  void lsp_hover_or_diagnostic();
  void request_hover_at(std::size_t byte, float x, float y);
  void lsp_confirm_completion();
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

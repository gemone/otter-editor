// The embedded Lua engine (otter::script): one lua_State, the five
// registries (hooks/slots/rules/modes/config), and the runaway guards.
// sol2 types never leave src/script.

#pragma once

#include "script/action_registry.h"
#include "script/config_store.h"
#include "script/hook_dispatcher.h"
#include "script/memory_guard.h"
#include "script/menu_registry.h"
#include "script/plugin_registry.h"
#include "script/plugin_scope.h"
#include "script/result.h"
#include "script/rule_registry.h"
#include "script/slot_registry.h"

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "key/alias.h"
#include "command/command.h"

namespace otter::app {
class App;
}

namespace otter::ui {
struct Filetree_row;
} // namespace otter::ui

namespace otter::log {
class Logger;
}

namespace otter::document {
class Document;
class PropertyIntervalTree;
} // namespace otter::document

namespace otter::syntax {
class Syntax_engine;
} // namespace otter::syntax

namespace otter::git {
struct Repo_status;
} // namespace otter::git

namespace otter::script {

// LuaState, ApiBindings (api_bindings.h), ModeManager (mode_manager.h)
// and ScriptLoader (loader.h) are defined by their own headers.
class LuaState;
class ApiBindings;
class ModeManager;
class ScriptLoader;
class Grammar_loader; // language_bindings.h, included by script.cpp
class Git_jobs;       // git_jobs.h, included by script.cpp
// The doc usertype payload (doc_usertype.h, included by script.cpp): the
// engine tracks every live one so a closed document nulls them out.
struct Doc_handle;
struct Snapshot; // rollback.h, included by script.cpp

// One collected text property (ruling 3): the half-open byte range a rule
// wants a face applied to, with the face name. rule_name carries the
// rule that produced the span when the caller names itself through the
// optional fourth properties.add argument; direct adds carry "".
struct Property_span {
  std::size_t start = 0;
  std::size_t finish = 0;
  std::string face;
  std::string rule_name;
};

// One {start, finish, text} row of the format-before-save batch: the
// pre-edit byte range [start, finish) becomes `text`.
struct Format_edit {
  std::size_t start = 0;
  std::size_t finish = 0;
  std::string text;
};

// The statusline material the App hands statusline.render (ruling 9).
// sol types stay out of the App: the engine turns this into the `ed`
// table. `line`/`col` arrive 1-based, `path` is "" for an untitled
// buffer.
struct Statusline_material {
  std::string mode_badge;
  std::size_t line = 1;
  std::size_t col = 1;
  std::size_t line_count = 1;
  std::string path;
  bool dirty = false;
};

// The tab-strip row the App produces ONCE per tab and hands to both
// surfaces the spec names (§5.2/§7): the otter.tab.list() info rows and
// the tabbar.render ask's tab_info — one struct, so the two shapes cannot
// drift. Like the statusline ruling, sol types stay out of the App: the
// engine (or the binder) turns this into the Lua table. `name` is the
// built-in title (tab_display_name), `path` is "" for an untitled tab,
// `index` is the tab's 0-based position, cursor_line/cursor_col are
// 1-based like the status bar, and language is the syntax id for the
// path ("" untitled/unknown). A non-empty string answer replaces ONLY
// the label text (the App re-measures the width from the final text, so
// the x zone, the ellipsis and the click zones stay aligned); ""/nil/
// error/non-string keeps the built-in name.
struct Tabbar_material {
  std::size_t index = 0;
  std::string path;
  std::string name;
  bool modified = false;
  std::string language;
  std::size_t cursor_line = 1;
  std::size_t cursor_col = 1;
  bool is_active = false;
  bool is_untitled = true;
};

// One resolved context-menu card row: label + the ActionRegistry ref the
// App's Popup_action carries. sol types never leave script/ (the App
// converts, the Script_action precedent).
struct Menu_action {
  std::string label;
  std::uint64_t ref = 0;
};

// The pressed tree row the context menu builds from (the filetree_menu
// command's inputs). The path/extension UTF-8 conversions happen inside
// build_menu through the binding_support helpers.
struct Menu_row {
  std::filesystem::path path;
  std::string name;
  bool is_dir = false;
  bool is_symlink = false;
  bool expanded = false;
  std::size_t depth = 0;
};

// The context menu's build result: matched rows in registration order
// (capped at the caller's slot count) plus the truncation flag — the
// warning is rate-limited here in script/, not the App.
struct Menu_build {
  std::vector<Menu_action> rows;
  bool truncated = false;
};

// One resolved git context-menu row: a label plus the registered command it
// runs. Unlike Menu_action the row carries no ActionRegistry ref — the App
// executes the command by id at pick time (and re-checks it there).
struct Git_menu_action {
  std::string label;
  command::CommandId command = 0;
  // True for rows that act on the whole tab (Stage all / Unstage all /
  // Commit…) rather than the pressed row: the App skips its row-identity
  // re-check at pick time so a status install does not fail them.
  bool row_agnostic = false;
};

// The git panel's per-tab menu build: rows from otter.git.menu[tab] whose
// command names resolve, in table order (capped at the caller's slot count),
// plus the names that did not resolve. The truncation warning is rate-limited
// inside script/, like Menu_build's.
struct Git_menu_build {
  std::vector<Git_menu_action> rows;
  std::vector<std::string> skipped; // unregistered command names, in order
  bool truncated = false;
};

// The seven git panel tab contract names in the shipped order. The default
// tab_order of Git_panel_config, and the membership test a configured list
// is sanitized against.
std::vector<std::string> default_git_panel_tab_order();

// The git panel's declaration table (G18-EXT4): the strip's docking
// position, tab display order and conflict-collapse switch. The App reads it
// when the panel shows; every wrong-typed or unknown value falls back to its
// default (left / shipped order / true). tab_order always names all seven
// contracts, duplicates and unknown names dropped and missing names appended
// in the shipped order.
struct Git_panel_config {
  enum class Position : std::uint8_t { left, right, bottom };
  Position position = Position::left;
  std::vector<std::string> tab_order = default_git_panel_tab_order();
  bool collapse_on_conflict = true;
  // The tab a fresh panel starts on (a contract name; "status" when the
  // configured one is unknown) and the enabled tab subset (contract names in
  // tab_order sequence; empty = every tab).
  std::string default_tab = "status";
  std::vector<std::string> tabs_enabled; // empty = every tab
};

// One finished otter.git job, in the App's sol-free vocabulary (G-K9, D3):
// the App reads the slot and the engine turns this into the callback's
// {code, out, err, timed_out, cancelled} table. code is -1 when the job
// never ran or was killed; a cancelled result carries no output.
struct Git_job_result {
  std::string out;
  std::string err;
  int code = -1;
  bool timed_out = false;
  bool cancelled = false;
};

// The engine owns the Lua state and every registry. Construction never
// touches the App (the pointer is stored only); initialize() builds the
// state and binds the API. A failed initialize means Lua is absent —
// the editor keeps its built-in behavior (the caller logs and continues).
class ScriptEngine {
  static const otter::log::Logger log_;

public:
  // Null is legal (registry-only tests pass nullptr); bindings that
  // need the App null-check inside bind_all.
  explicit ScriptEngine(app::App *app);
  ~ScriptEngine();

  ScriptEngine(const ScriptEngine &) = delete;
  ScriptEngine &operator=(const ScriptEngine &) = delete;
  ScriptEngine(ScriptEngine &&) = delete;
  ScriptEngine &operator=(ScriptEngine &&) = delete;

  // Build the Lua state and every subsystem, then bind the otter.* API.
  // False = Lua is absent this session; the editor keeps its built-in
  // behavior (the caller logs and continues).
  [[nodiscard]] bool initialize();

  // Per-frame entry (App::service_timers): the loader's pending load
  // queue drains, mergeable hooks fire once, and — at most once a
  // second — a memory verdict lands. A queued otter.plugin.reload() runs
  // first, before this frame's work, so the rebuilt state serves it.
  void tick();

  // otter.plugin.reload(): the request is consumed at the next tick()
  // because reload() destroys the Lua state and must never run inside a
  // Lua call stack.
  void request_reload() { reload_requested_ = true; }
  [[nodiscard]] bool reload_pending() const { return reload_requested_; }
  // Monotonic count of completed reloads. App compares it across a tick to
  // notice reloads triggered from Lua APIs (which cannot arm App-side
  // reopen flags themselves) and restore the swept manager/dashboard.
  [[nodiscard]] std::uint64_t reload_generation() const {
    return reload_generation_;
  }

  // Re-evaluate the `for` triggers of every open document. The startup
  // file opens BEFORE App::run's plugin scan (and a reload re-scans with
  // documents still open), so its trigger point ran against an empty
  // pending table; the loader cannot know those documents, the engine
  // can. Queued loads drain on the next tick, which also re-attaches a
  // freshly registered major to the open buffer.
  void notify_open_documents();

  // Re-run the open flow for documents whose mode stack is still empty
  // (an absent state counts as empty): the command-line file, or a file
  // opened before a lazy `for` plugin registered its major. Called after
  // a load batch in the tick pass, and by notify_open_documents(), which
  // passes `note_attached` so the documents left alone also re-note
  // their `for` triggers against the rebuilt pending table.
  void reconcile_open_documents(bool note_attached = false);

  // The render chain's rule pass (rulings 2/3): set the render phase,
  // hand the rules one 50 ms budget, and let the embedded Lua driver
  // (rule_bindings.cpp) fill `out` with lua-rule spans. Failures and
  // budget overruns log (rate limited) and never break the frame.
  void run_visible_rules(document::Document &doc, std::size_t first_byte,
                         std::size_t last_byte,
                         document::PropertyIntervalTree &out);

  // -- (B3) the four ask-points (ruling 13) ---------------------------------
  // Every one walks the slot registry along the focused mode stack under
  // a per-slot budget. A slot VALUE yields the parsed answer; nil, an
  // error, a wrong-typed value or no slot at all yields the default
  // chain (the caller's built-in behavior), with the error logged
  // (rate-limited) by the slot registry itself.

  // indent.compute(line, prev_line, doc) -> number. -1 when the slot does
  // not answer (the Editor's built-in default then applies). 0-based
  // lines, like every doc method.
  int indent_columns(document::Document &doc, std::size_t line,
                     std::size_t prev_line);

  // format.before_save(doc) -> { {start, finish, text}, ... }. nullopt =
  // skip formatting and save as-is: no slot, nil, an error, an empty
  // table, or any row missing a field or carrying a wrong type (no
  // partial application).
  [[nodiscard]] std::optional<std::vector<Format_edit>>
  format_before_save(document::Document &doc);

  // statusline.render(ed) -> string. Empty = the App draws its built-in
  // status bar this frame (no slot, nil, an error, a non-string return).
  std::string statusline_text(const Statusline_material &material);

  // tabbar.render(tab_info, index) -> string. Empty = the tab keeps its
  // built-in title this frame (no slot, nil, an error, a non-string
  // return). The ask rides tab_bar_items(), never draw; the caller hands
  // the focused mode stack in (one copy per rebuild, not per tab) and owns
  // the frame-wide budget scope around the ask loop (see MemoryGuard::
  // begin_frame) — one 20 ms stall per rebuild, not one per tab.
  std::string tabbar_text(const Tabbar_material &material,
                          std::span<const std::string> mode_stack);

  // filetree.render(row, index) -> string. Empty = the row keeps its
  // built-in name this frame (no slot, nil, an error, a non-string
  // return). tabbar_text's contract one list over: the ask rides the
  // file tree's render row loop (the press path resolves by ROW INDEX,
  // so draw-time asking cannot desync press/paint), the caller hands the
  // focused mode stack in and owns the frame-wide budget scope around the
  // loop (see MemoryGuard::begin_frame) — one 20 ms stall per pass, not
  // one per row. The row arrives as the view's own ui::Filetree_row (the
  // engine reads the fields; no per-row material copy — unlike
  // Tabbar_material there is exactly one consumer chain).
  std::string filetree_text(const ui::Filetree_row &row,
                            std::span<const std::string> mode_stack);

  // Whether ANY slot registration answers `name` (any mode layer). The
  // render ask-points' no-slot fast path (the tab bar's per rebuild, the
  // file tree's per pass): one name-only registry scan instead of one Lua
  // entry per visible tab / row.
  bool has_slot(std::string_view name) const;

  // hover.content(doc, byte) -> string. nullopt = the LSP hover pipeline
  // continues unchanged (no slot, nil, an error, a non-string return).
  [[nodiscard]] std::optional<std::string>
  hover_content(document::Document &doc, std::size_t byte);
  void on_document_opened(document::Document &doc, const std::string &path);
  // Marks the document closed: every live doc object pointing at it
  // renders inert (its methods throw "doc object has no document"), so a
  // Lua-held handle can never see the replacement buffer's bytes.
  void on_document_closed(document::Document &doc);
  void set_focused_doc(document::Document *doc);

  // Rendering read-only phase (rule-driver only): while set, Lua buffer
  // writes throw and otter.properties.add is legal (the driver moves the
  // collected spans into the frame's property tree).
  bool render_phase() const { return render_phase_; }
  void set_render_phase(bool on) { render_phase_ = on; }

  // -- doc object lifecycle (doc_usertype.h) -------------------------------
  // Registration points for Doc_handle's ctor/dtor. Raw pointers, tiny
  // population (one per Lua-held doc object). Called with null-engine
  // handles allowed to no-op.
  void track_doc_handle(Doc_handle *handle);
  void untrack_doc_handle(Doc_handle *handle);
  // Nulls the doc pointer of every live handle pointing at `doc`.
  void null_doc_handles_for(const document::Document *doc);

  // The focused document (null = none) — what the otter.buffer sugar and
  // editor bindings resolve at every call.
  document::Document *focused_doc() const { return focused_doc_; }

  // The syntax engine serving the focused document (App installs its own
  // at startup; script tests install a local one). Null = otter.ts
  // degrades to an empty span table.
  void set_syntax(syntax::Syntax_engine *syntax) { syntax_ = syntax; }
  syntax::Syntax_engine *syntax() const { return syntax_; }

  // The one-shot status-bar notice channel (compile failures land here;
  // ruling 9's notice lane). App installs a forwarder to its status bar;
  // null = the notice is dropped.
  void set_notice_channel(std::function<void(const std::string &)> channel) {
    notice_channel_ = std::move(channel);
  }
  // Fires the channel; a no-op when none is installed.
  void show_notice(const std::string &text) {
    if (notice_channel_)
      notice_channel_(text);
  }

  // The focused document's canonical mode stack (empty when Lua is
  // absent, no document is focused, or no mode matched). Render hooks
  // fire along it; sol stays out of the caller's translation unit.
  [[nodiscard]] std::vector<std::string> focused_mode_stack() const;

  // The path a document was opened under ("" when unknown — a document
  // focused without on_document_opened has none).
  std::string_view path_of(const document::Document *doc) const;

  // Text properties collected during the render phase (ruling 3). Batch
  // B's App::draw consumes and clears.
  std::vector<Property_span> &frame_properties() { return frame_properties_; }
  const std::vector<Property_span> &frame_properties() const {
    return frame_properties_;
  }

  // Subsystem accessors. lua_state()/bindings() return null until
  // initialize() ran; mode_manager()/loader()/grammar_loader() exist from
  // initialize().
  LuaState *lua_state() { return lua_.get(); }
  ApiBindings *bindings() { return bindings_.get(); }
  ModeManager *mode_manager() { return modes_.get(); }
  ScriptLoader *loader() { return loader_.get(); }
  Grammar_loader *grammar_loader() { return grammar_loader_.get(); }
  HookDispatcher &hooks() { return hooks_; }
  SlotRegistry &slots() { return slots_; }
  ActionRegistry &actions() { return actions_; }
  MenuRegistry &menus() { return menus_; }
  RuleRegistry &rules() { return rules_; }
  MemoryGuard &memory_guard() { return memory_; }
  ConfigStore &config() { return config_; }
  // The phase-20 catalog: every builtin asset, builtin/user/workspace
  // plugin and init.lua, plus the permission lookup.
  Plugin_registry &plugins() { return plugins_; }
  const Plugin_registry &plugins() const { return plugins_; }

  // The active plugin owner ("" = host). Every stored callback re-pushes
  // the owner that registered it; the registries hold a stable pointer to
  // this stack.
  Owner_stack &owners() { return owners_; }
  const Owner_stack &owners() const { return owners_; }
  std::string_view current_owner() const { return owners_.current(); }

  // The phase-20 permission check. Host (empty owner) and builtin owners
  // pass; a user/workspace plugin needs the declared capability.
  [[nodiscard]] bool has_permission(Permission permission) const;
  // Throws Permission_denied naming the active owner and the attempted
  // action; the message carries the manifest/directive remediation.
  void require_permission(Permission permission, std::string_view action) const;

  // The file-tree context menu's card rows for a pressed tree row (the
  // filetree_menu command's build half): filter menus() by the row's shape
  // (the MenuRegistry::matches contract), wrap each callback with the row's
  // info table, cap at max_rows (extras report truncated), and store every
  // callback through ActionRegistry — the same generation-tagged path
  // message.post uses, so a reload/rollback prunes them. The UTF-8
  // conversions (path, extension) go through the binding_support helpers;
  // no sol handle leaves script/. An uninitialized state builds nothing.
  Menu_build build_menu(const Menu_row &row, std::size_t max_rows);

  // The git panel's context-menu rows for one tab: read otter.git.menu[tab]
  // (a 1-based array of {label, command}), resolve every command name
  // against the App's registry, and return the ids. Unknown names are
  // skipped and collected; malformed entries are ignored; an overflow past
  // max_rows sets truncated. The live table is read whole per call and no
  // sol handle is stored. An uninitialized state (or a null App) builds
  // nothing.
  Git_menu_build build_git_menu(std::string_view tab, std::size_t max_rows);

  // The git panel's declaration table: read otter.git.panel live and
  // sanitize it (unknown position -> left, a non-boolean collapse flag ->
  // true, an unknown/duplicate/empty tab_order -> the shipped order with
  // missing names appended). No sol handle is stored; a null state or an
  // absent table answers the defaults.
  Git_panel_config git_panel_config();

  // The binding-time key alias registry (expand_key_name resolves
  // through it; rollback snapshots/restores it). Engine-owned since A4:
  // the old otter::lua Binder owned it, so multiple load_config calls
  // accumulate against one registry.
  key::alias::Name_registry &aliases() { return aliases_; }

  // The App this engine serves (null in registry-only tests). The
  // legacy otter.* tables degrade to script errors when null.
  app::App *app() const { return app_; }

  // Anonymous Lua command names ("lua#N"): monotonic per engine so the
  // rebuilt generation's names never collide with the swept generation's
  // names in the App's command registry.
  std::size_t next_anon_command() { return ++anon_commands_; }

  // The hook emission wrapper (ruling 16's `on` trigger evaluation):
  // the loader's pending table checks the event name first (a hit
  // enqueues the plugin), then the dispatcher emits as usual. Every
  // internal emitter — mode lifecycle hooks, the diagnostics hook —
  // goes through here, never through hooks().emit directly.
  template <class... Args>
  bool emit_hook(std::string_view name, std::span<const std::string> mode_stack,
                 Args &&...args) {
    if (on_trigger_note_)
      on_trigger_note_(name);
    return hooks_.emit(name, mode_stack, std::forward<Args>(args)...);
  }

  // -- the git seam (G-K9) ------------------------------------------------
  // A monotonic job id: never reset by reload(), so a late completion of a
  // job whose callback the reload dropped is an unknown id, not a collision
  // with a freshly registered one.
  std::uint64_t next_git_job() { return ++git_job_seq_; }

  // The pending-callback registry (null before initialize(); binders only
  // run after it exists).
  Git_jobs *git_jobs() { return git_jobs_.get(); }

  // Main-thread completion seam: the App reads a settled slot and hands the
  // sol-free result here. An unknown id (cancelled, reloaded, already
  // completed) is a no-op. A throwing callback is logged (rate limited) and
  // dropped; the engine keeps running.
  void complete_git_job(std::uint64_t id, Git_job_result result);

  // Main-thread install seam: fires on_git_status along the global
  // registration with the §七 snapshot table (the same shape status()
  // returns). The table is built BEFORE any callback runs, so a callback
  // that rebinds the cache can never dangle the reference.
  void emit_git_status(const git::Repo_status &status);

  // Ruling 10's second-chance reload: the whole Lua side rebuilds — the
  // five registries, the loader's tables, the state itself, and every
  // App-side artifact the dying generation created (script commands and
  // their keymap rows, script states, aliases, the mx filter) swept back
  // to the C++ baseline — then load_all re-registers everything fresh,
  // so no dead closure of the destroyed state stays reachable and no
  // gen-2 re-registration can collide.
  void reload();

private:
  // The string ask-points' shared tail (statusline_text and the tab bar's
  // ask were byte-identical clones here): a string value maps to the
  // string; nil, an error or any other type maps to "" — the built-in
  // surface draws this frame.
  static std::string string_answer_or_empty(const Slot_result &hit);

  // The string slots' shared skeleton (arm the budget, walk the registry
  // along the stack, parse). tabbar_text rides it too: inside
  // tab_bar_items' frame scope, MemoryGuard::begin clamps to the frame's
  // deadline (see begin_frame), so the per-ask arm is the shared budget,
  // not a fresh one.
  template <class... Args>
  std::string invoke_string_scoped(std::string_view name, long long timeout_ms,
                                   std::span<const std::string> mode_stack,
                                   Args &&...args) {
    memory_.begin(timeout_ms);
    Slot_result hit =
        slots_.invoke(name, mode_stack, std::forward<Args>(args)...);
    memory_.end();
    return string_answer_or_empty(hit);
  }

  // Build a fresh Lua state, attach the memory guard, bind the API.
  // Shared by initialize() and reload().
  [[nodiscard]] bool build_state();

  // One rate-limited warning per long window (rule-driver failure spam).
  void warn_limited(std::string_view message);

  // The `for` trigger evaluation point (ruling 16): pending plugins
  // whose `for` list matches this document's extension or major mode
  // name enqueue here. Shared by the open flow and
  // notify_open_documents(), which re-runs it against a fresh table.
  void note_for_triggers(const document::Document &doc,
                         const std::string &path);

  // True when the document's mode stack is still empty (an absent state
  // counts as empty) and a registered major now claims its path, so
  // on_document_opened() would attach one. Shared by the reconcile pass
  // and notify_open_documents()'s post-load re-scan.
  [[nodiscard]] bool mode_attach_pending(const document::Document &doc,
                                         const std::string &path) const;

  // Member order IS the destruction contract (destroyed in reverse): the
  // Lua state is declared first so every sol handle in the registries
  // dies before the state does. The ONE exception is the doc-handle
  // registry below: declared before lua_, destroyed LAST, so the
  // Doc_handle destructors that run while the Lua state closes (GC
  // finalizers) can still unregister themselves from a living vector.
  std::vector<Doc_handle *> doc_handles_;
  std::unique_ptr<LuaState> lua_;
  std::unique_ptr<ApiBindings> bindings_;
  std::unique_ptr<ModeManager> modes_;
  // Declared before the registries that hold its address; stable across
  // reload() (which only clears it).
  Owner_stack owners_;
  HookDispatcher hooks_;
  SlotRegistry slots_;
  ActionRegistry actions_;
  MenuRegistry menus_;
  // At most one truncation line per second (the ActionRegistry warn_limited
  // cadence): a context menu reopens often and the cap fires on every open
  // once a config out-registers the slots.
  std::chrono::steady_clock::time_point menu_truncate_warn_{};
  // The git menu's own one-line-per-second truncation latch (same cadence as
  // the file tree's above; a separate latch so the two surfaces do not
  // silence each other).
  std::chrono::steady_clock::time_point git_menu_truncate_warn_{};
  RuleRegistry rules_;
  MemoryGuard memory_;
  ConfigStore config_;
  // Declared before loader_ so the loader (which writes records) is
  // destroyed first; the catalog itself owns no sol handles.
  Plugin_registry plugins_;
  std::unique_ptr<ScriptLoader> loader_;
  // The runtime grammar loader (spec §2): background compile jobs and
  // their main-thread completions. Holds no sol state, so it survives a
  // reload() (its completions then fire into the rebuilt state). Declared
  // after loader_: destroyed before it.
  std::unique_ptr<Grammar_loader> grammar_loader_;
  // The syntax engine behind otter.ts (see set_syntax).
  syntax::Syntax_engine *syntax_ = nullptr;
  // The status-bar notice channel (see set_notice_channel).
  std::function<void(const std::string &)> notice_channel_;
  // The App pointer: stored only at construction; the legacy bindings
  // reach the editor state through it (degrading to script errors when
  // null).
  app::App *app_ = nullptr;
  document::Document *focused_doc_ = nullptr;
  // The path each engine-known document opened under (filled by
  // on_document_opened, dropped by on_document_closed).
  std::unordered_map<const document::Document *, std::string> doc_paths_;
  // The render-phase property collector (ruling 3).
  std::vector<Property_span> frame_properties_;
  bool render_phase_ = false;
  // Rate-limit latch behind warn_limited (rule-driver failures).
  std::chrono::steady_clock::time_point last_rule_warn_{};
  // The 1 s tick cadence for the memory verdicts.
  std::chrono::steady_clock::time_point last_tick_{};
  // The binding-time key alias registry.
  key::alias::Name_registry aliases_;
  // Monotonic counter behind next_anon_command().
  std::size_t anon_commands_ = 0;
  // Ruling 10's first/second hard-verdict tracker: false until the
  // first reload fired, then the next hard verdict disables Lua.
  bool hard_reloaded_ = false;
  // otter.plugin.reload(): set from Lua, consumed at the top of tick().
  bool reload_requested_ = false;
  std::uint64_t reload_generation_ = 0;
  // The loader's `on` trigger note, installed when the loader is
  // created (a std::function keeps script.h free of loader.h).
  std::function<void(std::string_view)> on_trigger_note_;
  // The otter.git pending callbacks (G-K9): sol handles of the CURRENT
  // state. Declared after lua_ (destroyed before it) and cleared by
  // reload() while the state is alive. git_job_seq_ deliberately survives
  // a reload (see next_git_job).
  std::uint64_t git_job_seq_ = 0;
  std::unique_ptr<Git_jobs> git_jobs_;
  // The C++-only baseline (take_snapshot before the first Lua ran):
  // reload() sweeps the App registries back to it. Kept behind a
  // pointer (rollback.h stays out of this header); declared last so it
  // is destroyed before the Lua state, like every other sol holder.
  std::unique_ptr<Snapshot> baseline_;
};

} // namespace otter::script

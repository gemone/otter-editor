#include "app/app.h"
#include "app/progress.h"
#include "app/session.h"
#include "document/property.h"
#include "editor/wrap.h"
#include "file/file.h"
#include "file/operations.h"
#include "git/cache.h"
#include "git/client.h"
#include "git/log_cache.h"
#include "history/blake3.h"
#include "history/linear_history.h"
#include "history/paths.h"
#include "history/payload_store.h"
#include "history/transaction.h"
#include "keymap/default_bindings.h"
#include "log/log.h"
#include "lsp/features.h"
#include "lsp/position.h"
#include "platform/config.h"
#include "platform/fonts.h"
#include "platform/heap.h"
#include "platform/path.h"
#include "platform/mmap.h"
#include "platform/uri.h"
#include "render/render.h"
#include "script/loader.h"
#include "script/mode_manager.h"
#include "script/script.h"
#include "terminal/terminal_view.h"
#include "ui/bind_defaults.h"
#include "ui/editor_view.h"
#include "ui/file_tree_view.h"
#include "ui/list_view.h"
#include "ui/metrics.h"
#include "ui/output_view.h"
#include "ui/placeholder_view.h"
#include "ui/text_fit.h"
#include <cstdio>
#include <cstdlib>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <system_error>
#include <vector>

#include "app/app_internal.h"

namespace otter::app {
using namespace detail;

namespace {


sdl::Result<std::string> default_font_path() {
  auto base = sdl::base_path();
  if (!base)
    return std::unexpected(base.error());
  return *base + OTTER_DEFAULT_FONT;
}


#ifdef OTTER_UNIFONT_FONT
sdl::Result<std::string> fallback_font_path() {
  auto base = sdl::base_path();
  if (!base)
    return std::unexpected(base.error());
  return *base + OTTER_UNIFONT_FONT;
}

#else
sdl::Result<std::string> fallback_font_path() { return std::string(); }
#endif

#ifdef OTTER_UNIFONT_UPPER_FONT
sdl::Result<std::string> upper_font_path() {
  auto base = sdl::base_path();
  if (!base)
    return std::unexpected(base.error());
  return *base + OTTER_UNIFONT_UPPER_FONT;
}

#else
sdl::Result<std::string> upper_font_path() { return std::string(); }
#endif

// The fallback chain the UI font opens with: the unifont coverage pair
// plus the optional OTTER_ICON_FONT icon font (a mistyped path is dropped
// with a debug line). run() opens the default with it; apply_font reuses
// it so a switched font keeps the coverage.
std::vector<std::string> font_fallback_chain() {
  std::vector<std::string> fallbacks;
  if (auto f = fallback_font_path(); f && !f->empty())
    fallbacks.push_back(*f);
  if (auto u = upper_font_path(); u && !u->empty())
    fallbacks.push_back(*u);
  if (auto icon = platform::env_var("OTTER_ICON_FONT");
      icon && !icon->empty() && platform::looks_like_font_file(*icon))
    fallbacks.push_back(*icon);
  return fallbacks;
}

// A cheap font-file probe for OTTER_ICON_FONT. is_regular_file() only stats,
// so an unreadable or non-font file would still reach sdl::Font::add_fallback,
// whose TTF_OpenFont failure logs at WARNING on every launch. Reading the
// first four bytes and matching a known sfnt/WOFF signature keeps mistyped
// paths (a directory, a text/image file) on the silent debug path.


// LuaLS fallback configuration (the configpath restart): workspace.library
// pinned at the shipped type definitions. The build drops a template next
// to otter.lua; this runtime refresh rewrites it with the absolute path —
// LuaLS resolves relative library entries against the workspace root, not
// the config file's directory, so a relative entry would land on the
// opened file's folder instead of the types dir. Best-effort: on failure
// the restart still passes --configpath at the build-time template.
bool write_luals_config(const std::string &types_dir) {
  const std::filesystem::path dir = platform::path_from_utf8(types_dir);
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  if (ec)
    return false;
  std::ofstream out(dir / "config.lua", std::ios::binary | std::ios::trunc);
  if (!out)
    return false;
  out << "-- LuaLS fallback configuration: the built-in editor API type\n"
      << "-- definitions (types/otter.lua). Rewritten by the editor\n"
      << "-- at the configpath restart with the runtime path.\n"
      << "return {\n"
      << "    workspace = { library = { '" << types_dir << "' } },\n"
      << "}\n";
  return out.good();
}


// Log and report a startup step's failure; the message already names the
// failing operation.
int startup_failed(const sdl::Error &error) {
  log_.error("startup failed: " + sdl::message(error));
  return 1;
}

} // namespace

const otter::log::Logger App::log_;

ui::Layout_node make_default_panel_layout() {
  // Editor 3 / terminal 1 / output 1 inside the main column. The terminal
  // and the output log both start hidden, so the initial split is still the
  // 75/25 editor/output shape; showing the terminal grows the column to
  // thirds without moving the sidebar's 4:1 share.
  ui::Layout_node column = ui::Layout_node::split(
      ui::Split_direction::column, {ui::Layout_node::leaf("editor", 3.0f),
                                    ui::Layout_node::leaf("terminal", 1.0f),
                                    ui::Layout_node::leaf("output", 1.0f)});
  column.set_weight(4.0f);
  return ui::Layout_node::split(
      ui::Split_direction::row,
      {ui::Layout_node::leaf("files", 1.0f), std::move(column)});
}

render::Color App::message_color(Severity severity) const {
  // Severity colours are theme keys (docs/notifications.md §6); a theme that
  // omits one keeps the palette's exact pixels.
  switch (severity) {
  case Severity::success:
    return ui::resolve_color(&applied_theme_.styles, "message.success",
                             kMessage_success);
  case Severity::error:
    return ui::resolve_color(&applied_theme_.styles, "message.error",
                             kMessage_error);
  case Severity::warn:
    return ui::resolve_color(&applied_theme_.styles, "message.warn", kNoticeFg);
  case Severity::info:
    break; // info is the fallback colour (and the unreachable default)
  }
  return ui::resolve_color(&applied_theme_.styles, "message.info", kStatusFg);
}

App::App() {  // The tree classifies each listing through the metadata cache: one
  // batched stat pass instead of a status call per entry, refreshed by the
  // watcher's invalidation and the save completion below.
  file_tree_.set_stat_cache(&stat_cache_);
  // Frame-pacing budget: 120 Hz by default (the project's smoothness
  // target). OTTER_FRAME_HZ pins it explicitly; otherwise run() adopts the
  // display's own refresh rate once the window exists (a 60 Hz panel should
  // not be driven at 120). Clamped to 30..240 so a typo cannot turn the loop
  // into a spin or a slideshow.
  if (const auto hz = platform::env_var("OTTER_FRAME_HZ"); hz && !hz->empty()) {
    try {
      const long parsed = std::stol(*hz);
      frame_hz_ = static_cast<unsigned>(std::clamp<long>(parsed, 30, 240));
      frame_hz_explicit_ = true;
    } catch (const std::exception &) {
      log_.warning("OTTER_FRAME_HZ is not a number: " + *hz);
    }
  }
  // The session gate reads ONCE here (the process environment is stable
  // during a session; every later save/restore path stays branch-cheap) —
  // the SDL dummy-driver static cache uses the same one-read pattern.
  // "" counts as unset per the platform env contract, so a POSIX-only
  // OTTER_NO_SESSION="" stays enabled.
  const auto no_session = platform::env_var("OTTER_NO_SESSION");
  session_enabled_ = !no_session || no_session->empty();

  // The git kernel is optional and, like the session gate, reads the
  // environment ONCE: the headless suites run with OTTER_NO_GIT=1 so no App
  // construction queues rev-parse subprocesses. The client is constructed
  // BEFORE the cache (the cache holds it by reference) and both before the
  // startup workspace, so the constructor's set_workspace can submit the
  // first discovery.
  const auto no_git = platform::env_var("OTTER_NO_GIT");
  if (!no_git || no_git->empty()) {
    git_client_ = std::make_unique<git::Client>();
    git_cache_ = std::make_unique<git::State_cache>(*git_client_);
    git_log_cache_ = std::make_unique<git::Log_cache>(*git_client_);
  }

  // The startup workspace: OTTER_WORKSPACE (the workspace-root env the
  // launcher contract reserves) first, then OTTER_ROOT (tests and
  // launchers pin it), then the cwd. Either env only seeds the INITIAL
  // value — set_workspace (C-x C-p) still overrides at runtime, so the
  // explicit workspace model stands.
  std::optional<std::string> startup_root =
      platform::env_var("OTTER_WORKSPACE");
  if (!startup_root || startup_root->empty())
    startup_root = platform::env_var("OTTER_ROOT");
  if (startup_root && !startup_root->empty()) {
    static_cast<void>(set_workspace(*startup_root));
  } else {
    std::error_code ec;
    if (const auto cwd = std::filesystem::current_path(ec); !ec)
      static_cast<void>(set_workspace(cwd));
  }

  // The multi-instance guard runs once the root is settled and before any
  // state file can be written.
  acquire_workspace_lock();

  // The first buffer exists from construction on: every accessor and the
  // panel wiring below dereference the active tab, and the list never
  // empties (closing the last tab opens a fresh untitled one).
  append_tab();

  // Registration order IS the focus cycle order, so register in layout
  // pre-order: "files" first, then "editor". Each Panel is a container; the
  // File_tree_view/Editor_view/Output_view it hosts owns only content state.
  // The sidebar keeps Panel's visible default; callers that want a full-width
  // editor hide it through set_panel_visible (no env escape).
  auto file_tree_view = std::make_unique<ui::File_tree_view>(file_tree_);
  file_tree_view_ = file_tree_view.get();
  auto file_tree_panel =
      std::make_unique<ui::Panel>("files", std::move(file_tree_view));
  file_tree_container_ =
      focus_manager_.register_panel(std::move(file_tree_panel));
  // A FILE activation opens through the session (unsaved-changes guard
  // included) and hands the keyboard to the editor only on success; a
  // directory toggles inside the widget and never reaches here. The same
  // body backs otter.filetree.open.
  file_tree_view_->set_activate([this](const std::filesystem::path &path) {
    tree_click_open_ = true;
    const bool opened = open_path(path);
    tree_click_open_ = false;
    return opened;
  });
  // The filetree.render ask chain (mirrors set_activate): the view stays
  // script-agnostic; App owns the slot walk, the frame budget scope and
  // the mode-stack copy.
  install_filetree_asks(*file_tree_view_);
  // The editor body is a view over the active tab's buffer; it owns its
  // own viewport (line cache, scroll mirror, visible-row geometry), so the
  // same buffer can later be shown by a second body. attach() rebinds the
  // body on every later switch.
  auto editor_view = std::make_unique<ui::Editor_view>(tab().doc, tab().editor);
  editor_view_ = editor_view.get();
  editor_container_ = focus_manager_.register_panel(
      std::make_unique<ui::Panel>("editor", std::move(editor_view)));
  // The first pane: the body already exists, so only the routing record is
  // new. Every split appends another record + Panel; the primary stays the
  // panel existing tests and Lua call editor_panel() on.
  {
    auto pane = std::make_unique<Editor_pane>();
    pane->id = "editor";
    pane->container = editor_container_;
    pane->view = editor_view_;
    pane->view_slot = 0;
    // The constructor's initial buffer(s) all belong to the first pane.
    for (const auto &tab : tabs_)
      pane->tabs.push_back(tab.get());
    pane->tabs.active = pane->tabs.empty() ? 0 : pane->tabs.size() - 1;
    focused_pane_ = pane.get();
    editor_panes_.push_back(std::move(pane));
  }
  // The output log starts HIDDEN, so it reserves no space and is never
  // focused. The first append_output shows it without stealing focus;
  // toggle_output_panel and a future otter.output binding drive it
  // explicitly.
  auto output_view = std::make_unique<ui::Output_view>();
  output_view_ = output_view.get();
  auto output_panel =
      std::make_unique<ui::Panel>("output", std::move(output_view));
  output_panel->set_visible(false);
  output_container_ = focus_manager_.register_panel(std::move(output_panel));
  // The terminal panel is built in, hidden, and LAZILY spawned: no shell
  // runs until the first open. It registers after output so F6's cycle
  // order is files -> editor -> output -> terminal.
  auto terminal_view = std::make_unique<terminal::Terminal_view>();
  terminal_view_ = terminal_view.get();
  auto terminal_panel =
      std::make_unique<ui::Panel>("terminal", std::move(terminal_view));
  terminal_panel->set_visible(false);
  terminal_container_ =
      focus_manager_.register_panel(std::move(terminal_panel));
  // Startup focus is the editor, NOT the first visible panel: the sidebar
  // registers first and is visible by default, so first-visible auto-focus
  // would land there. Set it now, after every panel exists and BEFORE the
  // change hook, so this transition fires only the content's no-op
  // on_focus_changed and never the hook that touches SDL/IME before
  // sdl::Instance::create(). A test that hides the sidebar after construction
  // finds the editor already focused, so this is a no-op for it too.
  focus_manager_.set_focus(editor_container_->id());
  // Any focus move changes who owns the keyboard: drop a stale composition
  // and half-typed sequence, then re-sync SDL text input/IME. The editor's
  // state, cursor, selection and scroll are untouched — focus is not a
  // modal state.
  focus_manager_.set_change_hook([this](std::string_view, std::string_view) {
    clear_preedit();
    cancel_pending();
    sync_text_input();
    sync_editor_focus();
  });

  if (auto instance = sdl::Instance::create())
    sdl_ = std::move(*instance);
  else
    sdl_startup_error_ = instance.error();

  // The built-in asset root, resolved once: the Lua language server's
  // types library and the loader's builtin_dir both derive from it.
  if (auto base = sdl::base_path())
    builtin_base_ = *base;

  // Built-in palette first; an explicit OTTER_THEME wins, otherwise the
  // shipped themes/dark.json. A missing file is fine — defaults stand.
  theme_ = render::default_theme();
  if (auto custom = platform::env_var("OTTER_THEME")) {
    if (!render::load_theme(*custom, theme_))
      log_.warning("theme: cannot read " + *custom);
  } else if (auto dir = platform::executable_dir(); !dir.empty()) {
    const std::filesystem::path path = dir / "themes" / "dark.json";
    std::error_code ec;
    if (std::filesystem::exists(path, ec) &&
        !render::load_theme(platform::path_to_utf8(path), theme_))
      log_.warning("theme: cannot read " + platform::path_to_utf8(path));
  }
  // The one theme application path (see apply_theme); the emission is a
  // no-op here — the script engine does not exist yet — so the startup
  // application notifies Lua through run()'s post-load_all re-application
  // below.
  apply_theme();

  // Built-in language servers. Missing executables are not an error: the
  // matching document simply opens without LSP features. Registered here
  // (not in run()) because main loads the file before the loop starts.
  lsp_.register_server(
      "clangd", "cpp",
      {".c", ".h", ".cc", ".cpp", ".cxx", ".hh", ".hpp", ".hxx"}, "clangd");
  lsp_.register_server("pyright", "python", {".py"}, "pyright-langserver",
                       {"--stdio"});
  lsp_.register_server("rust-analyzer", "rust", {".rs"}, "rust-analyzer");
  // The Lua language server rides on the built-in type definitions:
  // types/ (otter.lua) reaches LuaLS through a generated config.lua whose
  // workspace.library points at the directory: LuaLS's --doc flag is its
  // documentation EXPORT mode (it writes docs and exits), not a library
  // loader, so it must never be passed to a server. A server that fails to
  // start with the configpath gets ONE restart with no arguments. Missing
  // executable: the same "cannot start" warning as the other built-ins.
  // Missing otter.lua: register plain and say so once — the server still
  // works, just without the otter.* completions.
  // The types dir resolves like the loader's builtin_asset: the install
  // root (<OTTER_RESOURCE_DIR>/types) is the read location even when the
  // SDL base path failed (builtin_base_ empty) — the exe-dir types/
  // serves only without the env root, and a miss keeps the env-rooted
  // path so the warning names the install location.
  std::filesystem::path types_dir;
  if (const auto root = platform::resource_dir(); !root.empty())
    types_dir = root / "types";
  else if (!builtin_base_.empty())
    types_dir = platform::path_from_utf8(builtin_base_) / "types";
  if (!types_dir.empty()) {
    std::error_code ec;
    if (std::filesystem::exists(types_dir / "otter.lua", ec)) {
      const std::string types = platform::path_to_utf8(types_dir);
      lsp_.register_server(
          "lua-language-server", "lua", {".lua"}, "lua-language-server",
          [types]() -> std::vector<std::string> {
            (void)write_luals_config(types);
            return {"--configpath=" +
                    platform::path_to_utf8(platform::path_from_utf8(types) /
                                           "config.lua")};
          },
          []() -> std::vector<std::string> { return {}; });
    } else {
      log_.warning("lua-language-server: type definitions missing (" +
                   platform::path_to_utf8(types_dir / "otter.lua") +
                   "); registering without the otter.lua library");
      lsp_.register_server("lua-language-server", "lua", {".lua"},
                           "lua-language-server");
    }
  } else {
    lsp_.register_server("lua-language-server", "lua", {".lua"},
                         "lua-language-server");
  }

  setup_keymap();

  // The script engine (batch A1 skeleton): the Lua state exists from
  // startup. A failed build means Lua is absent this session — log and
  // keep the built-in behavior (batch A4 moves config/plugin loading
  // through the engine's loader).
  script_ = std::make_unique<script::ScriptEngine>(this);
  if (!script_->initialize()) {
    log_.warning("script engine: initialize failed; Lua is disabled");
    script_.reset();
  }
  // The buffer is the focused document from the first frame: the
  // otter.buffer sugar, hooks and the rule driver all resolve through
  // it (load_file re-notifies open + focus when a file replaces it).
  if (script_) {
    script_->set_focused_doc(&tab().doc);
    // otter.ts.spans reads the focused document's syntax chain; the
    // App-owned engine holds the ACTIVE document's parse.
    script_->set_syntax(&syntax_);
    // Compile failures surface through the status bar's notice lane.
    script_->set_notice_channel(
        [this](const std::string &text) { show_status_notice(text); });
    // WP5: the loader's workspace pass scans <root>/.otter/plugins when
    // the root is trusted. The constructor's set_workspace ran before the
    // engine existed, so seed the root here.
    if (script_->loader() != nullptr)
      script_->loader()->set_workspace_root(workspace_root_string());
  }

  // The saved session does NOT restore here: restore fires on_open /
  // didOpen and run()'s config-specific server reattach covers only tab(),
  // so a constructor-end restore would run before plugins/init.lua exist
  // and strand every restored background tab without its config-specific
  // server. main() restores right after this constructor and before its
  // argv open; an explicit open of an already-restored path dedupes through
  // load_file's find-by-identity.
}

void App::acquire_workspace_lock() {
  // No session persistence means no shared state files to guard (tests and
  // OTTER_NO_SESSION runs must never touch the developer's real locks).
  if (!session_enabled_)
    return;
  const std::string root = workspace_root_string();
  const std::filesystem::path base = platform::data_dir();
  if (root.empty() || base.empty())
    return; // no usable data dir: degrade, nothing to write anyway

  const std::string lock_path =
      history::hashed_key_path(base, "workspaces", root, ".lock");
  const std::filesystem::path parent =
      platform::path_from_utf8(lock_path).parent_path();
  if (auto made = platform::ensure_dir(parent); !made) {
    log_.warning("workspace lock: cannot create " +
                 platform::path_to_utf8(parent));
    return;
  }
  // One exclusive writer per workspace. A shared-lock fallback cannot work
  // here: a shared request conflicts with the held exclusive lock, so the
  // second instance simply records the busy answer as read-only.
  if (workspace_lock_.try_acquire(lock_path))
    return;
  read_only_ = true;
  status_notice_ = "Another instance is editing this project — read-only";
  log_.warning("workspace lock busy; read-only mode");
}

App::~App() {
  // Stop the git kernel FIRST: its executor joins the lane workers, and the
  // cache holds a non-owning client reference, so the cache goes before the
  // client. A worker only touches its own slot, but a join before unrelated
  // member teardown keeps shutdown deterministic.
  if (git_client_)
    git_client_->shutdown();
  // A buffer snapshot holds user bytes that must not outlive the process;
  // remove the temps only after the workers stopped (an in-flight
  // `git diff --no-index` may still hold one open on Windows).
  clear_diff_temp_files();
  git_log_cache_.reset();
  git_cache_.reset();
  git_client_.reset();
  // Stop the shell BEFORE any other member teardown: librio's IO thread may
  // still call the wake trampoline, and SDL is already gone by the time the
  // panel registry (which owns the view) is destroyed.
  if (terminal_view_ != nullptr)
    terminal_view_->stop();
  stop_save();
  // Deterministic teardown: the finder's worker must be joined before the
  // members it reads are destroyed (it is independent, but a join here keeps
  // shutdown free of a background scan's last publish).
  fuzzy_finder_.stop();
}

bool App::apply_font(const std::string &path) {
  if (window_ == nullptr)
    return false;
  auto backend = render::BackendFactory::create(window_->renderer(), path,
                                                font_fallback_chain());
  if (!backend) {
    log_.warning("font switch failed for '" + path + "'");
    return false;
  }
  backend_ = std::move(*backend);
  return true;
}

int App::run() {
  if (debug_events_)
    fprintf(stderr, "[run] enter\n");
  if (sdl_startup_error_)
    return startup_failed(*sdl_startup_error_);
  load_linear_history();

  auto window = sdl::Window::create("Otter", kWindowWidth, kWindowHeight);
  if (!window)
    return startup_failed(window.error());
  window_ = std::move(*window);
  // Pace frames to the panel actually in use (unless OTTER_FRAME_HZ pinned
  // a rate). A 60 Hz display driven at 120 only burns CPU; a 144/165 Hz one
  // gets the smoother cadence it can show. Display-change window events
  // refresh this again below.
  if (!frame_hz_explicit_) {
    const int refresh = window_->display_refresh_hz();
    if (refresh > 0)
      frame_hz_ = static_cast<unsigned>(std::clamp(refresh, 30, 240));
  }

  auto font_path = default_font_path();
  if (!font_path)
    return startup_failed(font_path.error());
  auto fallback = fallback_font_path();
  if (!fallback)
    return startup_failed(fallback.error());
  auto upper = upper_font_path();
  if (!upper)
    return startup_failed(upper.error());
  std::vector<std::string> fallbacks{*fallback, *upper};
  // An optional icon font joins LAST so PUA/Nerd glyphs (file-tree icons, a
  // user's prompt symbols) resolve without widening the default coverage for
  // everyone. A missing or unreadable path is ignored: the bundled fonts
  // still cover the built-in icon set, and a typo must not spam a warning on
  // every launch.
  auto backend = render::BackendFactory::create(window_->renderer(), *font_path,
                                                font_fallback_chain());
  if (!backend)
    return startup_failed(backend.error());
  backend_ = std::move(*backend);

  // The registry owns every state transition (keys, M-x, Lua, rollback), so
  // this hook is the one place that sees them all: a real mode change ends
  // the typing run, and any change re-syncs the IME policy.
  states_.set_change_hook([this](std::string_view from, std::string_view to) {
    if (from != to) {
      tab().editor.end_typing_run();
      clear_preedit(); // a mode switch cancels the IME composition
    }
    sync_text_input();
  });

  // Seed only a fresh untitled buffer: an empty FILE opened by main() is a
  // real buffer, and saving it must not write the demo text into it.
  if (tab().doc.byte_length() == 0 && !tab().session.has_path()) {
    tab().doc.insert(
        0, "Otter — an SDL3 code editor in the making.\n"
           "\xe7\xbc\x96\xe8\xbe\x91\xe5\x99\xa8: "
           "type to edit, arrows move, M-x runs commands, C-x C-c quits.\n"
           "\n");
    tab().doc.mark_clean(); // demo seed, not a user edit: start untitled-clean
  }
  update_title();

  // The whole startup load sequence runs through the loader now
  // (built-in modal_vim.lua -> user init.lua -> plugins/ scan; ruling 1
  // keeps that order). The OTTER_NO_PLUGIN / OTTER_NO_CONFIG escapes
  // and the OTTER_CONFIG override are read inside.
  if (script_ && script_->loader() != nullptr) {
    const std::size_t lsp_generation = lsp_.config_generation();
    std::string builtin_dir;
    if (auto base = sdl::base_path())
      builtin_dir = *base;
    else
      log_.warning(sdl::message(base.error()));
    script_->loader()->load_all(builtin_dir);
    // The startup file opened before this scan, so its `for` trigger ran
    // against an empty pending table; re-evaluate it (and any document
    // opened through the App earlier) now that plugins are known.
    script_->notify_open_documents();
    // Every document attached its LSP client before init.lua could
    // register or replace a server. Reattach only when a registration
    // actually happened: this is what lets a filename-specific entry (say
    // xmake.lua) apply to `otter xmake.lua` on the command line.
    if (lsp_.config_generation() != lsp_generation) {
      // restart() drops EVERY client and session (a same-name replacement
      // changes the launch args); re-attach every open document, not just
      // the startup one — session-restored tabs were opened before the
      // load sequence ran, and re-attaching only one left the rest without
      // a server for the whole session (gd/grr/hover silently refused).
      std::optional<std::size_t> first;
      for (std::size_t i = 0; i < tabs_.size(); ++i)
        if (tabs_[i]->session.has_path()) {
          first = i;
          break;
        }
      if (first) {
        Tab &lead = *tabs_[*first];
        lsp_.restart(lead.doc, lead.session.path());
        for (std::size_t i = 0; i < tabs_.size(); ++i) {
          if (i == *first || !tabs_[i]->session.has_path())
            continue;
          lsp_.on_document_opened(tabs_[i]->doc, tabs_[i]->session.path());
        }
      }
    }
  }
  // Re-apply the startup theme AFTER the load sequence: the config may
  // register on_theme_changed, and the re-application is idempotent —
  // this is the first application the hook can actually hear.
  apply_theme();
  // WP7: the workspace's untrusted plugins get one card per session (the
  // dashboard may be the surface behind it; the card is modal).
  maybe_prompt_workspace_trust();
  // The startup state may be modal (NORMAL): settle the IME before the loop.
  sync_text_input();

  // Event-driven loop: redraw only when something changed. While idle the
  // loop sleeps inside sdl::wait (a flat-out poll/present loop burned a
  // full core, especially under software GL); the timeout is the hook for
  // a future caret blink. A half-typed key sequence shortens the sleep so
  // its timeout and the which-key panel stay responsive.
  update_geometry();
  layout_dirty_ = false;
  draw();
  while (!quit_requested_) {
    std::optional<sdl::Event> waiting; // reset by the catch on a bad event
    bool dirty = false;                // set by the catch too
    try {
      // While a save runs, wake often enough to advance its progress bar. The
      // fuzzy popup wants the same cadence: a late index has to repopulate the
      // list within ~50 ms rather than a quarter second.
      const bool jobs_running =
          save_ != nullptr || any_tab_busy() || tab().editor.paste_active() ||
          replace_all_active() || notifications_.current() != nullptr ||
          (search_.query && search_.engine.running()) || macro_playing_ ||
          // Queued input is work: without this the loop can sleep the idle
          // 250 ms after a bulk job drains before replaying what was typed.
          !paste_queue_.empty();
      unsigned wait_ms =
          tab().editor.paste_active() || tab().editor.history_replay_active()
              ? 5u
              : (jobs_running
                     ? 33u
                     : (pending_keymap() != nullptr || fuzzy_ ? 50u : 250u));
      // An armed search deadline is not work by itself: sleep TO it instead
      // of paying the 33 ms job cadence for the whole idle window.
      if (!jobs_running) {
        const auto now = std::chrono::steady_clock::now();
        for (const auto *due : {&search_.debounce_due, &search_.rescan_due}) {
          if (!*due)
            continue;
          const auto left =
              std::chrono::duration_cast<std::chrono::milliseconds>(**due - now)
                  .count();
          wait_ms = std::min(wait_ms, static_cast<unsigned>(
                                          std::clamp<long long>(left, 1, 250)));
        }
      }
      // A frame held back by the pacing budget is PERSISTENT state: the
      // state change that asked for it must survive until it is painted,
      // even if the next iteration's own event scan sees nothing new. Wake
      // at the due time; once it has passed with nothing to draw the hold
      // is stale and is dropped (the clamp would otherwise tick forever).
      if (frame_pending_) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= next_frame_due_) {
          // Due: paint on this iteration even if `dirty` is false.
        } else {
          const auto left =
              std::chrono::duration_cast<std::chrono::milliseconds>(
                  next_frame_due_ - now)
                  .count();
          wait_ms = std::min(wait_ms, static_cast<unsigned>(
                                          std::clamp<long long>(left, 1, 250)));
        }
      }
      // A visible terminal needs no poll timeout: its IO thread pushes one
      // SDL wakeup per undrained burst (Event_type::wakeup), so an idle
      // session with a live shell sleeps the full idle timeout.
      waiting = sdl::wait(wait_ms);
      if (debug_events_) {
        static auto last_report = std::chrono::steady_clock::now();
        static std::uint64_t loops = 0;
        static std::uint64_t idle = 0;
        static std::atomic<int> last_type{-1};
        ++loops;
        if (!waiting)
          ++idle;
        else
          last_type.store(static_cast<int>(waiting->type));
        const auto now = std::chrono::steady_clock::now();
        if (now - last_report >= std::chrono::seconds(1)) {
          fprintf(stderr, "[loop] %llu iters, %llu idle, last_event_type=%d\n",
                  (unsigned long long)loops, (unsigned long long)idle,
                  last_type.load());
          loops = idle = 0;
          last_report = now;
        }
      }

      // geometry first: scroll clamping needs the current row count
      // (resize events refresh it again below)
      update_geometry();
      dirty = false;
      // Classify this iteration's dirty source: when the ONLY thing that
      // changed is terminal output, draw() repaints just the terminal rect
      // inside the frame target instead of the whole window.
      bool saw_terminal_wake = false;
      bool other_dirty = false;
      // file-dialog answers arrive here: async callback -> main loop
      if (const auto chosen = dialog_.poll()) {
        if (dialog_intent_ == detail::Dialog_intent::open)
          load_file(*chosen);
        else if (dialog_intent_ == detail::Dialog_intent::save_as)
          save_file_as(*chosen);
        dialog_intent_ = detail::Dialog_intent::none;
        dirty = true;
        other_dirty = true;
      }
      while (waiting) {
        // Macro playback advances one bounded slice per drained event too:
        // input arriving during a replay must neither starve it nor make a
        // queued quit race ahead of the macro's own effect on the buffer.
        if (macro_playing_ && !quit_requested_)
          macro_tick();
        // A visibility toggle earlier in this same drain left the panel rects
        // stale; recompute before the next event so its pointer hit test sees
        // the layout the user will actually be looking at (not the slot from
        // before the toggle).
        if (layout_dirty_) {
          update_geometry();
          layout_dirty_ = false;
          dirty = true;
          other_dirty = true;
        }
        if (waiting->type == sdl::Event_type::wakeup)
          saw_terminal_wake = true;
        else
          other_dirty = true;
        handle_event(*waiting);
        // the state-change hook already ended the typing run; keep the policy
        // sync as a cheap net for in-place policy edits
        sync_text_input();
        if (waiting->type != sdl::Event_type::other)
          dirty = true;
        if (quit_requested_)
          break;
        waiting = sdl::poll();
      }
      if (!quit_requested_ && service_timers()) {
        dirty = true;
        other_dirty = true;
      }
      // The terminal's IO thread only flags output; sample it here so a
      // poll timeout still paints the frame it was armed for.
      if (!quit_requested_ && terminal_view_ != nullptr &&
          terminal_view_->take_wake()) {
        dirty = true;
        saw_terminal_wake = true;
      }
      // A shell that exited (Ctrl-D, `exit`) closes its panel: no dead
      // terminal and no restart prompt. The next open starts a new one.
      if (!quit_requested_ && terminal_view_ != nullptr &&
          terminal_view_->take_exit()) {
        static_cast<void>(terminal_close());
        dirty = true;
        other_dirty = true;
      }
      // One idle iteration: queue work runs only when no event was waiting
      // (so the user's input never sits behind a paste slice), then the bulk
      // jobs are sampled every iteration so a completion toast cannot miss
      // one that ends between two (throttled) redraws.
      {
        const bool stats_on = render_stats_enabled();
        const auto idle_begin = stats_on
                                    ? std::chrono::steady_clock::now()
                                    : std::chrono::steady_clock::time_point{};
        if (pump_idle(waiting.has_value())) {
          dirty = true;
          other_dirty = true;
        }
        if (stats_on)
          g_render_stats.pump_ns += static_cast<std::uint64_t>(
              std::chrono::duration_cast<std::chrono::nanoseconds>(
                  std::chrono::steady_clock::now() - idle_begin)
                  .count());
      }
      // Destroyed panels park until this seam: the reap sits after all
      // event/idle work (so any Lua callback that destroyed its own panel
      // has long returned) and before layout/draw touch the tree.
      reap_dead_panels();
      // A visibility toggle inside the drained events changed the layout after
      // this iteration's update_geometry: recompute before painting.
      if (!quit_requested_ && layout_dirty_) {
        update_geometry();
        layout_dirty_ = false;
        dirty = true;
        other_dirty = true;
      }
      if (dirty) {
        // Panels/dialogs on top can overlap the terminal rect; repainting
        // only that rect would then erase them, so they force a full frame.
        const bool overlays = echo_active() || popup_count() > 0 || fuzzy_ ||
                              browser_ || hover_panel_ || completion_panel_;
        frame_terminal_only_ = frame_target_ != nullptr && saw_terminal_wake &&
                               !other_dirty && !overlays &&
                               terminal_container_ != nullptr &&
                               terminal_container_->visible();
      }
      const bool want_draw = dirty || frame_pending_;
      if (!quit_requested_ && want_draw) {
        const bool bulk = tab().editor.paste_active();
        const auto now = std::chrono::steady_clock::now();
        const auto frame_gap = std::chrono::microseconds(1'000'000 / frame_hz_);
        if (now < next_frame_due_) {
          // Within the current frame budget: hold the frame. The next
          // iteration's wait is clamped to the remaining time below, so
          // the frame lands on schedule instead of after an idle sleep.
          frame_pending_ = true;
        } else if (!bulk ||
                   now - last_bulk_draw_ >= std::chrono::milliseconds(100)) {
          last_bulk_draw_ = now;
          next_frame_due_ = now + frame_gap;
          frame_pending_ = false;
          draw();
        } else {
          // A bulk paste streams slices; its repaint keeps the 100 ms
          // cadence (a full redraw per slice would eat the paste budget).
          frame_pending_ = true;
        }
      }
    } catch (const std::exception &error) {
      // One bad command or frame (a stale position, a half-applied edit)
      // must not take the editor down: report it and keep the session.
      log_.error(std::string("event loop: ") + error.what());
      show_status_notice(std::string("internal error: ") + error.what());
      waiting.reset(); // drop the event that failed instead of replaying it
      dirty = true;
    }
  }

  debug_memory_dump("exit");
  flush_linear_history(); // the debounce must not drop the tail on quit
  save_session(); // ditto the session: quit's flush captures final state
  if (debug_events_)
    fprintf(stderr,
            "[run] exit quit_requested=%d save=%d pending=%d "
            "paste_active=%d queue=%zu\n",
            (int)quit_requested_, (int)(save_ != nullptr),
            (int)tab().editor.has_pending_edit_job(),
            (int)tab().editor.paste_active(), paste_queue_.size());
  if (render_stats_enabled()) {
    const Render_stats &s = g_render_stats;
    const render::Text_stats text = render::text_stats();
    const auto avg_ms = [](std::uint64_t total, std::uint64_t count) {
      return count == 0 ? 0.0
                        : static_cast<double>(total) /
                              static_cast<double>(count) / 1e6;
    };
    fprintf(stderr,
            "[render] frames=%llu draw_ms_avg=%.2f draw_ms_max=%.2f "
            "draw_ms_total=%.1f geom_calls=%llu geom_ms_avg=%.3f\n",
            static_cast<unsigned long long>(s.frames),
            avg_ms(s.draw_ns, s.frames),
            static_cast<double>(s.max_draw_ns) / 1e6,
            static_cast<double>(s.draw_ns) / 1e6,
            static_cast<unsigned long long>(s.geometry_calls),
            avg_ms(s.geometry_ns, s.geometry_calls));
    // Frame percentiles from the histogram: bucket i covers [i, i+1) tenths
    // of a millisecond, so the reported value is that bucket's upper edge.
    const auto percentile_ms = [&s](double p) {
      if (s.frames == 0)
        return 0.0;
      const auto target = std::max<std::uint64_t>(
          1,
          static_cast<std::uint64_t>(p * static_cast<double>(s.frames) + 0.5));
      std::uint64_t seen = 0;
      for (std::uint32_t i = 0; i < Render_stats::kFrameHistBuckets; ++i) {
        seen += s.frame_hist[i];
        if (seen >= target)
          return static_cast<double>(i + 1) * 0.1;
      }
      return static_cast<double>(s.max_draw_ns) / 1e6;
    };
    fprintf(stderr, "[frame] p50=%.2f p95=%.2f p99=%.2f overflow=%u\n",
            percentile_ms(0.50), percentile_ms(0.95), percentile_ms(0.99),
            static_cast<unsigned>(s.frame_hist_overflow));
    fprintf(stderr,
            "[phase] prep=%.2f paint=%.2f tabs=%.2f status=%.2f present=%.2f "
            "syntax=%.2f syn_query=%.2f rules=%.2f\n",
            avg_ms(s.prep_ns, s.frames), avg_ms(s.paint_ns, s.frames),
            avg_ms(s.tabs_ns, s.frames), avg_ms(s.status_ns, s.frames),
            avg_ms(s.present_ns, s.frames), avg_ms(s.syntax_ns, s.frames),
            avg_ms(s.syntax_query_ns, s.frames), avg_ms(s.rules_ns, s.frames));
    fprintf(stderr, "[pump] pump_ms_total=%.1f terminal_only_frames=%llu\n",
            static_cast<double>(s.pump_ns) / 1e6,
            static_cast<unsigned long long>(s.terminal_only_frames));
    fprintf(stderr,
            "[syntax] parses=%llu parse_ms=%.1f spans=%llu span_build_ms=%.2f "
            "window_ms=%.2f\n",
            static_cast<unsigned long long>(syntax_.parse_count()),
            static_cast<double>(syntax_.parse_ns()) / 1e6,
            static_cast<unsigned long long>(s.spans_built),
            static_cast<double>(s.span_build_ns) / 1e6,
            static_cast<double>(s.window_ns) / 1e6);
    fprintf(stderr,
            "[text] draw=%llu draw_misses=%llu measure=%llu "
            "measure_misses=%llu segments=%llu\n",
            static_cast<unsigned long long>(text.draw_calls),
            static_cast<unsigned long long>(text.draw_misses),
            static_cast<unsigned long long>(text.measure_calls),
            static_cast<unsigned long long>(text.measure_misses),
            static_cast<unsigned long long>(text.segments));
    fprintf(stderr, "[calls] per_frame rect=%.0f text=%.0f\n",
            s.frames == 0 ? 0.0
                          : static_cast<double>(text.rect_calls) /
                                static_cast<double>(s.frames),
            s.frames == 0 ? 0.0
                          : static_cast<double>(text.draw_calls) /
                                static_cast<double>(s.frames));
  }
  return 0;
}

bool App::idle_services() {
  bool dirty = false;
  // Idle shape maintenance: a big edit flags the rope; the probe
  // walks every node when flagged, so it is throttled and never runs
  // during bulk replays (their 1 MiB sub-edits re-arm the flag every tick).
  // One tab per pass, round-robin: every tab's rope deserves the probe, but
  // doing them all in one idle slice would multiply the hitch.
  const auto shape_now = std::chrono::steady_clock::now();
  if (shape_now - last_shape_check_ >= std::chrono::seconds(5)) {
    last_shape_check_ = shape_now;
    const std::size_t count = tabs_.size();
    for (std::size_t i = 0; i < count; ++i) {
      const std::size_t index = (shape_tab_ + i) % count;
      Tab &t = *tabs_[index];
      if (t.editor.paste_active() || t.editor.history_replay_active())
        continue;
      t.doc.maintain_shape();
      shape_tab_ = index + 1; // the next pass starts after this one
      break;
    }
  }
  if (tab().editor.paste_active()) {
    tab().editor.advance_paste();
    dirty = true;
    if (!tab().editor.paste_active())
      trim_heap(); // the bulk phase just ended
  } else if (tab().editor.history_replay_active()) {
    tab().editor.advance_history_replay();
    dirty = true; // real frames render between ticks
    if (!tab().editor.history_replay_active()) {
      debug_memory_dump("replay-end");
      trim_heap(); // the replay just ended
    }
  } else if (!paste_queue_.empty() && !tab().editor.has_pending_edit_job() &&
             !replace_all_active()) {
    if (debug_events_) {
      const auto &reg = tab().editor.unnamed_register();
      fprintf(stderr, "[replay] queue=%zu reg_parts=%zu linewise=%d\n",
              paste_queue_.size(), reg.parts.size(), (int)reg.linewise);
    }
    // the paste finished: replay queued input through the normal
    // dispatch paths, preserving the key/text distinction
    auto queue = std::move(paste_queue_);
    paste_queue_.clear();
    for (auto &entry : queue) {
      if (auto *key = std::get_if<key::Key>(&entry))
        dispatch_key(*key);
      else
        handle_text_input(std::get<std::string>(entry));
    }
    dirty = true;
  } else if (macro_playing_) {
    // Macro playback slices through the same normal dispatch paths, a
    // bounded number of events per idle tick.
    macro_tick();
    dirty = true;
  }
  return dirty;
}

bool App::pump_idle(bool event_waiting) {
  bool dirty = false;
  // Queue work runs ONLY in idle time: no event was waiting, so the user's
  // input (handled above) never sits behind a paste slice.
  if (!quit_requested_ && !event_waiting)
    dirty = idle_services();
  // Sample the bulk jobs every iteration so a completion toast cannot miss
  // a job that ends between two (throttled) redraws.
  sample_completions();
  return dirty;
}

// The frame-between test seam: see app.h for the run()-structure citation
// (what is replayed, what is intentionally skipped, and why pump-only is
// safe after run() has returned).
void App::pump_frame_for_test() {
  update_geometry();
  bool dirty = false;
  // Prime the drain: run()'s final iteration parks in sdl::wait, which
  // queues an SDL poll sentinel; when quit latches, the drain's quit break
  // skips the closing poll that would normally consume it. The sentinel is
  // dequeued only by the NEXT poll call — which reports "no event" — so a
  // poll can answer empty while real events follow it. Polling again when
  // the first answer is empty walks past the stale sentinel (a second empty
  // answer is a genuinely empty queue).
  std::optional<sdl::Event> waiting = sdl::poll();
  if (!waiting)
    waiting = sdl::poll();
  while (waiting) {
    // Same per-event shape as run()'s drain: re-layout after a visibility
    // toggle earlier in the batch, handle, resync the IME policy, mark
    // dirty. No quit break: run() has already latched quit_requested_.
    if (layout_dirty_) {
      update_geometry();
      layout_dirty_ = false;
      dirty = true;
    }
    handle_event(*waiting);
    sync_text_input();
    if (waiting->type != sdl::Event_type::other)
      dirty = true;
    waiting = sdl::poll();
  }
  // The draw is UNCONDITIONAL (the header's contract): a card opened by
  // run()'s final quit-skipped iteration must get its frame here even
  // when nothing marks the frame dirty — the session-save side effect
  // must not be load-bearing.
  (void)service_timers();
  if (terminal_view_ != nullptr && terminal_view_->take_wake())
    dirty = true;
  if (terminal_view_ != nullptr && terminal_view_->take_exit()) {
    static_cast<void>(terminal_close());
    dirty = true;
  }
  (void)pump_idle(false);
  reap_dead_panels(); // the run() reap, mirrored on the test seam
  if (layout_dirty_) {
    update_geometry();
    layout_dirty_ = false;
  }
  draw();
}

void App::update_title() {
  if (!window_)
    return; // pre-run loads: run() titles the window once it exists
  std::string title = "Otter — " + tab().session.display_name();
  if (doc_dirty())
    title += " •";
  window_->set_title(title);
  title_dirty_ = doc_dirty();
}

void App::apply_theme() {
  render::apply_theme(theme_, applied_theme_);
  // The terminal resolves its foreground/background/cursor/selection from
  // the same table; the engine is told the palette at (re)creation too.
  if (terminal_view_ != nullptr)
    terminal_view_->apply_palette(applied_theme_.styles);
  // (B2) The theme hook: after the style table rebuilt. Null-safe — the
  // constructor's first application has no engine yet, so Lua hears the
  // startup theme through run()'s post-load_all re-application.
  static_cast<void>(emit_script_hook(*this, "on_theme_changed"));
}

void App::handle_event(const sdl::Event &event) {
  last_event_ms_ = sdl::ticks_ms();
  switch (event.type) {
  case sdl::Event_type::quit:
    // window X: same guarded path as the quit command
    request_quit();
    return;
  case sdl::Event_type::key_down: {
    // a bare key means the IME no longer owns the keyboard: any composition
    // it was showing is stale (the IME consumes composing keys itself)
    clear_preedit();
    const key::Key k{event.key_code, event.key_mods};
    // Esc while a macro plays is the user interrupting it, not part of the
    // macro; the key still dispatches afterwards (it may cancel a pending
    // sequence as usual).
    if (macro_playing_ && k.code == key::kEsc && k.mods == key::mod_none)
      macro_stop_playback();
    macro_record_key(k);
    dispatch_key(k);
    return;
  }
  case sdl::Event_type::text_editing: {
    // A focused panel that wants text (the terminal) keeps the composition
    // state so its key events can be suppressed while the IME owns the
    // keyboard. No composition text is drawn for a panel.
    if (ui::Panel *owner = keyboard_panel();
        owner != nullptr && owner->wants_text_input()) {
      set_preedit(event.text, event.text_start, event.text_length);
      return;
    }
    // A focused non-editor panel owns the keyboard: no IME composition is
    // drawn or recorded for it.
    if (panel_owns_keyboard())
      return;
    // composition update: draw only, never part of the document
    const auto *st = states_.active();
    const auto policy =
        st ? st->text_input_policy : keymap::state::Text_input_policy::insert;
    // The editor inserts, and a redirect line (M-x, prompt) composes into its
    // buffer; a popup has no text field and draws no composition.
    const bool edits_line =
        policy == keymap::state::Text_input_policy::insert ||
        (policy == keymap::state::Text_input_policy::redirect &&
         st->on_text_input);
    if (edits_line)
      set_preedit(event.text, event.text_start, event.text_length);
    return;
  }
  case sdl::Event_type::text_input: {
    // Raw user text, recorded even when the dispatcher later swallows it:
    // playback reproduces the same state, so the same text dies again.
    macro_record_text(event.text);
    if (debug_input_)
      fprintf(stderr, "[tevent] '%s' pending=%d swallow=%d composed=%d\n",
              event.text.c_str(), static_cast<int>(pending_keymap() != nullptr),
              static_cast<int>(swallow_next_text_),
              static_cast<int>(swallow_composed_));
    // a commit always ends the composition, even if its text is swallowed
    clear_preedit();
    // a half-typed sequence swallows the text its keys would produce
    if (pending_keymap() != nullptr)
      return; // a half-typed sequence swallows the text its keys would produce
    // ...and so does a key that just completed or died in one: the key
    // died with the sequence, its text dies too (one event, one clear)
    if (swallow_next_text_) {
      swallow_next_text_ = false;
      swallow_composed_ = false;
      return;
    }
    // A focused non-editor panel never inserts: a printable key and its
    // text die at the panel instead of reaching the document. A panel that
    // wants text (the terminal) receives the commit instead.
    if (panel_owns_keyboard()) {
      if (ui::Panel *owner = keyboard_panel())
        static_cast<void>(owner->on_text_input(event.text));
      return;
    }
    handle_text_input(event.text);
    return;
  }
  case sdl::Event_type::mouse_wheel: {
    // The focused panel owns the wheel too: it becomes a panel-layer key
    // (<wheel-up>/<wheel-down> -> the list commands) and never scrolls the
    // body behind it. Enter and the echo line page one unit per notch; the
    // body scrolls its usual three lines.
    const bool panel_scroll = panel_owns_keyboard();
    // Accumulate fractional motion (trackpads); scroll whole notches only.
    // wheel_y > 0 = view earlier content. Each notch is a keymap event:
    // <wheel-up>/<wheel-down> (and ctrl-/alt- variants) are rebindable,
    // and the mx state binds them to its own pagers.
    constexpr float kLinesPerUnit = 3.0f;
    const float scale = (echo_active() || panel_scroll) ? 1.0f : kLinesPerUnit;
    pending_scroll_ += event.wheel_y * scale;
    const int whole = static_cast<int>(pending_scroll_);
    if (whole == 0)
      return;
    pending_scroll_ -= static_cast<float>(whole);

    // A notch over a pane's tab strip scrolls THAT strip (positional wheel,
    // one tab per notch). The manual window lives until the next tab
    // activation (activate_tab resets it); the follow state's window start
    // is the wheel's base so scrolling up from the active tab works.
    if (Editor_pane *strip_pane = strip_at(event.mouse_x, event.mouse_y)) {
      const std::size_t count = tab_bar_items(*strip_pane).size();
      if (count > 0) {
        std::size_t base = strip_pane->strip_first;
        if (base == 0) {
          const ui::Tab_bar_geometry geo = tab_bar_geometry(*strip_pane);
          base = geo.entries.empty() ? 0 : geo.entries.front().index;
        }
        const long delta = whole > 0 ? -static_cast<long>(whole)
                                     : static_cast<long>(whole);
        const long next =
            std::clamp<long>(static_cast<long>(base) + delta, 0,
                             static_cast<long>(count - 1));
        strip_pane->strip_first = static_cast<std::size_t>(next);
      }
      pending_scroll_ = 0.0f;
      return;
    }
    const std::uint32_t code =
        whole > 0 ? key::kMouseWheelUp : key::kMouseWheelDown;
    const int steps = whole > 0 ? whole : -whole;
    for (int i = 0; i < steps; ++i)
      dispatch_key(key::Key{code, event.key_mods});
    return;
  }
  case sdl::Event_type::mouse_button: {
    pointer_x_ = event.mouse_x;
    pointer_y_ = event.mouse_y;
    if (!event.mouse_down) {
      // Right release: no key and no drag state touch — the menu opened on
      // the press, and the release must neither close it nor end a left
      // drag the right button never owned (it branches BEFORE the block
      // drag's commit point).
      if (event.mouse_button == sdl::Mouse_button::right)
        return;
      // Tab drag release: resolve the drop (reorder/move/edge split) and
      // consume the release. A motionless press already switched on the
      // press and falls through to the normal release path.
      if (tab_drag_.armed) {
        const bool dragged = tab_drag_.dragging;
        if (dragged)
          drop_tab_drag(event.mouse_x, event.mouse_y);
        tab_drag_ = Tab_drag{};
        if (dragged)
          return;
      }
      // A focused panel's widget may have captured the press (a terminal
      // selection drag); the release ends it before the body's drag state is
      // touched.
      if (ui::Panel *owner = keyboard_panel())
        static_cast<void>(owner->on_mouse_release(
            event.mouse_x - owner->rect().x, event.mouse_y - owner->rect().y));
      // The release is the block drag's commit point; it ends the drag
      // whatever surface the pointer is over (a panel taking the keyboard
      // below must not strand an armed drag). The keymap's <mouse-release>
      // still runs below.
      end_block_drag(true);
      if (seam_dragging_) {
        end_seam_drag();
        return;
      }
      // Release: a scrollbar drag ends (no hit test — the press owned the
      // axis), otherwise the gesture layer hears <mouse-release>. The bound
      // command (scrollbar_release) clears the panel's active axis. A
      // focused non-editor panel owns the pointer, so the body hears no
      // gesture — but clear any drag armed before the focus move so a later
      // body drag cannot inherit it.
      if (panel_owns_keyboard()) {
        end_scrollbar_drag();
        return;
      }
      dispatch_key(key::Key{key::kMouseRelease, key::mod_none});
      return;
    }
    // Right press: the context-menu gesture. A live context menu consumes
    // the press first (a row runs, away dismisses); otherwise the press
    // moves focus to the panel UNDER THE POINTER (the editor included — the
    // shared focus_hit_panel move, so <mouse-right> always reaches the key
    // layer of the surface the user aimed at, never a stale focused panel)
    // and dispatches the pseudo-key. The per-button differences stay: no
    // caret mapping, no drag arming, no scrollbar/tab-strip hit tests, and
    // a seam press is consumed silently (resize is a left-drag affair).
    if (event.mouse_button == sdl::Mouse_button::right) {
      if (consume_press_away_card(event.mouse_x, event.mouse_y))
        return;
      if (event.mouse_y < 0.0f || event.mouse_y >= layout_.status_top)
        return;
      if (ui::Layout_node::Seam_hit seam;
          panel_layout_.seam_at(layout_bounds_, visible_panels(), event.mouse_x,
                                event.mouse_y, 3.0f, seam))
        return;
      ui::Panel *hit = hit_panel(event.mouse_x, event.mouse_y);
      if (hit == nullptr)
        return; // layout gap: nothing to focus, nothing to dispatch
      focus_hit_panel(hit);
      dispatch_key(key::Key{key::kMouseRight, event.key_mods});
      return;
    }
    // A new left press ends any previous tab-drag state.
    tab_drag_ = Tab_drag{};
    // The left press consumes a live context menu too (run a row, or click
    // away to dismiss) — before the drag-arming machinery, so the dismissal
    // press never starts a gesture.
    if (consume_press_away_card(event.mouse_x, event.mouse_y))
      return;
    // Record the press's shift intent up front: some presses are consumed
    // before on_click (popup, toast, status bar, a non-editor panel), yet a
    // drag that follows still has to know whether it extends or starts over.
    press_extend_ = event.key_shift;
    clear_preedit();    // clicking cancels an IME composition
    close_lsp_panels(); // a click leaves any LSP panel

    // A non-modal card closes on any press inside it (the pointer is its
    // second dismissal, beside Esc; it owns no keyboard, so there is no
    // other way to answer it). The rect comes from the last draw; a live
    // redirect hides the card, so its stale rect must not dismiss it.
    if (!echo_active() && !popups_.empty() && !popups_.front().modal &&
        popup_rect_.contains(event.mouse_x, event.mouse_y)) {
      popup_dismiss(false);
      return;
    }
    // Clicking the visible toast opens its detail card (non-modal) and drops
    // the toast; a toast without a detail is simply dismissed. A live
    // redirect (M-x, a picker, the command line) owns the press's intent, and
    // a card raised there would cover the surface being typed into — the
    // toast waits for that surface to close.
    if (const Message *toast = notifications_.current();
        toast != nullptr && !echo_active() &&
        toast_rect_.contains(event.mouse_x, event.mouse_y)) {
      if (!toast->detail.empty())
        open_nonmodal_popup(toast->text, toast->detail, toast->severity);
      notifications_.dismiss_current();
      return;
    }

    // Click-to-focus BEFORE the editor's scrollbar hit test: the topmost
    // visible panel under the pointer owns the press. A press in a
    // non-editor panel only moves focus and returns — it must never reach
    // the body's caret mapping or text input, so the caret stays put.
    //
    // A click outside the content band (the status bar, or above it) is not
    // a body click: without this guard it would fall through to byte_at,
    // whose y clamp lands on the last line and moves the caret.
    if (event.mouse_y < 0.0f || event.mouse_y >= layout_.status_top) {
      return;
    }
    // A surface that BINDS the pointer pseudo-key (the references band
    // rows) owns the press across its whole rect: the band reserves its
    // layout space BELOW the editor panel, so its clicks land in the
    // layout gap and must still reach the state's keymap row.
    const std::uint32_t pointer_code =
        event.mouse_clicks >= 3   ? key::kMouseTriple
        : event.mouse_clicks == 2 ? key::kMouseDouble
                                  : key::kMouseLeft;
    const key::Key pointer_probe{pointer_code, event.key_mods};
    const auto *pointer_state = states_.active();
    const bool surface_owns_pointer =
        pointer_state != nullptr &&
        pointer_state->text_input_policy ==
            keymap::state::Text_input_policy::redirect &&
        pointer_state->keymap
            .lookup(std::span<const key::Key>(&pointer_probe, 1))
            .has_value();

    // Horizontal overflow means "past the end of the line": clamp x to the
    // content edge so the hit test still resolves to the panel owning that
    // row and byte_at keeps its end-of-line mapping.
    // A press on (or within 3px of) a seam resizes the split: the layout
    // owns the pointer for the whole drag, so focus and the caret stay put.
    if (ui::Layout_node::Seam_hit seam;
        panel_layout_.seam_at(layout_bounds_, visible_panels(), event.mouse_x,
                              event.mouse_y, 3.0f, seam)) {
      // A stale armed drag (the release was consumed elsewhere) must not
      // survive into the seam's own drag; the preview drops uncommitted.
      end_scrollbar_drag();
      end_block_drag(false);
      seam_drag_ = seam;
      seam_dragging_ = true;
      return;
    }
    const float hit_x = std::clamp(
        event.mouse_x, 0.0f, static_cast<float>(window_->size().first) - 1.0f);
    ui::Panel *hit = panel_at(hit_x, event.mouse_y);
    if (hit == nullptr) {
      // Inside the content band but in a layout gap between panels: nothing
      // to focus and no caret to move.
      if (surface_owns_pointer) {
        // The band's rows live exactly here (its reserved layout strip):
        // the owning state's keymap row handles the press.
        pointer_x_ = event.mouse_x;
        pointer_y_ = event.mouse_y;
        // The owning state stays active: its keymap row IS the handler.
        dispatch_key(key::Key{pointer_code, event.key_mods});
        return;
      }
      return;
    }
    focus_hit_panel(hit);
    Editor_pane *hit_pane = pane_for_panel(hit);
    mouse_pane_ = hit_pane;
    if (hit_pane == nullptr) {
      // The focused panel now owns the press: hand it RECT-LOCAL coordinates
      // so it can hit-test its own rows without knowing where it sits. The
      // file tree selects the row first and activates it (single click;
      // later clicks of a double/triple are its to ignore). The terminal
      // reads the count to pick character/word/line selection.
      static_cast<void>(hit->on_mouse_press(
          event.mouse_x - hit->rect().x, event.mouse_y - hit->rect().y,
          event.mouse_clicks, event.key_mods));
      return;
    }
    // A press in an editor pane continues below (tab strip, scrollbars, byte
    // mapping, pseudo-key dispatch); focus_hit_panel already handed the
    // keyboard back and sync_editor_focus made this pane's view slot live.

    // The tab strip owns the panel's top kTabBarHeight px; hit-test it
    // before the scrollbars and the caret mapping so a click on chrome
    // never reaches byte_at. The geometry is rebuilt HERE from the live
    // tabs_, not read back from the last draw: a resize or a close landing
    // between draw and press cannot redirect the click to another tab.
    if (hit_pane->container->visible()) {
      // A tabbar.render handler running inside the geometry rebuild can
      // open or close tabs mid-ask; a hit computed against that snapshot
      // would target a shifted list, so a live-size change voids the click.
      const std::size_t listed = hit_pane->tabs.size();
      const ui::Tab_bar_geometry geo = tab_bar_geometry(*hit_pane);
      if (geo.strip.contains(event.mouse_x, event.mouse_y)) {
        // A press inside the strip's band is the strip's — a tab hit acts,
        // the remainder (the "…" zone included) is a deliberate no-op, and
        // either way the press is consumed: it never falls through to the
        // caret mapping.
        if (const std::optional<ui::Tab_bar_hit> hit =
                ui::tab_bar_hit(geo, event.mouse_x, event.mouse_y)) {
          if (echo_active())
            switch_state_back();
          if (hit_pane->tabs.size() != listed) {
            return; // the rebuild mutated the list; the hit is ambiguous
          }
          if (hit->close) {
            static_cast<void>(close_tab(hit->index));
          } else {
            const std::string strip_pane_id = hit_pane->id;
            static_cast<void>(switch_tab(hit->index));
            // The switch ran on_tab_switched (user Lua): a handler may have
            // closed this pane — re-resolve by id before its tab list.
            Editor_pane *armed = nullptr;
            for (const auto &candidate : editor_panes_)
              if (candidate->id == strip_pane_id)
                armed = candidate.get();
            // Arm a drag: a press that moves is a tab drag, a release
            // without motion stays the plain click above.
            if (armed != nullptr && hit->index < armed->tabs.size()) {
              tab_drag_ = Tab_drag{true, false, armed->tabs[hit->index]->id,
                                   event.mouse_x, event.mouse_y};
              tab_drag_.pane_id = strip_pane_id;
            }
          }
        }
        return;
      }
    }

    // Overlay scrollbars are hit-tested FIRST: a bar click dispatches the
    // bar's pseudo key instead of <mouse-left>, so the pointer bindings
    // never see it. The keymap stays the single dispatch path.
    const ui::Scroll_axis axis =
        hit_pane->view->scrollbar_hit(event.mouse_x, event.mouse_y);
    if (axis != ui::Scroll_axis::none && !surface_owns_pointer) {
      if (echo_active())
        switch_state_back();
      const std::uint32_t code = axis == ui::Scroll_axis::vertical
                                     ? key::kScrollbarVertical
                                     : key::kScrollbarHorizontal;
      // Same staleness guard as the seam/panel presses above: a stale armed
      // block drag (its release was consumed elsewhere) must not survive
      // into the bar's own drag; the preview drops uncommitted. The axis
      // itself needs no equivalent disarm — the bar command overwrites it.
      end_block_drag(false);
      // Bar presses are unconditional: key mods must not turn a plain
      // click into an unbound ctrl-<scrollbar-vertical> chord. The bound
      // command (scrollbar_press_*) owns the axis and the pointer jump.
      dispatch_key(key::Key{code, key::mod_none});
      return;
    }
    // A press off the bars ends any stale drag before it becomes a click.
    // The block drag drops uncommitted here: the dispatch below arms a new
    // gesture (plain/extend/cursor/block) that owns the set from now on.
    end_scrollbar_drag();
    end_block_drag(false);

    // A click in the document is focus moving back to the body: an
    // echo-line state (M-x) yields before the caret lands. A surface that
    // BINDS the pointer pseudo-key itself (the references band rows) keeps
    // the press — the keymap row is the owner, and the dispatch below is
    // what selects the clicked row.
    if (echo_active() && !surface_owns_pointer)
      switch_state_back();
    pointer_x_ = event.mouse_x;
    pointer_y_ = event.mouse_y;
    mouse_byte_ = byte_at(event.mouse_x, event.mouse_y);
    // Pointer gestures are pseudo-keys in the same keymap as keyboard
    // chords: <mouse-left>, <mouse-double>, <mouse-triple>. The default
    // table binds ctrl-/alt-<mouse-left> to mouse_add_cursor; a user can
    // rebind any of them from Lua.
    dispatch_key(key::Key{pointer_code, event.key_mods});
    return;
  }
  case sdl::Event_type::mouse_motion:
    pointer_x_ = event.mouse_x;
    pointer_y_ = event.mouse_y;
    // A seam drag reads its own state instead of the motion event's button
    // mask: Wayland motion carries no buttons, and SDL's synthesized mask is
    // not reliable across compositor warps. The press armed the drag; the
    // release clears it.
    if (seam_dragging_) {
      hover_panel_.reset();
      drag_seam(event.mouse_x, event.mouse_y);
      return;
    }
    // A tab drag owns the pointer until release; a click that never moves
    // stays a plain tab click. Motion state is App-owned: Wayland motion
    // carries no reliable button mask (the seam drag's precedent).
    if (tab_drag_.armed) {
      if (!tab_drag_.dragging &&
          (std::abs(event.mouse_x - tab_drag_.press_x) > 4.0f ||
           std::abs(event.mouse_y - tab_drag_.press_y) > 4.0f))
        tab_drag_.dragging = true;
      if (tab_drag_.dragging) {
        hover_panel_.reset();
        return;
      }
    }
    if (event.mouse_down) {
      // drag: the press set the anchor; the caret follows the pointer and
      // extends the selection (the binding is <mouse-drag>) — unless a
      // scrollbar owns the drag, in which case the bar follows instead.
      hover_panel_.reset();
      // A focused non-editor panel owns the pointer: the terminal extends
      // its own selection; a body drag would move a caret the user cannot
      // see (behind the panel).
      if (ui::Panel *owner = keyboard_panel()) {
        static_cast<void>(owner->on_mouse_drag(
            event.mouse_x - owner->rect().x, event.mouse_y - owner->rect().y));
        return;
      }
      if (dragging_axis_ != ui::Scroll_axis::none) {
        dispatch_key(key::Key{key::kScrollbarDrag, key::mod_none});
        return;
      }
      // Block selection: the press armed a rect drag. Motion carries no
      // modifiers, so the armed state is App-owned (the scrollbar axis
      // precedent); each tick re-materializes the rectangle as plain
      // per-line selections (no undo group — select_ranges is not an edit).
      if (block_drag_) {
        block_drag_to(event.mouse_x, event.mouse_y);
        return;
      }
      // Only a text drag needs the byte under the pointer (byte_at fills the
      // row cache and measures glyphs), so it runs after the bar branch.
      mouse_byte_ = byte_at(event.mouse_x, event.mouse_y);
      // Motion carries no modifier bits, so a drag cannot tell a shift
      // continuation from a fresh gesture; the press recorded that intent.
      // A drag begun by a non-extend press starts over with one caret, the
      // drop a press consumed early (popup, status bar — never reaching
      // on_click) would otherwise have made.
      if (!press_extend_)
        tab().editor.clear_extra_cursors();
      dispatch_key(key::Key{key::kMouseDrag, event.key_mods});
      return;
    }
    // Bare motion only feeds hover tracking; service_timers fires the
    // request once the pointer has been still for 300 ms.
    // The pointer is over the focused panel, not the body, so there is no
    // editor hover to track (mouse_byte_ still maps the body).
    if (panel_owns_keyboard()) {
      mouse_present_ = false;
      hover_panel_.reset();
      return;
    }
    mouse_present_ = true;
    hover_x_ = event.mouse_x;
    hover_y_ = event.mouse_y;
    last_mouse_move_ms_ = sdl::ticks_ms();
    hover_panel_.reset();
    return;
  case sdl::Event_type::mouse_leave:
    mouse_present_ = false;
    hover_panel_.reset();
    tab_drag_ = Tab_drag{};
    end_seam_drag();
    // A release outside the window never arrives; drop the drag so the
    // next press starts clean. The block drag commits: whatever the rect
    // materialized stays, like a release that did arrive.
    end_scrollbar_drag();
    end_block_drag(true);
    return;
  case sdl::Event_type::window:
    // A resize/display change may have moved the window to a panel with a
    // different refresh rate: re-adopt it (an explicit OTTER_FRAME_HZ wins).
    if (!frame_hz_explicit_ && window_) {
      const int refresh = window_->display_refresh_hz();
      if (refresh > 0)
        frame_hz_ = static_cast<unsigned>(std::clamp(refresh, 30, 240));
    }
    return;
  case sdl::Event_type::wakeup: // terminal output: the loop redraws
  case sdl::Event_type::other:
    return;
  }
}

bool App::service_timers() {
  bool dirty = false;
  // The service paths relocate the caret OUTSIDE the command path (LSP
  // landings, drained jumps), where execute's post-command caret pull
  // never runs. Without a pull at this seam a jump's caret moves off-screen
  // and the jump only becomes visible on the next keypress. One snapshot/
  // compare around the whole service body covers every such path (the
  // user-driven moves between ticks were already pulled by execute).
  const std::uint64_t caret_tab = tab().id;
  const std::size_t caret_byte = tab().editor.cursor().byte();
  // Messages tick every loop iteration: the countdown freezes while a modal
  // popup or the command line owns the keyboard, or a bulk paste/replace/replay
  // owns the editor (including pending line-index work).
  {
    const bool paused =
        prompt_.has_value() || popup_modal_active() ||
        tab().editor.paste_active() || tab().editor.has_pending_edit_job() ||
        tab().editor.history_replay_active() || replace_all_active();
    if (notifications_.tick(std::chrono::steady_clock::now(), paused))
      dirty = true;
  }
  if (popup_promote_pending_) {
    popup_promote_pending_ = false;
    promote_queued_popup();
  }
  // A prompt requested from a cancel hook waited out the state switch: show
  // it now that no transition is running.
  if (pending_prompt_ && !prompt_cancel_in_flight_) {
    detail::Prompt next = std::move(*pending_prompt_);
    pending_prompt_.reset();
    open_prompt(std::move(next));
    dirty = true;
  }
  // Both persisted-state throttles share the same shape (Throttle, app.h):
  // a 1 s debounce so a service tick is idle time and input events never
  // pay for the fsync+rename.
  if (linear_history_throttle_.due(history::now_ms(), 1000)) {
    flush_linear_history();
    dirty = true;
  }
  if (service_session_save(history::now_ms()))
    dirty = true;
  // A background save reports progress and completion here; the document
  // stays editable throughout. Pending edit jobs (huge cuts streaming to
  // the payload store) ride the same polling cadence.
  if (save_) {
    const int percent = save_percent();
    if (percent != save_->last_percent) {
      save_->last_percent = percent;
      dirty = true;
    }
    if (service_save())
      dirty = true;
  }
  // G-L3's smart-checkout save-all batch: advances one dirty tab at a time
  // (and settles its callback once the queue drains).
  if (service_save_all())
    dirty = true;
  // The debounce runs BEFORE a query exists (the first query is born here),
  // so it cannot live inside the search_.query gate below.
  service_search_debounce();
  // The search scan feeds/publishes at the same cadence as the other jobs;
  // the on-demand next-match sweep rides it too.
  if (search_.query) {
    service_search();
    service_search_nav();
    if (search_.highlights_dirty || nav_job_.active)
      dirty = true;
  }
  if (replace_all_active()) {
    service_replace_all();
    dirty = true;
  }
  // A cut streams into its OWN tab's document: service every tab's queue,
  // so a background tab's finished worker assembles its journal record
  // without waiting for the user to switch back.
  for (const auto &t : tabs_) {
    if (!t->editor.has_pending_edit_job())
      continue;
    t->editor.service_pending_edits();
    const bool done = !t->editor.has_pending_edit_job();
    // The badge and the re-assembled record are the ACTIVE tab's to draw; a
    // background job only needs the redraw once it drains (its toast).
    if (t.get() == &tab() || done)
      dirty = true;
    if (done)
      trim_heap(); // a cut frees gigabytes of rope nodes: return the arena
  }
  // A quit (or quit_forget) asked to wait for a streaming edit/paste or a
  // cut job: retry once everything drained.
  if (quit_after_save_ && !save_ && !any_tab_busy() &&
      !active_streaming_edit()) {
    quit_after_save_ = false;
    if (quit_forget_pending_) {
      quit_forget_pending_ = false;
      discard_all_unsaved();
      quit_requested_ = true;
    } else {
      request_quit();
    }
  }

  // Open-document watching. Native backends are drained every iteration
  // (a non-blocking read); the polling backend's stat sweep runs on the
  // 1 s cadence. App owns the cadence so watcher tests never sleep.
  // The tree-watch reconcile runs first: a directory the user just
  // expanded is registered before this frame's poll can deliver events
  // for it, and it creates the backend for browse-only sessions.
  sync_tree_watches();
  if (watcher_) {
    const std::uint64_t watch_now = history::now_ms();
    if (watcher_->native() || watch_now - last_watch_poll_ms_ >= kWatchPollMs) {
      last_watch_poll_ms_ = watch_now;
      for (const auto &event : watcher_->poll())
        handle_watch_event(event, watch_now);
    }
    // First time the watcher admits it lost fidelity (inotify overflow or a
    // polling fallback): re-read the open file once. A dirty buffer takes
    // the "changed on disk" notice instead (the modified policy decides).
    if (watcher_->degraded() && !watch_degraded_seen_) {
      watch_degraded_seen_ = true;
      if (const std::string active_key = watched_path(); !active_key.empty())
        handle_watch_event({file::Watch_kind::modified, active_key}, watch_now);
    }
    if (watch_events_due(watch_now))
      dirty = true;
  }
  // Git status: install a settled discovery, re-derive the branch label and
  // the tree marks from an installed snapshot, and keep the snapshot fresh
  // while a repository is bound (the status bar and the tree are consumers).
  // The cache's TTL throttles the actual subprocess, so this tick is cheap on
  // an idle repository; only a derived-state change dirties the frame.
  if (git_client_) {
    if (git_client_->poll()) {
      ++git_install_count_;
      static_cast<void>(git_apply_repo());
    }
    if (git_cache_) {
      // A generation bump (bind, invalidate_status/all) may drop the visible
      // snapshot without a poll install; rebuild the derived display so the
      // branch and marks cannot linger stale.
      const std::uint64_t generation = git_cache_->generation();
      if (generation != git_display_generation_) {
        git_display_generation_ = generation;
        git_display_stale_ = true;
      }
      const std::uint64_t installs_before = git_cache_->install_seq();
      if (git_cache_->poll()) {
        ++git_status_settles_;
        git_display_stale_ = true;
        // A settled status read means the worktree was just walked: a file
        // may have been rewritten with no watcher event naming it. Re-check
        // every open document, but only on a REAL install — install_seq
        // bumps only when the snapshot changed, so an identical TTL poll
        // never stats.
        if (git_cache_->install_seq() != installs_before)
          recheck_stale_tabs();
        // An install is the on_git_status point (G-K9): the snapshot is
        // copied and its operation flags filled BEFORE any callback, so the
        // hook carries the same table otter.git.status() would return.
        if (git_cache_->get()) {
          git::Repo_status copy = *git_cache_->get();
          git_fill_operation_flags(copy.branch);
          if (script_ != nullptr)
            script_->emit_git_status(copy);
        }
      }
      if (git_update_display())
        dirty = true;
      if (git_status_wanted())
        static_cast<void>(git_cache_->ensure_fresh());
    }
  }
  // A latched external change on the ACTIVE tab resolves as soon as nothing
  // works on its editor (its own save, an edit job): the switch-in, or the
  // live event, may have found it busy. resolve_external_change keeps the
  // latch while that lasts.
  if (tab().external_change != Tab::External_change::none &&
      resolve_external_change())
    dirty = true;
  // history::now_ms (steady clock), never the SDL tick clock below. Every
  // tab: a background tab's open typing group must reach its WAL too.
  for (const auto &t : tabs_)
    t->editor.flush_idle_history();
  // One honest notice per session: the journal keeps working in memory,
  // but the disk copy stopped at the failure point.
  if (!history_error_noted_ && any_history_broken()) {
    history_error_noted_ = true;
    log_.error("undo history write failed; continuing in memory");
    status_notice_ = "Undo history could not be saved — check disk space";
    dirty = true;
  }
  const std::uint32_t now = sdl::ticks_ms();

  // No timers kill a pending sequence any more: a prefix key has exactly
  // one meaning (binding OR prefix, never both — ruling 4), so there is
  // no ambiguity to resolve by timeout. A pending lives until its next
  // key, an escape, or a mode switch; which-key stays up the whole time.
  (void)now;

  // Background line scan: only after a quiet period and with no multi-key
  // sequence pending (a scan started mid-typing is discarded by the next
  // edit anyway). Merging may discover lines or EOF -> redraw.
  // The scan runs on its own thread and every edit stops it (generation
  // checked merges), so continuous pointer motion must NOT starve it —
  // the old 500 ms-without-events gate meant the index never completed on
  // a busy session and every far jump paid a synchronous full scan.
  const bool idle = pending_keymap() == nullptr && now - last_event_ms_ >= 120;
  for (const auto &t : tabs_)
    if (t->doc.poll_background_scan(idle))
      dirty = true; // a background tab's index builds while the user is away

  // Deferred syntax reparse (see Syntax_engine::kDeferredParseBytes): a large
  // heap document's edit only marks the tree stale, and the one full parse
  // runs when typing pauses. The visible text stays uncolored until then,
  // which is the deliberate trade for keeping a fast typist cheap.
  if (idle && syntax_.stale() && syntax_.service_reparse(tab().doc)) {
    search_.highlights_dirty = true;
    dirty = true;
  }

  const bool want_panel = which_key_enabled_ && pending_keymap() != nullptr &&
                          now - pending_since_ >= which_key_delay_ms_;
  if (want_panel != which_key_visible_) {
    which_key_visible_ = want_panel;
    dirty = true;
  }
  // An index that lands after the popup opened must repopulate the list
  // (the user may have typed while the scan ran). Comparing the published
  // generation is the only cross-thread signal the finder exposes.
  if (fuzzy_ && fuzzy_finder_.index_ready() != fuzzy_->index_seen) {
    fuzzy_->index_seen = fuzzy_finder_.index_ready();
    fuzzy_refilter();
    dirty = true;
  }
  // Poll language servers: diagnostics arriving (or a crashed server)
  // need the next frame. A cross-file jump requested by a response runs
  // here, outside the manager's client iteration.
  if (lsp_.tick())
    dirty = true;
  // otter.git completions dispatch here, on the main thread and BEFORE the
  // script tick: a callback can queue another job, and a lazy plugin the
  // loader drains this frame still exists for the next tick.
  service_git_jobs();
  // Interactive GIT_EDITOR sessions: open the message tab, answer the helper
  // when the tab dies, and drain a settled slot into its Lua callback.
  service_git_editor();
  // The diff split view's pipeline: a settled diff starts the side fetches,
  // a settled side fetch advances the pair build — all on this thread.
  if (service_diff_jobs())
    dirty = true;
  // Resolved merge conflicts stage beside the diff pipeline; a settled
  // `git add` refreshes the status snapshot through mark_dirty().
  if (service_merge_stages())
    dirty = true;
  // The git panel derives its rows from the snapshot on installs only.
  if (service_git_panel_loads())
    dirty = true;
  // The History tab's Log_cache (pages and commit details) drains beside the
  // typed reads; a settled detail opens its pending buffer here.
  if (service_git_panel_history())
    dirty = true;
  if (service_git_stash_patch())
    dirty = true;
  if (git_panel_sync())
    dirty = true;
  // Script engine per-frame tick: the load queue drains, mergeable
  // hooks fire, and (once a second) a memory verdict lands — the first
  // hard one reloads Lua, a second disables it (ruling 10).
  if (script_) {
    // Capture the surfaces a reload would sweep: a reload triggered from
    // Lua (otter.plugin.reload/install/remove/trust_workspace) or the
    // memory hard verdict cannot arm App-side reopen flags itself.
    const std::uint64_t generation = script_->reload_generation();
    const bool manager_open = plugin_view_ != nullptr;
    const std::string manager_selection =
        manager_open ? plugin_selected_id() : std::string{};
    const bool dashboard_open = dashboard_active_;
    script_->tick();
    if (script_->reload_generation() != generation) {
      reload_reopen_manager_ = reload_reopen_manager_ || manager_open;
      reload_reopen_dashboard_ =
          reload_reopen_dashboard_ || dashboard_open;
      if (!manager_selection.empty() && plugin_reselect_id_.empty())
        plugin_reselect_id_ = manager_selection;
    }
    finish_deferred_reload();
  }
  if (lsp_ui_dirty_) {
    lsp_ui_dirty_ = false;
    dirty = true;
  }
  if (pending_jump_) {
    service_pending_jump();
    dirty = true;
  }
  if (references_band_) {
    // Rows enrich a couple per tick (window read + scratch parse each): the
    // list fills in visibly instead of stalling one frame on IO.
    if (!references_band_->pending &&
        references_band_->enrich_cursor < references_band_->refs.size()) {
      enrich_ref_rows(2);
      dirty = true;
    }
    // A pending band dies when its requesting bytes move: the landing will
    // drop (stamp judge), so the strip must not linger.
    if (references_band_->pending &&
        references_band_->revision != tab().doc.revision()) {
      references_close();
      dirty = true;
    }
  }
  // 300 ms of stillness over a new byte asks the server for hover text.
  if (mouse_present_ && !hover_panel_ && !completion_panel_ && !echo_active() &&
      now - last_mouse_move_ms_ >= 300 && mouse_byte_ != last_hover_byte_) {
    last_hover_byte_ = mouse_byte_;
    request_hover_at(mouse_byte_, hover_x_, hover_y_);
  }
  if (tab().id != caret_tab || tab().editor.cursor().byte() != caret_byte) {
    active_editor_view().ensure_caret_visible();
    dirty = true;
  }
  return dirty;
}

script::Result<void> App::load_plugin(const std::string &path) {
  return load_config(path); // the same snapshot/rollback contract
}

script::Result<void> App::load_config(const std::string &path) {
  if (script_ == nullptr || script_->loader() == nullptr)
    return std::unexpected(script::Error{"script engine unavailable", ""});
  auto loaded = script_->loader()->load_file(path);
  if (!loaded)
    log_.warning("config failed, defaults retained: " +
                 script::message(loaded.error()));
  return loaded;
}

void App::request_quit() {
  // A save in flight finishes first; then the normal unsaved guard runs.
  // A pending edit job (huge cut streaming) defers the same way: when it
  // completes, service_timers re-runs request_quit.
  if (save_) {
    quit_after_save_ = true;
    status_notice_ = "Saving... will quit when it finishes";
    return;
  }
  if (any_tab_busy() || active_streaming_edit() || replace_all_active()) {
    quit_after_save_ = true; // reuses the same finish-then-retry hook
    status_notice_ = "Finishing the edit... will quit when it drains";
    return;
  }
  // A script may veto quitting. The hook runs only after the mechanical
  // deferrals above (a half-written buffer is not a policy question) and
  // before the unsaved guard, so a veto is reported even when work is dirty.
  // post_message, not status_notice_: request_quit re-enters from
  // completion paths (service_save/service_timers) where the active tab's
  // status lane may not be the one the user is watching. It intentionally
  // re-fires on those retries — a handler that vetoes again keeps blocking.
  if (emit_script_hook(*this, "on_before_quit")) {
    post_message(Severity::warn, "A script blocked quitting");
    return;
  }
  // data safety first: unsaved work in ANY tab blocks closing until saved
  // (or explicitly discarded via quit_forget; a real Save/Discard/Cancel
  // dialog is a later phase)
  if (any_tab_dirty()) {
    status_notice_ =
        "Unsaved changes — C-x C-s saves; M-x quit_forget discards";
    return;
  }
  quit_requested_ = true;
}

bool App::doc_dirty() {
  // the raw flag says "some edit happened"; the save point says whether
  // undos walked the content back to what is on disk
  return unsaved(tab());
}

Popup_origin popup_origin_at(Popup_anchor anchor, float win_w,
                             float content_bottom, float panel_w,
                             float panel_h) {
  const bool on_left = anchor == Popup_anchor::top_left ||
                       anchor == Popup_anchor::center_left ||
                       anchor == Popup_anchor::bottom_left;
  const bool on_right = anchor == Popup_anchor::top_right ||
                        anchor == Popup_anchor::center_right ||
                        anchor == Popup_anchor::bottom_right;
  const bool on_bottom = anchor == Popup_anchor::bottom_left ||
                         anchor == Popup_anchor::bottom_center ||
                         anchor == Popup_anchor::bottom_right;

  Popup_origin origin;
  origin.x = (win_w - panel_w) / 2.0f; // centred column by default
  if (on_left)
    origin.x = kMargin;
  else if (on_right)
    origin.x = win_w - panel_w - kMargin;
  origin.x = std::clamp(origin.x, kMargin,
                        std::max(kMargin, win_w - panel_w - kMargin));

  origin.y = kOverlayTop; // the palette's historical top offset
  if (anchor == Popup_anchor::center || anchor == Popup_anchor::center_left ||
      anchor == Popup_anchor::center_right)
    origin.y = (content_bottom - panel_h) / 2.0f;
  else if (on_bottom)
    origin.y = content_bottom - panel_h - 4.0f; // just above the status bar
  origin.y = std::max(kOverlayTop, origin.y);
  return origin;
}


// True when `what` may not run because a frame is drawing: the render
// loops hold raw pane/tab pointers, so render-phase Lua must not mutate
// the pane set. Sets the status notice and returns true; callers return.
bool App::blocked_in_render(const char *what) {
  if (!render_phase_)
    return false;
  status_notice_ = std::string("Cannot ") + what +
                   " while the frame is drawing";
  return true;
}

} // namespace otter::app
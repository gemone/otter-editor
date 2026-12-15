#include "app/app.h"
#include "app/progress.h"
#include "app/session.h"
#include "document/property.h"
#include "editor/wrap.h"
#include "file/file.h"
#include "file/operations.h"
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
#include "platform/path.h"
#include "platform/heap.h"
#include "platform/mmap.h"
#include "platform/uri.h"
#include "render/render.h"
#include "render/svg.h"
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

Session_layout session_layout_of(const ui::Layout_node &node) {
  Session_layout out;
  out.weight = node.weight();
  if (node.is_leaf()) {
    out.kind = Session_layout::Kind::leaf;
    out.panel_id = node.panel_id();
    return out;
  }
  out.kind = Session_layout::Kind::split;
  out.direction =
      node.direction() == ui::Split_direction::row ? "row" : "column";
  for (const ui::Layout_node &child : node.children()) {
    // The git panel is created lazily and re-docked from its config, so no
    // restore can ever satisfy a leaf naming it: apply_session_data's
    // valid_layout rejects a leaf with no registered panel, and one rejected
    // leaf invalidates the WHOLE tree — every saved pane would collapse into
    // the primary column. Save the tree without it.
    if (child.is_leaf() && child.panel_id() == "git")
      continue;
    out.children.push_back(session_layout_of(child));
  }
  // Dropping the leaf can leave a one-child split behind; promote the survivor
  // so the written tree still satisfies the two-children split rule.
  if (out.children.size() == 1)
    return out.children.front();
  return out;
}

} // namespace

void App::note_history_error(const std::optional<history::Error> &error) {
  if (!error)
    return;
  // editing still works, only persistence is lost
  log_.warning("undo history unavailable: " + history::message(*error));
  status_notice_ = error->code == history::Error_code::locked
                       ? "Undo history in use by another instance"
                       : "Undo history unavailable — see log";
}

void App::flush_linear_history() {
  // A read-only instance owns none of the shared stores: navigation,
  // recent files and the command/search histories stay as loaded.
  if (read_only_)
    return;
  linear_history_throttle_.commit(history::now_ms());
  history::save_navigation(nav_, history::navigation_path());
  history::save_recency(recent_, history::recent_path());
  history::save_recency(command_history_, history::command_path());
  history::save_recency(search_history_, history::search_path());
  history::save_recency(replace_history_, history::replace_path());
}

void App::load_linear_history() {
  if (linear_history_loaded_)
    return;
  linear_history_loaded_ = true;
  // Merge, not replace: load_file for the startup document runs BEFORE this
  // (its recency touch is in memory but, with debounced writes, not yet on
  // disk). Disk entries are the older half; in-memory entries are re-touched
  // on top in order, so the session's own opens stay the newest.
  const auto merge_recency = [](auto &live, const std::string &path) {
    using Log = std::decay_t<decltype(live)>;
    using Item = typename Log::value_type;
    Log disk;
    history::load_recency(disk, path);
    for (const Item &item : live.items())
      disk.touch(item);
    live.restore(disk.items());
  };
  merge_recency(recent_, history::recent_path());
  merge_recency(command_history_, history::command_path());
  merge_recency(search_history_, history::search_path());
  merge_recency(replace_history_, history::replace_path());

  // The navigation timeline is session state, not a recency list: only the
  // persisted one exists at startup, so a restore (not a merge) is right.
  history::load_navigation(nav_, history::navigation_path());
}

// The session file is small (one row per open tab), so the close/quit-time
// write is sync on the UI thread (a close must not lose its row if the
// process dies before the next 1 s tick); the throttle keeps the churn
// paths (open/switch) off the hot path.
bool App::save_session() {
  if (!session_enabled_)
    return false;
  const bool written = write_session_file(history::now_ms());
  // The saved hook rides the IMMEDIATE saves only: the service tick's
  // throttled flush calls write_session_file silently, so a one-second
  // save does not run scripts once per flush.
  if (written)
    static_cast<void>(
        emit_script_hook(*this, "on_session_saved", session_file_path()));
  return written;
}

bool App::write_session_file(std::uint64_t now_ms) {
  // Two gates, both "the file's content must not be a lie": the dashboard
  // has no workspace engaged (a quit flush would stamp the dashboard leaf
  // into the startup root's session file), and the resume teardown's closes
  // each flush the session — mid-resume flushes would clobber the very file
  // being applied (and an aborted resume would leave it wrecked). A
  // read-only instance (another instance holds the workspace lock) never
  // writes the shared file at all.
  if (dashboard_active_ || restoring_session_ || read_only_)
    return false;
  Session_data data;
  data.workspace_root = workspace_root_string();
  data.focused_pane =
      focused_editor_pane() != nullptr ? focused_editor_pane()->id : "editor";
  data.layout = session_layout_of(panel_layout_);
  for (const auto &pane : editor_panes_) {
    Session_pane saved;
    saved.id = pane->id;
    // The saved index names the ROWS below, not the live tab list: a
    // skipped tab (a generated read-only buffer, a clean untitled) shifts
    // every later row. Track the active tab's row while the rows are
    // built; a skipped ACTIVE tab points at the nearest preceding row
    // (restore clamps the rest).
    saved.active_tab = 0;
    for (std::size_t index = 0; index < pane->tabs.size(); ++index) {
      Tab *t = pane->tabs[index];
      const bool active = index == pane->tabs.active;
      // An interactive GIT_EDITOR message tab is a temporary session buffer:
      // never persist it (reopening message.txt would resurrect a dead job).
      if (is_git_editor_tab(t->id)) {
        if (active && !saved.tabs.empty())
          saved.active_tab = saved.tabs.size() - 1;
        continue;
      }
      // A generated buffer is not restorable by path: it carries no path to
      // reopen and a synthetic title is not a location. Never persist it
      // (not even as a placeholder row).
      if (t->editor.read_only()) {
        if (active && !saved.tabs.empty())
          saved.active_tab = saved.tabs.size() - 1;
        continue;
      }
      // A clean untitled tab carries nothing restorable: no path to reopen,
      // and buffer content was never persisted — its row would only
      // resurrect an empty Untitled on every relaunch (and each relaunch
      // re-saves it, so a fresh start could never shake it). A dirty
      // untitled keeps its row: it restores as a fresh placeholder, same as
      // a hand-edited empty-path row.
      if (t->session.path().empty() && !unsaved(*t)) {
        if (active && !saved.tabs.empty())
          saved.active_tab = saved.tabs.size() - 1;
        continue;
      }
      if (active)
        saved.active_tab = saved.tabs.size();
      Session_tab entry;
      entry.path = t->session.path(); // empty = untitled (restored fresh)
      const editor::Cursor &caret = t->editor.cursor(pane->view_slot);
      entry.cursor.byte_offset = caret.byte();
      entry.cursor.line = static_cast<std::uint32_t>(caret.line(t->doc));
      entry.cursor.char_col =
          static_cast<std::uint32_t>(caret.char_col(t->doc));
      const auto selections = t->editor.selections(pane->view_slot);
      if (!selections.empty() && !selections.front().empty(t->doc)) {
        entry.has_selection = true;
        const auto [first, second] = selections.front().range(t->doc);
        entry.sel_start = first;
        entry.sel_end = second;
      }
      // The live anchor for the pane's shown tab; a background tab in this
      // pane has its parked anchor in scroll_by_tab.
      if (pane->tab() == t) {
        entry.scroll_line = pane->view->scroll_anchor().line;
      } else if (auto it = pane->scroll_by_tab.find(t->id);
                 it != pane->scroll_by_tab.end()) {
        entry.scroll_line = it->second.line;
      }
      saved.tabs.push_back(std::move(entry));
    }
    data.panes.push_back(std::move(saved));
  }
  const std::string file = session_file_path();
  if (file.empty()) {
    log_.warning("session: nowhere to write (no config dir)");
    return false;
  }
  if (auto written = file::write_state_file(file, serialize_session(data));
      !written) {
    log_.warning("session: cannot save: " + file::message(written.error()));
    return false;
  }
  session_throttle_.commit(now_ms);
  return true;
}

// Pass 1 opens only; pass 2 applies cursor/selection/scroll. The split is
// the park hazard: every open parks the previously active tab and the park
// writes the view's fresh anchor into its Tab::scroll, so no per-tab value
// survives an earlier application — apply only after all opens have run.
// Restore is called from main() right after construction (why not the
// constructor: see the constructor comment); missing files are skipped
// (with a log); per-tab values are clamped, never trusted. Returns the
// restored tab count (0 on every early return and when no row produced a
// tab — see app.h).
std::size_t App::restore_session() {
  if (blocked_in_render("restore a session"))
    return 0;
  if (!session_enabled_)
    return 0;
  const std::string file = session_file_path();
  if (file.empty())
    return 0; // no session yet: a quiet fresh start
  auto text = file::read_all(file);
  if (!text)
    return 0;
  const auto data = parse_session(*text);
  if (!data) {
    log_.warning("session: corrupt or truncated; starting fresh");
    return 0;
  }
  if (data->version != 3) {
    // Only the v3 format restores: a v1/v2 file logs once and starts
    // fresh (compatibility was waived when v3 shipped with stage 16; the
    // hand-written-session tests all speak v3).
    log_.warning("session: old format (v" + std::to_string(data->version) +
                 "); starting fresh");
    return 0;
  }
  return apply_session_data(*data);
}

// The apply half of restore: assumes the FRESH constructor state (one
// primary pane with its seed tab, no extra panes) and applies the session's
// panes, layout, tabs and per-tab state. Shared by the startup restore and
// the dashboard's in-place workspace restore, which tears the live state
// down to that same fresh state first. The invalid-layout fallback resets
// to the default tree rather than keeping the current one: on the dashboard
// the current tree is the dashboard leaf, and a bad file must not strand it.
std::size_t App::apply_session_data(const Session_data &session) {
  restoring_session_ = true;

  // ---- resolve (once): which saved pane lands on which live pane ----
  // Every later pass reads this mapping instead of re-resolving ids.
  std::unordered_map<std::string, Editor_pane *> pane_by_id;
  pane_by_id[primary_pane().id] = &primary_pane();
  std::unordered_set<std::string> placeable{primary_pane().id};
  for (const Session_pane &saved : session.panes)
    if (!saved.id.empty() && saved.id.rfind("editor-", 0) == 0)
      placeable.insert(saved.id);
  const std::function<bool(const Session_layout &)> valid_layout =
      [&](const Session_layout &node) {
        if (node.kind == Session_layout::Kind::leaf)
          // Built-in panels (files/terminal/output) already exist in the
          // fresh app; editor- panes are validated against the file's own
          // list.
          return !node.panel_id.empty() &&
                 (placeable.count(node.panel_id) != 0 ||
                  focus_manager_.find(node.panel_id) != nullptr);
        if (node.children.size() < 2)
          return false;
        for (const Session_layout &child : node.children)
          if (!valid_layout(child))
            return false;
        return true;
      };
  const bool layout_ok = valid_layout(session.layout);

  // Recreate the extra editor panes (slots from the free list; at startup
  // it is empty, so the ids are the fresh sequential ones).
  std::uint32_t max_serial = 1;
  if (layout_ok) {
    for (const Session_pane &saved : session.panes) {
      if (saved.id.empty() || pane_by_id.count(saved.id) != 0)
        continue;
      if (saved.id.rfind("editor-", 0) != 0)
        continue;
      if (Editor_pane *created =
              create_editor_pane(saved.id, allocate_pane_view_slot()))
        pane_by_id[saved.id] = created;
      try {
        max_serial = std::max(max_serial, static_cast<std::uint32_t>(
                                              std::stoul(saved.id.substr(7))));
      } catch (const std::exception &) {
      }
    }
  }
  next_editor_pane_serial_ = std::max(next_editor_pane_serial_, max_serial + 1);

  // Apply the panel layout (validated above; every leaf names a pane that
  // now exists). An invalid tree degrades to the single-pane layout: every
  // row lands in the primary pane, visible and accounted for.
  if (layout_ok) {
    const std::function<ui::Layout_node(const Session_layout &)> convert =
        [&](const Session_layout &node) {
          if (node.kind == Session_layout::Kind::leaf)
            return ui::Layout_node::leaf(node.panel_id, node.weight);
          std::vector<ui::Layout_node> children;
          children.reserve(node.children.size());
          for (const Session_layout &child : node.children)
            children.push_back(convert(child));
          ui::Layout_node out = ui::Layout_node::split(
              node.direction == "column" ? ui::Split_direction::column
                                         : ui::Split_direction::row,
              std::move(children));
          out.set_weight(node.weight);
          return out;
        };
    set_panel_layout(convert(session.layout));
  } else {
    // A bad tree must not strand the current one (on the dashboard the
    // current tree is the dashboard leaf): fall back to the default
    // layout. At startup the current tree IS the default, so the fallback
    // is identical there — behavior-preserving for the startup path.
    set_panel_layout(make_default_panel_layout());
  }

  struct Resolved {
    Editor_pane *pane;
    const Session_pane *saved;
  };
  std::vector<Resolved> resolved;
  std::unordered_set<std::string> seen;
  for (const Session_pane &saved : session.panes) {
    if (saved.id.empty() || !seen.insert(saved.id).second)
      continue; // duplicate id in the file: the first row wins
    const auto found = pane_by_id.find(saved.id);
    // A pane the layout could not host restores into the primary pane:
    // its tabs must be visible, not silent invisible leftovers.
    resolved.push_back({found != pane_by_id.end() ? found->second
                                                  : &primary_pane(),
                        &saved});
  }

  // ---- per resolved pane: open the rows, then apply the saved state ----
  for (const Resolved &r : resolved) {
    Editor_pane *pane = r.pane;
    const Session_pane &saved = *r.saved;
    focus_manager_.set_focus(pane->id);
    if (pane->tabs.empty())
      open_fresh_tab(Tab_origin::restore);
    Tab *seed = pane->tabs.empty() ? nullptr : pane->tabs.front();
    if (seed == nullptr || seed->session.has_path()) {
      open_fresh_tab(Tab_origin::restore);
      seed = pane->tabs.back();
    }
    bool seed_consumed = false;
    // The tab each row landed on (parallel to saved.tabs); the state pass
    // below addresses rows by this mapping instead of re-matching paths.
    std::vector<Tab *> row_tabs;
    row_tabs.reserve(saved.tabs.size());
    for (const Session_tab &row : saved.tabs) {
      if (row.path.empty()) {
        if (!seed_consumed && seed != nullptr && !seed->session.has_path()) {
          seed->restored_placeholder = true; // the seed IS this row
          row_tabs.push_back(seed);
          seed_consumed = true;
        } else {
          open_fresh_tab(Tab_origin::restore);
          if (!pane->tabs.empty()) {
            pane->tabs.back()->restored_placeholder = true;
            row_tabs.push_back(pane->tabs.back());
          } else {
            row_tabs.push_back(nullptr);
          }
        }
        continue;
      }
      std::error_code ec;
      if (!std::filesystem::exists(platform::path_from_utf8(row.path), ec)) {
        log_.info("session: missing, skipped: " + row.path);
        row_tabs.push_back(nullptr);
        continue;
      }
      if (!load_file(row.path)) {
        row_tabs.push_back(nullptr);
        continue;
      }
      if (seed != nullptr && seed->session.has_path())
        seed_consumed = true; // open_tab replaced the clean placeholder
      row_tabs.push_back(find_tab_by_path(row.path));
    }
    if (seed != nullptr && !seed_consumed && !seed->session.has_path() &&
        pane->tabs.size() > 1 && !unsaved(*seed)) {
      pane->tabs.erase_ptr(seed);
      // Drop the synthetic placeholder this pane no longer needs;
      // destroy_tab_entry carries the full close-side cleanup (parse
      // cache, LSP document state, syntax anchors, parked anchors).
      destroy_tab_entry(*seed, /*record_recently_closed=*/false,
                        /*close_live_parse=*/true, /*remove_registry=*/true);
    }
    // The saved index names the session's tab list, which never contains
    // the synthetic seed: apply it AFTER the drop.
    if (!pane->tabs.empty())
      pane->tabs.active = std::min(saved.active_tab, pane->tabs.size() - 1);

    // Saved view state per row: cursor, selection, scroll (byte authority;
    // clamp everything). Degraded rows live in the primary pane where the
    // open pass put their buffers.
    for (std::size_t i = 0; i < saved.tabs.size(); ++i) {
      Tab *match = row_tabs[i];
      if (match == nullptr)
        continue;
      match->editor.ensure_view(pane->view_slot);
      match->editor.set_active_view(pane->view_slot);
      const std::size_t length = match->doc.byte_length();
      const std::size_t byte = static_cast<std::size_t>(std::min(
          saved.tabs[i].cursor.byte_offset,
          static_cast<std::uint64_t>(length)));
      static_cast<void>(match->editor.select_range(byte, byte));
      if (saved.tabs[i].has_selection) {
        const std::size_t start = static_cast<std::size_t>(std::min(
            saved.tabs[i].sel_start,
            static_cast<std::uint64_t>(length)));
        const std::size_t end = static_cast<std::size_t>(std::min(
            saved.tabs[i].sel_end,
            static_cast<std::uint64_t>(length)));
        if (start <= end)
          static_cast<void>(match->editor.select_range(start, end));
      }
      const std::size_t line = static_cast<std::size_t>(
          std::min(saved.tabs[i].scroll_line,
                   static_cast<std::uint64_t>(match->doc.known_line_count() - 1)));
      pane->scroll_by_tab[match->id] = editor::Visual_row{line, 0};
    }
  }

  // ---- finalize: placeholders end, focus, rebind, report ----
  for (const auto &tab : tabs_)
    tab->restored_placeholder = false;
  Editor_pane *focus = nullptr;
  if (auto it = pane_by_id.find(session.focused_pane); it != pane_by_id.end())
    focus = it->second;
  if (focus == nullptr)
    focus = &primary_pane();
  focus_manager_.set_focus(focus->id);
  restoring_session_ = false;
  // Restored anchors must land even though the passes above already
  // attached every pane (is_bound_to would otherwise skip the rebind
  // and keep the pre-restore scroll).
  rebind_editor_panes(/*force=*/true);
  rebind_active_surfaces();
  session_throttle_ = {};
  static_cast<void>(
      emit_script_hook(*this, "on_session_restored", tabs_.size()));
  return tabs_.size();
}

// The startup dashboard: every launch lands here instead of auto-restoring
// the workspace's session — resume is explicit (pick a workspace from the
// list). OTTER_NO_DASHBOARD and an argv file give the old startup (default
// layout, no restore either way); the panel registers lazily so the default
// path stays byte-identical for the suites.
void App::enter_dashboard(bool argv_file) {
  if (!session_enabled_ || argv_file)
    return;
  const auto no_dashboard = platform::env_var("OTTER_NO_DASHBOARD");
  if (no_dashboard && !no_dashboard->empty())
    return;
  if (!create_panel("dashboard", "dashboard"))
    return;
  set_panel_layout(ui::Layout_node::leaf("dashboard", 1.0f));
  static_cast<void>(focus_manager_.set_focus("dashboard"));
  dashboard_active_ = true;
  rebuild_dashboard_rows();
  load_dashboard_logo();
}

// The welcome logo: OTTER_RESOURCE_DIR first (the install-root contract),
// then the executable dir beside the themes. Missing is fine — the view
// keeps the plain title.
void App::load_dashboard_logo() {
  if (dashboard_ == nullptr)
    return;
  std::optional<std::filesystem::path> logo;
  if (const auto root = platform::env_var("OTTER_RESOURCE_DIR");
      root && !root->empty()) {
    const std::filesystem::path candidate =
        platform::path_from_utf8(*root) / "logo.svg";
    std::error_code ec;
    if (std::filesystem::exists(candidate, ec))
      logo = candidate;
  }
  if (!logo) {
    if (const auto dir = platform::executable_dir(); !dir.empty()) {
      const std::filesystem::path candidate = dir / "logo.svg";
      std::error_code ec;
      if (std::filesystem::exists(candidate, ec))
        logo = candidate;
    }
  }
  if (!logo)
    return;
  if (const auto text = file::read_all(logo->string()))
    if (const auto image = render::rasterize_svg(*text, 96.0f))
      dashboard_->set_logo(*image);
}

// The resume list: workspace sessions newest-first, then recency and the
// fixed rows. Section headers are action<0 rows the view paints dim and
// never selects; activation routes by action id (see dashboard_activate_row).
void App::rebuild_dashboard_rows() {
  if (dashboard_ == nullptr)
    return;
  std::vector<ui::Dashboard_view::Row> rows;
  auto header = [](const char *text) {
    ui::Dashboard_view::Row row;
    row.label = text;
    return row;
  };
  rows.push_back(header("Workspaces"));
  const auto sessions = enumerate_workspace_sessions();
  const std::uint64_t now = history::now_ms();
  for (const auto &session : sessions) {
    ui::Dashboard_view::Row row;
    row.label = session.root;
    const std::uint64_t age = now > session.mtime_ms ? now - session.mtime_ms : 0;
    std::string age_text = "now";
    if (age >= 86'400'000)
      age_text = std::to_string(age / 86'400'000) + "d ago";
    else if (age >= 3'600'000)
      age_text = std::to_string(age / 3'600'000) + "h ago";
    else if (age >= 60'000)
      age_text = std::to_string(age / 60'000) + "m ago";
    row.detail = std::to_string(session.tab_count) +
                 (session.tab_count == 1 ? " tab, " : " tabs, ") + age_text;
    row.action = 0;
    row.payload = session.path;
    rows.push_back(std::move(row));
  }
  rows.push_back(header("Recent files"));
  std::size_t shown = 0;
  for (const auto &item : recent_files().items()) {
    if (shown >= 6)
      break;
    ui::Dashboard_view::Row row;
    row.label = item.path;
    row.action = 1;
    row.payload = item.path;
    rows.push_back(std::move(row));
    ++shown;
  }
  rows.push_back(header("Configuration"));
  ui::Dashboard_view::Row config;
  config.label = "Open user config (init.lua)";
  config.action = 2;
  rows.push_back(std::move(config));
  ui::Dashboard_view::Row folder;
  folder.label = "Open folder... (pick any directory as the workspace)";
  folder.action = 3;
  rows.push_back(std::move(folder));
  ui::Dashboard_view::Row plugins;
  plugins.label = "Manage plugins...";
  plugins.detail = "enable, disable, trust workspace";
  plugins.action = 4;
  rows.push_back(std::move(plugins));
  dashboard_->set_rows(std::move(rows));
  dashboard_->set_title("Otter", "enter open, up/down move, j/k");
}

// The row vocabulary: 0 = workspace resume (payload = session file), 1 =
// recent file, 2 = user config. Header rows never reach here.
void App::dashboard_activate_row(const ui::Dashboard_view::Row &row) {
  switch (row.action) {
  case 0:
    static_cast<void>(apply_workspace_session(row.payload));
    return;
  case 1:
    exit_dashboard_to_default();
    static_cast<void>(open_path(row.payload));
    return;
  case 2: {
    exit_dashboard_to_default();
    std::string config;
    if (script_ != nullptr && script_->loader() != nullptr)
      config = script_->loader()->user_config_path();
    if (config.empty())
      config =
          platform::path_to_utf8(platform::config_dir() / "init.lua");
    static_cast<void>(open_path(config));
    return;
  }
  case 3:
    // The directory picker is the existing C-x C-p browser flow: leave the
    // dashboard for the default startup, then hand control to the browser.
    exit_dashboard_to_default();
    workspace_switch();
    return;
  case 4:
    // The plugin manager replaces the dashboard as the whole window; its
    // close command restores the default layout.
    exit_dashboard_to_default();
    open_plugin_manager();
    return;
  default:
    return;
  }
}

// Leaving the dashboard without a resume: the startup workspace engages
// with the default layout (a session resume keeps the file's own layout
// and sets its own notices).
void App::exit_dashboard_to_default() {
  if (!dashboard_active_)
    return;
  dashboard_active_ = false;
  reload_reopen_dashboard_ = false; // an explicit exit wins over a reopen
  set_panel_layout(make_default_panel_layout());
  static_cast<void>(focus_manager_.set_focus(primary_pane().id));
}

// The dashboard's in-place resume: any workspace's session file, applied in
// place. The apply passes assume the fresh constructor shape, so the live
// state tears down first — through the public close seam so hooks and
// per-tab cleanup fire, and a hook veto aborts with a notice. Unsaved work
// blocks behind a modal decision (the resume closes every tab; the discard
// path is an explicit card choice, never silent), busy tabs refuse, and
// session writes are suppressed for the whole batch (mid-resume closes
// would clobber the file being applied).
bool App::apply_workspace_session(const std::string &session_path) {
  if (blocked_in_render("apply a workspace session"))
    return false;
  auto text = file::read_all(session_path);
  if (!text) {
    status_notice_ = "Cannot read the session file";
    return false;
  }
  const auto data = parse_session(*text);
  if (!data || data->version != 3 || data->workspace_root.empty()) {
    status_notice_ = "Corrupt session file — not restored";
    return false;
  }
  std::error_code ec;
  if (!std::filesystem::is_directory(data->workspace_root, ec)) {
    status_notice_ = "Workspace folder is gone";
    return false;
  }
  if (any_tab_busy()) {
    status_notice_ = "A save or job is in flight — retry in a moment";
    return false;
  }
  if (any_tab_dirty()) {
    open_action_popup(
        "Resume workspace", "Open tabs have unsaved changes.",
        {Popup_action{"Discard and resume",
                      [this, session_path] {
                        discard_all_unsaved();
                        static_cast<void>(apply_workspace_session(session_path));
                      }},
         Popup_action{"Cancel", [] {}}},
        Severity::warn);
    return false;
  }
  // Silent batch: no opened-hook flood, no recency writes, and — the
  // load-bearing part — no session WRITES: mid-resume closes each flush
  // the session, and flushing while applying would clobber the very file
  // being applied (an aborted resume would leave it wrecked).
  restoring_session_ = true;
  if (!teardown_to_fresh_state()) {
    restoring_session_ = false;
    status_notice_ = "Tab close vetoed — workspace not switched";
    return false;
  }
  if (!set_workspace(data->workspace_root)) {
    restoring_session_ = false;
    status_notice_ = "Workspace folder is gone";
    return false;
  }
  // Cleared before the seed loads: the resume is a content action that
  // leaves the dashboard, and every load_file during the apply then sees a
  // plain editor startup instead of re-entering the exit seam mid-batch
  // (session writes stay suppressed by restoring_session_ regardless).
  dashboard_active_ = false;
  const std::size_t restored = apply_session_data(*data);
  status_notice_ =
      "Workspace resumed (" + std::to_string(restored) + " tabs)";
  return true;
}

// A named seam rather than a bare flag write at every call site: the
// per-tab state stage (F5) hooks the same dirty mark, so each site stays
// one call instead of one inline flag assignment.
void App::note_session_change() { session_throttle_.mark(); }

// The clock comes in as a parameter so tests drive the throttle without
// sleeps; the stamp the flush commits is the same injected value (see
// write_session_file).
bool App::service_session_save(std::uint64_t now_ms) {
  if (!session_throttle_.due(now_ms, 1000))
    return false;
  return write_session_file(now_ms);
}

std::string App::session_file_path() const {
  // workspace_start() falls back to the cwd when the constructor left the
  // workspace unset, so the key is never an accidental empty string.
  return session_file_for_root(path_string(workspace_start()).value_or(""));
}

bool App::clear_session() {
  // Gated like every session entry point: with the feature off there is
  // no file anywhere, so there is nothing to clear and nothing to report.
  if (!session_enabled_)
    return false;
  const std::string file = session_file_path();
  if (file.empty())
    return false;
  std::error_code ec;
  std::filesystem::remove(file, ec);
  // "Gone" includes "never existed": remove() of a missing file is not an
  // error, and the caller only needs the post-condition.
  return !ec;
}

std::string App::canon_path_or_same(const std::string &path) {
  try {
    return platform::path_to_utf8(
        platform::canon_or_same(platform::path_from_utf8(path)));
  } catch (const std::exception &) {
    return path; // keep the raw spelling; the history is best-effort
  }
}

void App::note_recent_file(const std::string &path) {
  // The restore's opens are not user activity: without this, every launch
  // floods recent.json (and its recency order) with the restored files.
  if (restoring_session_)
    return;
  std::string stored = canon_path_or_same(path);
  const std::int64_t now = static_cast<std::int64_t>(history::now_ms() / 1000);
  recent_.touch(history::RecentFile{std::move(stored), now});
  linear_history_throttle_.mark();
}

void App::clear_navigation_history() {
  nav_.clear();
  linear_history_throttle_.mark();
}

void App::clear_recent_files() {
  recent_.clear();
  linear_history_throttle_.mark();
}

void App::clear_command_history() {
  command_history_.clear();
  linear_history_throttle_.mark();
}

void App::set_navigation_max_size(std::size_t size) {
  nav_.set_max_size(size);
  linear_history_throttle_.mark();
}

void App::set_recent_max_size(std::size_t size) {
  recent_.set_max_size(size);
  linear_history_throttle_.mark();
}

void App::set_command_max_size(std::size_t size) {
  command_history_.set_max_size(size);
  linear_history_throttle_.mark();
}

void App::set_search_timeout_ms(std::uint32_t milliseconds) {
  search_.timeout_ms = std::clamp<std::uint32_t>(milliseconds, 1, 10000);
}

void App::set_regex_search(bool enabled) {
  if (search_.regex == enabled)
    return;
  search_.regex = enabled;
  if (search_.query) {
    cancel_replace_all(); // a queued/streaming job used the old engine
    restart_search_scan();
    search_jump_pending_ = true;
  }
}

void App::clear_search_history() {
  search_history_.clear();
  linear_history_throttle_.mark();
}

void App::clear_replace_history() {
  replace_history_.clear();
  linear_history_throttle_.mark();
}

void App::set_search_max_size(std::size_t size) {
  search_history_.set_max_size(size);
  linear_history_throttle_.mark();
}

void App::set_replace_max_size(std::size_t size) {
  replace_history_.set_max_size(size);
  linear_history_throttle_.mark();
}

// Switch to the most recent OTHER file (D2 lift of the open_recent
// command's lambda): skip the current path, skip vanished entries, stop
// when an existing entry is refused (its own notice explains why).
void App::open_recent_other() {
  const std::string current = canon_path_or_same(tab().session.path());
  std::error_code exists_ec;
  bool attempted = false;
  for (std::size_t i = 0; i < recent_.size(); ++i) {
    const history::RecentFile *entry = recent_.from_end(i);
    if (!current.empty() && entry->path == current)
      continue;
    if (!std::filesystem::exists(entry->path, exists_ec) || exists_ec)
      continue; // vanished entry: try the next one
    // Copy before opening: a successful open touches the log (moves
    // the entry), which invalidates `entry`.
    const std::string candidate = entry->path;
    attempted = true;
    if (open_path(candidate))
      return;
    break;
  }
  if (!attempted)
    status_notice_ = "No other recent file";
}

bool App::open_recent(std::size_t index) {
  const history::RecentFile *entry = recent_.from_end(index);
  return entry != nullptr && open_path(entry->path);
}

} // namespace otter::app
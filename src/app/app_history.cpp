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
#include "platform/heap.h"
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
  for (const ui::Layout_node &child : node.children())
    out.children.push_back(session_layout_of(child));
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
  Session_data data;
  data.workspace_root = workspace_root_string();
  data.focused_pane =
      focused_editor_pane() != nullptr ? focused_editor_pane()->id : "editor";
  data.layout = session_layout_of(panel_layout_);
  for (const auto &pane : editor_panes_) {
    Session_pane saved;
    saved.id = pane->id;
    saved.active_tab = pane->active_tab;
    for (Tab *t : pane->tabs) {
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
  if (render_phase_) {
    status_notice_ = "Cannot restore a session while the frame is drawing";
    return 0;
  }
  if (render_phase_) {
    status_notice_ = "Cannot restore a session while the frame is drawing";
    return 0;
  }
  if (render_phase_) {
    status_notice_ = "Cannot restore a session while the frame is drawing";
    return 0;
  }
  if (render_phase_) {
    status_notice_ = "Cannot restore a session while the frame is drawing";
    return 0;
  }
  if (render_phase_) {
    status_notice_ = "Cannot restore a session while the frame is drawing";
    return 0;
  }
  if (render_phase_) {
    status_notice_ = "Cannot restore a session while the frame is drawing";
    return 0;
  }
  if (render_phase_) {
    status_notice_ = "Cannot restore a session while the frame is drawing";
    return 0;
  }
  if (render_phase_) {
    status_notice_ = "Cannot restore a session while the frame is drawing";
    return 0;
  }
  if (render_phase_) {
    status_notice_ = "Cannot restore a session while the frame is drawing";
    return 0;
  }
  if (render_phase_) {
    status_notice_ = "Cannot restore a session while the frame is drawing";
    return 0;
  }
  if (!session_enabled_)
    return 0;
  const std::string file = session_file_path();
  if (file.empty())
    return 0;
  auto text = file::read_all(file);
  if (!text)
    return 0; // no session yet: a quiet fresh start
  const auto data = parse_session(*text);
  if (!data) {
    log_.warning("session: corrupt or truncated; starting fresh");
    return 0;
  }
  if (data->version == 3) {
    restoring_session_ = true;
    // 1. Validate the saved layout BEFORE recreating any pane: every leaf
    // must name the primary or an editor- pane the file lists. An invalid
    // tree degrades to a single-pane restore (every row lands in the
    // primary) instead of leaving invisible, unplaceable leftovers.
    std::unordered_map<std::string, Editor_pane *> pane_by_id;
    pane_by_id[primary_pane().id] = &primary_pane();
    std::unordered_set<std::string> placeable{primary_pane().id};
    for (const Session_pane &saved : data->panes)
      if (!saved.id.empty() && saved.id.rfind("editor-", 0) == 0)
        placeable.insert(saved.id);
    const std::function<bool(const Session_layout &)> valid_layout =
        [&](const Session_layout &node) {
          if (node.kind == Session_layout::Kind::leaf)
            // Built-in panels (files/terminal/output) already exist in the
            // fresh app; editor- panes are validated against the file's
            // own list.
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
    const bool layout_ok = valid_layout(data->layout);
    std::uint32_t max_serial = 1;
    if (layout_ok) {
      // 2. Recreate the extra editor panes (slots from the free list; at
      // startup it is empty, so the ids are the fresh sequential ones).
      for (const Session_pane &saved : data->panes) {
        if (saved.id.empty() || pane_by_id.count(saved.id) != 0)
          continue;
        if (saved.id.rfind("editor-", 0) != 0)
          continue;
        if (Editor_pane *created =
                create_editor_pane(saved.id, allocate_pane_view_slot()))
          pane_by_id[saved.id] = created;
        try {
          max_serial = std::max(
              max_serial,
              static_cast<std::uint32_t>(std::stoul(saved.id.substr(7))));
        } catch (const std::exception &) {
        }
      }
    }
    next_editor_pane_serial_ =
        std::max(next_editor_pane_serial_, max_serial + 1);

    // 2b. Apply the panel layout (validated above; every leaf names a pane
    // that now exists).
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
      panel_layout_ = convert(data->layout);
      layout_dirty_ = true;
      recompute_layout_rects();
    }

    // 3. Open each pane's tabs. A clean untitled seed is kept so open_tab's
    // placeholder rule can replace it; an unused seed is dropped afterwards
    // (a first path already open in another pane appends a second view and
    // leaves the seed behind).
    std::unordered_set<std::string> consumed_rows;
    for (const Session_pane &saved : data->panes) {
      if (saved.id.empty() || !consumed_rows.insert(saved.id).second)
        continue; // duplicate id in the file: the first row wins
      auto found = pane_by_id.find(saved.id);
      // A pane the layout could not host restores into the primary pane:
      // its tabs must be visible, not silent invisible leftovers.
      Editor_pane *pane =
          found != pane_by_id.end() ? found->second : &primary_pane();
      focus_manager_.set_focus(pane->id);
      if (pane->tabs.empty())
        open_fresh_tab(Tab_origin::restore);
      Tab *seed = pane->tabs.empty() ? nullptr : pane->tabs.front();
      if (seed == nullptr || seed->session.has_path()) {
        open_fresh_tab(Tab_origin::restore);
        seed = pane->tabs.back();
      }
      bool seed_consumed = false;
      for (const Session_tab &row : saved.tabs) {
        if (row.path.empty()) {
          if (!seed_consumed && seed != nullptr && !seed->session.has_path()) {
            seed->restored_placeholder = true; // the seed IS this row
            seed_consumed = true;
          } else {
            open_fresh_tab(Tab_origin::restore);
            if (!pane->tabs.empty())
              pane->tabs.back()->restored_placeholder = true;
          }
          continue;
        }
        std::error_code ec;
        if (!std::filesystem::exists(std::filesystem::path(row.path), ec)) {
          log_.info("session: missing, skipped: " + row.path);
          continue;
        }
        if (!load_file(row.path))
          continue;
        if (seed != nullptr && seed->session.has_path())
          seed_consumed = true; // open_tab replaced the clean placeholder
      }
      if (seed != nullptr && !seed_consumed && !seed->session.has_path() &&
          pane->tabs.size() > 1 && !unsaved(*seed)) {
        for (std::size_t i = 0; i < pane->tabs.size(); ++i) {
          if (pane->tabs[i] != seed)
            continue;
          pane->tabs.erase(pane->tabs.begin() + static_cast<std::ptrdiff_t>(i));
          break;
        }
        // Drop the synthetic placeholder this pane no longer needs;
        // destroy_tab_entry carries the full close-side cleanup (parse
        // cache, LSP document state, syntax anchors, parked anchors).
        destroy_tab_entry(*seed, /*record_recently_closed=*/false,
                          /*close_live_parse=*/true, /*remove_registry=*/true);
      }
      // The saved index names the session's tab list, which never contains
      // the synthetic seed: apply it AFTER the drop.
      if (!pane->tabs.empty())
        pane->active_tab = std::min(saved.active_tab, pane->tabs.size() - 1);
    }

    // 4. Per-pane cursor/selection/scroll (byte authority; clamp everything).
    // Degraded layouts: rows whose saved pane was never created land on
    // the primary pane (where pass 3 put their buffers) instead of being
    // skipped; a duplicated saved id applies once.
    std::vector<std::string> degraded_applied;
    for (const Session_pane &saved : data->panes) {
      auto found = pane_by_id.find(saved.id);
      Editor_pane *pane = nullptr;
      if (found != pane_by_id.end()) {
        pane = found->second;
      } else {
        if (std::find(degraded_applied.begin(), degraded_applied.end(),
                      saved.id) != degraded_applied.end())
          continue;
        degraded_applied.push_back(saved.id);
        pane = &primary_pane();
      }
      std::size_t cursor_index = 0;
      for (const Session_tab &row : saved.tabs) {
        Tab *match = nullptr;
        for (std::size_t i = cursor_index; i < pane->tabs.size(); ++i) {
          Tab *candidate = pane->tabs[i];
          if (candidate->session.path() == row.path) {
            match = candidate;
            cursor_index = i + 1;
            break;
          }
        }
        if (match == nullptr)
          continue;
        match->editor.ensure_view(pane->view_slot);
        match->editor.set_active_view(pane->view_slot);
        const std::size_t length = match->doc.byte_length();
        const std::size_t byte = static_cast<std::size_t>(std::min(
            row.cursor.byte_offset, static_cast<std::uint64_t>(length)));
        static_cast<void>(match->editor.select_range(byte, byte));
        if (row.has_selection) {
          const std::size_t start = static_cast<std::size_t>(
              std::min(row.sel_start, static_cast<std::uint64_t>(length)));
          const std::size_t end = static_cast<std::size_t>(
              std::min(row.sel_end, static_cast<std::uint64_t>(length)));
          if (start <= end)
            static_cast<void>(match->editor.select_range(start, end));
        }
        const std::size_t line = static_cast<std::size_t>(std::min(
            row.scroll_line,
            static_cast<std::uint64_t>(match->doc.known_line_count() - 1)));
        pane->scroll_by_tab[match->id] = editor::Visual_row{line, 0};
        if (pane->view_slot == 0)
          match->scroll.line = line;
      }
    }

    // 5. Focus and rebind. Restore-only placeholder protection ends here.
    for (const auto &tab : tabs_)
      tab->restored_placeholder = false;
    Editor_pane *focus = nullptr;
    if (auto it = pane_by_id.find(data->focused_pane); it != pane_by_id.end())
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

  // Pass 1. stored row index -> position in tabs_, recorded per PATH row;
  // an untitled row (hand-edited or older files may carry them) appends a
  // fresh untitled tab and maps through the surviving pathless tabs below.
  // Missing files are skipped entirely.
  std::vector<std::pair<std::size_t, std::size_t>> opened;
  std::vector<std::size_t> untitled_rows;
  restoring_session_ = true;
  for (std::size_t i = 0; i < data->tabs.size(); ++i) {
    const Session_tab &entry = data->tabs[i];
    if (entry.path.empty()) {
      // A hand-edited file's untitled row: a fresh tab, in place. The
      // restore origin keeps the per-tab opened hook quiet (the batch hook
      // covers it).
      open_fresh_tab(Tab_origin::restore);
      untitled_rows.push_back(i);
    } else {
      std::error_code ec;
      if (!std::filesystem::exists(std::filesystem::path(entry.path), ec)) {
        log_.info("session: missing, skipped: " + entry.path);
        continue;
      }
      if (!open_tab(entry.path))
        continue; // the open already announced its failure
      opened.push_back({i, tabs_.size() - 1});
    }
  }
  restoring_session_ = false;
  if (opened.empty() && untitled_rows.empty())
    return 0; // nothing restored: the constructor's untitled placeholder stands
  // Pass 2. Byte authority: line/char_col are informational. The clamp IS
  // the guard for a file truncated since the save ...
  for (const auto [stored, position] : opened) {
    const Session_tab &entry = data->tabs[stored];
    Tab &t = *tabs_[position];
    const std::size_t length = t.doc.byte_length();
    const std::size_t byte = static_cast<std::size_t>(
        std::min(entry.cursor.byte_offset, static_cast<std::uint64_t>(length)));
    static_cast<void>(t.editor.select_range(byte, byte));
    if (entry.has_selection) {
      const std::size_t start = static_cast<std::size_t>(
          std::min(entry.sel_start, static_cast<std::uint64_t>(length)));
      const std::size_t end = static_cast<std::size_t>(
          std::min(entry.sel_end, static_cast<std::uint64_t>(length)));
      if (start <= end)
        static_cast<void>(t.editor.select_range(start, end));
    }
    // Clamp through the sparse index: line_count() scans a streamed
    // document to EOF (seconds on a multi-GiB file), while
    // known_line_count() reads only the index already built — at least 1,
    // so the -1 is safe.
    t.scroll.line = static_cast<std::size_t>(
        std::min(entry.scroll_line,
                 static_cast<std::uint64_t>(t.doc.known_line_count() - 1)));
  }
  // Untitled rows map to the surviving pathless tabs in tab order: an
  // appended one can have been replaced by a later path row's open (the
  // clean-untitled placeholder rule), and the fresh-start tab itself can
  // play the session's untitled slot — what must survive is the COUNT and
  // the tab order, not which object plays the role.
  std::vector<std::size_t> untitled_positions;
  for (std::size_t p = 0; p < tabs_.size(); ++p)
    if (!tabs_[p]->session.has_path())
      untitled_positions.push_back(p);
  // Exact remap over every row that produced a tab (path rows and untitled
  // rows alike); a stored index that named a skipped row keeps the last
  // opened tab active (it already is after pass 1).
  const std::size_t want =
      std::min(data->last_active_tab, data->tabs.size() - 1);
  bool matched = false;
  for (const auto [stored, position] : opened) {
    if (stored == want) {
      if (const auto pane_index = pane_index_of_tab(tabs_[position]->id)) {
        park_active_tab();
        activate_tab(*pane_index);
      }
      matched = true;
      break;
    }
  }
  if (!matched) {
    // `want` names an untitled row: the k-th untitled row takes the k-th
    // surviving pathless tab. A hand-edited file can name more untitled
    // rows than survived (open_tab replaces clean placeholders), so an
    // unserved row keeps the last opened tab active — same as a skipped row.
    for (std::size_t r = 0; r < untitled_rows.size(); ++r) {
      if (untitled_rows[r] == want && r < untitled_positions.size()) {
        if (const auto pane_index =
                pane_index_of_tab(tabs_[untitled_positions[r]]->id)) {
          park_active_tab();
          activate_tab(*pane_index);
        }
        break;
      }
    }
  }
  // The restore's own opens marked the session dirty through the normal
  // open path; clear it so the first service tick does not rewrite what
  // was just read (a redundant write ~1 s after every startup).
  session_throttle_ = {};
  // The restored hook lands once, after the final active tab is in place —
  // the count it reports is the tab list a handler will see.
  static_cast<void>(
      emit_script_hook(*this, "on_session_restored", tabs_.size()));
  // The restored count: every session row that produced a tab (path rows
  // via open_tab, untitled rows via a fresh tab) — what otter.session.
  // restore's `restored > 0` reports on.
  return opened.size() + untitled_rows.size();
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
    return platform::canon_or_same(std::filesystem::path(path)).string();
  } catch (const std::system_error &) {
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
  search_timeout_ms_ = std::clamp<std::uint32_t>(milliseconds, 1, 10000);
}

void App::set_regex_search(bool enabled) {
  if (search_regex_ == enabled)
    return;
  search_regex_ = enabled;
  if (search_query_) {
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

bool App::open_recent(std::size_t index) {
  const history::RecentFile *entry = recent_.from_end(index);
  return entry != nullptr && open_path(entry->path);
}

} // namespace otter::app
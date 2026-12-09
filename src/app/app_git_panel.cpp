// The git panel (phase 18, V2a): the lazily created singleton, its layout
// docking, and the Status tab's material. The view is dumb presentation; this
// module derives rows from the State_cache's snapshot on installs, routes row
// activation into the V3 diff split, and gives the shared list commands their
// focused-list target.
//
// The panel is not part of the default startup layout: the first toggle
// splits the editor leaf once (left docking) and every later show reuses that
// leaf, so layouts and focus cycles of every morning without git stay
// byte-identical.

#include "app/app.h"

#include "git/cache.h"
#include "git/presentation.h"
#include "ui/git_view.h"
#include "ui/panel.h"

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace otter::app {

ui::Git_view *App::focused_git_view() const {
  ui::Panel *slot = focus_manager_.focus();
  return slot != nullptr ? slot->content_as<ui::Git_view>() : nullptr;
}

bool App::git_panel_toggle() {
  if (git_panel_ == nullptr) {
    if (!create_panel("git", "git"))
      return false;
    // A freshly registered panel is visible but has no layout leaf (an
    // empty rect). Start hidden so the show path below docks it; otherwise
    // the visible branch would treat it as an already-shown panel.
    set_panel_visible("git", false);
    rebuild_git_panel_rows();
    git_panel_seq_ = git_cache_ != nullptr ? git_cache_->install_seq() : 0;
  }
  ui::Panel *panel = focus_manager_.find("git");
  if (panel == nullptr)
    return false;
  if (panel->visible()) {
    // The terminal toggle's shape: a second call on the focused panel hides
    // it; a call from elsewhere brings focus back instead.
    if (focus_manager_.focus() == panel)
      set_panel_visible("git", false);
    else
      focus_manager_.set_focus("git");
    return true;
  }
  if (!git_panel_placed_) {
    // Dock left of the editor column: a row split with the git leaf first.
    // A custom layout without an editor leaf falls back to the focused
    // editor pane's container.
    bool split =
        panel_layout_.split_leaf("editor", "git", ui::Split_direction::row,
                                 /*new_first=*/true);
    if (!split) {
      Editor_pane *pane = focused_editor_pane();
      split = pane != nullptr &&
              panel_layout_.split_leaf(pane->id, "git",
                                       ui::Split_direction::row,
                                       /*new_first=*/true);
    }
    if (!split) {
      status_notice_ = "Cannot place the git panel";
      return false;
    }
    git_panel_placed_ = true;
    layout_dirty_ = true;
    recompute_layout_rects();
  }
  set_panel_visible("git", true);
  focus_manager_.set_focus("git");
  return true;
}

void App::git_panel_sync() {
  if (git_panel_ == nullptr)
    return;
  const std::uint64_t seq =
      git_cache_ != nullptr ? git_cache_->install_seq() : 0;
  if (seq == git_panel_seq_)
    return;
  git_panel_seq_ = seq;
  rebuild_git_panel_rows();
}

void App::rebuild_git_panel_rows() {
  if (git_panel_ == nullptr)
    return;
  std::vector<ui::Git_view::Row> rows;
  std::string empty;
  if (git_cache_ == nullptr || !git_cache_->root()) {
    empty = "No repository";
  } else if (const auto &snapshot = git_cache_->get()) {
    const std::vector<git::Git_panel_row> built =
        git::build_git_panel_rows(*snapshot);
    rows.reserve(built.size());
    for (const git::Git_panel_row &row : built) {
      ui::Git_view::Row out;
      out.header = row.kind == git::Git_panel_row::Kind::header;
      out.text = row.text;
      out.path = row.path;
      out.index = row.index;
      out.worktree = row.worktree;
      rows.push_back(std::move(out));
    }
    if (rows.empty())
      empty = "Working tree clean";
  } else {
    empty = "Loading status…";
  }
  git_panel_->set_empty_text(std::move(empty));
  git_panel_->set_rows(std::move(rows));
}

void App::git_panel_activate(const std::string &path) {
  if (git_cache_ == nullptr || !git_cache_->root())
    return;
  // Staged rows compare the index against HEAD; unstaged/untracked and
  // conflicted rows compare the worktree against the index.
  git::Diff_range range = git::Diff_range::worktree_vs_index;
  if (const auto &snapshot = git_cache_->get()) {
    for (const git::File_status &file : snapshot->files) {
      if (file.path != path)
        continue;
      if (!file.unmerged && file.index != git::Change::none)
        range = git::Diff_range::index_vs_head;
      break;
    }
  }
  static_cast<void>(open_diff(path, range));
}

} // namespace otter::app

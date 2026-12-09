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

bool App::git_refresh_status() {
  if (!git_cache_ || !git_cache_->root())
    return false;
  // mark_dirty + ensure_fresh only: invalidate_status would bump the
  // generation and retire live diff pairs; the visible snapshot stays until
  // the new install lands.
  git_cache_->mark_dirty();
  return git_cache_->ensure_fresh();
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
    // Dock as a FULL-HEIGHT left column: splitting the editor leaf would
    // make the panel only as tall as the editor, leaving the terminal and
    // output beside nothing. The tree is rebuilt with the git leaf beside
    // the top-level sidebar slot: right after a leading "files" leaf (the
    // default [files | editor column] shape), otherwise at the left edge.
    std::vector<ui::Layout_node> children;
    const std::span<const ui::Layout_node> existing = panel_layout_.children();
    const bool leading_files =
        !panel_layout_.is_leaf() && !existing.empty() &&
        existing.front().is_leaf() && existing.front().panel_id() == "files";
    if (leading_files) {
      children.push_back(ui::Layout_node(existing.front()));
      children.push_back(ui::Layout_node::leaf("git", 1.0f));
      for (std::size_t i = 1; i < existing.size(); ++i)
        children.push_back(ui::Layout_node(existing[i]));
      set_panel_layout(ui::Layout_node::split(ui::Split_direction::row,
                                              std::move(children)));
    } else if (panel_layout_.is_leaf() ||
               panel_layout_.direction() != ui::Split_direction::row) {
      children.push_back(ui::Layout_node::leaf("git", 1.0f));
      children.push_back(std::move(panel_layout_));
      set_panel_layout(ui::Layout_node::split(ui::Split_direction::row,
                                              std::move(children)));
    } else {
      children.push_back(ui::Layout_node::leaf("git", 1.0f));
      for (const ui::Layout_node &child : existing)
        children.push_back(ui::Layout_node(child));
      set_panel_layout(ui::Layout_node::split(ui::Split_direction::row,
                                              std::move(children)));
    }
    git_panel_placed_ = true;
  }
  set_panel_visible("git", true);
  focus_manager_.set_focus("git");
  return true;
}

bool App::git_panel_sync() {
  if (git_panel_ == nullptr)
    return false;
  const std::uint64_t seq =
      git_cache_ != nullptr ? git_cache_->install_seq() : 0;
  if (seq == git_panel_seq_)
    return false;
  git_panel_seq_ = seq;
  rebuild_git_panel_rows();
  return true;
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
      out.unmerged = row.unmerged;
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
  // -unormal reports an untracked directory as one "dir/" record: there is
  // no file to diff.
  if (!path.empty() && path.back() == '/') {
    status_notice_ = "Untracked directory: " + path;
    return;
  }
  // Staged rows compare the index against HEAD; unstaged and conflicted
  // rows compare the worktree against the index; an untracked file has no
  // index side at all, so it takes the empty-vs-worktree form.
  git::Diff_range range = git::Diff_range::worktree_vs_index;
  bool untracked = false;
  if (const auto &snapshot = git_cache_->get()) {
    for (const git::File_status &file : snapshot->files) {
      if (file.path != path)
        continue;
      if (file.worktree == git::Change::untracked)
        untracked = true;
      else if (!file.unmerged && file.index != git::Change::none)
        range = git::Diff_range::index_vs_head;
      break;
    }
  }
  if (untracked)
    static_cast<void>(open_diff_untracked(path));
  else
    static_cast<void>(open_diff(path, range));
}

} // namespace otter::app

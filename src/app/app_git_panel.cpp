// The git panel (phase 18, V2a/V2b): the lazily created singleton, its
// layout docking, the seven-tab strip (Status/Branches/Tags/Remotes/History/
// Stash/Worktrees) and each tab's material. The view is dumb presentation;
// this module derives the Status rows from the State_cache snapshot on
// installs, drains the typed Branches/Tags/Remotes/Stash/Worktree reads on
// the service tick, drives History through Log_cache (pages plus commit
// details), and routes row activation by tab (Status opens the diff split,
// Branches runs the plugin's checkout, Tags/Remotes/Stash/Worktrees are
// read-only notices, History opens a generated commit buffer).
//
// The panel is not part of the default startup layout: the first toggle
// splits the editor leaf once (left docking) and every later show reuses that
// leaf, so layouts and focus cycles of every morning without git stay
// byte-identical.

#include "app/app.h"

#include "git/cache.h"
#include "git/client.h"
#include "git/log_cache.h"
#include "git/presentation.h"
#include "git/refs.h"
#include "git/worktrees.h"
#include "log/log.h"
#include "script/script.h"
#include "ui/git_view.h"
#include "ui/panel.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>
#include "platform/path.h"

namespace otter::app {

namespace {

// The seven tab identities, keyed by KIND: every meaning-bearing branch of
// the panel keys these, never a slot. The strip order comes from
// Git_panel_tabs::order, which the tab_order config permutes.
constexpr Git_tab_kind kStatusTab = Git_tab_kind::status;
constexpr Git_tab_kind kBranchesTab = Git_tab_kind::branches;
constexpr Git_tab_kind kTagsTab = Git_tab_kind::tags;
constexpr Git_tab_kind kRemotesTab = Git_tab_kind::remotes;
constexpr Git_tab_kind kHistoryTab = Git_tab_kind::history;
constexpr Git_tab_kind kStashTab = Git_tab_kind::stash;
constexpr Git_tab_kind kWorktreesTab = Git_tab_kind::worktrees;

// EXT21: how long a successfully installed ref list stays fresh. A tab
// activation re-reads a loaded list only once its TTL has elapsed; the
// install/.git-event invalidation (which clears the loaded flag) still wins
// within the window. Internal constants: no config/API surface.
constexpr std::chrono::milliseconds kBranchesListTtl{30'000};
constexpr std::chrono::milliseconds kTagsListTtl{30'000};
constexpr std::chrono::milliseconds kRemotesListTtl{30'000};
constexpr std::chrono::milliseconds kStashesListTtl{10'000};
constexpr std::chrono::milliseconds kWorktreesListTtl{5'000};

// The per-kind list TTL: the test override replaces every entry, else the
// PRD table above applies. Status and History keep their own caches and never
// consult this table.
std::chrono::milliseconds git_panel_list_ttl(
    Git_tab_kind kind,
    const std::optional<std::chrono::milliseconds> &override_ttl) {
  if (override_ttl)
    return *override_ttl;
  switch (kind) {
  case Git_tab_kind::branches:
    return kBranchesListTtl;
  case Git_tab_kind::tags:
    return kTagsListTtl;
  case Git_tab_kind::remotes:
    return kRemotesListTtl;
  case Git_tab_kind::stash:
    return kStashesListTtl;
  case Git_tab_kind::worktrees:
    return kWorktreesListTtl;
  default:
    return std::chrono::milliseconds::zero();
  }
}

// True when a loaded list's install is older than its TTL. A zero TTL is
// always expired, which is what the deterministic tests rely on. `now` is the
// caller's (possibly test-shifted) ref-list clock.
bool git_panel_list_expired(std::chrono::steady_clock::time_point now,
                            std::chrono::steady_clock::time_point loaded_at,
                            std::chrono::milliseconds ttl) {
  return now - loaded_at >= ttl;
}

std::string_view git_tab_contract_name(Git_tab_kind kind) {
  switch (kind) {
  case Git_tab_kind::status:
    return "status";
  case Git_tab_kind::branches:
    return "branches";
  case Git_tab_kind::tags:
    return "tags";
  case Git_tab_kind::remotes:
    return "remotes";
  case Git_tab_kind::history:
    return "history";
  case Git_tab_kind::stash:
    return "stash";
  case Git_tab_kind::worktrees:
    return "worktrees";
  }
  return "status";
}

// "status" -> "Status": the display label is the contract name with its
// first byte uppercased (the strip and active_tab_name() round-trip through
// that one rule).
std::string git_tab_label(std::string_view contract) {
  std::string label(contract);
  if (!label.empty())
    label[0] = static_cast<char>(
        std::toupper(static_cast<unsigned char>(label[0])));
  return label;
}

std::optional<Git_tab_kind> git_tab_kind_from_contract(std::string_view name) {
  if (name == "status")
    return Git_tab_kind::status;
  if (name == "branches")
    return Git_tab_kind::branches;
  if (name == "tags")
    return Git_tab_kind::tags;
  if (name == "remotes")
    return Git_tab_kind::remotes;
  if (name == "history")
    return Git_tab_kind::history;
  if (name == "stash")
    return Git_tab_kind::stash;
  if (name == "worktrees")
    return Git_tab_kind::worktrees;
  return std::nullopt;
}

// The share `id` holds of its direct parent's axis (weights included for
// hidden siblings, matching Layout_node::set_panel_ratio's derivation).
bool find_panel_share(const ui::Layout_node &node, std::string_view id,
                      float &share) {
  const std::span<const ui::Layout_node> children = node.children();
  for (const ui::Layout_node &child : children) {
    if (child.is_leaf() && child.panel_id() == id) {
      float total = 0.0f;
      for (const ui::Layout_node &sibling : children)
        total += sibling.weight();
      if (total <= 0.0f)
        return false;
      share = child.weight() / total;
      return true;
    }
    if (find_panel_share(child, id, share))
      return true;
  }
  return false;
}

// The porcelain letter for one changed-file state (the Commit_detail lines
// read "<letter> <path>"). Local to the panel: the kernel's presentation
// helper keeps its mapping private to the status rows.
char change_letter(git::Change change) {
  switch (change) {
  case git::Change::none:
    return ' ';
  case git::Change::modified:
    return 'M';
  case git::Change::added:
    return 'A';
  case git::Change::deleted:
    return 'D';
  case git::Change::renamed:
    return 'R';
  case git::Change::copied:
    return 'C';
  case git::Change::type_changed:
    return 'T';
  case git::Change::untracked:
    return '?';
  case git::Change::ignored:
    return '!';
  case git::Change::unmerged:
    return 'U';
  }
  return ' ';
}

// The branch list keeps the parser's order (it already sorts by refname) and
// skips remote-tracking refs: this tab is the local checkout surface.
std::vector<ui::Git_view::Row>
build_branch_rows(const std::vector<git::Branch_entry> &entries) {
  std::vector<ui::Git_view::Row> rows;
  rows.reserve(entries.size());
  for (const git::Branch_entry &branch : entries) {
    if (branch.is_remote)
      continue;
    // The full refname minus refs/heads/: %(refname:short) is ambiguous
    // when a tag shares the branch name (it prints "heads/<x>", and
    // checking that spelling out detaches HEAD).
    std::string name = branch.name;
    constexpr std::string_view kHeads = "refs/heads/";
    if (name.rfind(kHeads, 0) == 0)
      name.erase(0, kHeads.size());
    ui::Git_view::Row row;
    row.name = name;
    // The full tip oid: a single click opens that commit's detail, and the
    // History rows carry the same identity.
    row.id = branch.oid;
    row.text = std::string(branch.is_head ? "* " : "  ") + name;
    if (!branch.upstream.empty())
      row.text += " -> " + branch.upstream;
    rows.push_back(std::move(row));
  }
  return rows;
}

// "<name> <short oid>": the parser already sorts by refname. The name is
// the row identity (panel_selection) and the short oid is the tag object
// for an annotated tag.
std::vector<ui::Git_view::Row>
build_tag_rows(const std::vector<git::Tag_entry> &entries) {
  std::vector<ui::Git_view::Row> rows;
  rows.reserve(entries.size());
  for (const git::Tag_entry &tag : entries) {
    ui::Git_view::Row row;
    row.name = tag.name;
    row.id = tag.short_oid;
    row.text = tag.name + " " + tag.short_oid;
    rows.push_back(std::move(row));
  }
  return rows;
}

std::vector<ui::Git_view::Row>
build_remote_rows(const std::vector<git::Remote_entry> &entries) {
  std::vector<ui::Git_view::Row> rows;
  rows.reserve(entries.size());
  for (const git::Remote_entry &remote : entries) {
    ui::Git_view::Row row;
    row.name = remote.name;
    row.text = remote.name + " " + remote.fetch_url;
    rows.push_back(std::move(row));
  }
  return rows;
}

// "<ref> <message> (<date>)"; an empty message keeps "<ref> (<date>)".
std::vector<ui::Git_view::Row>
build_stash_rows(const std::vector<git::Stash_entry> &entries) {
  std::vector<ui::Git_view::Row> rows;
  rows.reserve(entries.size());
  for (const git::Stash_entry &stash : entries) {
    ui::Git_view::Row row;
    row.id = stash.ref;
    row.message = stash.message;
    row.text = stash.ref;
    if (!stash.message.empty())
      row.text += " " + stash.message;
    row.text += " (" + stash.date + ")";
    rows.push_back(std::move(row));
  }
  return rows;
}

// "<branch-or-(detached)> <path>" plus " [current]"/" [dirty]"/" [locked]".
std::vector<ui::Git_view::Row>
build_worktree_rows(const std::vector<git::Worktree_info> &entries) {
  std::vector<ui::Git_view::Row> rows;
  rows.reserve(entries.size());
  for (const git::Worktree_info &worktree : entries) {
    ui::Git_view::Row row;
    row.branch =
        worktree.branch.empty() ? std::string("(detached)") : worktree.branch;
    row.id = platform::path_to_utf8(worktree.path);
    row.current = worktree.is_current;
    row.dirty = worktree.is_dirty;
    row.locked = worktree.is_locked;
    row.text = row.branch + " " + row.id;
    if (row.current)
      row.text += " [current]";
    if (row.dirty)
      row.text += " [dirty]";
    if (row.locked)
      row.text += " [locked]";
    rows.push_back(std::move(row));
  }
  return rows;
}

ui::Git_view::Row make_history_row(const git::Log_entry &entry) {
  ui::Git_view::Row row;
  row.id = entry.oid;
  row.subject = entry.subject;
  row.text = entry.short_oid;
  if (!entry.subject.empty())
    row.text += " " + entry.subject;
  return row;
}

} // namespace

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

std::size_t App::git_panel_active_slot() const {
  const std::vector<Git_tab_kind> &order = git_panel_tabs_.order;
  for (std::size_t i = 0; i < order.size(); ++i)
    if (order[i] == git_panel_tabs_.active)
      return i;
  return 0;
}

void App::apply_git_panel_config() {
  script::Git_panel_config config; // defaults: left, shipped order, true
  if (script_ != nullptr)
    config = script_->git_panel_config();
  git_panel_collapse_on_conflict_ = config.collapse_on_conflict;
  // The sanitizer already names all seven contracts; map them to kinds and
  // append any absent kind in the shipped order (defensive) so the strip
  // always carries all seven tabs.
  std::vector<Git_tab_kind> order;
  order.reserve(7);
  for (const std::string &name : config.tab_order)
    if (const auto kind = git_tab_kind_from_contract(name))
      order.push_back(*kind);
  for (const std::string &name : script::default_git_panel_tab_order())
    if (const auto kind = git_tab_kind_from_contract(name))
      if (std::find(order.begin(), order.end(), *kind) == order.end())
        order.push_back(*kind);
  // tabs_enabled filters the order to the named contracts, keeping their
  // tab_order sequence. An empty list means every tab; a filter that would
  // leave nothing keeps the full order, so the strip is never tabless.
  if (!config.tabs_enabled.empty()) {
    std::vector<Git_tab_kind> enabled;
    enabled.reserve(order.size());
    for (const Git_tab_kind kind : order) {
      const std::string name(git_tab_contract_name(kind));
      if (std::find(config.tabs_enabled.begin(), config.tabs_enabled.end(),
                    name) != config.tabs_enabled.end())
        enabled.push_back(kind);
    }
    if (!enabled.empty())
      order = std::move(enabled);
  }
  git_panel_tabs_.order = std::move(order);
  git_panel_tabs_.names.clear();
  for (const Git_tab_kind kind : git_panel_tabs_.order)
    git_panel_tabs_.names.push_back(
        git_tab_label(git_tab_contract_name(kind)));

  // The active kind must always be one of the strip's tabs. The first apply
  // selects default_tab when it is enabled, else Status when enabled, else
  // the first enabled tab. Later applies keep the user's tab; only a config
  // that disabled it moves the panel to default_tab (when enabled) or the
  // first enabled tab.
  const auto is_enabled = [&](Git_tab_kind kind) {
    return std::find(git_panel_tabs_.order.begin(), git_panel_tabs_.order.end(),
                     kind) != git_panel_tabs_.order.end();
  };
  const auto default_kind = git_tab_kind_from_contract(config.default_tab);
  if (!git_panel_default_tab_applied_) {
    git_panel_default_tab_applied_ = true;
    if (default_kind && is_enabled(*default_kind))
      git_panel_tabs_.active = *default_kind;
    else if (is_enabled(kStatusTab))
      git_panel_tabs_.active = kStatusTab;
    else if (!git_panel_tabs_.order.empty())
      git_panel_tabs_.active = git_panel_tabs_.order.front();
  } else if (!is_enabled(git_panel_tabs_.active)) {
    if (default_kind && is_enabled(*default_kind))
      git_panel_tabs_.active = *default_kind;
    else if (!git_panel_tabs_.order.empty())
      git_panel_tabs_.active = git_panel_tabs_.order.front();
  }

  Git_panel_position position = Git_panel_position::left;
  switch (config.position) {
  case script::Git_panel_config::Position::right:
    position = Git_panel_position::right;
    break;
  case script::Git_panel_config::Position::bottom:
    position = Git_panel_position::bottom;
    break;
  case script::Git_panel_config::Position::left:
    position = Git_panel_position::left;
    break;
  }
  // A changed side re-docks on this show: drop the leaf the old side built
  // (set_panel_layout also clears the placement latch) so dock_git_panel
  // starts from the bare editor tree.
  if (git_panel_placed_ && git_panel_docked_position_ != position) {
    ui::Layout_node layout = panel_layout_;
    if (layout.remove_leaf("git"))
      set_panel_layout(std::move(layout));
    git_panel_placed_ = false;
    git_panel_conflict_collapsed_ = false;
    git_panel_restore_ratio_ = 0.0f;
  }
  git_panel_docked_position_ = position;
  if (git_panel_ != nullptr) {
    git_panel_->set_tabs(git_panel_tabs_.names);
    git_panel_->set_active_tab(git_panel_active_slot());
  }
}

void App::dock_git_panel(Git_panel_position position) {
  // Every side docks as a FULL-HEIGHT (or full-width) member of a TOP-LEVEL
  // split, never inside the editor column: a leaf split there would only be
  // as tall as the editor, leaving the terminal and output beside nothing.
  std::vector<ui::Layout_node> children;
  const std::span<const ui::Layout_node> existing = panel_layout_.children();
  const bool root_row = !panel_layout_.is_leaf() &&
                        panel_layout_.direction() == ui::Split_direction::row;
  switch (position) {
  case Git_panel_position::left: {
    // Right after a leading "files" leaf (the default [files | editor column]
    // shape), otherwise at the left edge.
    const bool leading_files =
        root_row && !existing.empty() && existing.front().is_leaf() &&
        existing.front().panel_id() == "files";
    if (leading_files) {
      children.push_back(ui::Layout_node(existing.front()));
      children.push_back(ui::Layout_node::leaf("git", 1.0f));
      for (std::size_t i = 1; i < existing.size(); ++i)
        children.push_back(ui::Layout_node(existing[i]));
    } else if (!root_row) {
      children.push_back(ui::Layout_node::leaf("git", 1.0f));
      children.push_back(std::move(panel_layout_));
    } else {
      children.push_back(ui::Layout_node::leaf("git", 1.0f));
      for (const ui::Layout_node &child : existing)
        children.push_back(ui::Layout_node(child));
    }
    set_panel_layout(ui::Layout_node::split(ui::Split_direction::row,
                                            std::move(children)));
    break;
  }
  case Git_panel_position::right: {
    // The end of the top-level row (the window's right edge); a non-row root
    // is wrapped so the panel still spans the full height.
    if (root_row) {
      for (const ui::Layout_node &child : existing)
        children.push_back(ui::Layout_node(child));
    } else {
      children.push_back(std::move(panel_layout_));
    }
    children.push_back(ui::Layout_node::leaf("git", 1.0f));
    set_panel_layout(ui::Layout_node::split(ui::Split_direction::row,
                                            std::move(children)));
    break;
  }
  case Git_panel_position::bottom: {
    // The whole editor tree above, the panel across the full width below.
    // The 4:1 share mirrors the default column's editor-to-output ratio, so
    // the panel opens as a strip rather than half the window.
    ui::Layout_node tree = std::move(panel_layout_);
    tree.set_weight(4.0f);
    children.push_back(std::move(tree));
    children.push_back(ui::Layout_node::leaf("git", 1.0f));
    set_panel_layout(ui::Layout_node::split(ui::Split_direction::column,
                                            std::move(children)));
    break;
  }
  }
  git_panel_placed_ = true;
  git_panel_docked_position_ = position;
  git_panel_conflict_collapsed_ = false;
  git_panel_restore_ratio_ = 0.0f;
}

bool App::sync_git_panel_conflict_collapse() {
  if (!git_panel_placed_)
    return false; // no leaf to resize
  // A live seam drag owns the split: never move it under the pointer. The
  // edge is re-evaluated on the next tick, so a release mid-conflict still
  // collapses afterwards.
  if (seam_dragging_)
    return false;
  const ui::Panel *panel = focus_manager_.find("git");
  const bool visible = panel != nullptr && panel->visible();
  // A hidden, uncollapsed panel has nothing to shrink or restore: skip the
  // per-tick scan of snapshot->files entirely. A collapsed panel still scans
  // so it restores when conflicts clear, even while hidden (the next show is
  // then already at the remembered share).
  if (!visible && !git_panel_conflict_collapsed_)
    return false;
  bool unmerged = false;
  if (git_cache_ != nullptr) {
    if (const auto &snapshot = git_cache_->get()) {
      for (const git::File_status &file : snapshot->files) {
        if (file.unmerged) {
          unmerged = true;
          break;
        }
      }
    }
  }
  if (unmerged && visible && git_panel_collapse_on_conflict_) {
    if (git_panel_conflict_collapsed_)
      return false; // edge already fired: a user resize wins while conflicts stay
    float share = 0.0f;
    if (!find_panel_share(panel_layout_, "git", share))
      return false;
    if (!resize_panel("git", ui::Layout_node::kMinRatio))
      return false;
    git_panel_restore_ratio_ = share;
    git_panel_conflict_collapsed_ = true;
    return true;
  }
  // Restore on the first snapshot without unmerged rows, and also when the
  // config switched the behavior off while the panel sat collapsed.
  if (git_panel_conflict_collapsed_ &&
      (!unmerged || !git_panel_collapse_on_conflict_)) {
    const float share = git_panel_restore_ratio_;
    git_panel_restore_ratio_ = 0.0f;
    git_panel_conflict_collapsed_ = false;
    if (share > 0.0f) {
      // A remembered share above the allowed band (a near-full-width panel
      // from session weights or otter.layout.set) cannot be restored
      // verbatim: set_panel_ratio would reject it, the latch is already
      // cleared, and the panel would stay at the minimum width forever.
      // Clamp into the band the resize accepts.
      const float target = std::clamp(share, ui::Layout_node::kMinRatio,
                                      1.0f - ui::Layout_node::kMinRatio);
      return resize_panel("git", target);
    }
  }
  return false;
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
    git_panel_events_ = git_cache_ != nullptr ? git_cache_->events() : 0;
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
  // The show path reads otter.git.panel: the tab order and the collapse
  // switch take effect now, and a changed position re-docks (the dock leaf
  // the previous side built is removed first). The panel is hidden at this
  // point, so the re-dock never moves a visible split.
  apply_git_panel_config();
  if (!git_panel_placed_)
    dock_git_panel(git_panel_docked_position_);
  set_panel_visible("git", true);
  focus_manager_.set_focus("git");
  // A hidden panel skipped install-driven refetches: repaint the model and
  // reload the active ref tab when its list is stale.
  git_panel_push_active_rows();
  git_panel_request_active_load();
  return true;
}

bool App::git_panel_sync() {
  if (git_panel_ == nullptr)
    return false;
  bool changed = false;
  // The conflict-collapse edge is snapshot-driven, not install-driven: a
  // settled conflict resolution may keep the same install sequence bytes'
  // shape, so evaluate it every tick (it only moves the layout on an edge).
  if (sync_git_panel_conflict_collapse())
    changed = true;
  // A generation bump is a rebind (set_workspace drops or swaps the root):
  // the in-flight ref reads name the old repository and every tab row is
  // stale. Drop them all and reload the visible tab from the new root.
  const std::uint64_t generation =
      git_cache_ != nullptr ? git_cache_->generation() : 0;
  if (generation != git_panel_generation_) {
    git_panel_generation_ = generation;
    git_panel_loads_.clear();
    git_panel_tabs_.branch_rows.clear();
    git_panel_tabs_.tag_rows.clear();
    git_panel_tabs_.remote_rows.clear();
    git_panel_tabs_.history_rows.clear();
    git_panel_tabs_.stash_rows.clear();
    git_panel_tabs_.worktree_rows.clear();
    git_panel_tabs_.branches_loaded = false;
    git_panel_tabs_.tags_loaded = false;
    git_panel_tabs_.remotes_loaded = false;
    git_panel_tabs_.stashes_loaded = false;
    git_panel_tabs_.worktrees_loaded = false;
    git_panel_tabs_.history_has_more = false;
    git_panel_tabs_.history_empty.clear();
    git_pending_commit_oid_.reset();
    git_stash_patch_.reset();
    clear_stash_loading_notice();
    git_panel_tabs_.status_empty.clear();
    rebuild_git_panel_rows();
    git_panel_seq_ = git_cache_ != nullptr ? git_cache_->install_seq() : 0;
    git_panel_events_ = git_cache_ != nullptr ? git_cache_->events() : 0;
    git_panel_request_active_load();
    git_panel_push_active_rows();
    changed = true;
  }
  const std::uint64_t seq =
      git_cache_ != nullptr ? git_cache_->install_seq() : 0;
  const std::uint64_t events =
      git_cache_ != nullptr ? git_cache_->events() : 0;
  const bool content_changed = seq != git_panel_seq_;
  const bool events_changed = events != git_panel_events_;
  if (!content_changed && !events_changed) {
    // No install or event this tick. A visible ref list still re-reads once
    // its own TTL elapses (the refocus path has no activation of its own);
    // the request is a no-op while the list is fresh.
    const ui::Panel *panel = focus_manager_.find("git");
    if (panel != nullptr && panel->visible())
      git_panel_request_active_load(/*loaded_only=*/true);
    return changed;
  }
  git_panel_seq_ = seq;
  git_panel_events_ = events;
  // Every install or external event invalidates the typed lists: a branch,
  // stash or worktree can appear or vanish with no porcelain change at all.
  // An in-flight read of any kind settles with pre-change bytes, so latch a
  // re-request on it — including reads of an inactive tab. The visible tab
  // refetches now (bounded by the event cadence, never a poll of its own); a
  // hidden panel pays nothing until the show path reloads it.
  git_panel_tabs_.branches_loaded = false;
  git_panel_tabs_.tags_loaded = false;
  git_panel_tabs_.remotes_loaded = false;
  git_panel_tabs_.stashes_loaded = false;
  git_panel_tabs_.worktrees_loaded = false;
  for (Git_panel_load &load : git_panel_loads_)
    load.again = true;
  // History is driven by Log_cache: a content install (a commit, checkout,
  // reset) retires the cached pages; details stay immutable. The invalidation
  // itself lives in service_git_panel_history so a commit made while the panel
  // is destroyed still retires the pages; here the visible tab only asks for
  // the fresh first page.
  if (content_changed && git_log_cache_ != nullptr)
    git_panel_tabs_.history_has_more = false;
  if (content_changed)
    rebuild_git_panel_rows();
  const ui::Panel *panel = focus_manager_.find("git");
  if (panel != nullptr && panel->visible()) {
    if (events_changed) {
      // A real invalidation (watcher or write refresh): drop the loaded flags
      // and force the visible ref list to re-read. A status settle no longer
      // bumps `events`, so the per-kind TTLs are not reset every five seconds.
      switch (git_panel_tabs_.active) {
      case kBranchesTab:
        git_panel_refetch_branches();
        break;
      case kTagsTab:
        git_panel_refetch_tags();
        break;
      case kRemotesTab:
        git_panel_refetch_remotes();
        break;
      case kHistoryTab:
        git_panel_request_active_load();
        break;
      case kStashTab:
        git_panel_refetch_stashes();
        break;
      case kWorktreesTab:
        git_panel_refetch_worktrees();
        break;
      default:
        break;
      }
    } else {
      // No hard event: a visible list re-reads only once its own TTL has
      // elapsed (the refocus path has no show/activation of its own).
      git_panel_request_active_load();
    }
    git_panel_push_active_rows();
  }
  return true;
}

void App::git_panel_refetch_branches() {
  for (Git_panel_load &load : git_panel_loads_)
    if (load.kind == Git_panel_load::Kind::branches) {
      load.again = true; // settle first: the in-flight result is stale
      return;
    }
  static_cast<void>(git_panel_request_branches());
}

void App::git_panel_refetch_tags() {
  for (Git_panel_load &load : git_panel_loads_)
    if (load.kind == Git_panel_load::Kind::tags) {
      load.again = true; // settle first: the in-flight result is stale
      return;
    }
  static_cast<void>(git_panel_request_tags());
}

void App::git_panel_refetch_remotes() {
  for (Git_panel_load &load : git_panel_loads_)
    if (load.kind == Git_panel_load::Kind::remotes) {
      load.again = true;
      return;
    }
  static_cast<void>(git_panel_request_remotes());
}

void App::git_panel_refetch_stashes() {
  for (Git_panel_load &load : git_panel_loads_)
    if (load.kind == Git_panel_load::Kind::stashes) {
      load.again = true; // settle first: the in-flight result is stale
      return;
    }
  static_cast<void>(git_panel_request_stashes());
}

void App::git_panel_refetch_worktrees() {
  for (Git_panel_load &load : git_panel_loads_)
    if (load.kind == Git_panel_load::Kind::worktrees) {
      load.again = true;
      return;
    }
  static_cast<void>(git_panel_request_worktrees());
}

bool App::service_git_panel_loads() {
  if (git_panel_loads_.empty())
    return false;
  const std::uint64_t generation =
      git_cache_ != nullptr ? git_cache_->generation() : 0;
  bool changed = false;
  bool active_changed = false;
  bool reload_branches = false;
  bool reload_tags = false;
  bool reload_remotes = false;
  bool reload_stashes = false;
  bool reload_worktrees = false;
  for (auto it = git_panel_loads_.begin(); it != git_panel_loads_.end();) {
    Git_panel_load &load = *it;
    if (load.generation != generation) {
      // The workspace moved while the read was in flight: its bytes name the
      // old repository.
      it = git_panel_loads_.erase(it);
      continue;
    }
    bool done = false;
    bool cancelled = false;
    bool failed = false;
    std::string error;
    // LATENT (behaviour deliberately unchanged): none of the five list arms
    // below reads slot->no_repo, so an exit-128 "not a repository" read would
    // take the success path — rows cleared, loaded=true, no failure notice.
    // It is masked today because git_panel_push_active_rows derives no_repo
    // from the cache root first, so a list is never read outside a bound
    // repository. Recorded here so the gap is not mistaken for a handled case.
    switch (load.kind) {
    case Git_panel_load::Kind::branches: {
      std::optional<std::vector<git::Branch_entry>> entries;
      {
        const auto &slot = std::get<std::shared_ptr<git::Branch_slot>>(load.slot);
        std::lock_guard lock(slot->mutex);
        done = slot->done;
        cancelled = slot->cancelled;
        failed = slot->failed;
        error = slot->error;
        if (done)
          entries = slot->entries; // copy under the worker's lock
      }
      if (!done) {
        ++it;
        continue;
      }
      if (cancelled) {
        // Nothing was produced; the read is simply gone.
        it = git_panel_loads_.erase(it);
        continue;
      }
      if (failed) {
        // Keep the last good list: a timed-out read must not clear the tab.
        // The attempt time defers the per-tick TTL retry, so a persistently
        // failing read is retried on activation/event or after a full TTL,
        // never at frame rate. A latched install still earns its refetch.
        git_panel_tabs_.branches_loaded_at = git_panel_list_now();
        note_git_panel_failure("git branches read failed", error);
        if (load.again)
          reload_branches = true;
        it = git_panel_loads_.erase(it);
        continue;
      }
      git_panel_tabs_.branch_rows.clear();
      if (entries)
        git_panel_tabs_.branch_rows = build_branch_rows(*entries);
      git_panel_tabs_.branches_loaded = true;
      git_panel_tabs_.branches_loaded_at = git_panel_list_now();
      if (git_panel_tabs_.active == kBranchesTab)
        active_changed = true;
      if (load.again) {
        git_panel_tabs_.branches_loaded = false;
        reload_branches = true;
      }
      break;
    }
    case Git_panel_load::Kind::tags: {
      std::optional<std::vector<git::Tag_entry>> entries;
      {
        const auto &slot = std::get<std::shared_ptr<git::Tag_slot>>(load.slot);
        std::lock_guard lock(slot->mutex);
        done = slot->done;
        cancelled = slot->cancelled;
        failed = slot->failed;
        error = slot->error;
        if (done)
          entries = slot->entries; // copy under the worker's lock
      }
      if (!done) {
        ++it;
        continue;
      }
      if (cancelled) {
        // Nothing was produced; the read is simply gone.
        it = git_panel_loads_.erase(it);
        continue;
      }
      if (failed) {
        // Keep the last good list and defer the per-tick TTL retry.
        git_panel_tabs_.tags_loaded_at = git_panel_list_now();
        note_git_panel_failure("git tags read failed", error);
        if (load.again)
          reload_tags = true;
        it = git_panel_loads_.erase(it);
        continue;
      }
      git_panel_tabs_.tag_rows.clear();
      if (entries)
        git_panel_tabs_.tag_rows = build_tag_rows(*entries);
      git_panel_tabs_.tags_loaded = true;
      git_panel_tabs_.tags_loaded_at = git_panel_list_now();
      if (git_panel_tabs_.active == kTagsTab)
        active_changed = true;
      if (load.again) {
        git_panel_tabs_.tags_loaded = false;
        reload_tags = true;
      }
      break;
    }
    case Git_panel_load::Kind::remotes: {
      std::optional<std::vector<git::Remote_entry>> entries;
      {
        const auto &slot = std::get<std::shared_ptr<git::Remote_slot>>(load.slot);
        std::lock_guard lock(slot->mutex);
        done = slot->done;
        cancelled = slot->cancelled;
        failed = slot->failed;
        error = slot->error;
        if (done)
          entries = slot->entries;
      }
      if (!done) {
        ++it;
        continue;
      }
      if (cancelled) {
        it = git_panel_loads_.erase(it);
        continue;
      }
      if (failed) {
        // Defer the per-tick TTL retry: a failing read waits for the TTL.
        git_panel_tabs_.remotes_loaded_at = git_panel_list_now();
        note_git_panel_failure("git remotes read failed", error);
        if (load.again)
          reload_remotes = true;
        it = git_panel_loads_.erase(it);
        continue;
      }
      git_panel_tabs_.remote_rows.clear();
      if (entries)
        git_panel_tabs_.remote_rows = build_remote_rows(*entries);
      git_panel_tabs_.remotes_loaded = true;
      git_panel_tabs_.remotes_loaded_at = git_panel_list_now();
      if (git_panel_tabs_.active == kRemotesTab)
        active_changed = true;
      if (load.again) {
        git_panel_tabs_.remotes_loaded = false;
        reload_remotes = true;
      }
      break;
    }
    case Git_panel_load::Kind::stashes: {
      std::optional<std::vector<git::Stash_entry>> entries;
      {
        const auto &slot = std::get<std::shared_ptr<git::Stash_slot>>(load.slot);
        std::lock_guard lock(slot->mutex);
        done = slot->done;
        cancelled = slot->cancelled;
        failed = slot->failed;
        error = slot->error;
        if (done)
          entries = slot->entries;
      }
      if (!done) {
        ++it;
        continue;
      }
      if (cancelled) {
        it = git_panel_loads_.erase(it);
        continue;
      }
      if (failed) {
        // Defer the per-tick TTL retry: a failing read waits for the TTL.
        git_panel_tabs_.stashes_loaded_at = git_panel_list_now();
        note_git_panel_failure("git stash read failed", error);
        if (load.again)
          reload_stashes = true;
        it = git_panel_loads_.erase(it);
        continue;
      }
      git_panel_tabs_.stash_rows.clear();
      if (entries)
        git_panel_tabs_.stash_rows = build_stash_rows(*entries);
      git_panel_tabs_.stashes_loaded = true;
      git_panel_tabs_.stashes_loaded_at = git_panel_list_now();
      if (git_panel_tabs_.active == kStashTab)
        active_changed = true;
      if (load.again) {
        git_panel_tabs_.stashes_loaded = false;
        reload_stashes = true;
      }
      break;
    }
    case Git_panel_load::Kind::worktrees: {
      std::optional<std::vector<git::Worktree_info>> entries;
      {
        const auto &slot =
            std::get<std::shared_ptr<git::Worktree_slot>>(load.slot);
        std::lock_guard lock(slot->mutex);
        done = slot->done;
        cancelled = slot->cancelled;
        failed = slot->failed;
        error = slot->error;
        if (done)
          entries = slot->entries;
      }
      if (!done) {
        ++it;
        continue;
      }
      if (cancelled) {
        it = git_panel_loads_.erase(it);
        continue;
      }
      if (failed) {
        // Defer the per-tick TTL retry: a failing read waits for the TTL.
        git_panel_tabs_.worktrees_loaded_at = git_panel_list_now();
        note_git_panel_failure("git worktree read failed", error);
        if (load.again)
          reload_worktrees = true;
        it = git_panel_loads_.erase(it);
        continue;
      }
      git_panel_tabs_.worktree_rows.clear();
      if (entries)
        git_panel_tabs_.worktree_rows = build_worktree_rows(*entries);
      git_panel_tabs_.worktrees_loaded = true;
      git_panel_tabs_.worktrees_loaded_at = git_panel_list_now();
      if (git_panel_tabs_.active == kWorktreesTab)
        active_changed = true;
      if (load.again) {
        git_panel_tabs_.worktrees_loaded = false;
        reload_worktrees = true;
      }
      break;
    }
    }
    changed = true;
    it = git_panel_loads_.erase(it);
  }
  // A latched re-request only goes out when its tab is the active, visible
  // one: a read that settles while the panel is hidden or on another tab
  // just stays unloaded (the next activation reloads it), so a slow read
  // cannot spawn a new one on every event.
  const ui::Panel *panel = focus_manager_.find("git");
  const bool visible = panel != nullptr && panel->visible();
  if (visible) {
    if (reload_branches && git_panel_tabs_.active == kBranchesTab)
      static_cast<void>(git_panel_request_branches());
    if (reload_tags && git_panel_tabs_.active == kTagsTab)
      static_cast<void>(git_panel_request_tags());
    if (reload_remotes && git_panel_tabs_.active == kRemotesTab)
      static_cast<void>(git_panel_request_remotes());
    if (reload_stashes && git_panel_tabs_.active == kStashTab)
      static_cast<void>(git_panel_request_stashes());
    if (reload_worktrees && git_panel_tabs_.active == kWorktreesTab)
      static_cast<void>(git_panel_request_worktrees());
  }
  if (active_changed)
    git_panel_push_active_rows();
  return changed;
}

bool App::service_git_panel_history() {
  if (git_log_cache_ == nullptr)
    return false;
  bool changed = false;
  // Retire the cached pages on a status content install regardless of the
  // panel's existence: a commit made while the panel is destroyed must not
  // leave a stale page inside the 60s TTL for the recreated panel.
  const std::uint64_t install_seq =
      git_cache_ != nullptr ? git_cache_->install_seq() : 0;
  if (install_seq != git_log_cache_seq_) {
    git_log_cache_seq_ = install_seq;
    git_log_cache_->invalidate_all();
    git_panel_tabs_.history_has_more = false;
    changed = true;
  }
  const bool installed = git_log_cache_->poll();
  const ui::Panel *panel = focus_manager_.find("git");
  const bool visible = panel != nullptr && panel->visible();
  if (installed) {
    changed = true;
    if (visible && git_panel_tabs_.active == kHistoryTab)
      git_panel_push_active_rows();
  }
  if (git_pending_commit_oid_) {
    if (const git::Commit_detail *detail =
            git_log_cache_->detail(*git_pending_commit_oid_)) {
      open_commit_detail(*detail);
      git_pending_commit_oid_.reset();
      changed = true;
    } else if (!git_log_cache_->in_flight()) {
      // The read settled without a detail: give up instead of waiting behind
      // the cache's backoff with "Loading commit…" stuck on screen.
      note_git_panel_failure("git show failed", *git_pending_commit_oid_);
      git_pending_commit_oid_.reset();
      if (status_notice_ == "Loading commit…")
        status_notice_.clear();
      changed = true;
    }
  }
  return changed;
}

void App::git_history_mode_changed() {
  if (git_log_cache_ == nullptr)
    return;
  git_log_cache_->invalidate_all();
  // The scope change supersedes any status install already published this
  // frame: an on_git_status hook just ran apply_history_all after poll()
  // bumped install_seq, so service_git_panel_history() would otherwise fire a
  // second invalidate_all() that cancels the page job submitted below. Record
  // the sequence as consumed; a later install still retires the pages.
  git_log_cache_seq_ = git_cache_ != nullptr ? git_cache_->install_seq() : 0;
  git_panel_tabs_.history_has_more = false;
  // Never leave rows from the previous scope (e.g. cross-branch commits
  // after switching back to HEAD) visible or selectable while the new page
  // loads.
  git_panel_tabs_.history_rows.clear();
  git_panel_tabs_.history_empty = "Loading history…";
  const ui::Panel *panel = focus_manager_.find("git");
  if (panel == nullptr || !panel->visible() ||
      git_panel_tabs_.active != kHistoryTab)
    return;
  // The invalidated first page is cold: request it now and repaint the tab so
  // the visible list reloads without waiting for a tab switch.
  static_cast<void>(
      git_log_cache_->ensure_page(0, git::Log_cache::k_default_page));
  git_panel_push_active_rows();
}

void App::rebuild_git_panel_history_rows() {
  auto &tabs = git_panel_tabs_;
  const std::size_t limit = git::Log_cache::k_default_page;
  const bool no_repo =
      git_log_cache_ == nullptr || !git_log_cache_->root();
  const git::Log_page *first =
      no_repo ? nullptr : git_log_cache_->page(0, limit);
  if (first == nullptr) {
    // Cold, invalidated or no repository: keep the last good list (a failed
    // or pending refresh must not blank the tab) and report why it is empty.
    // A scope change is the exception: git_history_mode_changed() drops the
    // rows itself so the old scope cannot stay selectable.
    tabs.history_empty = no_repo ? "No repository" : "Loading history…";
    return;
  }
  std::vector<ui::Git_view::Row> rows;
  std::set<std::string> seen;
  std::size_t offset = 0;
  bool has_more = false;
  while (true) {
    const git::Log_page *page =
        offset == 0 ? first : git_log_cache_->page(offset, limit);
    if (page == nullptr)
      break;
    for (const git::Log_entry &entry : page->entries) {
      // Defensive: a refreshed page overlapping an appended one must not
      // duplicate a commit row.
      if (seen.insert(entry.oid).second)
        rows.push_back(make_history_row(entry));
    }
    has_more = page->has_more;
    if (!page->has_more || page->entries.empty())
      break;
    offset += page->entries.size();
  }
  tabs.history_rows = std::move(rows);
  tabs.history_has_more = has_more;
  tabs.history_empty = tabs.history_rows.empty() ? "No commits" : "";
}

void App::git_panel_history_more() {
  if (git_log_cache_ == nullptr || git_panel_tabs_.active != kHistoryTab)
    return;
  if (!git_panel_tabs_.history_has_more)
    return;
  static_cast<void>(git_log_cache_->ensure_page(
      git_panel_tabs_.history_rows.size(), git::Log_cache::k_default_page));
}

void App::open_commit_detail(const git::Commit_detail &detail) {
  // The buffer is arriving; retire the "Loading commit…" notice it carried.
  if (status_notice_ == "Loading commit…")
    status_notice_.clear();
  const std::string title = detail.entry.short_oid + " (commit)";
  if (focus_tab_named(title))
    return; // the same commit is already open: focus it, never duplicate it
  std::string text;
  text += "commit " + detail.entry.oid + "\n";
  text += "Author: " + detail.entry.author + " " + detail.entry.email + "\n\n";
  text += detail.entry.subject + "\n\n";
  for (const git::Changed_file &file : detail.files) {
    text += change_letter(file.change);
    text += ' ';
    const bool renamed = file.change == git::Change::renamed ||
                         file.change == git::Change::copied;
    if (renamed && !file.orig_path.empty())
      text += file.orig_path + " -> " + file.path;
    else
      text += file.path;
    text += '\n';
  }
  text += '\n';
  text += detail.patch;
  static_cast<void>(open_buffer_text(title, std::move(text), true));
}

bool App::git_panel_request_commit(const std::string &oid) {
  if (oid.empty() || git_log_cache_ == nullptr)
    return false;
  // A cached detail is immutable: open it at once. Otherwise ask and keep the
  // oid; the service tick opens the buffer when the read installs.
  if (const git::Commit_detail *detail = git_log_cache_->detail(oid)) {
    open_commit_detail(*detail);
    return true;
  }
  const bool submitted = git_log_cache_->ensure_detail(oid);
  if (!submitted && !git_log_cache_->in_flight()) {
    // The cache declined (no repository, or a backoff from a recent failure):
    // no read is coming, so do not park a "Loading commit…".
    status_notice_ = "Commit detail unavailable";
    return false;
  }
  if (!git_pending_commit_oid_ || *git_pending_commit_oid_ != oid) {
    git_pending_commit_oid_ = oid;
    status_notice_ = "Loading commit…";
  }
  return true;
}

void App::clear_stash_loading_notice() {
  if (status_notice_ == "Loading stash…" ||
      status_notice_ == "A stash diff is still loading")
    status_notice_.clear();
}

bool App::service_git_stash_patch() {
  if (!git_stash_patch_)
    return false;
  const std::string ref = git_stash_patch_->ref;
  const std::uint64_t generation = git_stash_patch_->generation;
  bool done = false;
  bool cancelled = false;
  bool no_repo = false;
  bool failed = false;
  std::string error;
  std::optional<std::string> patch;
  {
    std::lock_guard lock(git_stash_patch_->slot->mutex);
    done = git_stash_patch_->slot->done;
    cancelled = git_stash_patch_->slot->cancelled;
    no_repo = git_stash_patch_->slot->no_repo;
    failed = git_stash_patch_->slot->failed;
    error = git_stash_patch_->slot->error;
    if (done)
      patch = git_stash_patch_->slot->patch; // copy under the worker's lock
  }
  if (!done)
    return false;
  const bool stale =
      git_cache_ == nullptr || git_cache_->generation() != generation;
  git_stash_patch_.reset();
  if (cancelled || stale) {
    // The workspace moved (or the job was killed): its bytes name the old
    // repository, so no buffer opens.
    clear_stash_loading_notice();
    return true;
  }
  if (failed) {
    note_git_panel_failure("git stash show failed", error);
    status_notice_ = error;
    return true;
  }
  if (no_repo) {
    status_notice_ = "No repository";
    return true;
  }
  open_stash_patch(ref, patch ? std::move(*patch) : std::string{});
  clear_stash_loading_notice();
  return true;
}

void App::open_stash_patch(const std::string &ref, std::string text) {
  const std::string title = ref + " (stash)";
  if (focus_tab_named(title))
    return; // a racing Enter already opened it: focus, never duplicate
  if (text.empty())
    text = "(no changes)";
  if (!open_buffer_text(title, std::move(text), true))
    status_notice_ = "Cannot open the stash diff";
}

bool App::focus_tab_named(const std::string &name) {
  for (const auto &tab : tabs_) {
    if (tab->session.display_name() != name)
      continue;
    Editor_pane *owner = pane_for_tab(tab->id);
    if (owner == nullptr)
      continue;
    if (focus_manager_.focus() != owner->container)
      focus_manager_.set_focus(owner->id);
    for (std::size_t i = 0; i < owner->tabs.size(); ++i) {
      if (owner->tabs[i]->id != tab->id)
        continue;
      if (owner->tabs.active != i)
        static_cast<void>(switch_tab(i));
      return true;
    }
  }
  return false;
}

void App::note_git_panel_failure(std::string_view what,
                                 const std::string &error) {
  const auto now = std::chrono::steady_clock::now();
  if (git_panel_failure_log_ &&
      now - *git_panel_failure_log_ < std::chrono::seconds(5))
    return;
  git_panel_failure_log_ = now;
  log_.warning("{}: {}", what, error);
}

void App::git_panel_next_tab() {
  if (git_panel_ == nullptr || git_panel_tabs_.order.empty())
    return;
  git_panel_switch_tab((git_panel_active_slot() + 1) %
                       git_panel_tabs_.order.size());
}

void App::git_panel_prev_tab() {
  if (git_panel_ == nullptr || git_panel_tabs_.order.empty())
    return;
  const std::size_t count = git_panel_tabs_.order.size();
  git_panel_switch_tab((git_panel_active_slot() + count - 1) % count);
}

void App::git_panel_switch_tab(std::size_t index) {
  if (git_panel_ == nullptr || git_panel_tabs_.order.empty())
    return;
  index %= git_panel_tabs_.order.size();
  // The slot only addresses the strip: the KIND is the tab's identity, so
  // every material/activation branch keeps keying it.
  git_panel_tabs_.active = git_panel_tabs_.order[index];
  git_panel_->set_active_tab(index);
  // set_rows resets the selection to the first row when this tab's rows
  // carry no path (the ref lists do not): a switch always lands on the first
  // actionable line.
  git_panel_push_active_rows();
  // The viewport and reveal latch belong to the tab that was showing.
  git_panel_->reset_scroll();
  git_panel_request_active_load();
}

void App::git_panel_push_active_rows() {
  if (git_panel_ == nullptr)
    return;
  const bool no_repo = git_cache_ == nullptr || !git_cache_->root();
  git_panel_->set_prefix_bytes(git_panel_tabs_.active == kStatusTab ? 2 : 0);
  switch (git_panel_tabs_.active) {
  case kBranchesTab:
    if (no_repo)
      git_panel_->set_empty_text("No repository");
    else
      git_panel_->set_empty_text(git_panel_tabs_.branches_loaded
                                     ? "No branches"
                                     : "Loading branches…");
    git_panel_->set_rows(git_panel_tabs_.branch_rows);
    return;
  case kTagsTab:
    if (no_repo)
      git_panel_->set_empty_text("No repository");
    else
      git_panel_->set_empty_text(git_panel_tabs_.tags_loaded
                                     ? "No tags"
                                     : "Loading tags…");
    git_panel_->set_rows(git_panel_tabs_.tag_rows);
    return;
  case kRemotesTab:
    if (no_repo)
      git_panel_->set_empty_text("No repository");
    else
      git_panel_->set_empty_text(git_panel_tabs_.remotes_loaded
                                     ? "No remotes"
                                     : "Loading remotes…");
    git_panel_->set_rows(git_panel_tabs_.remote_rows);
    return;
  case kHistoryTab:
    // Log_cache is the source: rebuild from the cached pages before painting
    // so a revisit within the TTL shows the loaded list, not "Loading…".
    rebuild_git_panel_history_rows();
    git_panel_->set_empty_text(git_panel_tabs_.history_empty);
    git_panel_->set_rows(git_panel_tabs_.history_rows);
    return;
  case kStashTab:
    if (no_repo)
      git_panel_->set_empty_text("No repository");
    else
      git_panel_->set_empty_text(git_panel_tabs_.stashes_loaded
                                     ? "No stashes"
                                     : "Loading stashes…");
    git_panel_->set_rows(git_panel_tabs_.stash_rows);
    return;
  case kWorktreesTab:
    if (no_repo)
      git_panel_->set_empty_text("No repository");
    else
      git_panel_->set_empty_text(git_panel_tabs_.worktrees_loaded
                                     ? "No worktrees"
                                     : "Loading worktrees…");
    git_panel_->set_rows(git_panel_tabs_.worktree_rows);
    return;
  default:
    git_panel_->set_empty_text(git_panel_tabs_.status_empty);
    git_panel_->set_rows(git_panel_tabs_.status_rows);
    return;
  }
}

void App::git_panel_request_active_load(bool loaded_only) {
  if (git_panel_ == nullptr)
    return;
  const auto now = git_panel_list_now();
  const auto want = [&](bool loaded, std::chrono::steady_clock::time_point at,
                        Git_tab_kind kind) {
    const bool expired = git_panel_list_expired(
        now, at, git_panel_list_ttl(kind, git_panel_list_ttl_override_));
    return loaded_only ? (loaded && expired) : (!loaded || expired);
  };
  switch (git_panel_tabs_.active) {
  case kBranchesTab:
    if (want(git_panel_tabs_.branches_loaded,
             git_panel_tabs_.branches_loaded_at, kBranchesTab))
      static_cast<void>(git_panel_request_branches());
    return;
  case kTagsTab:
    if (want(git_panel_tabs_.tags_loaded,
             git_panel_tabs_.tags_loaded_at, kTagsTab))
      static_cast<void>(git_panel_request_tags());
    return;
  case kRemotesTab:
    if (want(git_panel_tabs_.remotes_loaded,
             git_panel_tabs_.remotes_loaded_at, kRemotesTab))
      static_cast<void>(git_panel_request_remotes());
    return;
  case kHistoryTab:
    // The TTL policy lives in Log_cache: ensure_page is a no-op while a cold
    // or in-flight page covers the request.
    if (git_log_cache_ != nullptr)
      static_cast<void>(git_log_cache_->ensure_page(
          0, git::Log_cache::k_default_page));
    return;
  case kStashTab:
    if (want(git_panel_tabs_.stashes_loaded,
             git_panel_tabs_.stashes_loaded_at, kStashTab))
      static_cast<void>(git_panel_request_stashes());
    return;
  case kWorktreesTab:
    if (want(git_panel_tabs_.worktrees_loaded,
             git_panel_tabs_.worktrees_loaded_at, kWorktreesTab))
      static_cast<void>(git_panel_request_worktrees());
    return;
  default:
    return;
  }
}

bool App::git_panel_request_branches() {
  if (!git_client_ || !git_cache_ || !git_cache_->root() ||
      git_client_->shutting_down())
    return false;
  // One read in flight per kind: an install during the read must not stack a
  // second worker that could settle out of order.
  for (const Git_panel_load &load : git_panel_loads_)
    if (load.kind == Git_panel_load::Kind::branches)
      return true;
  git::Branch_request request =
      git_client_->request_branches(*git_cache_->root());
  if (request.slot == nullptr || request.id == 0)
    return false;
  Git_panel_load load;
  load.kind = Git_panel_load::Kind::branches;
  load.generation = git_cache_->generation();
  load.slot = std::move(request.slot);
  git_panel_loads_.push_back(std::move(load));
  ++git_panel_branch_loads_;
  return true;
}

bool App::git_panel_request_tags() {
  if (!git_client_ || !git_cache_ || !git_cache_->root() ||
      git_client_->shutting_down())
    return false;
  for (const Git_panel_load &load : git_panel_loads_)
    if (load.kind == Git_panel_load::Kind::tags)
      return true;
  git::Tag_request request = git_client_->request_tags(*git_cache_->root());
  if (request.slot == nullptr || request.id == 0)
    return false;
  Git_panel_load load;
  load.kind = Git_panel_load::Kind::tags;
  load.generation = git_cache_->generation();
  load.slot = std::move(request.slot);
  git_panel_loads_.push_back(std::move(load));
  ++git_panel_tag_loads_;
  return true;
}

bool App::git_panel_request_remotes() {
  if (!git_client_ || !git_cache_ || !git_cache_->root() ||
      git_client_->shutting_down())
    return false;
  for (const Git_panel_load &load : git_panel_loads_)
    if (load.kind == Git_panel_load::Kind::remotes)
      return true;
  git::Remote_request request =
      git_client_->request_remotes(*git_cache_->root());
  if (request.slot == nullptr || request.id == 0)
    return false;
  Git_panel_load load;
  load.kind = Git_panel_load::Kind::remotes;
  load.generation = git_cache_->generation();
  load.slot = std::move(request.slot);
  git_panel_loads_.push_back(std::move(load));
  ++git_panel_remote_loads_;
  return true;
}

bool App::git_panel_request_stashes() {
  if (!git_client_ || !git_cache_ || !git_cache_->root() ||
      git_client_->shutting_down())
    return false;
  for (const Git_panel_load &load : git_panel_loads_)
    if (load.kind == Git_panel_load::Kind::stashes)
      return true;
  git::Stash_request request =
      git_client_->request_stashes(*git_cache_->root());
  if (request.slot == nullptr || request.id == 0)
    return false;
  Git_panel_load load;
  load.kind = Git_panel_load::Kind::stashes;
  load.generation = git_cache_->generation();
  load.slot = std::move(request.slot);
  git_panel_loads_.push_back(std::move(load));
  ++git_panel_stash_loads_;
  return true;
}

bool App::git_panel_request_worktrees() {
  if (!git_client_ || !git_cache_ || !git_cache_->root() ||
      git_client_->shutting_down())
    return false;
  for (const Git_panel_load &load : git_panel_loads_)
    if (load.kind == Git_panel_load::Kind::worktrees)
      return true;
  git::Worktree_request request =
      git_client_->request_worktrees(*git_cache_->root());
  if (request.slot == nullptr || request.id == 0)
    return false;
  Git_panel_load load;
  load.kind = Git_panel_load::Kind::worktrees;
  load.generation = git_cache_->generation();
  load.slot = std::move(request.slot);
  git_panel_loads_.push_back(std::move(load));
  ++git_panel_worktree_loads_;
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
  git_panel_tabs_.status_rows = std::move(rows);
  git_panel_tabs_.status_empty = std::move(empty);
  if (git_panel_tabs_.active == kStatusTab)
    git_panel_push_active_rows();
}

void App::git_panel_open_selected() {
  if (git_panel_ == nullptr)
    return;
  const std::size_t selected = git_panel_->selected();
  if (selected >= git_panel_->rows().size())
    return;
  // The row is COPIED: activation may rebuild the material (a refresh, a tab
  // switch), and the reference would dangle.
  const ui::Git_view::Row row = git_panel_->rows()[selected];
  if (row.header)
    return;
  git_panel_activate(row);
}

void App::git_panel_activate(const ui::Git_view::Row &row) {
  if (git_panel_ == nullptr)
    return;
  // The row's meaning comes from the tab, not the callback payload: the ref
  // lists carry no path and the data tabs carry their identity in `id`.
  if (git_panel_tabs_.active == kBranchesTab) {
    // A single click views the branch's latest commit in the read-only detail
    // buffer; the keyboard (Enter) and the double click run the checkout
    // (docs/phase18-git.md: click views, double click checks out). A stray
    // click must not mutate the tree.
    if (git_panel_->activate_clicks() == 1) {
      static_cast<void>(git_panel_request_commit(row.id));
      return;
    }
    command::Command *checkout =
        commands_.find_by_name("git_checkout_branch");
    if (checkout == nullptr) {
      // OTTER_NO_PLUGIN: the kernel panel still works, the action does not.
      status_notice_ = "No git action plugin";
      return;
    }
    if (auto ran = commands_.execute(checkout->id); !ran)
      status_notice_ = "Git checkout is unavailable";
    return;
  }
  if (git_panel_tabs_.active == kTagsTab) {
    status_notice_ = "Use the row menu for tag actions";
    return;
  }
  if (git_panel_tabs_.active == kRemotesTab) {
    status_notice_ = "Use the row menu for remote actions";
    return;
  }
  if (git_panel_tabs_.active == kHistoryTab) {
    static_cast<void>(git_panel_request_commit(row.id));
    return;
  }
  if (git_panel_tabs_.active == kStashTab) {
    const std::string &ref = row.id;
    if (ref.empty())
      return;
    // Dedupe by title, exactly like a commit detail: the same stash is one
    // buffer, and a racing second Enter must not queue a second read.
    const std::string title = ref + " (stash)";
    if (focus_tab_named(title))
      return;
    if (git_stash_patch_) {
      if (git_stash_patch_->ref == ref)
        return; // already loading this one
      // One in-flight read: reuse a ready buffer already open for the other
      // stash; otherwise say why nothing happened instead of dropping it.
      status_notice_ = "A stash diff is still loading";
      return;
    }
    if (!git_client_ || !git_cache_ || !git_cache_->root()) {
      status_notice_ = "No repository";
      return;
    }
    git::Stash_patch_request request =
        git_client_->request_stash_patch(*git_cache_->root(), ref);
    if (request.slot == nullptr) {
      status_notice_ = "Stash diff unavailable";
      return;
    }
    // Keep even a synchronously rejected read (id 0): its error is reported
    // by the service drain like any worker failure.
    git_stash_patch_ = Stash_patch_pending{ref, git_cache_->generation(),
                                           std::move(request.slot)};
    status_notice_ = "Loading stash…";
    return;
  }
  if (git_panel_tabs_.active == kWorktreesTab) {
    // A single click only selects (the Branches rule); Enter and the double
    // click switch the workspace. The switch is the existing set_workspace:
    // rediscovery, generation bump and session identity follow from it.
    if (git_panel_->activate_clicks() == 1)
      return;
    // The target is COPIED: set_workspace runs discovery and a future
    // synchronous rebuild here would dangle this row reference.
    const std::string target = row.id;
    if (target.empty() || row.current)
      return; // a header/missing row, or already the current checkout
    std::error_code ec;
    if (!std::filesystem::is_directory(target, ec)) {
      // A removed path reports ENOENT (not an error for the user): only a
      // real access failure is "unavailable".
      const bool gone = !ec || ec == std::errc::no_such_file_or_directory ||
                        ec == std::errc::not_a_directory;
      status_notice_ = gone ? "Worktree directory is missing"
                            : "Worktree directory is unavailable";
      return;
    }
    status_notice_ =
        set_workspace(target) ? "Workspace: " + target
                              : "Cannot switch to " + target;
    return;
  }
  const std::string &path = row.path;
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
  bool deleted = false;
  if (const auto &snapshot = git_cache_->get()) {
    for (const git::File_status &file : snapshot->files) {
      if (file.path != path)
        continue;
      if (file.worktree == git::Change::untracked)
        untracked = true;
      else if (!file.unmerged && file.index != git::Change::none)
        range = git::Diff_range::index_vs_head;
      deleted = file.worktree == git::Change::deleted;
      break;
    }
  }
  if (untracked)
    static_cast<void>(open_diff_untracked(path));
  else if (range == git::Diff_range::worktree_vs_index && !deleted &&
           open_buffer_diff(path))
    return; // EXT19: an open dirty buffer diffed against the index
  else
    static_cast<void>(open_diff(path, range));
}

} // namespace otter::app

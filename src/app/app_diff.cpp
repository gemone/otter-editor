// The diff split view (phase 18, V3b). `open_diff` validates and queues a
// unified-diff read; the service tick then fetches both side texts (git show
// or a direct worktree read), builds a row split with one generated
// read-only tab per side, and records the pair. The pair lives until one of
// its tabs closes; a second `open_diff` for the same range re-focuses it.
//
// Every stage runs on the main thread: the client's worker only settles its
// slot, and this module reads that slot from service_diff_jobs(). Scroll
// synchronization maps the focused side's anchor through the parsed diff
// (git/diff_map.h) and hands it to the sibling pane.

#include "app/app.h"

#include "file/file.h"
#include "git/cache.h"
#include "git/client.h"
#include "git/diff_map.h"
#include "platform/config.h"
#include "ui/editor_view.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <fstream>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace otter::app {
namespace {

// The runner's capture cap: a side above it fails closed instead of showing
// a silently truncated prefix.
constexpr std::size_t kDiffSideCap = 8 * 1024 * 1024;

bool worktree_range(git::Diff_range range) {
  return range == git::Diff_range::worktree_vs_index ||
         range == git::Diff_range::worktree_vs_head;
}

// The exact side labels the split tabs carry: the pre-image and the
// post-image name of the comparison.
std::string old_label(git::Diff_range range, const std::string &a) {
  switch (range) {
  case git::Diff_range::worktree_vs_index:
    return "index";
  case git::Diff_range::index_vs_head:
  case git::Diff_range::worktree_vs_head:
    return "HEAD";
  case git::Diff_range::commit_range:
    return a.substr(0, 7);
  }
  return {};
}

std::string new_label(git::Diff_range range, const std::string &b) {
  switch (range) {
  case git::Diff_range::worktree_vs_index:
  case git::Diff_range::worktree_vs_head:
    return "worktree";
  case git::Diff_range::index_vs_head:
    return "index";
  case git::Diff_range::commit_range:
    return b.substr(0, 7);
  }
  return {};
}

std::string side_name(const char *prefix, const std::string &path,
                      const std::string &label) {
  return std::string(prefix) + path + " (" + label + ")";
}

// The `git show <rev>:<path>` spec: an empty revision is the index (`:path`).
std::string show_spec(const std::string &rev, const std::string &path) {
  return rev.empty() ? ":" + path : rev + ":" + path;
}

struct Side_poll {
  bool pending = false;
  bool ok = false;
  bool truncated = false;
  std::string text;
  std::string error;
};

// Reads one settled raw slot on the main thread. The slot is moved out of
// because the build never reads it again.
Side_poll poll_git_side(const std::shared_ptr<git::Git_slot> &slot) {
  Side_poll out;
  if (!slot) {
    out.ok = true;
    return out;
  }
  std::lock_guard lock(slot->mutex);
  if (!slot->done) {
    out.pending = true;
    return out;
  }
  if (slot->cancelled) {
    out.error = "cancelled";
    return out;
  }
  if (slot->no_repo) {
    out.error = "not a git repository";
    return out;
  }
  if (slot->failed) {
    out.error = slot->error.empty() ? "git show failed" : slot->error;
    out.truncated = out.error.find("truncated") != std::string::npos;
    return out;
  }
  out.ok = true;
  out.text = std::move(slot->out);
  return out;
}

// The empty side of an untracked comparison: a zero-byte file under the
// cache dir. The client's --no-index request takes a caller-owned temp path;
// service_diff_jobs removes it when the diff settles (an aborted quit may
// leave one zero-byte file behind, which is harmless).
std::filesystem::path make_untracked_temp() {
  const std::filesystem::path cache = platform::cache_dir();
  if (cache.empty())
    return {};
  const std::filesystem::path dir = cache / "git-diff";
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  if (ec)
    return {};
  static std::atomic<std::uint64_t> sequence{0};
  const auto stamp =
      std::chrono::steady_clock::now().time_since_epoch().count();
  const std::filesystem::path file =
      dir / ("untracked-" + std::to_string(stamp) + "-" +
             std::to_string(sequence.fetch_add(1)) + ".tmp");
  std::ofstream out(file, std::ios::binary | std::ios::trunc);
  if (!out.good())
    return {};
  out.close();
  if (!out.good())
    return {};
  return file;
}

} // namespace

bool App::open_diff(std::string path, git::Diff_range range, std::string a,
                    std::string b) {
  return open_diff_impl(std::move(path), range, std::move(a), std::move(b),
                        /*untracked=*/false);
}

bool App::open_diff_untracked(std::string path) {
  return open_diff_impl(std::move(path), git::Diff_range::worktree_vs_index,
                        std::string{}, std::string{}, /*untracked=*/true);
}

bool App::open_diff_impl(std::string path, git::Diff_range range, std::string a,
                         std::string b, bool untracked) {
  if (path.empty() || path.find('\0') != std::string::npos) {
    status_notice_ = "No file path";
    return false;
  }
  if (range == git::Diff_range::commit_range && (a.empty() || b.empty())) {
    status_notice_ = "A commit range needs two revisions";
    return false;
  }
  git::Client *client = git_client();
  git::State_cache *cache = git_cache();
  if (client == nullptr || cache == nullptr || !cache->root()) {
    status_notice_ = "Not a git repository";
    return false;
  }
  // Prune first: a half-dead pair's surviving side is retired there, so a
  // rebuild reuses the pane without stacking another stale snapshot.
  prune_diff_pairs();
  // A live pair for the identical request is re-focused, never duplicated.
  for (const Diff_pair &pair : diff_pairs_) {
    if (pair.path == path && pair.range == range && pair.a == a &&
        pair.b == b && pair.untracked == untracked && reuse_diff_pair(pair)) {
      return true;
    }
  }
  // An identical request already in flight (the diff or a side fetch still
  // pending) must not queue a second build: that would open a duplicate
  // split when both settle. A build from an older generation is about to
  // be dropped, so it never answers the new request.
  for (const Diff_build &build : diff_builds_)
    if (build.path == path && build.range == range && build.a == a &&
        build.b == b && build.untracked == untracked &&
        build.generation == cache->generation())
      return true;

  Diff_build build;
  build.id = next_diff_id_++;
  build.path = std::move(path);
  build.range = range;
  build.a = std::move(a);
  build.b = std::move(b);
  build.generation = cache->generation();
  build.untracked = untracked;

  git::Diff_request request;
  if (untracked) {
    // `git diff` has no index side for a file git does not know: compare an
    // empty temp file against the worktree path with --no-index (exit 1
    // means "there are differences", which the client treats as success).
    const std::filesystem::path temp = make_untracked_temp();
    if (temp.empty()) {
      status_notice_ = "Cannot read the diff";
      return false;
    }
    // The client's request takes the path's narrow spelling (the std::string
    // member keeps the temp removable; std::filesystem::path does not
    // convert to std::string on MSVC).
    build.temp_path = temp.string();
    request = client->request_diff_no_index(*cache->root(), build.temp_path,
                                            build.path);
  } else {
    request = client->request_diff(*cache->root(), range, build.path, build.a,
                                   build.b);
  }
  if (request.slot == nullptr || request.id == 0) {
    if (!build.temp_path.empty()) {
      std::error_code ec;
      std::filesystem::remove(build.temp_path, ec);
    }
    status_notice_ = "Cannot read the diff";
    return false;
  }
  build.diff_slot = std::move(request.slot);
  diff_builds_.push_back(std::move(build));
  return true;
}

std::size_t App::diff_pair_count() {
  prune_diff_pairs();
  return diff_pairs_.size();
}

bool App::service_diff_jobs() {
  if (diff_builds_.empty())
    return false;
  // Pick one build with a settled stage. Building a pair opens tabs and
  // fires hooks (which may queue another diff), so a local moved-out copy
  // keeps this pass independent of vector reallocation.
  std::size_t pick = diff_builds_.size();
  for (std::size_t i = 0; i < diff_builds_.size(); ++i) {
    Diff_build &build = diff_builds_[i];
    if (!build.diff_settled) {
      if (build.diff_slot) {
        std::lock_guard lock(build.diff_slot->mutex);
        if (build.diff_slot->done) {
          pick = i;
          break;
        }
      }
      continue;
    }
    if (build.old_slot && !build.old_ready) {
      std::lock_guard lock(build.old_slot->mutex);
      if (build.old_slot->done) {
        pick = i;
        break;
      }
    }
    if (build.new_slot && !build.new_ready) {
      std::lock_guard lock(build.new_slot->mutex);
      if (build.new_slot->done) {
        pick = i;
        break;
      }
    }
  }
  if (pick == diff_builds_.size())
    return false;
  Diff_build build = std::move(diff_builds_[pick]);
  diff_builds_.erase(diff_builds_.begin() +
                     static_cast<std::ptrdiff_t>(pick));

  // Every stage re-checks the workspace: a switch while the diff or a side
  // fetch was pending must drop the build, never open the old repository's
  // side texts in the new workspace.
  if (git_cache_ == nullptr || !git_cache_->root() ||
      build.generation != git_cache_->generation()) {
    // The stale build went away; its untracked temp file goes with it.
    if (!build.temp_path.empty()) {
      std::error_code ec;
      std::filesystem::remove(build.temp_path, ec);
    }
    return true;
  }

  bool keep = true;
  bool acted = false;
  if (!build.diff_settled) {
    acted = true; // every path below settles, fails or drops the build
    std::optional<git::File_diff> diff;
    bool cancelled = false;
    bool no_repo = false;
    bool failed = false;
    std::string error;
    {
      std::lock_guard lock(build.diff_slot->mutex);
      cancelled = build.diff_slot->cancelled;
      no_repo = build.diff_slot->no_repo;
      failed = build.diff_slot->failed;
      error = build.diff_slot->error;
      diff = std::move(build.diff_slot->diff);
    }
    // The untracked form's empty side file has done its job once the diff
    // settled, whatever the outcome.
    if (!build.temp_path.empty()) {
      std::error_code ec;
      std::filesystem::remove(build.temp_path, ec);
      build.temp_path.clear();
    }
    if (cancelled ||
        (git_cache_ != nullptr && build.generation != git_cache_->generation())) {
      keep = false;
    } else if (no_repo) {
      status_notice_ = "Not a git repository";
      keep = false;
    } else if (failed) {
      status_notice_ = error.empty() ? "git diff failed" : error;
      keep = false;
    } else if (!diff) {
      status_notice_ = "No changes: " + build.path;
      keep = false;
    } else if (diff->binary) {
      status_notice_ = "Binary file: " + build.path;
      keep = false;
    } else {
      // The no-index diff names the empty temp as its old side; the pair's
      // old side is empty by definition, and the new side is the path.
      build.old_path = build.untracked ? std::string{} : diff->old_path;
      build.new_path = build.untracked ? build.path : diff->new_path;
      build.diff = std::move(*diff);
      build.diff_settled = true;
      keep = start_diff_side_fetches(build);
    }
  }

  if (keep && build.diff_settled) {
    if (build.old_slot && !build.old_ready) {
      Side_poll side = poll_git_side(build.old_slot);
      if (side.pending) {
        diff_builds_.push_back(std::move(build));
        return acted;
      }
      if (!side.ok) {
        status_notice_ =
            side.truncated ? "Diff too large: " + build.path : side.error;
        keep = false;
      } else {
        build.old_text = std::move(side.text);
        build.old_ready = true;
        acted = true;
      }
    }
    if (keep && build.new_slot && !build.new_ready) {
      Side_poll side = poll_git_side(build.new_slot);
      if (side.pending) {
        diff_builds_.push_back(std::move(build));
        return acted;
      }
      if (!side.ok) {
        status_notice_ =
            side.truncated ? "Diff too large: " + build.path : side.error;
        keep = false;
      } else {
        build.new_text = std::move(side.text);
        build.new_ready = true;
        acted = true;
      }
    }
  }

  if (keep && build.diff_settled && build.old_ready && build.new_ready) {
    static_cast<void>(build_diff_pair(build));
    keep = false;
  }
  if (keep)
    diff_builds_.push_back(std::move(build));
  return true; // built a pair or dropped the build with a notice
}

bool App::start_diff_side_fetches(Diff_build &build) {
  git::Client *client = git_client();
  if (client == nullptr || git_cache_ == nullptr || !git_cache_->root()) {
    status_notice_ = "Not a git repository";
    return false;
  }
  const std::filesystem::path root = *git_cache_->root();

  // Old side.
  if (build.old_path.empty()) {
    build.old_ready = true;
  } else {
    std::string rev;
    switch (build.range) {
    case git::Diff_range::worktree_vs_index:
      rev.clear(); // the index spec
      break;
    case git::Diff_range::index_vs_head:
    case git::Diff_range::worktree_vs_head:
      rev = "HEAD";
      break;
    case git::Diff_range::commit_range:
      rev = build.a;
      break;
    }
    git::Git_request request =
        client->request_raw(root, {"show", show_spec(rev, build.old_path)});
    if (request.slot == nullptr) {
      status_notice_ = "Cannot read the old side";
      return false;
    }
    build.old_slot = std::move(request.slot);
  }

  // New side.
  if (build.new_path.empty()) {
    build.new_ready = true;
  } else if (worktree_range(build.range)) {
    const std::filesystem::path file = root / build.new_path;
    std::error_code ec;
    const auto size = std::filesystem::file_size(file, ec);
    if (ec) {
      status_notice_ = "Cannot read '" + file.string() + "': " + ec.message();
      return false;
    }
    if (size > kDiffSideCap) {
      status_notice_ = "Diff too large: " + build.path;
      return false;
    }
    auto content = file::read_all(file.string());
    if (!content) {
      status_notice_ = file::message(content.error());
      return false;
    }
    if (content->size() > kDiffSideCap) {
      status_notice_ = "Diff too large: " + build.path;
      return false;
    }
    build.new_text = std::move(*content);
    build.new_ready = true;
  } else {
    std::string rev;
    switch (build.range) {
    case git::Diff_range::index_vs_head:
      rev.clear(); // the index spec
      break;
    case git::Diff_range::commit_range:
      rev = build.b;
      break;
    case git::Diff_range::worktree_vs_index:
    case git::Diff_range::worktree_vs_head:
      break;
    }
    git::Git_request request =
        client->request_raw(root, {"show", show_spec(rev, build.new_path)});
    if (request.slot == nullptr) {
      status_notice_ = "Cannot read the new side";
      return false;
    }
    build.new_slot = std::move(request.slot);
  }
  return true;
}

bool App::build_diff_pair(Diff_build &build) {
  Editor_pane *left = focused_editor_pane();
  if (left == nullptr) {
    status_notice_ = "No editor pane";
    return false;
  }
  const std::string left_id = left->id;
  // The right side returns to the pane the last pair used while that pane
  // still exists: closing one side and reopening must not nest another
  // split (repeated cycles would hit the pane/depth caps and orphan
  // generated tabs).
  Editor_pane *right = nullptr;
  bool created_split = false;
  if (!diff_right_pane_.empty() && diff_right_pane_ != left_id) {
    for (const auto &pane : editor_panes_)
      if (pane->id == diff_right_pane_)
        right = pane.get();
    if (right != nullptr && !focus_manager_.set_focus(right->id))
      right = nullptr;
  }
  if (right == nullptr) {
    const std::size_t before = editor_panes_.size();
    // Row split (side by side); focus lands in the new right pane. Both side
    // tabs open AFTER the split, so the user's tab is carried, never
    // replaced.
    split_editor_pane(ui::Split_direction::row);
    if (editor_panes_.size() <= before)
      return false; // refused; split_editor_pane set the notice
    right = focused_editor_pane();
    if (right == nullptr || right->id == left_id) {
      status_notice_ = "Cannot split this editor pane";
      return false;
    }
    created_split = true;
    diff_right_pane_ = right->id;
  }
  const std::string right_id = right->id;

  // A refusal must not leave a half-built pair: the side tab opened in THIS
  // build is destroyed, and a split created in THIS build is collapsed
  // (its only other tab is the carried user tab, still held by the left
  // pane). A pane reused from an earlier pair is never closed — it may
  // hold clean user tabs of its own.
  std::uint64_t opened_side = 0;
  const auto abandon = [&]() {
    if (opened_side != 0)
      static_cast<void>(teardown_tab(opened_side));
    if (created_split && focus_manager_.set_focus(right_id))
      close_focused_editor_pane();
    return false;
  };

  const std::string left_name =
      side_name("a/", build.old_path, old_label(build.range, build.a));
  const std::string right_name =
      side_name("b/", build.new_path, new_label(build.range, build.b));

  // Right side first (focus is already there), then the left pane.
  if (!open_buffer_text(right_name, std::move(build.new_text), true)) {
    status_notice_ = "Cannot open the diff side";
    return abandon();
  }
  opened_side = tab().id;
  const std::uint64_t right_tab = opened_side;
  if (!focus_manager_.set_focus(left_id) || focused_editor_pane() == nullptr ||
      focused_editor_pane()->id != left_id) {
    status_notice_ = "Cannot focus the diff pane";
    return abandon();
  }
  if (!open_buffer_text(left_name, std::move(build.old_text), true)) {
    status_notice_ = "Cannot open the diff side";
    return abandon();
  }
  const std::uint64_t left_tab = tab().id;

  Diff_pair pair;
  pair.left_tab = left_tab;
  pair.right_tab = right_tab;
  pair.left_pane = left_id;
  pair.right_pane = right_id;
  pair.path = build.path;
  pair.range = build.range;
  pair.a = build.a;
  pair.b = build.b;
  pair.generation = build.generation;
  pair.untracked = build.untracked;
  pair.diff = std::move(build.diff);
  diff_pairs_.push_back(std::move(pair));
  return true;
}

bool App::reuse_diff_pair(const Diff_pair &pair) {
  Editor_pane *left = nullptr;
  Editor_pane *right = nullptr;
  for (const auto &pane : editor_panes_) {
    if (pane->id == pair.left_pane)
      left = pane.get();
    else if (pane->id == pair.right_pane)
      right = pane.get();
  }
  if (left == nullptr || right == nullptr)
    return false;
  if (find_tab_by_id(pair.left_tab) == nullptr ||
      find_tab_by_id(pair.right_tab) == nullptr)
    return false;
  if (!left->tabs.holds_id(pair.left_tab) ||
      !right->tabs.holds_id(pair.right_tab))
    return false;
  // Activate each side tab, then leave focus on the left pane.
  if (focus_manager_.set_focus(right->id)) {
    const std::size_t index = right->tabs.index_of_id(pair.right_tab);
    if (index != Pane_tabs::npos && right->tabs.active != index)
      activate_tab(index);
  }
  if (!focus_manager_.set_focus(left->id))
    return false;
  const std::size_t index = left->tabs.index_of_id(pair.left_tab);
  if (index != Pane_tabs::npos && left->tabs.active != index)
    activate_tab(index);
  return true;
}

void App::prune_diff_pairs() {
  // A pair from another workspace generation shows the old repository's
  // bytes: it is not the current repository's view, so it never re-focuses
  // or sync-scrolls (its tabs stay open as standalone snapshots).
  const bool bound = git_cache_ != nullptr && bool(git_cache_->root());
  const std::uint64_t generation =
      git_cache_ != nullptr ? git_cache_->generation() : 0;
  const auto alive = [this](const std::string &pane_id,
                            std::uint64_t tab_id) {
    if (find_tab_by_id(tab_id) == nullptr)
      return false;
    for (const auto &pane : editor_panes_)
      if (pane->id == pane_id)
        return pane->tabs.holds_id(tab_id);
    return false;
  };
  // A half-dead pair (one side closed) leaves the other side's generated
  // tab behind; retiring it here keeps a rebuild from stacking stale
  // snapshots into the reused pane. The survivors are collected first —
  // teardown_tab runs user hooks, and a hook may call back in.
  std::vector<std::uint64_t> retiring;
  for (auto it = diff_pairs_.begin(); it != diff_pairs_.end();) {
    const bool left = alive(it->left_pane, it->left_tab);
    const bool right = alive(it->right_pane, it->right_tab);
    if (!bound || it->generation != generation) {
      it = diff_pairs_.erase(it); // stale workspace: keep both snapshots
      continue;
    }
    if (!left && !right) {
      it = diff_pairs_.erase(it);
      continue;
    }
    if (left && right) {
      ++it;
      continue;
    }
    retiring.push_back(left ? it->left_tab : it->right_tab);
    it = diff_pairs_.erase(it);
  }
  for (const std::uint64_t tab_id : retiring)
    static_cast<void>(teardown_tab(tab_id));
}

bool App::sync_diff_scroll() {
  Editor_pane *focused = focused_editor_pane();
  if (focused == nullptr || focused->tab() == nullptr)
    return false;
  const std::uint64_t tab_id = focused->tab()->id;
  for (const Diff_pair &pair : diff_pairs_) {
    bool from_old = false;
    std::uint64_t sibling_tab = 0;
    std::string sibling_pane_id;
    if (pair.left_pane == focused->id && pair.left_tab == tab_id) {
      from_old = true;
      sibling_tab = pair.right_tab;
      sibling_pane_id = pair.right_pane;
    } else if (pair.right_pane == focused->id && pair.right_tab == tab_id) {
      from_old = false;
      sibling_tab = pair.left_tab;
      sibling_pane_id = pair.left_pane;
    } else {
      continue;
    }
    Editor_pane *sibling = nullptr;
    for (const auto &pane : editor_panes_)
      if (pane->id == sibling_pane_id)
        sibling = pane.get();
    Tab *target = find_tab_by_id(sibling_tab);
    if (sibling == nullptr || target == nullptr ||
        sibling->tab() == nullptr || sibling->tab()->id != sibling_tab)
      continue;
    const editor::Visual_row anchor = focused->view->scroll_anchor();
    const std::int64_t target_lines =
        static_cast<std::int64_t>(target->doc.line_count());
    const std::int64_t mapped =
        git::map_line(pair.diff, from_old,
                      static_cast<std::int64_t>(anchor.line) + 1, target_lines);
    editor::Visual_row out;
    out.line = static_cast<std::size_t>(mapped > 0 ? mapped - 1 : 0);
    out.segment = 0;
    sibling->view->set_scroll_anchor(out);
    sibling->scroll_by_tab[sibling_tab] = out;
    return true;
  }
  return false;
}

} // namespace otter::app

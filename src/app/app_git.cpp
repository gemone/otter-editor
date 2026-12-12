// Git status wiring for the App (phase 18): workspace discovery, repository
// install, `.git` watch invalidation, the service-seam poll, and (V1b) the
// derived display state the status bar and the file tree consume.
//
// Refresh cadence: while a repository is bound and the startup dashboard is
// not engaged, every service tick calls ensure_fresh(); the cache's 5 s TTL
// (and its dirty flag) throttle the actual `git status` subprocess, so an
// idle repository pays one status per five seconds, not one per frame. The
// `.git` watches degrade to that TTL when the watcher is absent or a
// registration fails.

#include "app/app.h"

// app_internal.h inlines a ScriptEngine hook and a ui metric constant, so
// those definitions must precede it (the same include order app.cpp and
// app_files.cpp use).
#include "script/script.h"
#include "ui/metrics.h"
#include "ui/text_fit.h"

#include "log/log.h"

#include "app/app_internal.h"
#include "git/cache.h"
#include "git/client.h"
#include "git/log_cache.h"
#include "git/presentation.h"
#include "ui/file_tree_view.h"

#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <system_error>

namespace otter::app {
using namespace detail;

file::File_watcher *App::ensure_watcher() {
  // One backend for every registration kind: open documents, expanded tree
  // dirs and the repository's invalidation targets.
  if (!watcher_)
    watcher_ = file::File_watcher::create();
  return watcher_.get();
}

void App::git_bind_workspace() {
  if (!git_client_)
    return;
  // This runs from the constructor's set_workspace too, before any panel or
  // tab exists: it may only touch the client, the cache and (lazily, later
  // in git_sync_watches) the watcher backend.
  git_client_->discover(workspace_root_);
  // The previous repository is stale the moment the workspace moves: drop
  // the snapshot now so the discovery's install is the only writer.
  if (git_cache_ && git_cache_->root())
    git_cache_->bind(std::nullopt);
  if (git_log_cache_ && git_log_cache_->root())
    git_log_cache_->bind(std::nullopt);
  // The workspace moved even when the repository did not (a subdirectory
  // switch inside one repo): the tree root and the workspace filter both
  // changed, so the derived label and marks are stale regardless.
  git_display_stale_ = true;
  // A pending post-save stage names a path in the OLD workspace.
  merge_stage_after_save_.clear();
  git_clear_watches();
}

bool App::git_apply_repo() {
  if (!git_client_ || !git_cache_)
    return false;
  std::optional<std::filesystem::path> root;
  if (const auto &repo = git_client_->repo())
    root = repo->root;
  if (git_cache_->root() == root) {
    // Keep the log cache bound to the same root even if only it moved.
    if (git_log_cache_ && git_log_cache_->root() != root)
      git_log_cache_->bind(root);
    return false;
  }
  git_cache_->bind(root);
  if (git_log_cache_ && git_log_cache_->root() != root)
    git_log_cache_->bind(root);
  git_display_stale_ = true;
  git_sync_watches();
  // A NEW non-null root is the lazy plugin trigger (G-L1's on = list): the
  // same-root re-apply above returns early, so the hook fires once per root.
  if (root)
    emit_script_hook(*this, "on_git_repo");
  return true;
}

bool App::git_status_wanted() const {
  // The status bar and the tree marks are real consumers now: a bound
  // repository outside the startup dashboard always wants a snapshot. The
  // dashboard owns the window before a workspace is engaged and never pays
  // for a status either.
  return git_cache_ && git_cache_->root() && !dashboard_active();
}

char App::git_mark_at(const std::filesystem::path &path) const {
  // Test/Lua accessor, not the per-frame path: normalize the argument once,
  // then one exact lookup.
  const auto it = git_marks_.find(path.lexically_normal());
  return it == git_marks_.end() ? 0 : it->second;
}

bool App::git_update_display() {
  // Runs once per service tick; the derivation (a filesystem probe and a full
  // mark rebuild) runs only after something invalidated it.
  if (!git_display_stale_)
    return false;
  git_display_stale_ = false;

  const git::Repo_status *status =
      git_cache_ && git_cache_->get() ? &*git_cache_->get() : nullptr;
  std::string label;
  git::Status_marks marks;
  if (status != nullptr) {
    std::filesystem::path git_dir;
    if (git_client_ && git_client_->repo())
      git_dir = git_client_->repo()->git_dir;
    // The porcelain headers never carry an in-progress operation; the git
    // dir's own files do (one probe shared with otter.git.status()).
    git::Branch_status branch = status->branch;
    git_fill_operation_flags(branch);
    // A linked worktree's git dir lives under the main repository's
    // .git/worktrees/<name>; the label names it, the main worktree stays bare.
    std::string worktree_name;
    const std::filesystem::path common = git_common_dir();
    if (!git_dir.empty() && !common.empty() && common != git_dir)
      worktree_name = path_string(git_dir.filename()).value_or("");
    label = git::format_branch_label(branch, worktree_name, branch.merging,
                                     branch.rebasing);
    // The tree root may differ from the workspace (otter.filetree.set_root):
    // the marks are keyed in the tree's spelling so the rows hit directly.
    if (git_cache_->root() && !file_tree_.root().empty())
      marks = git::build_status_marks(*status, *git_cache_->root(),
                                      workspace_root_, file_tree_.root());
  }

  const bool label_changed = label != git_branch_text_;
  const bool marks_changed =
      git_marks_.size() != marks.size() || git_marks_ != marks;
  if (!label_changed && !marks_changed)
    return false;

  git_branch_text_ = std::move(label);
  git_marks_ = std::move(marks);
  ++git_display_updates_;
  // The mark provider reads git_marks_ live, so only the empty/non-empty
  // flip needs the file tree panels touched.
  const bool active = !git_marks_.empty();
  if (active != git_marks_active_) {
    git_marks_active_ = active;
    git_sync_marks_provider();
  }
  return true;
}

void App::git_sync_marks_provider() {
  for (ui::Panel *panel : focus_manager_.all_panels())
    if (auto *view = panel->content_as<ui::File_tree_view>())
      git_apply_marks(*view);
}

void App::git_apply_marks(ui::File_tree_view &view) {
  if (!git_marks_active_) {
    view.set_marks({});
    return;
  }
  // The lambda resolves through the live map: a changed snapshot repaints
  // with no re-install (the rows are looked up only when drawn). The tree's
  // nodes carry normalized absolute paths, so this is one exact find per
  // drawn row and no lexical pass on a clean (unmarked) row.
  view.set_marks([this](const std::filesystem::path &path, bool) {
    const auto it = git_marks_.find(path);
    return it == git_marks_.end() ? '\0' : it->second;
  });
}

std::filesystem::path App::git_common_dir() const {
  if (!git_client_ || !git_client_->repo())
    return {};
  const std::filesystem::path &git_dir = git_client_->repo()->git_dir;
  // A linked worktree's git dir carries `commondir` naming the main
  // repository's .git (usually a relative "../../.."). Branch and remote
  // refs live there, not in the per-worktree git dir.
  std::ifstream in(git_dir / "commondir", std::ios::binary);
  std::string line;
  if (!std::getline(in, line))
    return git_dir;
  while (!line.empty() && (line.back() == '\r' || line.back() == '\n'))
    line.pop_back();
  if (line.empty())
    return git_dir;
  const std::filesystem::path common(line);
  if (common.is_absolute())
    return common.lexically_normal();
  return (git_dir / common).lexically_normal();
}

void App::git_sync_watches() {
  git_clear_watches();
  if (!git_client_ || !git_client_->repo() || !git_cache_ || !git_cache_->root())
    return;
  file::File_watcher *watcher = ensure_watcher();
  if (watcher == nullptr)
    return;
  const std::filesystem::path &git_dir = git_client_->repo()->git_dir;
  const std::filesystem::path common = git_common_dir();
  // The watches are invalidation hints only: a failed registration (a
  // missing refs/remotes on a young repository, say) degrades to the TTL.
  const auto watch_file_target = [&](const std::filesystem::path &path) {
    if (!watcher->watch_file(path))
      return;
    const std::string key = watch_key(path);
    if (!key.empty())
      git_watched_.insert(key);
  };
  const auto watch_dir_target = [&](const std::filesystem::path &path) {
    if (!watcher->watch_dir(path))
      return;
    const std::string key = watch_key(path);
    if (!key.empty())
      git_watched_.insert(key);
  };
  // A refs tree nests (refs/heads/feature/x, refs/remotes/origin/main) and
  // watch_dir reports direct entries only, so register every directory in
  // the tree. A later-created directory is caught by the refs-root event,
  // which re-syncs the registrations.
  const auto watch_dir_tree = [&](const std::filesystem::path &root) {
    std::error_code ec;
    if (!std::filesystem::is_directory(root, ec))
      return;
    watch_dir_target(root);
    for (std::filesystem::recursive_directory_iterator it(root, ec), end;
         it != end; it.increment(ec)) {
      if (ec)
        return;
      const std::filesystem::path &path = it->path();
      if (it->is_directory(ec) && !ec)
        watch_dir_target(path);
    }
  };
  watch_file_target(git_dir / "index");
  watch_file_target(git_dir / "HEAD");
  // The refs root itself catches a refs/remotes tree appearing later (a
  // young repository has none at bind time).
  watch_dir_target(common / "refs");
  watch_dir_tree(common / "refs" / "heads");
  watch_dir_tree(common / "refs" / "remotes");
  watch_dir_tree(common / "refs" / "tags");
}

void App::git_clear_watches() {
  if (watcher_ != nullptr)
    for (const std::string &key : git_watched_)
      watcher_->unwatch(key);
  git_watched_.clear();
}

bool App::git_run_argv(std::uint64_t job_id, std::vector<std::string> args) {
  if (!git_client_ || !git_cache_ || !git_cache_->root() ||
      git_client_->shutting_down())
    return false;
  const git::Git_request request =
      git_client_->request_raw(*git_cache_->root(), std::move(args));
  if (request.slot == nullptr || request.id == 0)
    return false; // refused synchronously (bad argv) or shutting down
  git_pending_[job_id] =
      Git_pending_job{std::move(request.slot), git_cache_->generation(), false};
  return true;
}

bool App::git_run_shell(std::uint64_t job_id, std::string command_line) {
  if (!git_client_ || !git_cache_ || !git_cache_->root() ||
      git_client_->shutting_down())
    return false;
  const git::Git_request request =
      git_client_->request_shell(*git_cache_->root(), std::move(command_line));
  if (request.slot == nullptr || request.id == 0)
    return false; // refused synchronously (bad argv) or shutting down
  git_pending_[job_id] =
      Git_pending_job{std::move(request.slot), git_cache_->generation(), false};
  return true;
}

bool App::git_submit_typed(std::uint64_t job_id, git::Git_request request) {
  if (request.slot == nullptr)
    return false; // shutting down: no slot, no callback
  // A synchronously rejected write (id 0, a settled failed slot) is kept the
  // same way: its error must reach the Lua callback.
  git_pending_[job_id] =
      Git_pending_job{std::move(request.slot),
                      git_cache_ != nullptr ? git_cache_->generation() : 0,
                      false};
  return true;
}

bool App::git_stash_pop(std::uint64_t job_id, std::size_t index) {
  if (!git_client_ || !git_cache_ || !git_cache_->root() ||
      git_client_->shutting_down())
    return false;
  return git_submit_typed(
      job_id, git_client_->request_stash_pop(*git_cache_->root(), index));
}

bool App::git_stash_apply(std::uint64_t job_id, std::size_t index) {
  if (!git_client_ || !git_cache_ || !git_cache_->root() ||
      git_client_->shutting_down())
    return false;
  return git_submit_typed(
      job_id, git_client_->request_stash_apply(*git_cache_->root(), index));
}

bool App::git_stash_drop(std::uint64_t job_id, std::size_t index) {
  if (!git_client_ || !git_cache_ || !git_cache_->root() ||
      git_client_->shutting_down())
    return false;
  return git_submit_typed(
      job_id, git_client_->request_stash_drop(*git_cache_->root(), index));
}

bool App::git_reset(std::uint64_t job_id, std::string oid, bool hard) {
  if (!git_client_ || !git_cache_ || !git_cache_->root() ||
      git_client_->shutting_down())
    return false;
  return git_submit_typed(
      job_id,
      git_client_->request_reset(*git_cache_->root(), std::move(oid), hard));
}

bool App::git_would_overwrite(std::uint64_t job_id, std::string target,
                              git::Overwrite_op op) {
  if (!git_client_ || !git_cache_ || !git_cache_->root() ||
      git_client_->shutting_down())
    return false;
  return git_submit_typed(
      job_id, git_client_->request_would_overwrite(*git_cache_->root(),
                                                   std::move(target), op));
}

bool App::git_stash_push(std::uint64_t job_id, std::string message) {
  if (!git_client_ || !git_cache_ || !git_cache_->root() ||
      git_client_->shutting_down())
    return false;
  return git_submit_typed(
      job_id,
      git_client_->request_stash_push(*git_cache_->root(), std::move(message)));
}

bool App::git_worktree_add(std::uint64_t job_id, std::filesystem::path path,
                           std::string branch, git::Worktree_add_mode mode) {
  if (!git_client_ || !git_cache_ || !git_cache_->root() ||
      git_client_->shutting_down())
    return false;
  const bool uses_branch = mode != git::Worktree_add_mode::detached;
  return git_submit_typed(job_id,
                          git_client_->request_worktree_add(
                              *git_cache_->root(), std::move(path), mode,
                              uses_branch ? std::move(branch) : std::string{}));
}

bool App::git_worktree_remove(std::uint64_t job_id, std::filesystem::path path,
                              bool force) {
  if (!git_client_ || !git_cache_ || !git_cache_->root() ||
      git_client_->shutting_down())
    return false;
  return git_submit_typed(
      job_id, git_client_->request_worktree_remove(*git_cache_->root(),
                                                   std::move(path), force));
}

bool App::git_worktree_lock(std::uint64_t job_id,
                            std::filesystem::path path) {
  if (!git_client_ || !git_cache_ || !git_cache_->root() ||
      git_client_->shutting_down())
    return false;
  return git_submit_typed(
      job_id,
      git_client_->request_worktree_lock(*git_cache_->root(), std::move(path)));
}

bool App::git_worktree_unlock(std::uint64_t job_id,
                              std::filesystem::path path) {
  if (!git_client_ || !git_cache_ || !git_cache_->root() ||
      git_client_->shutting_down())
    return false;
  return git_submit_typed(
      job_id,
      git_client_->request_worktree_unlock(*git_cache_->root(),
                                           std::move(path)));
}

bool App::git_worktree_move(std::uint64_t job_id, std::filesystem::path from,
                            std::filesystem::path to) {
  if (!git_client_ || !git_cache_ || !git_cache_->root() ||
      git_client_->shutting_down())
    return false;
  return git_submit_typed(
      job_id, git_client_->request_worktree_move(
                  *git_cache_->root(), std::move(from), std::move(to)));
}

bool App::git_worktree_repair(std::uint64_t job_id,
                              std::filesystem::path path) {
  // A bare repair does not fix a moved worktree: the path is the command.
  if (path.empty())
    return false;
  if (!git_client_ || !git_cache_ || !git_cache_->root() ||
      git_client_->shutting_down())
    return false;
  return git_submit_typed(
      job_id, git_client_->request_worktree_repair(*git_cache_->root(),
                                                   {std::move(path)}));
}

bool App::git_worktree_prune(std::uint64_t job_id) {
  if (!git_client_ || !git_cache_ || !git_cache_->root() ||
      git_client_->shutting_down())
    return false;
  return git_submit_typed(
      job_id, git_client_->request_worktree_prune(*git_cache_->root()));
}

bool App::git_tag_create(std::uint64_t job_id, std::string name) {
  if (!git_client_ || !git_cache_ || !git_cache_->root() ||
      git_client_->shutting_down())
    return false;
  return git_submit_typed(
      job_id, git_client_->request_tag_create(*git_cache_->root(),
                                              std::move(name)));
}

bool App::git_tag_delete(std::uint64_t job_id, std::string name) {
  if (!git_client_ || !git_cache_ || !git_cache_->root() ||
      git_client_->shutting_down())
    return false;
  return git_submit_typed(
      job_id, git_client_->request_tag_delete(*git_cache_->root(),
                                              std::move(name)));
}

bool App::git_remote_add(std::uint64_t job_id, std::string name,
                         std::string url) {
  if (!git_client_ || !git_cache_ || !git_cache_->root() ||
      git_client_->shutting_down())
    return false;
  return git_submit_typed(
      job_id, git_client_->request_remote_add(*git_cache_->root(),
                                              std::move(name),
                                              std::move(url)));
}

bool App::git_remote_remove(std::uint64_t job_id, std::string name) {
  if (!git_client_ || !git_cache_ || !git_cache_->root() ||
      git_client_->shutting_down())
    return false;
  return git_submit_typed(
      job_id, git_client_->request_remote_remove(*git_cache_->root(),
                                                 std::move(name)));
}

bool App::git_branch_create(std::uint64_t job_id, std::string name) {
  if (!git_client_ || !git_cache_ || !git_cache_->root() ||
      git_client_->shutting_down())
    return false;
  return git_submit_typed(
      job_id, git_client_->request_branch_create(*git_cache_->root(),
                                                 std::move(name)));
}

bool App::git_branch_delete(std::uint64_t job_id, std::string name,
                            bool force) {
  if (!git_client_ || !git_cache_ || !git_cache_->root() ||
      git_client_->shutting_down())
    return false;
  return git_submit_typed(
      job_id, git_client_->request_branch_delete(*git_cache_->root(),
                                                 std::move(name), force));
}

bool App::git_branch_rename(std::uint64_t job_id, std::string from,
                            std::string to) {
  if (!git_client_ || !git_cache_ || !git_cache_->root() ||
      git_client_->shutting_down())
    return false;
  return git_submit_typed(
      job_id, git_client_->request_branch_rename(*git_cache_->root(),
                                                 std::move(from),
                                                 std::move(to)));
}

bool App::git_fetch(std::uint64_t job_id, std::string remote) {
  if (!git_client_ || !git_cache_ || !git_cache_->root() ||
      git_client_->shutting_down())
    return false;
  return git_submit_typed(
      job_id, git_client_->request_fetch(*git_cache_->root(),
                                         std::move(remote)));
}

bool App::git_pull(std::uint64_t job_id) {
  if (!git_client_ || !git_cache_ || !git_cache_->root() ||
      git_client_->shutting_down())
    return false;
  return git_submit_typed(job_id,
                          git_client_->request_pull(*git_cache_->root()));
}

bool App::git_push(std::uint64_t job_id, std::string remote) {
  if (!git_client_ || !git_cache_ || !git_cache_->root() ||
      git_client_->shutting_down())
    return false;
  return git_submit_typed(
      job_id, git_client_->request_push(*git_cache_->root(),
                                        std::move(remote)));
}

bool App::git_cancel_job(std::uint64_t job_id) {
  const auto it = git_pending_.find(job_id);
  if (it == git_pending_.end())
    return false;
  it->second.cancel_requested = true;
  return true;
}

void App::service_git_jobs() {
  if (git_pending_.empty())
    return;
  // TWO phases (collect, erase, then dispatch): a callback may safely call
  // run_async/cancel, which mutate the table again.
  struct Finished_job {
    std::uint64_t id = 0;
    script::Git_job_result result;
  };
  std::vector<Finished_job> finished;
  for (auto it = git_pending_.begin(); it != git_pending_.end();) {
    Git_pending_job &pending = it->second;
    if (pending.cancel_requested) {
      it = git_pending_.erase(it); // explicit cancel: no callback
      continue;
    }
    bool done = false;
    bool cancelled = false;
    bool failed = false;
    bool timed_out = false;
    std::string error;
    std::string out;
    std::string err;
    int code = -1;
    {
      std::lock_guard lock(pending.slot->mutex);
      done = pending.slot->done;
      cancelled = pending.slot->cancelled;
      failed = pending.slot->failed;
      timed_out = pending.slot->timed_out;
      error = pending.slot->error;
      out = pending.slot->out;
      err = pending.slot->err;
      code = pending.slot->exit_code;
    }
    if (!done) {
      ++it;
      continue;
    }
    script::Git_job_result result;
    const std::uint64_t generation = git_cache_ ? git_cache_->generation() : 0;
    if (cancelled || generation != pending.generation) {
      // A killed command or a workspace move: the callback learns the job
      // was cancelled and must not touch the UI's repository state.
      result.cancelled = true;
    } else {
      result.out = std::move(out);
      result.err = std::move(err);
      // The worker's `error` is the failure reason; git's stderr wins when
      // it wrote one.
      if (result.err.empty() && (failed || timed_out))
        result.err = std::move(error);
      result.code = code;
      result.timed_out = timed_out;
    }
    finished.push_back(Finished_job{it->first, std::move(result)});
    it = git_pending_.erase(it);
  }
  if (script_ != nullptr)
    for (Finished_job &job : finished)
      script_->complete_git_job(job.id, std::move(job.result));
}

std::size_t App::current_cursor_line() const {
  return tab().editor.cursor().line(tab().doc) + 1;
}

void App::git_fill_operation_flags(git::Branch_status &branch) const {
  branch.merging = false;
  branch.rebasing = false;
  branch.cherry_picking = false;
  branch.reverting = false;
  if (!git_client_ || !git_client_->repo())
    return;
  const std::filesystem::path &git_dir = git_client_->repo()->git_dir;
  std::error_code ec;
  branch.merging = std::filesystem::exists(git_dir / "MERGE_HEAD", ec);
  ec.clear();
  branch.rebasing = std::filesystem::exists(git_dir / "rebase-merge", ec) ||
                    std::filesystem::exists(git_dir / "rebase-apply", ec);
  ec.clear();
  branch.cherry_picking =
      std::filesystem::exists(git_dir / "CHERRY_PICK_HEAD", ec);
  ec.clear();
  branch.reverting = std::filesystem::exists(git_dir / "REVERT_HEAD", ec);
}

} // namespace otter::app

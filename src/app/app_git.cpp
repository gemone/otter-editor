// Git status wiring for the App (phase 18, V1a): workspace discovery,
// repository install, `.git` watch invalidation and the service-seam poll.
//
// No UI consumes the snapshot yet (the status bar segment and tree marks are
// V1b), so the frame cadence stays pull-gated: nothing here dirties the
// frame, and no git status job is submitted until a consumer raises the
// probe latch. The .git watches degrade to the cache's TTL when the watcher
// is absent or a registration fails.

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

#include <fstream>
#include <optional>
#include <string>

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
  git_clear_watches();
}

bool App::git_apply_repo() {
  if (!git_client_ || !git_cache_)
    return false;
  std::optional<std::filesystem::path> root;
  if (const auto &repo = git_client_->repo())
    root = repo->root;
  if (git_cache_->root() == root)
    return false;
  git_cache_->bind(root);
  git_sync_watches();
  return true;
}

bool App::git_status_wanted() const {
  // No consumer means no git process. The dashboard owns the window before
  // a workspace is engaged and never pays for a status either.
  return git_status_consumer_ && git_cache_ && git_cache_->root() &&
         !dashboard_active();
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
}

void App::git_clear_watches() {
  if (watcher_ != nullptr)
    for (const std::string &key : git_watched_)
      watcher_->unwatch(key);
  git_watched_.clear();
}

} // namespace otter::app

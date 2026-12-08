#include "git/client.h"

#include "git/command.h"
#include "git/executor.h"
#include "log/log.h"

#include <chrono>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace otter::git {

namespace {

const otter::log::Logger log_ = {};

// rev-parse prints one path plus a newline; CRLF appears on Windows builds.
std::string trim_line(std::string text) {
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
    text.pop_back();
  return text;
}

// A discovery settles three ways, and the caller must tell them apart: a
// found repository installs, "not a repository here" clears the state, but
// a transient failure (spawn failure, timeout, a broken git) must NOT wipe
// an already-known repository — the next successful poll will restore it.
enum class Discovery_kind { found, no_repo, failed };

struct Discovery {
  Discovery_kind kind = Discovery_kind::failed;
  std::optional<Repo_info> repo;
  std::string error;
};

bool is_not_a_repository(const Command_result &result) {
  return result.err.find("not a git repository") != std::string::npos;
}

// Runs the two rev-parse queries as one sequence. The always-on git
// environment (terminal prompt off, optional locks off) is applied by
// git::run itself.
Discovery discover_repo(const std::filesystem::path &workspace_root,
                        std::stop_token stop) {
  Discovery discovery;
  const Command_result top =
      run(workspace_root, {"rev-parse", "--show-toplevel"}, k_status_timeout,
          stop);
  if (top.cancelled || stop.stop_requested())
    return discovery; // cancelled: the task marks the slot cancelled
  if (!top.ok()) {
    if (!top.spawn_failed && !top.timed_out && is_not_a_repository(top)) {
      discovery.kind = Discovery_kind::no_repo;
      return discovery;
    }
    discovery.error =
        top.err.empty() ? "rev-parse --show-toplevel failed" : top.err;
    return discovery;
  }

  const Command_result git_dir =
      run(workspace_root, {"rev-parse", "--absolute-git-dir"},
          k_status_timeout, stop);
  if (git_dir.cancelled || stop.stop_requested())
    return discovery;
  if (!git_dir.ok()) {
    discovery.error =
        git_dir.err.empty() ? "rev-parse --absolute-git-dir failed"
                            : git_dir.err;
    return discovery;
  }

  std::string root = trim_line(top.out);
  std::string dir = trim_line(git_dir.out);
  if (root.empty() || dir.empty()) {
    discovery.error = "rev-parse returned an empty path";
    return discovery;
  }
  discovery.kind = Discovery_kind::found;
  discovery.repo = Repo_info{std::filesystem::path(std::move(root)),
                             std::filesystem::path(std::move(dir))};
  return discovery;
}

} // namespace

struct Client::Impl {
  // Written by the worker task, read by poll() on the main thread.
  struct Slot {
    std::mutex mutex;
    bool done = false;
    bool cancelled = false;
    bool hard_failure = false; // transient: keep the installed repo
    std::optional<Repo_info> repo; // nullopt = not a repository
  };

  struct Pending {
    std::uint64_t id = 0;
    std::uint64_t generation = 0;
    std::shared_ptr<Slot> slot;
  };

  // Main-thread state: pending results, the installed repo and the
  // generation that guards stale completions.
  std::vector<Pending> pending;
  std::optional<Repo_info> current;
  std::uint64_t generation = 0;
  std::uint64_t last_id = 0;
  bool shutting_down = false;

  // Log gate for failed discoveries: a workspace that stays outside any
  // repository must not write a line per poll tick. Lives before the
  // executor so a task still logging during the join sees it alive.
  std::mutex log_mutex;
  std::optional<std::chrono::steady_clock::time_point> last_failure_log;

  // Declared last: its destructor requests stop and joins both workers
  // before the state above (which a finishing task may still touch) is
  // destroyed.
  Executor executor;

  void note_failure(std::string_view message) {
    std::lock_guard lock(log_mutex);
    const auto now = std::chrono::steady_clock::now();
    if (last_failure_log && now - *last_failure_log < std::chrono::seconds(5))
      return; // rate limit: one line per five seconds at most
    last_failure_log = now;
    log_.warning("git discovery failed: {}", message);
  }
};

Client::Client() : impl_(std::make_unique<Impl>()) {}
Client::~Client() = default;

void Client::discover(std::filesystem::path workspace_root) {
  if (impl_->shutting_down)
    return;

  const std::uint64_t generation = ++impl_->generation;
  auto slot = std::make_shared<Impl::Slot>();
  Impl *impl = impl_.get();
  impl_->last_id = impl_->executor.submit_task(
      Lane::local, [impl, slot, root = std::move(workspace_root)](
                       std::stop_token stop) {
        {
          // A cancel() before the task started skips the git processes
          // entirely; the slot still settles so poll() can reap it.
          std::lock_guard lock(slot->mutex);
          if (slot->cancelled) {
            slot->done = true;
            return;
          }
        }

        Discovery discovery = discover_repo(root, stop);
        const bool stopped = stop.stop_requested();
        if (!stopped && discovery.kind == Discovery_kind::failed)
          impl->note_failure(discovery.error);

        std::lock_guard lock(slot->mutex);
        if (stopped) {
          slot->cancelled = true;
        } else if (discovery.kind == Discovery_kind::failed) {
          slot->hard_failure = true;
        } else {
          slot->repo = std::move(discovery.repo);
        }
        slot->done = true;
      });
  impl_->pending.push_back(
      Impl::Pending{impl_->last_id, generation, std::move(slot)});
}

bool Client::poll() {
  bool installed = false;
  std::vector<Impl::Pending> still_pending;
  still_pending.reserve(impl_->pending.size());
  for (auto &pending : impl_->pending) {
    std::optional<Repo_info> result;
    bool done = false;
    bool cancelled = false;
    bool hard_failure = false;
    {
      std::lock_guard lock(pending.slot->mutex);
      done = pending.slot->done;
      cancelled = pending.slot->cancelled;
      hard_failure = pending.slot->hard_failure;
      result = pending.slot->repo;
    }
    if (!done) {
      still_pending.push_back(std::move(pending));
      continue;
    }
    if (cancelled)
      continue; // explicit cancel drops the result
    if (pending.generation != impl_->generation)
      continue; // a newer discover() superseded this one
    if (hard_failure)
      continue; // transient: never wipe the last known repository
    impl_->current = std::move(result);
    installed = true;
  }
  impl_->pending.swap(still_pending);
  return installed;
}

const std::optional<Repo_info> &Client::repo() const { return impl_->current; }

std::uint64_t Client::last_id() const { return impl_->last_id; }

void Client::cancel(std::uint64_t id) {
  for (auto &pending : impl_->pending) {
    if (pending.id != id)
      continue;
    std::lock_guard lock(pending.slot->mutex);
    pending.slot->cancelled = true;
    return;
  }
}

void Client::shutdown() {
  impl_->shutting_down = true;
  for (auto &pending : impl_->pending) {
    std::lock_guard lock(pending.slot->mutex);
    pending.slot->cancelled = true;
  }
  impl_->pending.clear();
  impl_->executor.shutdown();
}

std::uint64_t Client::generation() const { return impl_->generation; }

} // namespace otter::git

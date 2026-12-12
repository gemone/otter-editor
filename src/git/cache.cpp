#include "git/cache.h"

#include "git/client.h"
#include "log/log.h"

#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace otter::git {

namespace {

const otter::log::Logger log_ = {};

// Phase 18's status TTL: a working tree older than this is refetched on the
// next ensure_fresh(), even with no watcher event.
constexpr std::chrono::milliseconds k_default_ttl{5000};

} // namespace

struct State_cache::Impl {
  struct Job {
    std::uint64_t id = 0;        // request id, kept for cancel/diagnostics
    std::uint64_t generation = 0;
    std::shared_ptr<Status_slot> slot;
  };

  explicit Impl(Client &client) : client(client) {}

  // Non-owning: the owner declares Client before State_cache.
  Client &client;
  std::optional<std::filesystem::path> root;
  std::optional<Repo_status> snapshot;
  std::optional<std::chrono::steady_clock::time_point> last_attempt;
  std::chrono::milliseconds ttl{k_default_ttl};
  bool dirty = false;
  std::uint64_t generation = 0;
  std::uint64_t installs = 0;
  std::uint64_t events = 0;
  std::optional<Job> job;
  std::uint64_t submissions = 0;

  // A root that keeps failing (a broken index, a hung git) must not write a
  // line per frame. Main-thread only, so no lock is needed.
  std::optional<std::chrono::steady_clock::time_point> last_failure_log;

  void note_failure(std::string_view message) {
    const auto now = std::chrono::steady_clock::now();
    if (last_failure_log && now - *last_failure_log < std::chrono::seconds(5))
      return;
    last_failure_log = now;
    log_.warning("git status failed: {}", message);
  }
};

State_cache::State_cache(Client &client)
    : impl_(std::make_unique<Impl>(client)) {}

State_cache::~State_cache() = default;

void State_cache::bind(std::optional<std::filesystem::path> repo_root) {
  // Callers pass the canonical discovered root; an alternate spelling of the
  // same directory counts as a new root (cold refetch, generation bump).
  if (impl_->root == repo_root)
    return;
  impl_->root = std::move(repo_root);
  ++impl_->generation;
  ++impl_->installs;
  impl_->snapshot.reset();
  if (impl_->job) {
    // Mark the dropped job cancelled so a queued-but-unstarted task skips its
    // git process. A task already running still finishes (one status
    // lifetime) and can briefly delay the new root's job on the FIFO lane;
    // its result is dropped by the generation guard.
    std::lock_guard lock(impl_->job->slot->mutex);
    impl_->job->slot->cancelled = true;
    impl_->job.reset();
  }
  // The previous attempt belonged to another root: make this one cold even
  // when the rebind happens inside the old root's TTL.
  impl_->last_attempt.reset();
  impl_->dirty = true;
  impl_->last_failure_log.reset(); // fresh root, fresh log budget
}

const std::optional<std::filesystem::path> &State_cache::root() const {
  return impl_->root;
}

const std::optional<Repo_status> &State_cache::get() const {
  return impl_->snapshot;
}

bool State_cache::ensure_fresh() {
  // A shutting-down client drops queued jobs unstarted; their slots never
  // settle, so forget the job instead of reporting in_flight forever.
  if (impl_->job && impl_->client.shutting_down())
    impl_->job.reset();
  if (!impl_->root || impl_->job)
    return false;

  const auto now = std::chrono::steady_clock::now();
  const bool cold = !impl_->last_attempt;
  const bool expired =
      impl_->ttl <= std::chrono::milliseconds(0) ||
      (impl_->last_attempt && now - *impl_->last_attempt >= impl_->ttl);
  if (!impl_->dirty && !cold && !expired)
    return false;

  Status_request request = impl_->client.request_status(*impl_->root);
  if (!request.slot)
    return false; // client shutting down: nothing was queued
  impl_->job = Impl::Job{request.id, impl_->generation, std::move(request.slot)};
  impl_->last_attempt = now;
  impl_->dirty = false;
  ++impl_->submissions;
  return true;
}

bool State_cache::poll() {
  if (impl_->job && impl_->client.shutting_down())
    impl_->job.reset(); // the executor may have dropped it unstarted
  if (!impl_->job)
    return false;

  const std::shared_ptr<Status_slot> slot = impl_->job->slot;
  bool done = false;
  bool cancelled = false;
  bool no_repo = false;
  bool failed = false;
  std::string error;
  std::optional<Repo_status> status;
  {
    std::lock_guard lock(slot->mutex);
    done = slot->done;
    cancelled = slot->cancelled;
    no_repo = slot->no_repo;
    failed = slot->failed;
    error = slot->error;
    if (done)
      status = std::move(slot->status);
  }
  if (!done)
    return false;

  const std::uint64_t generation = impl_->job->generation;
  impl_->job.reset();

  if (cancelled)
    return false; // the worker stopped before producing a result
  if (generation != impl_->generation) {
    impl_->dirty = true; // belongs to a root or state we have already left
    return false;
  }
  if (no_repo) {
    const bool had_snapshot = impl_->snapshot.has_value();
    impl_->snapshot.reset();
    if (had_snapshot)
      ++impl_->installs;
    return had_snapshot;
  }
  if (failed) {
    impl_->note_failure(error);
    return false; // transient: keep the last known snapshot
  }
  // A settled status read is NOT an invalidation event: the ref lists keep
  // their own per-kind TTLs (K3/EXT21) and the panel refreshes a visible list
  // when that TTL elapses. Only a real dirty marker (a watcher event or a
  // write refresh) bumps `events`, so an identical-content status poll cannot
  // reset the ref lists every five seconds.
  // The install sequence gates derived material (the git panel's rows and
  // ref lists): a TTL refetch that returns identical content must not look
  // like a change and reset the view every five seconds.
  if (impl_->snapshot && *impl_->snapshot == *status) {
    // identical: keep the installed snapshot, no sequence bump
  } else {
    impl_->snapshot = std::move(status);
    ++impl_->installs;
  }
  return true;
}

void State_cache::mark_dirty() {
  impl_->dirty = true;
  ++impl_->events;
}

void State_cache::invalidate_status() {
  ++impl_->generation;
  if (impl_->snapshot.has_value())
    ++impl_->installs; // get() changes: drop any derived material too
  impl_->snapshot.reset();
  impl_->dirty = true;
}

void State_cache::invalidate_all() { invalidate_status(); }

bool State_cache::in_flight() const { return impl_->job.has_value(); }

std::uint64_t State_cache::generation() const { return impl_->generation; }

std::uint64_t State_cache::install_seq() const { return impl_->installs; }

std::uint64_t State_cache::events() const { return impl_->events; }

std::uint64_t State_cache::submissions() const { return impl_->submissions; }

void State_cache::set_ttl(std::chrono::milliseconds ttl) {
  impl_->ttl = ttl;
}

std::chrono::milliseconds State_cache::ttl() const { return impl_->ttl; }

} // namespace otter::git

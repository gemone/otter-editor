// Repository discovery for the git kernel (phase 18, D3/D4). One workspace
// root is submitted to a local-lane task that runs `rev-parse` twice and
// writes a typed slot; the main thread installs that slot on poll() only
// when its generation is still current. No porcelain parsing, no cache, no
// UI wiring — those build on this sealed core.
//
// THREAD CONTRACT. discover()/poll()/cancel()/repo() are main-thread only.
// The worker task touches nothing but its own Slot (mutex-protected) and the
// client's rate-limited log gate.

#pragma once

#include "git/status.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

namespace otter::git {

struct Repo_info {
  std::filesystem::path root; // rev-parse --show-toplevel
  // rev-parse --absolute-git-dir. A linked worktree points inside the main
  // repository's .git/worktrees/<name>, which is stored as reported.
  std::filesystem::path git_dir;
};

// Written by the status worker, read by the cache on the main thread. The
// four flags are mutually exclusive once done is set.
struct Status_slot {
  std::mutex mutex;
  bool done = false;
  bool cancelled = false;
  bool no_repo = false;
  bool failed = false;
  std::string error;
  std::optional<Repo_status> status;
};

// A submitted status job. The slot is null only when the client is already
// shutting down, in which case no job was queued.
struct Status_request {
  std::uint64_t id = 0;
  std::shared_ptr<Status_slot> slot;
};

class Client {
public:
  Client();
  ~Client();

  Client(const Client &) = delete;
  Client &operator=(const Client &) = delete;

  // Queues a discovery on the local lane. Every call bumps generation(), so
  // a result from an older call is dropped by poll(): the newest workspace
  // always wins even when an older rev-parse finishes later.
  void discover(std::filesystem::path workspace_root);

  // Queues a status read on the local lane with `repo_root` as the working
  // directory:
  //   git status --porcelain=v2 -z --branch -unormal
  // The worker parses the output and settles the slot as one of ok, no
  // repository, failed or cancelled. Nothing installs on the client side;
  // State_cache owns that policy. Main thread only.
  Status_request request_status(std::filesystem::path repo_root);

  // Main-thread frame seam: installs every completed result whose
  // generation is current and drops stale/cancelled ones. Returns true when
  // a current result was installed — including the "no repository" outcome
  // (current becomes nullopt) — false when nothing settled.
  bool poll();

  // The installed state: a repository after a successful discovery,
  // nullopt outside one or before the first result.
  const std::optional<Repo_info> &repo() const;

  // Job id of the most recent discover(), for cancel().
  std::uint64_t last_id() const;

  // Drops a pending discovery: its result never installs and, if the task
  // has not started, it returns immediately. Unknown/already-consumed ids
  // are ignored.
  void cancel(std::uint64_t id);

  // Stops both lanes now: a running task observes its stop token and any
  // queued discovery is dropped. discover() afterwards has no effect.
  void shutdown();

  // True once shutdown() ran. Owners that poll a submitted slot (the cache)
  // use it to drop the request instead of waiting for a slot the executor
  // may have dropped unstarted.
  bool shutting_down() const;

  std::uint64_t generation() const;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace otter::git

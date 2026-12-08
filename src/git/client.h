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

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>

namespace otter::git {

struct Repo_info {
  std::filesystem::path root; // rev-parse --show-toplevel
  // rev-parse --absolute-git-dir. A linked worktree points inside the main
  // repository's .git/worktrees/<name>, which is stored as reported.
  std::filesystem::path git_dir;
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

  std::uint64_t generation() const;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace otter::git

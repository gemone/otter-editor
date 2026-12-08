// Git command executor: two lanes over the blocking CLI runner.
//
//   local    status/diff/log/stage/commit/worktree — short deadlines,
//            strict FIFO, so a write is never observed before the read
//            that queued it.
//   network  fetch/pull/push — the only work allowed to wait minutes,
//            on its own worker so a slow remote cannot stall a status
//            refresh (the panel must never look frozen).
//
// THREAD CONTRACT. submit() is cheap and never blocks; it may be called
// from the UI thread. Workers only append finished jobs to an internal
// queue — they never touch App state. The owner drains that queue with
// take_finished() from the main thread (the frame seam), the same way the
// background save job publishes its outcome. A destroyed executor requests
// stop, kills the running child and drops queued work: quit never waits
// out a deadline.

#pragma once

#include "git/command.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <stop_token>
#include <string>
#include <vector>

namespace otter::git {

enum class Lane : std::uint8_t { local, network };

// A job that finished, in completion order. The id is the one submit()
// returned, so a caller can route a result to the request that made it
// even when lanes interleave.
struct Finished {
  std::uint64_t id = 0;
  Command_result result;
};

class Executor {
public:
  Executor();
  ~Executor();

  Executor(const Executor &) = delete;
  Executor &operator=(const Executor &) = delete;

  // Queues `git <args>` on the lane and returns the job id. Never blocks.
  std::uint64_t submit(Lane lane, std::filesystem::path repo,
                       std::vector<std::string> args,
                       std::chrono::milliseconds timeout);

  // The custom-command variant: the line goes through the platform shell.
  std::uint64_t submit_shell(Lane lane, std::filesystem::path repo,
                             std::string command_line,
                             std::chrono::milliseconds timeout);

  // Runs `task` on the lane worker: FIFO behind the lane's argv jobs on
  // local, independent on network. The token is the worker's stop token,
  // requested on shutdown/destruction, so a task that blocks must poll it
  // and return. A task that throws is logged and the worker continues; it
  // publishes no Finished entry — it owns whatever slot it writes.
  std::uint64_t submit_task(Lane lane,
                            std::function<void(std::stop_token)> task);

  // Stops both workers now: queued jobs are dropped, a running argv job is
  // killed and a running task observes its stop token. Idempotent; the
  // destructor calls it. No submit runs after shutdown.
  void shutdown();

  // Main thread: every finished job since the last call, oldest first.
  std::vector<Finished> take_finished();

  // Queued (not yet started) jobs on the lane, for diagnostics. Counts argv
  // jobs and tasks alike.
  std::size_t queued(Lane lane) const;

private:
  // The workers, queues and the result mutex live here so their declaration
  // order (threads last-in-first-out) can be tuned in one place.
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace otter::git

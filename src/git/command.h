// The single process exit for git: a blocking CLI runner with a hard
// timeout, structured stderr and cancellation. Every git invocation in the
// editor goes through here; business code never builds a process itself.
//
// BLOCKING BY DESIGN. The runner waits out the child, so it is called from
// a worker thread (the git executor's lanes), never from the UI thread.
// The App's pump collects results; this layer has no notion of the app.
//
// NO SHELL for git itself: the argv is passed through untouched, so a file
// name with spaces or a quote can never split into extra arguments. The
// shell path exists only for user-defined custom commands (Lua's
// otter.git.run), where the shell syntax is the feature.

#pragma once

#include <chrono>
#include <filesystem>
#include <stop_token>
#include <string>
#include <utility>
#include <vector>

namespace otter::git {

// One invocation's outcome. The runner never throws: an unspawnable
// program, a timeout and a cancellation are all reported here.
struct Command_result {
  std::string out;
  std::string err;
  // -1 when the program never ran, or when the child died from a signal.
  int exit_code = -1;
  bool spawn_failed = false;
  bool timed_out = false;
  bool cancelled = false;
  // Either stream exceeded the capture cap; the stored prefix is kept.
  bool output_truncated = false;

  bool ok() const {
    return !spawn_failed && !timed_out && !cancelled && exit_code == 0;
  }
};

// A non-repository refusal: git exits 128 and writes this phrase to stderr.
// Discovery and the status worker treat it as "no repository here", not as a
// transient failure that must keep the last known state.
inline bool is_not_a_repository(const Command_result &result) {
  return result.err.find("not a git repository") != std::string::npos;
}

// Per-call budgets (phase 18's ruling): a status query is cheap, a local
// write may take a moment, a network round trip is the only one allowed to
// wait long. A timeout kills the child (and, on Windows, its tree).
inline constexpr std::chrono::milliseconds k_status_timeout{10'000};
inline constexpr std::chrono::milliseconds k_local_timeout{30'000};
inline constexpr std::chrono::milliseconds k_worktree_timeout{10'000};
inline constexpr std::chrono::milliseconds k_network_timeout{120'000};
// An interactive editor may legitimately stay open for a long time; ten
// minutes is the kernel's backstop, not a prompt.
inline constexpr std::chrono::milliseconds k_editor_timeout{600'000};

// Runs `git <args>` with `repo` as the working directory (empty = inherit).
// A requested stop kills the child and reports cancelled. Every call
// carries the always-on hygiene pair (GIT_TERMINAL_PROMPT=0,
// GIT_OPTIONAL_LOCKS=0); `env` adds or overrides entries on top (UTF-8
// pairs, empty = no extra entries).
Command_result run(const std::filesystem::path &repo,
                   const std::vector<std::string> &args,
                   std::chrono::milliseconds timeout,
                   std::stop_token stop = {},
                   std::vector<std::pair<std::string, std::string>> env = {});

// Runs a user command line through the platform shell (/bin/sh -c,
// cmd.exe /c) with the same timeout and cancellation contract.
Command_result run_shell(const std::filesystem::path &repo,
                         const std::string &command_line,
                         std::chrono::milliseconds timeout,
                         std::stop_token stop = {});

} // namespace otter::git

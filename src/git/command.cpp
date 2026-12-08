#include "git/command.h"

#include "process/process.h"

#include <chrono>
#include <cstddef>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace otter::git {

namespace {

// A runaway `git log` or `git status` on a pathological repo must not grow
// the capture without bound; the prefix is enough for every parser we have,
// and the truncation flag keeps the failure inspectable.
constexpr std::size_t k_max_capture = 8 * 1024 * 1024;

// The wait loop's granularity: a timeout is honoured to within one poll,
// and cancellation (quit) observes the stop request promptly.
constexpr auto k_poll_interval = std::chrono::milliseconds(10);

Command_result execute(std::string program, std::vector<std::string> args,
                       std::string cwd, std::chrono::milliseconds timeout,
                       std::stop_token stop) {
  Command_result result;
  if (timeout < std::chrono::milliseconds(1))
    timeout = std::chrono::milliseconds(1);

  // The callbacks run on the child's I/O thread. They only append to the
  // result (read after stop() joins that thread), so no locking is needed —
  // the same contract as the compiler invocation in the c_toolchain.
  const auto capture = [&result](std::string &sink, std::string_view chunk) {
    if (sink.size() >= k_max_capture) {
      result.output_truncated = true;
      return;
    }
    const std::size_t room = k_max_capture - sink.size();
    sink.append(chunk.substr(0, room));
    if (chunk.size() > room)
      result.output_truncated = true;
  };

  auto child = process::spawn(
      {std::move(program), std::move(args), std::move(cwd),
       [&result, &capture](std::string_view chunk) {
         capture(result.out, chunk);
       },
       [&result, &capture](std::string_view chunk) {
         capture(result.err, chunk);
       }});
  if (child == nullptr) {
    result.spawn_failed = true;
    return result;
  }

  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (child->alive()) {
    if (stop.stop_requested()) {
      child->stop(); // joins the reader thread before we read the capture
      result.cancelled = true;
      return result;
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      child->stop();
      result.timed_out = true;
      return result;
    }
    std::this_thread::sleep_for(k_poll_interval);
  }
  result.exit_code = child->exit_code();
  // stop() closes stdin, escalates a lingering child and joins the reader
  // thread; only then is the captured text safe to read.
  child->stop();
  return result;
}

} // namespace

Command_result run(const std::filesystem::path &repo,
                   const std::vector<std::string> &args,
                   std::chrono::milliseconds timeout,
                   std::stop_token stop) {
  return execute("git", args, repo.string(), timeout, stop);
}

Command_result run_shell(const std::filesystem::path &repo,
                         const std::string &command_line,
                         std::chrono::milliseconds timeout,
                         std::stop_token stop) {
#if defined(_WIN32)
  return execute("cmd.exe", {"/c", command_line}, repo.string(), timeout,
                 stop);
#else
  return execute("/bin/sh", {"-c", command_line}, repo.string(), timeout,
                 stop);
#endif
}

} // namespace otter::git

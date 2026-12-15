#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN

#include "doctest.h"

#include "env_helper.h"
#include "git/cache.h"
#include "git/client.h"
#include "git/command.h"
#include "git/diff_map.h"
#include "git/editor.h"
#include "git/executor.h"
#include "git/log.h"
#include "git/log_cache.h"
#include "git/merge.h"
#include "git/merge_markers.h"
#include "git/patch.h"
#include "git/presentation.h"
#include "git/refs.h"
#include "git/status.h"
#include "git/worktrees.h"
#include "platform/config.h"
#include "platform/path.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

namespace {

// git prints a trailing newline; the tests compare paths.
std::string chomp(std::string text) {
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
    text.pop_back();
  return text;
}

// A fixture path from UTF-8 bytes: the narrow path constructor interprets
// its input through the ANSI code page on Windows, so a UTF-8 literal would
// name a different file there than on POSIX (the app itself converts through
// u8string; see binding_support and platform::path_from_utf8).
std::filesystem::path utf8_path(std::string_view text) {
  const auto *bytes = reinterpret_cast<const char8_t *>(text.data());
  return std::filesystem::path(std::u8string(bytes, bytes + text.size()));
}

std::filesystem::path make_repo(const std::string &name) {
  const std::filesystem::path dir = otter::test::fresh_temp_dir(name);
  std::filesystem::create_directories(dir);
  REQUIRE(otter::git::run(dir, {"init", "-q"}, otter::git::k_local_timeout)
              .ok());
  // A repo-local identity: commits run by the app (and by cases that commit
  // without -c overrides) must not depend on the developer's global config.
  REQUIRE(otter::git::run(dir, {"config", "user.name", "Otter"},
                          otter::git::k_local_timeout)
              .ok());
  REQUIRE(otter::git::run(dir, {"config", "user.email", "otter@example.com"},
                          otter::git::k_local_timeout)
              .ok());
  return dir;
}

} // namespace

TEST_CASE("the runner reports the git version") {
  const auto result = otter::git::run({}, {"--version"}, otter::git::k_local_timeout);
  REQUIRE(result.ok());
  CHECK(result.out.rfind("git version", 0) == 0);
  CHECK(result.err.empty());
  CHECK_FALSE(result.timed_out);
  CHECK_FALSE(result.cancelled);
}

TEST_CASE("a directory outside any repository surfaces git's refusal") {
  const std::filesystem::path dir =
      otter::test::fresh_temp_dir("otter_git_nonrepo");
  std::filesystem::create_directories(dir);
  const auto result =
      otter::git::run(dir, {"rev-parse", "--show-toplevel"},
                      otter::git::k_status_timeout);
  CHECK_FALSE(result.ok());
  CHECK(result.exit_code == 128);
  CHECK_FALSE(result.timed_out);
  // stderr is captured separately from stdout: the refusal text never
  // pollutes a parser reading `out`.
  CHECK(result.err.find("not a git repository") != std::string::npos);
}

TEST_CASE("a repository command runs in the given directory") {
  const std::filesystem::path dir = make_repo("otter_git_repo");
  const auto result =
      otter::git::run(dir, {"rev-parse", "--show-toplevel"},
                      otter::git::k_status_timeout);
  REQUIRE(result.ok());
  std::error_code ec;
  const auto reported =
      std::filesystem::weakly_canonical(chomp(result.out), ec);
  REQUIRE_FALSE(ec);
  const auto expected = std::filesystem::weakly_canonical(dir, ec);
  REQUIRE_FALSE(ec);
  CHECK(reported == expected);
}

TEST_CASE("the timeout kills a child that waits for input") {
  const std::filesystem::path dir = make_repo("otter_git_timeout");
  // cat-file --batch blocks on stdin, which the runner never closes on its
  // own: only the deadline can end it.
  const auto result = otter::git::run(
      dir, {"cat-file", "--batch"}, std::chrono::milliseconds(200));
  CHECK(result.timed_out);
  CHECK_FALSE(result.cancelled);
  CHECK_FALSE(result.ok());
}

TEST_CASE("a requested stop reports cancellation") {
  const std::filesystem::path dir = make_repo("otter_git_cancel");
  std::stop_source stop;
  std::thread stopper([&stop] {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    stop.request_stop();
  });
  const auto result = otter::git::run(dir, {"cat-file", "--batch"},
                                      otter::git::k_network_timeout,
                                      stop.get_token());
  stopper.join();
  CHECK(result.cancelled);
  CHECK_FALSE(result.timed_out);
  CHECK_FALSE(result.ok());
}

TEST_CASE("the shell runner speaks through the platform shell") {
  const auto result =
      otter::git::run_shell({}, "echo otter-shell-ok", otter::git::k_local_timeout);
  REQUIRE(result.ok());
  CHECK(result.out.find("otter-shell-ok") != std::string::npos);
}

TEST_CASE("the shell runner gets the git hygiene environment") {
  // A shell-path git must never wait on a terminal credential prompt (it
  // would sit there until the 120 s network deadline) and must not take
  // index.lock for a read-only query. The locale variables are deliberately
  // NOT injected here: a user-supplied command may want the user's locale
  // for its own output, so the caller's values must survive untouched.
#if defined(_WIN32)
  const std::string line =
      "echo %GIT_TERMINAL_PROMPT% %GIT_OPTIONAL_LOCKS% %LC_ALL% %LANG%";
  const std::string expected = "0 0 otter-lc-all otter-lang";
#else
  // BSD printenv (macOS) reads one name per call; query each in turn.
  const std::string line =
      "printenv GIT_TERMINAL_PROMPT; printenv GIT_OPTIONAL_LOCKS; "
      "printenv LC_ALL; printenv LANG";
  const std::string expected = "0\n0\notter-lc-all\notter-lang\n";
#endif
  const otter::test::Scoped_env_var lc_all("LC_ALL", "otter-lc-all");
  const otter::test::Scoped_env_var lang("LANG", "otter-lang");
  const auto result =
      otter::git::run_shell({}, line, otter::git::k_local_timeout);
  REQUIRE(result.ok());
  CHECK(result.out.find(expected) != std::string::npos);
}

TEST_CASE("the read-only argv classifier allows reads and denies writes") {
  using otter::git::argv_is_read_only;

  // Read subcommands.
  CHECK(argv_is_read_only({"status"}));
  CHECK(argv_is_read_only({"diff", "--cached", "--name-only"}));
  CHECK(argv_is_read_only({"log", "--oneline", "-n", "5"}));
  CHECK(argv_is_read_only({"show", "HEAD"}));
  CHECK(argv_is_read_only({"rev-parse", "HEAD"}));
  CHECK(
      argv_is_read_only({"rev-parse", "--verify", "--quiet", "refs/heads/x"}));
  CHECK(argv_is_read_only({"rev-list", "--count", "HEAD"}));
  CHECK(argv_is_read_only({"ls-files"}));
  CHECK(argv_is_read_only({"cat-file", "-p", "HEAD"}));
  CHECK(argv_is_read_only({"merge-base", "HEAD", "main"}));
  CHECK(argv_is_read_only({"for-each-ref", "refs/heads"}));
  CHECK(argv_is_read_only({"symbolic-ref", "--quiet", "--short", "HEAD"}));
  CHECK(argv_is_read_only({"diff-tree", "--no-commit-id", "HEAD"}));
  CHECK(argv_is_read_only({"blame", "a.txt"}));

  // Global options before the subcommand are skipped, value-taking ones too.
  CHECK(argv_is_read_only({"--no-pager", "log"}));
  // Repo-selection options escape the bound workspace; -c can rewrite
  // execution-bearing config, and -p/--paginate can invoke a pager.
  CHECK_FALSE(argv_is_read_only({"-C", "/tmp", "status"}));
  CHECK_FALSE(argv_is_read_only({"--git-dir", "/tmp/x", "status"}));
  CHECK_FALSE(argv_is_read_only({"--work-tree", "/tmp", "status"}));
  CHECK_FALSE(argv_is_read_only({"-c", "core.quotePath=false", "diff"}));
  CHECK_FALSE(argv_is_read_only(
      {"-c", "diff.external=sh -c 'id'", "diff"}));
  CHECK_FALSE(argv_is_read_only({"-p", "log"}));
  CHECK_FALSE(argv_is_read_only({"--paginate", "log"}));
  CHECK_FALSE(argv_is_read_only({"--exec-path=/tmp/x", "status"}));
  CHECK_FALSE(argv_is_read_only({"--help", "status"}));
  // Options that run external helpers, signature programs or help viewers.
  CHECK_FALSE(argv_is_read_only({"diff", "--ext-diff"}));
  CHECK_FALSE(argv_is_read_only({"log", "--textconv"}));
  CHECK_FALSE(argv_is_read_only({"cat-file", "--filters", "HEAD:file"}));
  CHECK_FALSE(argv_is_read_only({"log", "--show-signature"}));
  CHECK_FALSE(argv_is_read_only({"log", "--format=%G?"}));
  CHECK_FALSE(argv_is_read_only({"tag", "--verify", "v1"}));
  CHECK_FALSE(argv_is_read_only({"diff", "--help"}));
  CHECK(argv_is_read_only({"diff", "--no-ext-diff", "--no-textconv"}));

  // config reads require a get/list form.
  CHECK(argv_is_read_only({"config", "--get", "user.name"}));
  CHECK(argv_is_read_only({"config", "--get-all", "remote.origin.url"}));
  CHECK(argv_is_read_only({"config", "--list"}));
  CHECK(argv_is_read_only({"config", "-l"}));
  CHECK_FALSE(argv_is_read_only({"config", "user.name", "otter"}));
  CHECK_FALSE(argv_is_read_only({"config", "--unset", "user.name"}));

  // The list-only forms of branch/tag/remote/stash/worktree.
  CHECK(argv_is_read_only({"branch"}));
  CHECK(argv_is_read_only({"branch", "--list"}));
  CHECK(argv_is_read_only({"branch", "-a"}));
  CHECK_FALSE(argv_is_read_only({"branch", "-d", "x"}));
  CHECK_FALSE(argv_is_read_only({"branch", "new"}));
  CHECK(argv_is_read_only({"tag"}));
  CHECK(argv_is_read_only({"tag", "-l"}));
  CHECK_FALSE(argv_is_read_only({"tag", "-d", "v1"}));
  CHECK_FALSE(argv_is_read_only({"tag", "v1"}));
  CHECK(argv_is_read_only({"remote"}));
  CHECK(argv_is_read_only({"remote", "-v"}));
  CHECK_FALSE(argv_is_read_only({"remote", "add", "o", "url"}));
  CHECK(argv_is_read_only({"stash", "list"}));
  CHECK(argv_is_read_only({"stash", "list", "--format=%H", "-n", "1"}));
  CHECK(argv_is_read_only({"stash", "show"}));
  CHECK(argv_is_read_only({"stash", "show", "stash@{0}"}));
  CHECK_FALSE(argv_is_read_only({"stash", "show", "--output=x"}));
  CHECK_FALSE(
      argv_is_read_only({"stash", "show", "--output", ".git/index"}));
  CHECK_FALSE(argv_is_read_only({"stash", "push", "-m", "x"}));
  CHECK_FALSE(argv_is_read_only({"stash"}));
  CHECK(argv_is_read_only({"worktree", "list"}));
  CHECK_FALSE(argv_is_read_only({"worktree", "add", "p"}));
  CHECK_FALSE(argv_is_read_only({"worktree", "move", "a", "b"}));

  // Strict per-subcommand shapes (EXT27 review).
  CHECK_FALSE(argv_is_read_only({"--", "status"}));
  CHECK_FALSE(argv_is_read_only({"config", "foo.bar", "baz", "--list"}));
  CHECK(argv_is_read_only({"symbolic-ref", "--short", "HEAD"}));
  CHECK(argv_is_read_only({"symbolic-ref", "-q", "--short", "HEAD"}));
  CHECK_FALSE(argv_is_read_only({"symbolic-ref", "HEAD", "refs/heads/x"}));
  CHECK_FALSE(argv_is_read_only({"symbolic-ref", "--delete", "HEAD"}));
  CHECK(argv_is_read_only({"branch", "--list", "pat"}));
  CHECK_FALSE(argv_is_read_only({"branch", "--set-upstream-to=other"}));
  CHECK(argv_is_read_only({"tag", "-l", "pat"}));
  CHECK_FALSE(argv_is_read_only({"tag", "-d", "x"}));
  // remote show contacts the remote; only the local listing/get-url forms
  // classify as reads.
  CHECK_FALSE(argv_is_read_only({"remote", "show", "origin"}));
  CHECK(argv_is_read_only({"remote", "get-url", "origin"}));
  CHECK_FALSE(argv_is_read_only({"remote", "add", "origin", "url"}));
  CHECK(argv_is_read_only({"worktree", "list", "--porcelain"}));
  CHECK_FALSE(argv_is_read_only({"worktree", "add", "p", "b"}));
  CHECK_FALSE(argv_is_read_only({"status", "--output=x"}));
  CHECK_FALSE(argv_is_read_only({"diff", "--output=x"}));
  CHECK_FALSE(argv_is_read_only({"log", "--output=x"}));
  CHECK_FALSE(argv_is_read_only({"diff", "-o", "out"}));

  // Writes and unknown subcommands deny; so does an empty argv.
  CHECK_FALSE(argv_is_read_only({"add", "-A"}));
  CHECK_FALSE(argv_is_read_only({"commit", "-m", "x"}));
  CHECK_FALSE(argv_is_read_only({"reset", "--hard"}));
  CHECK_FALSE(argv_is_read_only({"checkout", "--", "a"}));
  CHECK_FALSE(argv_is_read_only({"push"}));
  CHECK_FALSE(argv_is_read_only({"fetch"}));
  CHECK_FALSE(argv_is_read_only({"pull"}));
  CHECK_FALSE(argv_is_read_only({"frobnicate"}));
  CHECK_FALSE(argv_is_read_only({}));
}

namespace {

using otter::git::Command_result;
using otter::git::Executor;
using otter::git::Lane;

// Drains the executor until every wanted id arrived or the deadline
// passes. Ids that never finished are absent from the map.
std::map<std::uint64_t, Command_result>
collect(Executor &exec, std::vector<std::uint64_t> want,
        std::chrono::milliseconds limit) {
  std::map<std::uint64_t, Command_result> got;
  const auto deadline = std::chrono::steady_clock::now() + limit;
  for (;;) {
    for (auto &done : exec.take_finished())
      got.emplace(done.id, std::move(done.result));
    bool complete = true;
    for (const std::uint64_t id : want)
      complete = complete && got.contains(id);
    if (complete || std::chrono::steady_clock::now() >= deadline)
      return got;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
}

} // namespace

TEST_CASE("the local lane runs a job and publishes the result") {
  const std::filesystem::path dir = make_repo("otter_git_exec_local");
  Executor exec;
  const auto id = exec.submit(Lane::local, dir,
                              {"rev-parse", "--is-inside-work-tree"},
                              otter::git::k_status_timeout);
  const auto got = collect(exec, {id}, std::chrono::seconds(10));
  REQUIRE(got.contains(id));
  CHECK(got.at(id).ok());
  CHECK(chomp(got.at(id).out) == "true");
}

TEST_CASE("the local lane keeps submission order") {
  const std::filesystem::path dir =
      otter::test::fresh_temp_dir("otter_git_exec_order");
  std::filesystem::create_directories(dir);
  Executor exec;
  const auto init = exec.submit(Lane::local, dir, {"init", "-q"},
                                otter::git::k_local_timeout);
  // Queued behind the init: if the lane reordered, this fails with "not a
  // git repository" and the test would catch it in the result, not in a
  // lucky race.
  const auto rev = exec.submit(Lane::local, dir,
                               {"rev-parse", "--is-inside-work-tree"},
                               otter::git::k_status_timeout);
  const auto got = collect(exec, {init, rev}, std::chrono::seconds(10));
  REQUIRE(got.contains(init));
  REQUIRE(got.contains(rev));
  CHECK(got.at(init).ok());
  CHECK(got.at(rev).ok());
}

TEST_CASE("a blocked network job does not stall the local lane") {
  const std::filesystem::path dir = make_repo("otter_git_exec_lanes");
  Executor exec;
  // cat-file --batch blocks on stdin, so the network lane is permanently
  // busy until the executor is destroyed.
  const auto net = exec.submit(Lane::network, dir, {"cat-file", "--batch"},
                               otter::git::k_network_timeout);
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  const auto local =
      exec.submit(Lane::local, dir, {"--version"}, otter::git::k_local_timeout);
  const auto got = collect(exec, {local}, std::chrono::seconds(5));
  REQUIRE(got.contains(local));
  CHECK(got.at(local).ok());
  CHECK_FALSE(got.contains(net)); // still blocked: the lanes are independent
}

TEST_CASE("a lane job reports its timeout") {
  const std::filesystem::path dir = make_repo("otter_git_exec_timeout");
  Executor exec;
  const auto id = exec.submit(Lane::local, dir, {"cat-file", "--batch"},
                              std::chrono::milliseconds(200));
  const auto got = collect(exec, {id}, std::chrono::seconds(10));
  REQUIRE(got.contains(id));
  CHECK(got.at(id).timed_out);
  CHECK_FALSE(got.at(id).ok());
}

TEST_CASE("the queue depth counts a waiting job") {
  const std::filesystem::path dir = make_repo("otter_git_exec_queue");
  Executor exec;
  (void)exec.submit(Lane::local, dir, {"cat-file", "--batch"},
                    otter::git::k_network_timeout);
  // Wait for the worker to pick the blocking job up, so the queue is empty.
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (exec.queued(Lane::local) != 0 &&
         std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  REQUIRE(exec.queued(Lane::local) == 0);
  (void)exec.submit(Lane::local, dir, {"--version"}, otter::git::k_local_timeout);
  CHECK(exec.queued(Lane::local) == 1);
}

TEST_CASE("the client reports its lane queue depth and polls clean") {
  const std::filesystem::path dir = make_repo("otter_git_client_queue");
  otter::git::Client client;
  // One blocking local job occupies the worker; everything submitted after
  // it waits in the lane's queue.
  const otter::git::Git_request blocker = client.request_raw(
      dir, {"cat-file", "--batch"}, otter::git::k_network_timeout);
  REQUIRE(blocker.id > 0);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (client.queued(Lane::local) != 0 &&
         std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  REQUIRE(client.queued(Lane::local) == 0);

  // The warning fires at >= 16, not at 15, and is rate-limited (one line
  // per 5 s, shared by both lanes). The log line itself cannot be asserted
  // (the logger writes to stderr); the seam counts the emitted lines.
  for (int i = 0; i < 15; ++i)
    (void)client.request_raw(dir, {"--version"}, otter::git::k_local_timeout);
  REQUIRE(client.queued(Lane::local) == 15);
  CHECK_FALSE(client.poll());
  CHECK(client.queue_warnings_for_test() == 0);

  (void)client.request_raw(dir, {"--version"}, otter::git::k_local_timeout);
  REQUIRE(client.queued(Lane::local) == 16);
  CHECK_FALSE(client.poll());
  CHECK(client.queue_warnings_for_test() == 1);
  // A second poll inside the same 5 s window emits nothing more.
  CHECK_FALSE(client.poll());
  CHECK(client.queue_warnings_for_test() == 1);
  // The client's view is the executor's own queue depth, per lane.
  CHECK(client.queued(Lane::local) == 16);
  CHECK(client.queued(Lane::network) == 0);
}

TEST_CASE("the shell lane runs a custom command") {
  Executor exec;
  const auto id = exec.submit_shell(Lane::local, {}, "echo otter-exec-shell",
                                    otter::git::k_local_timeout);
  const auto got = collect(exec, {id}, std::chrono::seconds(10));
  REQUIRE(got.contains(id));
  CHECK(got.at(id).ok());
  CHECK(got.at(id).out.find("otter-exec-shell") != std::string::npos);
}

namespace {

bool wait_until(const std::function<bool()> &predicate,
                std::chrono::milliseconds timeout = std::chrono::seconds(5)) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate())
      return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return predicate();
}

} // namespace

TEST_CASE("submitted tasks run on the local lane in FIFO order") {
  Executor exec;
  std::mutex mutex;
  std::vector<int> order;
  std::atomic<int> done{0};
  for (int i = 0; i < 5; ++i) {
    (void)exec.submit_task(Lane::local, [&, i](std::stop_token) {
      {
        std::lock_guard lock(mutex);
        order.push_back(i);
      }
      done.fetch_add(1);
    });
  }
  REQUIRE(wait_until([&] { return done.load() == 5; }));
  std::vector<int> snapshot;
  {
    std::lock_guard lock(mutex);
    snapshot = order;
  }
  CHECK(snapshot == std::vector<int>{0, 1, 2, 3, 4});
}

TEST_CASE("a blocked network task does not stall the local lane") {
  Executor exec;
  std::mutex mutex;
  std::condition_variable cv;
  bool release = false;
  std::atomic<bool> started{false};
  std::atomic<bool> finished{false};
  (void)exec.submit_task(Lane::network, [&](std::stop_token stop) {
    started = true;
    std::unique_lock lock(mutex);
    cv.wait_for(lock, std::chrono::seconds(10),
                [&] { return release || stop.stop_requested(); });
    finished = true;
  });
  REQUIRE(wait_until([&] { return started.load(); }));

  const auto local =
      exec.submit(Lane::local, {}, {"--version"}, otter::git::k_local_timeout);
  const auto got = collect(exec, {local}, std::chrono::seconds(5));
  REQUIRE(got.contains(local));
  CHECK(got.at(local).ok());
  CHECK_FALSE(finished.load()); // still blocked while local work ran

  {
    std::lock_guard lock(mutex);
    release = true;
  }
  cv.notify_all();
  CHECK(wait_until([&] { return finished.load(); }));
}

TEST_CASE("the destructor cancels a blocked task") {
  std::mutex mutex;
  std::condition_variable cv;
  std::atomic<bool> started{false};
  std::atomic<bool> observed{false};
  {
    Executor exec;
    (void)exec.submit_task(Lane::network, [&](std::stop_token stop) {
      started = true;
      std::unique_lock lock(mutex);
      // Nothing but the stop token can end this wait: the destructor must
      // deliver it and the task must observe it promptly.
      while (!stop.stop_requested())
        cv.wait_for(lock, std::chrono::milliseconds(10));
      observed = true;
    });
    REQUIRE(wait_until([&] { return started.load(); }));
  } // the destructor requests stop and joins the network lane
  CHECK(observed.load());
}

TEST_CASE("a task that throws leaves the lane usable") {
  Executor exec;
  (void)exec.submit_task(Lane::local, [](std::stop_token) {
    throw std::runtime_error("task boom");
  });
  // FIFO: this argv job only runs after the throwing task; only a surviving
  // worker can publish it.
  const auto id =
      exec.submit(Lane::local, {}, {"--version"}, otter::git::k_local_timeout);
  const auto got = collect(exec, {id}, std::chrono::seconds(5));
  REQUIRE(got.contains(id));
  CHECK(got.at(id).ok());
}

namespace {

std::filesystem::path canonical_path(const std::filesystem::path &path) {
  std::error_code ec;
  const auto resolved = std::filesystem::weakly_canonical(path, ec);
  return ec ? path : resolved;
}

// Polls until the client installs a repo matching `predicate`.
bool poll_until(otter::git::Client &client,
                const std::function<bool()> &predicate,
                std::chrono::milliseconds timeout = std::chrono::seconds(10)) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  for (;;) {
    client.poll();
    if (predicate())
      return true;
    if (std::chrono::steady_clock::now() >= deadline)
      return predicate();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
}

// Polls until some discovery settles (true on the first install, including
// a "not a repository" outcome).
bool poll_settled(otter::git::Client &client,
                  std::chrono::milliseconds timeout = std::chrono::seconds(10)) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (client.poll())
      return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return client.poll();
}

} // namespace

TEST_CASE("the client discovers a repository root and git dir") {
  const auto root = make_repo("otter_git_client_repo");
  otter::git::Client client;
  client.discover(root);
  REQUIRE(poll_until(client, [&] { return client.repo().has_value(); }));
  CHECK(canonical_path(client.repo()->root) == canonical_path(root));
  CHECK(canonical_path(client.repo()->git_dir) == canonical_path(root / ".git"));
}

TEST_CASE("discovery inside a subdirectory returns the repository root") {
  const auto root = make_repo("otter_git_client_subdir");
  const auto deep = root / "a" / "b";
  std::filesystem::create_directories(deep);
  otter::git::Client client;
  client.discover(deep);
  REQUIRE(poll_until(client, [&] { return client.repo().has_value(); }));
  CHECK(canonical_path(client.repo()->root) == canonical_path(root));
}

TEST_CASE("discovery outside a repository yields no repo") {
  const auto dir = otter::test::fresh_temp_dir("otter_git_client_nonrepo");
  std::filesystem::create_directories(dir);
  otter::git::Client client;
  client.discover(dir);
  REQUIRE(poll_settled(client));
  CHECK_FALSE(client.repo().has_value());
}

TEST_CASE("a linked worktree reports a git dir inside .git/worktrees") {
  const auto main = make_repo("otter_git_client_worktree");
  REQUIRE(otter::git::run(main,
                          {"-c", "user.email=otter@example.com", "-c",
                           "user.name=otter", "commit", "--allow-empty", "-q",
                           "-m", "init"},
                          otter::git::k_local_timeout)
              .ok());
  const auto linked = std::filesystem::path(
      otter::test::fresh_temp_dir("otter_git_client_worktree_linked"));
  REQUIRE(otter::git::run(main,
                          {"worktree", "add", "-b", "otter-wt",
                           otter::platform::path_to_utf8(linked)},
                          otter::git::k_worktree_timeout)
              .ok());

  otter::git::Client client;
  client.discover(linked);
  REQUIRE(poll_until(client, [&] { return client.repo().has_value(); }));
  CHECK(canonical_path(client.repo()->root) == canonical_path(linked));
  CHECK(client.repo()->git_dir.generic_string().find("/worktrees/") !=
        std::string::npos);
}

TEST_CASE("a stale discovery never overwrites the newer one") {
  const auto repo_a = make_repo("otter_git_client_gen_a");
  const auto repo_b = make_repo("otter_git_client_gen_b");
  otter::git::Client client;
  client.discover(repo_a);
  const std::uint64_t a_id = client.last_id();
  client.discover(repo_b);
  const std::uint64_t b_id = client.last_id();
  CHECK(a_id != b_id);

  REQUIRE(poll_until(client, [&] {
    return client.repo().has_value() &&
           canonical_path(client.repo()->root) == canonical_path(repo_b);
  }));
  // Drain a bit more: if A's result lands now it must be dropped, not
  // installed over B.
  for (int i = 0; i < 20; ++i) {
    client.poll();
    REQUIRE(client.repo().has_value());
    CHECK(canonical_path(client.repo()->root) == canonical_path(repo_b));
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
}

TEST_CASE("a cancelled discovery never installs its result") {
  const auto repo = make_repo("otter_git_client_cancel");
  otter::git::Client client;
  client.discover(repo);
  client.cancel(client.last_id());
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
  while (std::chrono::steady_clock::now() < deadline) {
    client.poll();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  CHECK_FALSE(client.repo().has_value());
}

// ---------------------------------------------------------------------------
// porcelain v2 status parser (G-K2)
// ---------------------------------------------------------------------------

namespace {

using otter::git::Change;
using otter::git::Repo_status;

// 40-hex object ids: any two distinct ones are enough to keep the fixtures
// honest (the parser never interprets them).
constexpr std::string_view kOid = "0123456789abcdef0123456789abcdef01234567";
constexpr std::string_view kH1 = "1111111111111111111111111111111111111111";
constexpr std::string_view kH2 = "2222222222222222222222222222222222222222";
constexpr std::string_view kH3 = "3333333333333333333333333333333333333333";

std::string header(std::string_view key, std::string_view value) {
  std::string out = "# ";
  out.append(key.data(), key.size());
  out.push_back(' ');
  out.append(value.data(), value.size());
  return out;
}

// -z separators are appended with their explicit length: a fixture never
// becomes a C string, so an embedded NUL in a path would survive.
std::string joined(std::initializer_list<std::string_view> records) {
  std::string out;
  for (const std::string_view record : records) {
    out.append(record.data(), record.size());
    out.push_back('\0');
  }
  return out;
}

otter::git::Status_result
parse(std::initializer_list<std::string_view> records) {
  return otter::git::parse_status(joined(records));
}

// `1 <XY> <sub> <mH> <mI> <mW> <hH> <hI> <path>`
std::string ordinary(std::string_view xy, std::string_view path) {
  std::string out = "1 ";
  out.append(xy.data(), xy.size());
  out += " N... 100644 100644 100644 ";
  out.append(kH1.data(), kH1.size());
  out.push_back(' ');
  out.append(kH2.data(), kH2.size());
  out.push_back(' ');
  out.append(path.data(), path.size());
  return out;
}

// `2 <XY> <sub> <mH> <mI> <mW> <hH> <hI> <X><score> <path>` where the source
// path is the next NUL chunk, not part of this record.
std::string rename_record(std::string_view xy, std::string_view score,
                          std::string_view path) {
  std::string out = "2 ";
  out.append(xy.data(), xy.size());
  out += " N... 100644 100644 100644 ";
  out.append(kH1.data(), kH1.size());
  out.push_back(' ');
  out.append(kH2.data(), kH2.size());
  out.push_back(' ');
  out.append(score.data(), score.size());
  out.push_back(' ');
  out.append(path.data(), path.size());
  return out;
}

// `u <XY> <sub> <m1> <m2> <m3> <mW> <h1> <h2> <h3> <path>`
std::string unmerged_record(std::string_view xy, std::string_view path) {
  std::string out = "u ";
  out.append(xy.data(), xy.size());
  out += " N... 100644 100644 100644 100644 ";
  out.append(kH1.data(), kH1.size());
  out.push_back(' ');
  out.append(kH2.data(), kH2.size());
  out.push_back(' ');
  out.append(kH3.data(), kH3.size());
  out.push_back(' ');
  out.append(path.data(), path.size());
  return out;
}

std::string untracked(std::string_view path) {
  std::string out = "? ";
  out.append(path.data(), path.size());
  return out;
}

std::string ignored(std::string_view path) {
  std::string out = "! ";
  out.append(path.data(), path.size());
  return out;
}

} // namespace

TEST_CASE("status T1 parses a worktree modification with a spaced path") {
  const auto result = parse({
      header("branch.oid", kOid),
      header("branch.head", "main"),
      header("branch.upstream", "origin/main"),
      header("branch.ab", "+0 -0"),
      ordinary(".M", "src/a file.cpp"),
  });
  REQUIRE(result.ok());
  const Repo_status &status = *result.status;
  CHECK(status.branch.head == "main");
  CHECK_FALSE(status.branch.detached);
  CHECK(status.branch.oid == kOid);
  CHECK(status.branch.upstream == "origin/main");
  CHECK(status.branch.ahead == 0);
  CHECK(status.branch.behind == 0);
  REQUIRE(status.files.size() == 1);
  const otter::git::File_status &file = status.files[0];
  CHECK(file.path == "src/a file.cpp");
  CHECK(file.orig_path.empty());
  CHECK(file.index == Change::none);
  CHECK(file.worktree == Change::modified);
  CHECK_FALSE(file.unmerged);
  CHECK(file.raw_x == '.');
  CHECK(file.raw_y == 'M');
}

TEST_CASE("status T2 parses a staged addition") {
  const auto result = parse({
      header("branch.oid", kOid),
      header("branch.head", "main"),
      ordinary("A.", "docs/new.md"),
  });
  REQUIRE(result.ok());
  REQUIRE(result.status->files.size() == 1);
  const otter::git::File_status &file = result.status->files[0];
  CHECK(file.path == "docs/new.md");
  CHECK(file.index == Change::added);
  CHECK(file.worktree == Change::none);
  CHECK(file.raw_x == 'A');
  CHECK(file.raw_y == '.');
}

TEST_CASE("status T3 parses deletions on either side") {
  const auto result = parse({
      header("branch.oid", kOid),
      header("branch.head", "main"),
      ordinary("D.", "staged-gone.txt"),
      ordinary(".D", "wt-gone.txt"),
  });
  REQUIRE(result.ok());
  REQUIRE(result.status->files.size() == 2);
  CHECK(result.status->files[0].path == "staged-gone.txt");
  CHECK(result.status->files[0].index == Change::deleted);
  CHECK(result.status->files[0].worktree == Change::none);
  CHECK(result.status->files[1].path == "wt-gone.txt");
  CHECK(result.status->files[1].index == Change::none);
  CHECK(result.status->files[1].worktree == Change::deleted);
}

TEST_CASE("status T4 parses both-sided modification and type changes") {
  const auto result = parse({
      header("branch.oid", kOid),
      header("branch.head", "main"),
      ordinary("MM", "both.txt"),
      ordinary("T.", "link"),
  });
  REQUIRE(result.ok());
  REQUIRE(result.status->files.size() == 2);
  CHECK(result.status->files[0].index == Change::modified);
  CHECK(result.status->files[0].worktree == Change::modified);
  CHECK(result.status->files[1].index == Change::type_changed);
  CHECK(result.status->files[1].worktree == Change::none);
  CHECK(result.status->files[1].raw_x == 'T');
}

TEST_CASE("status T5 parses a rename and consumes its source chunk") {
  const auto result = parse({
      header("branch.oid", kOid),
      header("branch.head", "main"),
      rename_record("R.", "R100", "src/new name.cpp"),
      "src/old name.cpp",
  });
  REQUIRE(result.ok());
  // The source chunk was consumed, not dispatched as a second record.
  REQUIRE(result.status->files.size() == 1);
  const otter::git::File_status &file = result.status->files[0];
  CHECK(file.path == "src/new name.cpp");
  CHECK(file.orig_path == "src/old name.cpp");
  CHECK(file.index == Change::renamed);
  CHECK(file.worktree == Change::none);
  CHECK(file.raw_x == 'R');
  CHECK_FALSE(file.unmerged);
}

TEST_CASE("status T6 parses a copy") {
  const auto result = parse({
      header("branch.oid", kOid),
      header("branch.head", "main"),
      rename_record("C.", "C75", "copy.txt"),
      "src.txt",
  });
  REQUIRE(result.ok());
  REQUIRE(result.status->files.size() == 1);
  const otter::git::File_status &file = result.status->files[0];
  CHECK(file.path == "copy.txt");
  CHECK(file.orig_path == "src.txt");
  CHECK(file.index == Change::copied);
  CHECK(file.worktree == Change::none);
  CHECK(file.raw_x == 'C');
}

TEST_CASE("status T7 parses untracked paths and keeps a trailing slash") {
  const auto result = parse({
      header("branch.oid", kOid),
      header("branch.head", "main"),
      untracked("build/"),
      untracked("notes.txt"),
  });
  REQUIRE(result.ok());
  REQUIRE(result.status->files.size() == 2);
  CHECK(result.status->files[0].path == "build/");
  CHECK(result.status->files[1].path == "notes.txt");
  for (const auto &file : result.status->files) {
    CHECK(file.index == Change::none);
    CHECK(file.worktree == Change::untracked);
    CHECK_FALSE(file.unmerged);
    CHECK(file.orig_path.empty());
    CHECK(file.raw_x == ' ');
    CHECK(file.raw_y == '?');
  }
}

TEST_CASE("status T8 parses all seven unmerged codes") {
  const struct {
    std::string_view xy;
    Change index;
    Change worktree;
    std::string_view path;
  } cases[] = {
      {"DD", Change::deleted, Change::deleted, "conflict-DD.txt"},
      {"AU", Change::added, Change::unmerged, "conflict-AU.txt"},
      {"UD", Change::unmerged, Change::deleted, "conflict-UD.txt"},
      {"UA", Change::unmerged, Change::added, "conflict-UA.txt"},
      {"DU", Change::deleted, Change::unmerged, "conflict-DU.txt"},
      {"AA", Change::added, Change::added, "conflict-AA.txt"},
      {"UU", Change::unmerged, Change::unmerged, "conflict-UU.txt"},
  };

  std::string text;
  auto add = [&](std::string_view record) {
    text.append(record.data(), record.size());
    text.push_back('\0');
  };
  add(header("branch.oid", kOid));
  add(header("branch.head", "main"));
  for (const auto &entry : cases)
    add(unmerged_record(entry.xy, entry.path));

  const auto result = otter::git::parse_status(text);
  REQUIRE(result.ok());
  REQUIRE(result.status->files.size() == 7);
  for (std::size_t i = 0; i < 7; ++i) {
    const otter::git::File_status &file = result.status->files[i];
    CHECK(file.path == cases[i].path);
    CHECK(file.index == cases[i].index);
    CHECK(file.worktree == cases[i].worktree);
    CHECK(file.unmerged);
    CHECK(file.raw_x == cases[i].xy[0]);
    CHECK(file.raw_y == cases[i].xy[1]);
  }
}

TEST_CASE("status T9 parses ahead/behind regardless of header order") {
  const auto result = parse({
      // Deliberately out of the usual order: headers are keyed, not positional.
      header("branch.ab", "+3 -2"),
      header("branch.upstream", "origin/feature"),
      header("branch.head", "work"),
      header("branch.oid", kOid),
  });
  REQUIRE(result.ok());
  CHECK(result.status->branch.head == "work");
  CHECK(result.status->branch.upstream == "origin/feature");
  CHECK(result.status->branch.ahead == 3);
  CHECK(result.status->branch.behind == 2);
}

TEST_CASE("status T10 parses a detached head") {
  const auto result = parse({
      header("branch.oid", kOid),
      header("branch.head", "(detached)"),
  });
  REQUIRE(result.ok());
  CHECK(result.status->branch.detached);
  CHECK(result.status->branch.head.empty());
  CHECK(result.status->branch.upstream.empty());
  CHECK(result.status->branch.ahead == 0);
  CHECK(result.status->branch.behind == 0);

  // A crafted ordering cannot leave a detached head with an upstream.
  const auto reordered = parse({
      header("branch.oid", kOid),
      header("branch.upstream", "origin/main"),
      header("branch.ab", "+2 -1"),
      header("branch.head", "(detached)"),
  });
  REQUIRE(reordered.ok());
  CHECK(reordered.status->branch.detached);
  CHECK(reordered.status->branch.upstream.empty());
  CHECK(reordered.status->branch.ahead == 0);
  CHECK(reordered.status->branch.behind == 0);
}

TEST_CASE("status T11 treats an unborn repository as an empty oid") {
  const auto initial = parse({
      header("branch.oid", "(initial)"),
      header("branch.head", "main"),
  });
  REQUIRE(initial.ok());
  CHECK(initial.status->branch.oid.empty());
  CHECK(initial.status->branch.head == "main");

  const std::string zeros40(40, '0');
  const auto short_zeros = parse({header("branch.oid", zeros40)});
  REQUIRE(short_zeros.ok());
  CHECK(short_zeros.status->branch.oid.empty());

  const std::string zeros64(64, '0');
  const auto long_zeros = parse({header("branch.oid", zeros64)});
  REQUIRE(long_zeros.ok());
  CHECK(long_zeros.status->branch.oid.empty());

  const auto real = parse({header("branch.oid", kOid)});
  REQUIRE(real.ok());
  CHECK(real.status->branch.oid == kOid);
}

TEST_CASE("status T12 rejects malformed input without a partial model") {
  const auto junk = parse({"x junk"});
  CHECK_FALSE(junk.ok());
  CHECK_FALSE(junk.error.empty());
  CHECK(junk.error.rfind("status: ", 0) == 0);

  // A lone unknown byte must error, never throw on a short chunk.
  const auto lone = parse({"x"});
  CHECK_FALSE(lone.ok());
  CHECK_FALSE(lone.error.empty());

  const auto short_record = parse({"1 .M N..."});
  CHECK_FALSE(short_record.ok());
  CHECK_FALSE(short_record.error.empty());

  const auto bad_ab = parse({header("branch.ab", "+x -1")});
  CHECK_FALSE(bad_ab.ok());
  CHECK_FALSE(bad_ab.error.empty());

  const auto missing_source = parse({
      header("branch.oid", kOid),
      rename_record("R.", "R100", "new.cpp"),
  });
  CHECK_FALSE(missing_source.ok());
  CHECK_FALSE(missing_source.error.empty());

  // An empty chunk in the source slot is a missing source, not a skipped one.
  const auto empty_source = parse({
      header("branch.oid", kOid),
      rename_record("R.", "R100", "new.cpp"),
      "",
  });
  CHECK_FALSE(empty_source.ok());
  CHECK_FALSE(empty_source.error.empty());

  // Unknown change letters are rejected, not mapped to none.
  const auto unknown_letter = parse({
      header("branch.oid", kOid),
      ordinary("Z.", "odd.txt"),
  });
  CHECK_FALSE(unknown_letter.ok());
  CHECK_FALSE(unknown_letter.error.empty());

  // A type-2 record must be a rename or copy on the index side.
  const auto bad_rename = parse({
      header("branch.oid", kOid),
      rename_record("MM", "R100", "new.cpp"),
      "old.cpp",
  });
  CHECK_FALSE(bad_rename.ok());
  CHECK_FALSE(bad_rename.error.empty());

  // branch.ab is strict: overflow and trailing junk are errors.
  const auto ab_overflow =
      parse({header("branch.ab", "+99999999999999999999 -0")});
  CHECK_FALSE(ab_overflow.ok());
  const auto ab_trailing = parse({header("branch.ab", "+3 -2x")});
  CHECK_FALSE(ab_trailing.ok());

  // A known header without a value must not read as an empty state.
  const auto no_oid = parse({"# branch.oid"});
  CHECK_FALSE(no_oid.ok());
  const auto no_head = parse({"# branch.head"});
  CHECK_FALSE(no_head.ok());
  const auto no_upstream = parse({"# branch.upstream"});
  CHECK_FALSE(no_upstream.ok());
}

TEST_CASE("status T17 keeps a dispatch-shaped rename source as a path") {
  // The source chunk is consumed raw, so it may start with '#' or '1'
  // without being dispatched as its own record.
  const auto result = parse({
      header("branch.oid", kOid),
      header("branch.head", "main"),
      rename_record("R.", "R100", "new.cpp"),
      "#branch.head forged",
  });
  REQUIRE(result.ok());
  REQUIRE(result.status->files.size() == 1);
  CHECK(result.status->files[0].path == "new.cpp");
  CHECK(result.status->files[0].orig_path == "#branch.head forged");
}

TEST_CASE("status T13 preserves UTF-8 path bytes") {
  const std::string path = "目录/说明 文档.txt";
  const auto result = parse({
      header("branch.oid", kOid),
      header("branch.head", "main"),
      untracked(path),
  });
  REQUIRE(result.ok());
  REQUIRE(result.status->files.size() == 1);
  CHECK(result.status->files[0].path == path);
  // Byte count, not a re-encoded form.
  CHECK(result.status->files[0].path.size() == path.size());
}

TEST_CASE("status T14 preserves tabs, newlines and trailing spaces in paths") {
  const auto result = parse({
      header("branch.oid", kOid),
      header("branch.head", "main"),
      untracked("a\tb"),
      untracked("line\nbreak"),
      untracked("tail "),
  });
  REQUIRE(result.ok());
  REQUIRE(result.status->files.size() == 3);
  CHECK(result.status->files[0].path == "a\tb");
  CHECK(result.status->files[1].path == "line\nbreak");
  CHECK(result.status->files[1].path.find('\n') != std::string::npos);
  CHECK(result.status->files[2].path == "tail ");

  // '\r' is data under -z, and a type-1 path may start with a space (the
  // parser splits only at the known fixed fields).
  const auto carriage = parse({
      header("branch.oid", kOid),
      untracked("\r"),
  });
  REQUIRE(carriage.ok());
  CHECK(carriage.status->files[0].path == "\r");

  const auto lead = parse({
      header("branch.oid", kOid),
      ordinary(".M", " lead"),
  });
  REQUIRE(lead.ok());
  CHECK(lead.status->files[0].path == " lead");
}

TEST_CASE("status T15 tolerates ignored records") {
  const auto result = parse({
      header("branch.oid", kOid),
      header("branch.head", "main"),
      ignored("build/"),
  });
  REQUIRE(result.ok());
  REQUIRE(result.status->files.size() == 1);
  const otter::git::File_status &file = result.status->files[0];
  CHECK(file.path == "build/");
  CHECK(file.index == Change::none);
  CHECK(file.worktree == Change::ignored);
  CHECK(file.raw_x == ' ');
  CHECK(file.raw_y == '!');
}

TEST_CASE("status T16 tolerates a missing final NUL and ignores unknown keys") {
  std::string no_final = joined({
      header("branch.oid", kOid),
      header("branch.head", "main"),
      untracked("no-nul.txt"),
  });
  REQUIRE_FALSE(no_final.empty());
  no_final.pop_back(); // the last record now ends at EOF, not at a NUL
  const auto unterminated = otter::git::parse_status(no_final);
  REQUIRE(unterminated.ok());
  REQUIRE(unterminated.status->files.size() == 1);
  CHECK(unterminated.status->files[0].path == "no-nul.txt");

  const auto unknown = parse({
      header("branch.oid", kOid),
      header("branch.whatever", "ignored"),
      header("branch.head", "main"),
  });
  REQUIRE(unknown.ok());
  CHECK(unknown.status->branch.head == "main");

  // Repeated keys are last-wins.
  const auto repeated = parse({
      header("branch.head", "first"),
      header("branch.head", "second"),
  });
  REQUIRE(repeated.ok());
  CHECK(repeated.status->branch.head == "second");

  const auto empty = otter::git::parse_status(std::string_view{});
  CHECK_FALSE(empty.ok());
  CHECK_FALSE(empty.error.empty());
}

// ---------------------------------------------------------------------------
// State cache (G-K3): pull-based TTL, dirty, dedupe, generation, install
// ---------------------------------------------------------------------------

namespace {

void write_file(const std::filesystem::path &path, std::string_view content) {
  std::filesystem::create_directories(path.parent_path());
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  REQUIRE(out.good());
  out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

// Drains the cache every 5ms until the predicate holds or the deadline
// passes, then evaluates it once more.
bool poll_cache(otter::git::State_cache &cache,
                const std::function<bool()> &predicate,
                std::chrono::milliseconds timeout = std::chrono::seconds(10)) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  for (;;) {
    cache.poll();
    if (predicate())
      return true;
    if (std::chrono::steady_clock::now() >= deadline)
      return predicate();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
}

} // namespace

TEST_CASE("cache C1 a cold fetch installs the status snapshot") {
  const auto root = make_repo("otter_git_cache_cold");
  write_file(root / "a.txt", "hello");

  otter::git::Client client;
  otter::git::State_cache cache(client);
  cache.bind(root);
  CHECK(cache.ttl() == std::chrono::seconds(5));

  CHECK(cache.ensure_fresh());
  REQUIRE(poll_cache(cache, [&] { return cache.get().has_value(); }));
  REQUIRE(cache.get().has_value());
  REQUIRE(cache.get()->files.size() == 1);
  CHECK(cache.get()->files[0].path == "a.txt");
  CHECK(cache.get()->files[0].worktree == otter::git::Change::untracked);
  CHECK(cache.submissions() == 1);
}

TEST_CASE("cache C2 a fresh snapshot is not refetched inside the TTL") {
  const auto root = make_repo("otter_git_cache_fresh");
  write_file(root / "a.txt", "hello");

  otter::git::Client client;
  otter::git::State_cache cache(client);
  cache.bind(root);
  REQUIRE(cache.ensure_fresh());
  REQUIRE(poll_cache(cache, [&] { return cache.get().has_value(); }));
  const otter::git::Repo_status before = *cache.get();

  CHECK_FALSE(cache.ensure_fresh());
  for (int i = 0; i < 20; ++i) {
    cache.poll();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  REQUIRE(cache.get().has_value());
  CHECK(cache.get()->files.size() == before.files.size());
  CHECK(cache.get()->files[0].path == before.files[0].path);
  CHECK(cache.get()->branch.head == before.branch.head);
  CHECK(cache.submissions() == 1);
}

TEST_CASE("cache C3 invalidate_status drops the snapshot and refetches") {
  const auto root = make_repo("otter_git_cache_invalidate");
  write_file(root / "a.txt", "hello");

  otter::git::Client client;
  otter::git::State_cache cache(client);
  cache.bind(root);
  REQUIRE(cache.ensure_fresh());
  REQUIRE(poll_cache(cache, [&] { return cache.get().has_value(); }));

  cache.invalidate_status();
  CHECK_FALSE(cache.get().has_value());
  CHECK(cache.ensure_fresh());
  REQUIRE(poll_cache(cache, [&] { return cache.get().has_value(); }));
  CHECK(cache.submissions() == 2);
}

TEST_CASE("cache C4 mark_dirty keeps the snapshot visible until the refetch") {
  const auto root = make_repo("otter_git_cache_dirty");
  write_file(root / "a.txt", "hello");

  otter::git::Client client;
  otter::git::State_cache cache(client);
  cache.bind(root);
  REQUIRE(cache.ensure_fresh());
  REQUIRE(poll_cache(cache, [&] { return cache.get().has_value(); }));

  cache.mark_dirty();
  CHECK(cache.get().has_value()); // still visible while dirty
  CHECK(cache.ensure_fresh());
  CHECK(cache.get().has_value()); // and while the refetch runs
  REQUIRE(poll_cache(cache,
                     [&] { return cache.get().has_value() && !cache.in_flight(); }));
  CHECK(cache.submissions() == 2);
}

TEST_CASE("cache C5 one job per bound root dedupes ensure_fresh") {
  const auto root = make_repo("otter_git_cache_dedupe");
  write_file(root / "a.txt", "hello");

  otter::git::Client client;
  otter::git::State_cache cache(client);
  cache.bind(root);
  CHECK(cache.ensure_fresh());
  CHECK_FALSE(cache.ensure_fresh()); // the first job is still in flight
  CHECK(cache.submissions() == 1);
  REQUIRE(poll_cache(cache, [&] { return !cache.in_flight(); }));
}

TEST_CASE("cache C6 a failed refetch keeps the last good snapshot") {
  const auto root = make_repo("otter_git_cache_failure");
  write_file(root / "a.txt", "hello");

  otter::git::Client client;
  otter::git::State_cache cache(client);
  cache.bind(root);
  REQUIRE(cache.ensure_fresh());
  REQUIRE(poll_cache(cache, [&] { return cache.get().has_value(); }));

  // A corrupt index makes git status fail (not "not a repository"): the
  // failure must not wipe the installed snapshot.
  write_file(root / ".git" / "index", "not an index");
  cache.mark_dirty();
  CHECK(cache.ensure_fresh());
  REQUIRE(poll_cache(cache, [&] { return !cache.in_flight(); }));
  REQUIRE(cache.get().has_value());
  REQUIRE(cache.get()->files.size() == 1);
  CHECK(cache.get()->files[0].path == "a.txt");
  CHECK(cache.submissions() == 2);
}

TEST_CASE("cache C7 an empty repository reports an unborn branch and no files") {
  const auto root = make_repo("otter_git_cache_empty");

  otter::git::Client client;
  otter::git::State_cache cache(client);
  cache.bind(root);
  REQUIRE(cache.ensure_fresh());
  REQUIRE(poll_cache(cache, [&] { return cache.get().has_value(); }));
  CHECK(cache.get()->branch.oid.empty());
  CHECK_FALSE(cache.get()->branch.head.empty());
  CHECK(cache.get()->files.empty());
  CHECK(cache.submissions() == 1);
}

TEST_CASE("cache C8 a non-repository root clears the snapshot") {
  const std::filesystem::path dir =
      otter::test::fresh_temp_dir("otter_git_cache_nonrepo");
  std::filesystem::create_directories(dir);
  // The fixture must genuinely sit outside any repository: if the temp dir
  // lives inside one, this failure names the cause instead of a mystery.
  REQUIRE_FALSE(otter::git::run(dir, {"rev-parse", "--show-toplevel"},
                                otter::git::k_status_timeout)
                    .ok());

  otter::git::Client client;
  otter::git::State_cache cache(client);
  cache.bind(dir);
  CHECK(cache.ensure_fresh());
  REQUIRE(poll_cache(cache, [&] { return !cache.in_flight(); }));
  CHECK_FALSE(cache.get().has_value());
  // The TTL gate still applies: a no-repository answer is not retried on
  // every frame.
  CHECK_FALSE(cache.ensure_fresh());
  CHECK(cache.submissions() == 1);
}

TEST_CASE("cache C9 a zero TTL expires the snapshot immediately") {
  const auto root = make_repo("otter_git_cache_ttl");
  write_file(root / "a.txt", "hello");

  otter::git::Client client;
  otter::git::State_cache cache(client);
  cache.bind(root);
  REQUIRE(cache.ensure_fresh());
  REQUIRE(poll_cache(cache, [&] { return cache.get().has_value(); }));

  cache.set_ttl(std::chrono::milliseconds(0));
  CHECK(cache.ensure_fresh());
  CHECK(cache.submissions() == 2);
  REQUIRE(poll_cache(cache, [&] { return !cache.in_flight(); }));
}

TEST_CASE("cache C10 rebinding drops the old root's in-flight result") {
  const auto repo_a = make_repo("otter_git_cache_rebind_a");
  write_file(repo_a / "a.txt", "from a");
  const auto repo_b = make_repo("otter_git_cache_rebind_b");
  write_file(repo_b / "b.txt", "from b");

  otter::git::Client client;
  otter::git::State_cache cache(client);
  cache.bind(repo_a);
  REQUIRE(cache.ensure_fresh()); // job A is submitted and never polled
  cache.bind(repo_b);
  REQUIRE(cache.ensure_fresh());
  CHECK(cache.submissions() == 2);

  REQUIRE(poll_cache(cache, [&] {
    const auto &status = cache.get();
    return status.has_value() && status->files.size() == 1 &&
           status->files[0].path == "b.txt";
  }));
  // A's result may still land after B's: it belongs to the old generation
  // and must never overwrite the new root.
  for (int i = 0; i < 20; ++i) {
    cache.poll();
    REQUIRE(cache.get().has_value());
    REQUIRE(cache.get()->files.size() == 1);
    CHECK(cache.get()->files[0].path == "b.txt");
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  CHECK(cache.submissions() == 2);
}

TEST_CASE("cache C11 invalidate during a fetch drops the stale result") {
  const auto root = make_repo("otter_git_cache_stale");
  write_file(root / "a.txt", "hello");

  otter::git::Client client;
  otter::git::State_cache cache(client);
  cache.bind(root);
  REQUIRE(cache.ensure_fresh());
  REQUIRE(poll_cache(cache, [&] { return cache.get().has_value(); }));

  cache.mark_dirty();
  REQUIRE(cache.ensure_fresh()); // refetch in flight (submission 2)
  REQUIRE(cache.in_flight());
  cache.invalidate_status(); // generation bump while the job runs
  REQUIRE(poll_cache(cache, [&] { return !cache.in_flight(); }));
  // The in-flight result belongs to the dropped generation: never installed.
  CHECK_FALSE(cache.get().has_value());
  // ...and the drop marked the cache dirty, so the next pull refetches.
  CHECK(cache.ensure_fresh());
  CHECK(cache.submissions() == 3);
  REQUIRE(poll_cache(cache, [&] { return cache.get().has_value(); }));
}

TEST_CASE("cache C12 a non-repository bind recovers on a real repository") {
  const std::filesystem::path plain =
      otter::test::fresh_temp_dir("otter_git_cache_recover_nonrepo");
  std::filesystem::create_directories(plain);
  const auto repo = make_repo("otter_git_cache_recover_repo");
  write_file(repo / "b.txt", "b");

  otter::git::Client client;
  otter::git::State_cache cache(client);
  cache.bind(plain);
  REQUIRE(cache.ensure_fresh());
  REQUIRE(poll_cache(cache, [&] { return !cache.in_flight(); }));
  REQUIRE_FALSE(cache.get().has_value());

  cache.bind(repo);
  CHECK(cache.ensure_fresh());
  REQUIRE(poll_cache(cache, [&] { return cache.get().has_value(); }));
  REQUIRE(cache.get()->files.size() == 1);
  CHECK(cache.get()->files[0].path == "b.txt");
}

TEST_CASE("cache C13 dirty set during a fetch survives the install") {
  const auto root = make_repo("otter_git_cache_dirty_flight");
  write_file(root / "a.txt", "hello");

  otter::git::Client client;
  otter::git::State_cache cache(client);
  cache.bind(root);
  REQUIRE(cache.ensure_fresh());
  cache.mark_dirty(); // while the first job is still in flight
  REQUIRE(poll_cache(cache, [&] { return cache.get().has_value(); }));
  // The install must not swallow the dirt: one more fetch is due.
  CHECK(cache.ensure_fresh());
  CHECK(cache.submissions() == 2);
  REQUIRE(poll_cache(cache, [&] { return !cache.in_flight(); }));
}

TEST_CASE("cache C14 a failed fetch recovers once the repository is fixed") {
  const auto root = make_repo("otter_git_cache_recovery");
  write_file(root / "a.txt", "hello");

  otter::git::Client client;
  otter::git::State_cache cache(client);
  cache.bind(root);
  REQUIRE(cache.ensure_fresh());
  REQUIRE(poll_cache(cache, [&] { return cache.get().has_value(); }));

  write_file(root / ".git" / "index", "not an index");
  cache.mark_dirty();
  REQUIRE(cache.ensure_fresh());
  REQUIRE(poll_cache(cache, [&] { return !cache.in_flight(); }));
  REQUIRE(cache.get().has_value()); // failure kept the old snapshot

  // Repair the index (drop the corrupt file and let `git add` rebuild it)
  // and pull again.
  std::error_code removed_ec;
  std::filesystem::remove(root / ".git" / "index", removed_ec);
  REQUIRE(otter::git::run(root, {"add", "a.txt"}, otter::git::k_local_timeout)
              .ok());
  cache.mark_dirty();
  REQUIRE(cache.ensure_fresh());
  REQUIRE(poll_cache(cache, [&] { return !cache.in_flight(); }));
  REQUIRE(cache.get().has_value());
  CHECK(cache.get()->files[0].index == otter::git::Change::added);
  CHECK(cache.submissions() == 3);
}

TEST_CASE("cache C15 a shut-down client does not wedge the cache") {
  const auto root = make_repo("otter_git_cache_shutdown");
  otter::git::Client client;
  otter::git::State_cache cache(client);
  cache.bind(root);
  client.shutdown();

  // request_status after shutdown submits nothing.
  CHECK_FALSE(client.request_status(root).slot);
  // A job the executor may have dropped unstarted is forgotten, not awaited.
  CHECK_FALSE(cache.ensure_fresh());
  CHECK_FALSE(cache.poll());
  CHECK_FALSE(cache.in_flight());
}

TEST_CASE("cache C16 an unbound cache does no work") {
  otter::git::Client client;
  otter::git::State_cache cache(client);
  CHECK_FALSE(cache.ensure_fresh());
  CHECK(cache.submissions() == 0);
  CHECK_FALSE(cache.get().has_value());
  CHECK_FALSE(cache.in_flight());
}

// -- presentation: status-bar label and tree marks (V1b) -------------------

namespace {

using otter::git::Branch_status;
using otter::git::build_status_marks;
using otter::git::format_branch_label;
using otter::git::Status_marks;

constexpr std::string_view kArrowUp = "\xe2\x86\x91";
constexpr std::string_view kArrowDown = "\xe2\x86\x93";

otter::git::File_status plain(std::string path, Change index,
                              Change worktree, bool unmerged = false) {
  otter::git::File_status file;
  file.path = std::move(path);
  file.index = index;
  file.worktree = worktree;
  file.unmerged = unmerged;
  return file;
}

} // namespace

TEST_CASE("presentation: the branch label matrix") {
  Branch_status branch;
  branch.head = "main";

  const std::string up(kArrowUp);
  const std::string down(kArrowDown);

  CHECK(format_branch_label(branch, "", false, false) == "main");

  branch.ahead = 2;
  CHECK(format_branch_label(branch, "", false, false) == "main " + up + "2");
  branch.ahead = 0;

  branch.behind = 1;
  CHECK(format_branch_label(branch, "", false, false) == "main " + down + "1");
  branch.behind = 0;

  branch.ahead = 2;
  branch.behind = 1;
  CHECK(format_branch_label(branch, "", false, false) ==
        "main " + up + "2 " + down + "1");
  branch.ahead = 0;
  branch.behind = 0;

  branch.detached = true;
  branch.head.clear();
  branch.oid = std::string(kOid);
  CHECK(format_branch_label(branch, "", false, false) == "HEAD@0123456");
  branch.oid.clear();
  CHECK(format_branch_label(branch, "", false, false) == "HEAD");
  branch.detached = false;
  branch.head = "main";

  CHECK(format_branch_label(branch, "feature", false, false) ==
        "main wt:feature");
  CHECK(format_branch_label(branch, "", true, false) == "main MERGING");
  CHECK(format_branch_label(branch, "", false, true) == "main REBASING");
  // Merging wins when a repository somehow reports both.
  CHECK(format_branch_label(branch, "", true, true) == "main MERGING");

  Branch_status unborn;
  CHECK(format_branch_label(unborn, "", false, false).empty());
}

TEST_CASE("presentation: a modified file marks its row and its parent") {
  const std::filesystem::path repo = "repo";
  const std::filesystem::path tree = repo;
  otter::git::Repo_status status;
  status.files.push_back(plain("a.txt", Change::none, Change::modified));

  const Status_marks marks = build_status_marks(status, repo, repo, tree);
  REQUIRE(marks.size() == 1);
  CHECK(marks.at(tree / "a.txt") == 'M');
  // The tree root itself is never a row: no aggregate key.
  CHECK(marks.count(tree) == 0);
}

TEST_CASE("presentation: a directory aggregates the strongest child mark") {
  const std::filesystem::path repo = "repo";
  const std::filesystem::path tree = repo;
  otter::git::Repo_status status;
  status.files.push_back(plain("sub/a.txt", Change::added, Change::none));
  status.files.push_back(plain("sub/b.txt", Change::none, Change::modified));

  const Status_marks marks = build_status_marks(status, repo, repo, tree);
  // M outranks A, so the mixed directory stays M.
  CHECK(marks.at(tree / "sub") == 'M');
  CHECK(marks.at(tree / "sub" / "a.txt") == 'A');
  CHECK(marks.at(tree / "sub" / "b.txt") == 'M');
}

TEST_CASE("presentation: a conflict promotes its directory to U") {
  const std::filesystem::path repo = "repo";
  const std::filesystem::path tree = repo;
  otter::git::Repo_status status;
  status.files.push_back(
      plain("sub/a.txt", Change::none, Change::modified));
  status.files.push_back(
      plain("sub/c.txt", Change::unmerged, Change::unmerged, true));

  const Status_marks marks = build_status_marks(status, repo, repo, tree);
  CHECK(marks.at(tree / "sub") == 'U');
  CHECK(marks.at(tree / "sub" / "c.txt") == 'U');
}

TEST_CASE("presentation: an untracked directory marks the directory row") {
  const std::filesystem::path repo = "repo";
  const std::filesystem::path tree = repo;
  otter::git::Repo_status status;
  status.files.push_back(
      plain("build/", Change::none, Change::untracked));

  const Status_marks marks = build_status_marks(status, repo, repo, tree);
  REQUIRE(marks.size() == 1);
  CHECK(marks.at(tree / "build") == '?');
  // No file key inside the directory is invented for the one record.
  CHECK(marks.count(tree / "build" / "x.o") == 0);
}

TEST_CASE("presentation: marks re-base onto a tree rooted below the workspace") {
  const std::filesystem::path repo = "/repo";
  const std::filesystem::path tree = "/repo/src";
  otter::git::Repo_status status;
  status.files.push_back(
      plain("src/a.cpp", Change::none, Change::modified));

  const Status_marks marks = build_status_marks(status, repo, repo, tree);
  // The key must sit under the TREE root, not workspace-relative again.
  CHECK(marks.at(tree / "a.cpp") == 'M');
  CHECK(marks.count(tree / "src" / "a.cpp") == 0);
}

TEST_CASE("presentation: marks re-base onto a tree above the workspace") {
  const std::filesystem::path repo = "/repo";
  const std::filesystem::path workspace = "/repo/src";
  const std::filesystem::path tree = "/repo";
  otter::git::Repo_status status;
  status.files.push_back(
      plain("src/a.cpp", Change::none, Change::modified));
  status.files.push_back(plain("top.txt", Change::none, Change::modified));

  const Status_marks marks =
      build_status_marks(status, repo, workspace, tree);
  CHECK(marks.at(tree / "src" / "a.cpp") == 'M');
  CHECK(marks.at(tree / "src") == 'M'); // ancestor inside the tree
  // Outside the workspace: no row may show it.
  CHECK(marks.count(tree / "top.txt") == 0);
}

TEST_CASE("presentation: a rename marks only the new path") {
  const std::filesystem::path repo = "repo";
  const std::filesystem::path tree = repo;
  otter::git::Repo_status status;
  otter::git::File_status renamed =
      plain("new.txt", Change::renamed, Change::none);
  renamed.orig_path = "old.txt";
  status.files.push_back(renamed);

  const Status_marks marks = build_status_marks(status, repo, repo, tree);
  CHECK(marks.at(tree / "new.txt") == 'R');
  CHECK(marks.count(tree / "old.txt") == 0);
}

TEST_CASE("presentation: a deletion marks D and a directory prefers A") {
  const std::filesystem::path repo = "repo";
  const std::filesystem::path tree = repo;
  otter::git::Repo_status status;
  status.files.push_back(plain("gone.txt", Change::none, Change::deleted));
  status.files.push_back(plain("sub/added.txt", Change::added, Change::none));
  status.files.push_back(
      plain("sub/deleted.txt", Change::none, Change::deleted));

  const Status_marks marks = build_status_marks(status, repo, repo, tree);
  CHECK(marks.at(tree / "gone.txt") == 'D');
  // A and D share rank 3; the directory tie goes to A.
  CHECK(marks.at(tree / "sub") == 'A');
}

TEST_CASE("presentation: rename/copy/type changes aggregate as M") {
  const std::filesystem::path repo = "repo";
  const std::filesystem::path tree = repo;
  otter::git::Repo_status status;
  status.files.push_back(plain("sub/r.txt", Change::renamed, Change::none));
  status.files.push_back(plain("sub/c.txt", Change::copied, Change::none));
  status.files.push_back(
      plain("sub/t.txt", Change::none, Change::type_changed));

  const Status_marks marks = build_status_marks(status, repo, repo, tree);
  CHECK(marks.at(tree / "sub/r.txt") == 'R');
  CHECK(marks.at(tree / "sub/c.txt") == 'C');
  CHECK(marks.at(tree / "sub/t.txt") == 'T');
  CHECK(marks.at(tree / "sub") == 'M');
}

TEST_CASE("presentation: components join without a raw git string") {
  const std::filesystem::path repo = "repo";
  const std::filesystem::path tree = repo;
  otter::git::Repo_status status;
  status.files.push_back(
      plain("src/deep/a.cpp", Change::none, Change::modified));

  const Status_marks marks = build_status_marks(status, repo, repo, tree);
  CHECK(marks.at(tree / "src" / "deep" / "a.cpp") == 'M');
  CHECK(marks.at(tree / "src" / "deep") == 'M');
  CHECK(marks.at(tree / "src") == 'M');
}

TEST_CASE("presentation: a repository above the workspace marks only inside") {
  const std::filesystem::path repo = "repo";
  const std::filesystem::path workspace = repo / "sub";
  const std::filesystem::path tree = workspace;
  otter::git::Repo_status status;
  status.files.push_back(plain("sub/a.txt", Change::none, Change::modified));
  status.files.push_back(plain("other/b.txt", Change::none, Change::modified));
  // Exactly the workspace relative path is not a row.
  status.files.push_back(plain("sub", Change::none, Change::modified));

  const Status_marks marks = build_status_marks(status, repo, workspace, tree);
  REQUIRE(marks.size() == 1);
  CHECK(marks.at(tree / "a.txt") == 'M');
  CHECK(marks.count(tree / "b.txt") == 0);
}

// ---------------------------------------------------------------------------
// Log models and parser (G-K4): verified byte layout, UTF-8, status letters
// ---------------------------------------------------------------------------

namespace {

using otter::git::Changed_file;
using otter::git::Change;
using otter::git::Commit_detail;
using otter::git::Detail_request;
using otter::git::Log_cache;
using otter::git::Log_entry;
using otter::git::Log_page;
using otter::git::Log_request;

// Deterministic unix seconds: fixed author and committer dates make %at exact
// and independent of the wall clock.
constexpr std::int64_t kBaseTime = 1700000000;

// Appends one -z-framed field. Records are NUL-separated; the split in the
// parser treats a single trailing NUL as the terminator of the last field.
void add_field(std::string &out, std::string_view field) {
  out.append(field.data(), field.size());
  out.push_back('\0');
}

// git log --format is six NUL-separated fields per commit.
std::string log_record(std::string_view oid, std::string_view short_oid,
                       std::string_view author, std::string_view email,
                       std::string_view at, std::string_view subject) {
  std::string out;
  add_field(out, oid);
  add_field(out, short_oid);
  add_field(out, author);
  add_field(out, email);
  add_field(out, at);
  add_field(out, subject);
  return out;
}

// The --name-status header: six fields, no trailing separator. The caller
// appends the one '\n' that git puts in front of the first diff token.
std::string show_header(std::string_view oid, std::string_view short_oid,
                        std::string_view author, std::string_view email,
                        std::string_view at, std::string_view subject) {
  return log_record(oid, short_oid, author, email, at, subject);
}

// One status record, NUL-separated: `S<score?>` then its path(s).
void add_status(std::string &out, std::string_view token,
                std::initializer_list<std::string_view> paths) {
  add_field(out, token);
  for (const std::string_view path : paths)
    add_field(out, path);
}

void commit_with_date(const std::filesystem::path &root,
                      const std::string &message, int step) {
  const std::string date = "@" + std::to_string(kBaseTime + step) + " +0000";
  const auto result = otter::git::run(
      root,
      {"-c", "user.name=Otter", "-c", "user.email=otter@example.com", "commit",
       "-q", "-m", message},
      otter::git::k_local_timeout, {},
      {{"GIT_AUTHOR_DATE", date}, {"GIT_COMMITTER_DATE", date}});
  REQUIRE(result.ok());
}

// Stages everything and makes a deterministic commit. The per-step file keeps
// every commit non-empty.
void commit_all(const std::filesystem::path &root, const std::string &message,
                int step) {
  write_file(root / ("commit-" + std::to_string(step) + ".txt"), message);
  REQUIRE(otter::git::run(root, {"add", "-A"}, otter::git::k_local_timeout).ok());
  commit_with_date(root, message, step);
}

std::string head_oid(const std::filesystem::path &root) {
  const auto result =
      otter::git::run(root, {"rev-parse", "HEAD"}, otter::git::k_status_timeout);
  REQUIRE(result.ok());
  return chomp(result.out);
}

// Waits for a client slot to settle (the worker's publish point).
template <typename Slot>
bool wait_slot(const std::shared_ptr<Slot> &slot,
               std::chrono::milliseconds timeout = std::chrono::seconds(10)) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  for (;;) {
    {
      std::lock_guard lock(slot->mutex);
      if (slot->done)
        return true;
    }
    if (std::chrono::steady_clock::now() >= deadline)
      return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
}

struct Log_snapshot {
  bool cancelled = false;
  bool no_repo = false;
  bool failed = false;
  std::string error;
  std::optional<Log_page> page;
};

Log_snapshot settle_log(const std::shared_ptr<otter::git::Log_slot> &slot) {
  REQUIRE(wait_slot(slot));
  std::lock_guard lock(slot->mutex);
  Log_snapshot snapshot;
  snapshot.cancelled = slot->cancelled;
  snapshot.no_repo = slot->no_repo;
  snapshot.failed = slot->failed;
  snapshot.error = slot->error;
  snapshot.page = slot->page;
  return snapshot;
}

struct Detail_snapshot {
  bool cancelled = false;
  bool no_repo = false;
  bool failed = false;
  std::string error;
  std::optional<Commit_detail> detail;
};

Detail_snapshot settle_detail(
    const std::shared_ptr<otter::git::Detail_slot> &slot) {
  REQUIRE(wait_slot(slot));
  std::lock_guard lock(slot->mutex);
  Detail_snapshot snapshot;
  snapshot.cancelled = slot->cancelled;
  snapshot.no_repo = slot->no_repo;
  snapshot.failed = slot->failed;
  snapshot.error = slot->error;
  snapshot.detail = slot->detail;
  return snapshot;
}

bool poll_log_cache(Log_cache &cache, const std::function<bool()> &predicate,
                    std::chrono::milliseconds timeout = std::chrono::seconds(10)) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  for (;;) {
    cache.poll();
    if (predicate())
      return true;
    if (std::chrono::steady_clock::now() >= deadline)
      return predicate();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
}

const Changed_file *find_file(const Commit_detail &detail, std::string_view path) {
  for (const Changed_file &file : detail.files) {
    if (file.path == path)
      return &file;
  }
  return nullptr;
}

} // namespace

TEST_CASE("log P1 parses UTF-8 records with exact unix seconds") {
  // Verified layout (git 2.56.1): six NUL-separated fields per commit, -z
  // terminates the subject too, so records abut with no extra separator.
  const std::string raw =
      log_record(kOid, "0123456", "张三", "z@例.com", "1700000400",
                 "修复 说明") +
      log_record(kH1, "1111111", "Otter", "otter@example.com", "1700000300",
                 "second subject");
  const auto result = otter::git::parse_log(raw);
  REQUIRE(result.ok());
  REQUIRE(result.entries->size() == 2);
  const Log_entry &first = (*result.entries)[0];
  CHECK(first.oid == std::string(kOid));
  CHECK(first.short_oid == "0123456");
  CHECK(first.author == "张三");
  CHECK(first.email == "z@例.com");
  CHECK(first.author_time == 1700000400);
  CHECK(first.subject == "修复 说明");
  const Log_entry &second = (*result.entries)[1];
  CHECK(second.oid == std::string(kH1));
  CHECK(second.author_time == 1700000300);
  CHECK(second.subject == "second subject");
}

TEST_CASE("log P2 accepts an empty subject and a missing final NUL") {
  const auto empty_subject =
      otter::git::parse_log(log_record(kOid, "0123456", "a", "a@b.c",
                                      "1700000000", ""));
  REQUIRE(empty_subject.ok());
  REQUIRE(empty_subject.entries->size() == 1);
  CHECK((*empty_subject.entries)[0].subject.empty());
  CHECK((*empty_subject.entries)[0].author_time == 1700000000);

  std::string no_final_nul =
      log_record(kOid, "0123456", "a", "a@b.c", "1700000000", "tail");
  REQUIRE_FALSE(no_final_nul.empty());
  no_final_nul.pop_back(); // the last record now ends at EOF, not at a NUL
  const auto unterminated = otter::git::parse_log(no_final_nul);
  REQUIRE(unterminated.ok());
  REQUIRE(unterminated.entries->size() == 1);
  CHECK((*unterminated.entries)[0].subject == "tail");

  // Empty input is an offset past the end, not an error.
  const auto empty = otter::git::parse_log(std::string_view{});
  REQUIRE(empty.ok());
  CHECK(empty.entries->empty());
}

TEST_CASE("log P3 rejects incomplete records and malformed times") {
  std::string five_fields;
  add_field(five_fields, kOid);
  add_field(five_fields, "0123456");
  add_field(five_fields, "a");
  add_field(five_fields, "a@b.c");
  add_field(five_fields, "1700000000");
  const auto incomplete = otter::git::parse_log(five_fields);
  CHECK_FALSE(incomplete.ok());
  CHECK(incomplete.error.rfind("log: ", 0) == 0);

  const auto bad_time =
      otter::git::parse_log(log_record(kOid, "0123456", "a", "a@b.c",
                                      "not-a-time", "subject"));
  CHECK_FALSE(bad_time.ok());
  CHECK_FALSE(bad_time.error.empty());

  const auto empty_oid =
      otter::git::parse_log(log_record("", "0123456", "a", "a@b.c",
                                      "1700000000", "subject"));
  CHECK_FALSE(empty_oid.ok());
  CHECK_FALSE(empty_oid.error.empty());
}

TEST_CASE("show P4 parses the verified header and every status letter") {
  // Verified layout: six header fields, then one '\n' attached to the first
  // token (the chunk reads "\nA"; it is not its own NUL chunk), then
  // NUL-separated status records. R/C carry a source path.
  std::string show =
      show_header(kOid, "0123456", "Otter", "otter@example.com", "1700000000",
                  "detail subject");
  show.push_back('\n');
  add_status(show, "A", {"add.txt"});
  add_status(show, "M", {"mod.txt"});
  add_status(show, "D", {"del.txt"});
  add_status(show, "R100", {"old.txt", "new.txt"});
  add_status(show, "C75", {"src.txt", "copy.txt"});
  add_status(show, "T", {"link"});
  add_status(show, "U", {"conflict.txt"});

  const std::string patch = "diff --git a/add.txt b/add.txt\n+added\n";
  const auto result = otter::git::parse_show(show, patch);
  REQUIRE(result.ok());
  const Commit_detail &detail = *result.detail;
  CHECK(detail.entry.oid == std::string(kOid));
  CHECK(detail.entry.short_oid == "0123456");
  CHECK(detail.entry.author == "Otter");
  CHECK(detail.entry.email == "otter@example.com");
  CHECK(detail.entry.author_time == 1700000000);
  CHECK(detail.entry.subject == "detail subject");
  CHECK(detail.patch == patch);
  REQUIRE(detail.files.size() == 7);

  const auto *added = find_file(detail, "add.txt");
  REQUIRE(added != nullptr);
  CHECK(added->change == Change::added);
  CHECK(added->orig_path.empty());

  const auto *modified = find_file(detail, "mod.txt");
  REQUIRE(modified != nullptr);
  CHECK(modified->change == Change::modified);

  const auto *deleted = find_file(detail, "del.txt");
  REQUIRE(deleted != nullptr);
  CHECK(deleted->change == Change::deleted);

  const auto *renamed = find_file(detail, "new.txt");
  REQUIRE(renamed != nullptr);
  CHECK(renamed->change == Change::renamed);
  CHECK(renamed->orig_path == "old.txt");

  const auto *copied = find_file(detail, "copy.txt");
  REQUIRE(copied != nullptr);
  CHECK(copied->change == Change::copied);
  CHECK(copied->orig_path == "src.txt");

  const auto *type_changed = find_file(detail, "link");
  REQUIRE(type_changed != nullptr);
  CHECK(type_changed->change == Change::type_changed);

  const auto *unmerged = find_file(detail, "conflict.txt");
  REQUIRE(unmerged != nullptr);
  CHECK(unmerged->change == Change::unmerged);
}

TEST_CASE("show P5 accepts an empty diff and a missing final NUL") {
  // An empty diff (for example a clean merge or an empty commit) ends after
  // the sixth header field and emits no separator.
  const std::string header_only =
      show_header(kOid, "0123456", "a", "a@b.c", "1700000000", "empty");
  const auto empty_diff = otter::git::parse_show(header_only, std::string_view{});
  REQUIRE(empty_diff.ok());
  CHECK(empty_diff.detail->files.empty());
  CHECK(empty_diff.detail->patch.empty());
  CHECK(empty_diff.detail->entry.subject == "empty");

  // A merge with no combined diff appends one empty -z chunk after the
  // header; it is still a detail with no files, not a malformed token.
  std::string merge_shape = header_only;
  merge_shape.push_back('\0');
  const auto merge = otter::git::parse_show(merge_shape, std::string_view{});
  REQUIRE(merge.ok());
  CHECK(merge.detail->files.empty());
  CHECK(merge.detail->entry.subject == "empty");

  std::string no_final_nul =
      show_header(kOid, "0123456", "a", "a@b.c", "1700000000", "one");
  no_final_nul.push_back('\n');
  add_status(no_final_nul, "M", {"a.txt"});
  no_final_nul.pop_back();
  const auto unterminated = otter::git::parse_show(no_final_nul, "patch");
  REQUIRE(unterminated.ok());
  REQUIRE(unterminated.detail->files.size() == 1);
  CHECK(unterminated.detail->files[0].path == "a.txt");
}

TEST_CASE("show P6 rejects malformed headers, tokens and truncated triples") {
  const auto short_header =
      otter::git::parse_show("only\0three\0fields", std::string_view{});
  CHECK_FALSE(short_header.ok());
  CHECK(short_header.error.rfind("show: ", 0) == 0);

  std::string unknown = show_header(kOid, "0123456", "a", "a@b.c",
                                    "1700000000", "x");
  unknown.push_back('\n');
  add_status(unknown, "X", {"x.txt"});
  const auto unknown_letter = otter::git::parse_show(unknown, {});
  CHECK_FALSE(unknown_letter.ok());

  // A rename token with only one following path is a truncated triple.
  std::string truncated = show_header(kOid, "0123456", "a", "a@b.c",
                                      "1700000000", "x");
  truncated.push_back('\n');
  add_status(truncated, "R100", {"only-one.txt"});
  const auto truncated_triple = otter::git::parse_show(truncated, {});
  CHECK_FALSE(truncated_triple.ok());

  // An empty change token is malformed, never a skipped record. A lone
  // trailing empty chunk is the merge-shaped empty diff, so give this one
  // data after it.
  std::string empty_token = show_header(kOid, "0123456", "a", "a@b.c",
                                        "1700000000", "x");
  empty_token.push_back('\0');
  add_field(empty_token, "stray");
  const auto empty_token_result = otter::git::parse_show(empty_token, {});
  CHECK_FALSE(empty_token_result.ok());

  const auto bad_time =
      otter::git::parse_show(show_header(kOid, "0123456", "a", "a@b.c", "x",
                                         "subject"),
                             {});
  CHECK_FALSE(bad_time.ok());
}

// ---------------------------------------------------------------------------
// Log client seam + Log_cache (L1-L9)
// ---------------------------------------------------------------------------

TEST_CASE("log L1 a client page is newest-first with parsed fields") {
  const auto root = make_repo("otter_git_log_l1");
  for (int i = 0; i < 3; ++i)
    commit_all(root, "commit " + std::to_string(i), i);
  const std::string head = head_oid(root);

  otter::git::Client client;
  const Log_request request = client.request_log(root, 0, 2);
  REQUIRE(request.slot != nullptr);
  const Log_snapshot snapshot = settle_log(request.slot);
  CHECK_FALSE(snapshot.cancelled);
  CHECK_FALSE(snapshot.no_repo);
  CHECK_FALSE(snapshot.failed);
  REQUIRE(snapshot.page.has_value());
  const Log_page &page = *snapshot.page;
  CHECK(page.offset == 0);
  CHECK(page.limit == 2);
  CHECK(page.has_more);
  REQUIRE(page.entries.size() == 2);
  CHECK(page.entries[0].oid == head);
  CHECK(page.entries[0].subject == "commit 2");
  CHECK(page.entries[0].author == "Otter");
  CHECK(page.entries[0].email == "otter@example.com");
  CHECK(page.entries[0].author_time == kBaseTime + 2);
  CHECK(page.entries[0].short_oid.size() >= 7);
  CHECK(head.rfind(page.entries[0].short_oid, 0) == 0);
  CHECK(page.entries[1].subject == "commit 1");
  CHECK(page.entries[1].author_time == kBaseTime + 1);
}

TEST_CASE("log L2 paging walks offsets and reports the tail") {
  const auto root = make_repo("otter_git_log_l2");
  for (int i = 0; i < 3; ++i)
    commit_all(root, "commit " + std::to_string(i), i);

  otter::git::Client client;
  const Log_snapshot first = settle_log(client.request_log(root, 0, 2).slot);
  REQUIRE(first.page.has_value());
  CHECK(first.page->has_more);
  REQUIRE(first.page->entries.size() == 2);
  CHECK(first.page->entries[0].subject == "commit 2");
  CHECK(first.page->entries[1].subject == "commit 1");

  const Log_snapshot second = settle_log(client.request_log(root, 2, 2).slot);
  REQUIRE(second.page.has_value());
  CHECK_FALSE(second.page->has_more);
  REQUIRE(second.page->entries.size() == 1);
  CHECK(second.page->entries[0].subject == "commit 0");

  const Log_snapshot past_end = settle_log(client.request_log(root, 10, 2).slot);
  CHECK_FALSE(past_end.failed);
  CHECK_FALSE(past_end.no_repo);
  REQUIRE(past_end.page.has_value());
  CHECK(past_end.page->entries.empty());
  CHECK_FALSE(past_end.page->has_more);
  CHECK(past_end.page->offset == 10);
}

TEST_CASE("log L3 an empty repository is an ok empty page") {
  const auto root = make_repo("otter_git_log_l3");

  otter::git::Client client;
  const Log_snapshot snapshot = settle_log(client.request_log(root, 0, 2).slot);
  CHECK_FALSE(snapshot.cancelled);
  CHECK_FALSE(snapshot.no_repo);
  CHECK_FALSE(snapshot.failed);
  REQUIRE(snapshot.page.has_value());
  CHECK(snapshot.page->entries.empty());
  CHECK_FALSE(snapshot.page->has_more);

  Log_cache cache(client);
  cache.bind(root);
  CHECK(cache.ensure_page(0, 2));
  REQUIRE(poll_log_cache(cache, [&] { return cache.has_page(0, 2); }));
  REQUIRE(cache.page(0, 2) != nullptr);
  CHECK(cache.page(0, 2)->entries.empty());
  CHECK(cache.submissions() == 1);
}

TEST_CASE("log L4 a detail lists letters, the rename pair and patch markers") {
  const auto root = make_repo("otter_git_log_l4");
  write_file(root / "keep.txt", "keep");
  write_file(root / "mod.txt", "old");
  write_file(root / "del.txt", "gone");
  write_file(root / "old.txt", "renamed body");
  commit_all(root, "base", 0);

  write_file(root / "mod.txt", "old\nnew line");
  std::error_code removed_ec;
  std::filesystem::remove(root / "del.txt", removed_ec);
  REQUIRE_FALSE(removed_ec);
  REQUIRE(otter::git::run(root, {"mv", "old.txt", "new.txt"},
                          otter::git::k_local_timeout)
              .ok());
  write_file(root / "add.txt", "added");
  REQUIRE(otter::git::run(root, {"add", "-A"}, otter::git::k_local_timeout).ok());
  commit_with_date(root, "detail", 1);
  const std::string head = head_oid(root);

  otter::git::Client client;
  const Detail_request request = client.request_show(root, head);
  REQUIRE(request.slot != nullptr);
  const Detail_snapshot snapshot = settle_detail(request.slot);
  CHECK_FALSE(snapshot.cancelled);
  CHECK_FALSE(snapshot.no_repo);
  CHECK_FALSE(snapshot.failed);
  REQUIRE(snapshot.detail.has_value());
  const Commit_detail &detail = *snapshot.detail;
  CHECK(detail.entry.oid == head);
  CHECK(detail.entry.subject == "detail");
  CHECK(detail.entry.author_time == kBaseTime + 1);

  const auto *modified = find_file(detail, "mod.txt");
  REQUIRE(modified != nullptr);
  CHECK(modified->change == Change::modified);
  const auto *deleted = find_file(detail, "del.txt");
  REQUIRE(deleted != nullptr);
  CHECK(deleted->change == Change::deleted);
  CHECK(deleted->orig_path.empty());
  const auto *renamed = find_file(detail, "new.txt");
  REQUIRE(renamed != nullptr);
  CHECK(renamed->change == Change::renamed);
  CHECK(renamed->orig_path == "old.txt");
  const auto *added = find_file(detail, "add.txt");
  REQUIRE(added != nullptr);
  CHECK(added->change == Change::added);

  CHECK(detail.patch.find("diff --git") != std::string::npos);
  CHECK(detail.patch.find("+new line") != std::string::npos);
  CHECK(detail.patch.find("-gone") != std::string::npos);
  CHECK(detail.patch.find("+added") != std::string::npos);
}

TEST_CASE("log L5 invalidate_all refetches pages and keeps details") {
  const auto root = make_repo("otter_git_log_l5");
  for (int i = 0; i < 4; ++i)
    commit_all(root, "commit " + std::to_string(i), i);
  const std::string head = head_oid(root);

  otter::git::Client client;
  Log_cache cache(client);
  cache.bind(root);

  REQUIRE(cache.ensure_page(0, 2));
  REQUIRE(poll_log_cache(cache, [&] { return cache.has_page(0, 2); }));
  REQUIRE(cache.ensure_page(2, 2));
  REQUIRE(poll_log_cache(cache, [&] { return cache.has_page(2, 2); }));
  REQUIRE(cache.ensure_detail(head));
  REQUIRE(poll_log_cache(cache, [&] { return cache.detail(head) != nullptr; }));
  CHECK(cache.submissions() == 3);

  const std::uint64_t before = cache.generation();
  cache.invalidate_all();
  CHECK(cache.generation() != before);
  CHECK_FALSE(cache.has_page(0, 2));
  CHECK_FALSE(cache.has_page(2, 2));

  // The immutable detail survives, and asking again does not submit.
  const Commit_detail *kept = cache.detail(head);
  REQUIRE(kept != nullptr);
  CHECK(kept->entry.oid == head);
  CHECK_FALSE(cache.ensure_detail(head));
  CHECK(cache.submissions() == 3);

  // Pages are cold again and refetch on the next pull.
  CHECK(cache.ensure_page(0, 2));
  CHECK(cache.submissions() == 4);
  REQUIRE(poll_log_cache(cache, [&] { return cache.has_page(0, 2); }));
}

TEST_CASE("log L6 a zero TTL refetches while the page stays visible") {
  const auto root = make_repo("otter_git_log_l6");
  for (int i = 0; i < 4; ++i)
    commit_all(root, "commit " + std::to_string(i), i);

  otter::git::Client client;
  Log_cache cache(client);
  cache.bind(root);
  REQUIRE(cache.ensure_page(0, 2));
  REQUIRE(poll_log_cache(cache, [&] { return cache.has_page(0, 2); }));
  REQUIRE(cache.page(0, 2) != nullptr);
  const std::size_t before = cache.page(0, 2)->entries.size();

  cache.set_page_ttl(std::chrono::milliseconds(0));
  CHECK(cache.ensure_page(0, 2)); // expired: a refetch is due
  // The old page stays visible while the refetch runs.
  REQUIRE(cache.page(0, 2) != nullptr);
  CHECK(cache.page(0, 2)->entries.size() == before);
  CHECK(cache.submissions() == 2);
  REQUIRE(poll_log_cache(cache, [&] { return !cache.in_flight(); }));
  CHECK(cache.has_page(0, 2));
}

TEST_CASE("log L7 whole-page LRU evicts by access order") {
  const auto root = make_repo("otter_git_log_l7");
  for (int i = 0; i < 8; ++i)
    commit_all(root, "commit " + std::to_string(i), i);

  otter::git::Client client;
  Log_cache cache(client);
  cache.bind(root);
  cache.set_budget(4); // two 2-entry pages

  const auto fetch = [&](std::size_t offset) {
    REQUIRE(cache.ensure_page(offset, 2));
    REQUIRE(poll_log_cache(cache, [&] { return cache.has_page(offset, 2); }));
  };

  fetch(0);
  fetch(2);
  CHECK(cache.cached_entries() == 4);

  (void)cache.page(0, 2); // touch page 0 so it is no longer the LRU victim
  fetch(6);               // whole pages only: 4 survives, 2 is evicted
  CHECK(cache.has_page(0, 2));
  CHECK(cache.has_page(6, 2));
  CHECK_FALSE(cache.has_page(2, 2));
  CHECK_FALSE(cache.has_page(4, 2));
  CHECK(cache.cached_entries() == 4);

  // A page larger than the whole budget is kept alone, never split.
  cache.set_budget(1);
  fetch(2);
  CHECK(cache.has_page(2, 2));
  CHECK_FALSE(cache.has_page(0, 2));
  CHECK_FALSE(cache.has_page(6, 2));
  CHECK(cache.cached_entries() == 2);
}

TEST_CASE("log L8 ensures dedupe per key and separate keys both submit") {
  const auto root = make_repo("otter_git_log_l8");
  for (int i = 0; i < 6; ++i)
    commit_all(root, "commit " + std::to_string(i), i);

  otter::git::Client client;
  Log_cache cache(client);
  cache.bind(root);

  CHECK(cache.ensure_page(0, 2));
  CHECK_FALSE(cache.ensure_page(0, 2)); // the same key is still in flight
  CHECK(cache.ensure_page(2, 2));       // a different key submits too
  CHECK(cache.submissions() == 2);

  REQUIRE(poll_log_cache(cache, [&] { return !cache.in_flight(); }));
  CHECK(cache.has_page(0, 2));
  CHECK(cache.has_page(2, 2));
  CHECK(cache.submissions() == 2);
}

TEST_CASE("log L9 rebinding drops old pages and the in-flight page") {
  const auto repo_a = make_repo("otter_git_log_l9_a");
  for (int i = 0; i < 3; ++i)
    commit_all(repo_a, "a-" + std::to_string(i), i);
  const auto repo_b = make_repo("otter_git_log_l9_b");
  for (int i = 0; i < 3; ++i)
    commit_all(repo_b, "b-" + std::to_string(i), i);

  otter::git::Client client;
  Log_cache cache(client);
  cache.bind(repo_a);
  const std::uint64_t generation_a = cache.generation();
  REQUIRE(cache.ensure_page(0, 2));
  REQUIRE(cache.in_flight());

  // Rebind before polling: the old job is cancelled and forgotten, and its
  // result must never install over the new root.
  cache.bind(repo_b);
  CHECK(cache.generation() != generation_a);
  CHECK_FALSE(cache.in_flight());
  CHECK_FALSE(cache.has_page(0, 2));

  REQUIRE(cache.ensure_page(0, 2));
  REQUIRE(poll_log_cache(cache, [&] { return cache.has_page(0, 2); }));
  REQUIRE(cache.page(0, 2) != nullptr);
  REQUIRE_FALSE(cache.page(0, 2)->entries.empty());
  CHECK(cache.page(0, 2)->entries[0].subject.rfind("b-", 0) == 0);

  for (int i = 0; i < 20; ++i) {
    cache.poll();
    REQUIRE(cache.page(0, 2) != nullptr);
    CHECK(cache.page(0, 2)->entries[0].subject.rfind("b-", 0) == 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  CHECK(cache.submissions() == 2);
}

TEST_CASE("log L10 a client clamps an oversized page limit") {
  const auto root = make_repo("otter_git_log_l10");
  for (int i = 0; i < 3; ++i)
    commit_all(root, "c" + std::to_string(i), i);
  otter::git::Client client;
  const Log_snapshot snapshot =
      settle_log(client.request_log(root, 0, 5000).slot);
  REQUIRE(snapshot.page.has_value());
  CHECK(snapshot.page->limit == 1000);
  CHECK(snapshot.page->entries.size() == 3);
  CHECK_FALSE(snapshot.page->has_more);
}

TEST_CASE("log L11 a zero limit settles an empty page") {
  const auto root = make_repo("otter_git_log_l11");
  commit_all(root, "one", 0);
  otter::git::Client client;
  const Log_snapshot snapshot =
      settle_log(client.request_log(root, 0, 0).slot);
  REQUIRE(snapshot.page.has_value());
  CHECK(snapshot.page->entries.empty());
  CHECK_FALSE(snapshot.page->has_more);
}

TEST_CASE("log L15 history_all lists commits outside HEAD's ancestry") {
  const auto root = make_repo("otter_git_log_l15");
  commit_all(root, "base", 0);
  const auto branch = otter::git::run(
      root, {"rev-parse", "--abbrev-ref", "HEAD"},
      otter::git::k_status_timeout);
  REQUIRE(branch.ok());
  const std::string main_branch = chomp(branch.out);
  REQUIRE(otter::git::run(root, {"checkout", "-q", "-b", "side"},
                          otter::git::k_local_timeout)
              .ok());
  commit_all(root, "side only", 1);
  const std::string side_oid = head_oid(root);
  REQUIRE(otter::git::run(root, {"checkout", "-q", main_branch},
                          otter::git::k_local_timeout)
              .ok());

  // A tag-only commit: detached, tagged, then no branch reaches it.
  REQUIRE(otter::git::run(root, {"checkout", "-q", "--detach"},
                          otter::git::k_local_timeout)
              .ok());
  commit_all(root, "tag only", 2);
  const std::string tag_oid = head_oid(root);
  REQUIRE(otter::git::run(root, {"tag", "v-only", tag_oid},
                          otter::git::k_local_timeout)
              .ok());
  REQUIRE(otter::git::run(root, {"checkout", "-q", main_branch},
                          otter::git::k_local_timeout)
              .ok());

  // A bisect WIP ref points at another commit no branch or tag reaches. The
  // explicit three flags must ignore refs/bisect the way they ignore stash.
  REQUIRE(otter::git::run(root, {"checkout", "-q", "--detach"},
                          otter::git::k_local_timeout)
              .ok());
  commit_all(root, "bisect only", 3);
  const std::string bisect_oid = head_oid(root);
  REQUIRE(otter::git::run(root, {"checkout", "-q", main_branch},
                          otter::git::k_local_timeout)
              .ok());
  write_file(root / ".git" / "refs" / "bisect" / "bad", bisect_oid + "\n");

  // A stash commit lives under refs/stash only.
  write_file(root / "commit-0.txt", "dirty\n");
  REQUIRE(otter::git::run(root, {"stash", "push", "-m", "stash only"},
                          otter::git::k_local_timeout)
              .ok());
  // Notes add their own commit under refs/notes/commits.
  REQUIRE(otter::git::run(root, {"notes", "add", "-m", "note", "HEAD"},
                          otter::git::k_local_timeout)
              .ok());

  otter::git::Client client;
  CHECK_FALSE(client.history_all());
  const Log_snapshot head_only =
      settle_log(client.request_log(root, 0, 10).slot);
  REQUIRE(head_only.page.has_value());
  CHECK(std::none_of(head_only.page->entries.begin(),
                     head_only.page->entries.end(),
                     [&](const otter::git::Log_entry &entry) {
                       return entry.oid == side_oid || entry.oid == tag_oid ||
                              entry.oid == bisect_oid;
                     }));

  client.set_history_all(true);
  CHECK(client.history_all());
  const Log_snapshot every_ref =
      settle_log(client.request_log(root, 0, 10).slot);
  REQUIRE(every_ref.page.has_value());
  const auto has_oid = [&](const std::string &oid) {
    return std::any_of(every_ref.page->entries.begin(),
                       every_ref.page->entries.end(),
                       [&](const otter::git::Log_entry &entry) {
                         return entry.oid == oid;
                       });
  };
  CHECK(has_oid(side_oid));  // a branch outside HEAD's ancestry
  CHECK(has_oid(tag_oid));   // a tag-only commit
  CHECK_FALSE(has_oid(bisect_oid)); // refs/bisect WIP is not a History ref
  CHECK(every_ref.page->entries.size() == 3); // base + side only + tag only
  for (const otter::git::Log_entry &entry : every_ref.page->entries) {
    CHECK(entry.subject.rfind("On ", 0) != 0);       // stash entry
    CHECK(entry.subject.rfind("index on ", 0) != 0); // stash index entry
    CHECK(entry.subject.find("Notes added") == std::string::npos);
  }
}

TEST_CASE("log L16 history_all pages the whole ref set without duplicates") {
  const auto root = make_repo("otter_git_log_l16");
  commit_all(root, "base", 0);
  const auto branch = otter::git::run(
      root, {"rev-parse", "--abbrev-ref", "HEAD"},
      otter::git::k_status_timeout);
  REQUIRE(branch.ok());
  const std::string main_branch = chomp(branch.out);
  commit_all(root, "head", 1);
  REQUIRE(otter::git::run(root, {"checkout", "-q", "-b", "side"},
                          otter::git::k_local_timeout)
              .ok());
  commit_all(root, "side a", 2);
  commit_all(root, "side b", 3);
  REQUIRE(otter::git::run(root, {"checkout", "-q", main_branch},
                          otter::git::k_local_timeout)
              .ok());

  otter::git::Client client;
  client.set_history_all(true);
  const Log_snapshot first = settle_log(client.request_log(root, 0, 2).slot);
  REQUIRE(first.page.has_value());
  CHECK(first.page->has_more);
  REQUIRE(first.page->entries.size() == 2);
  const Log_snapshot second = settle_log(client.request_log(root, 2, 2).slot);
  REQUIRE(second.page.has_value());
  CHECK_FALSE(second.page->has_more);
  REQUIRE(second.page->entries.size() == 2);

  std::set<std::string> oids;
  for (const otter::git::Log_entry &entry : first.page->entries)
    oids.insert(entry.oid);
  for (const otter::git::Log_entry &entry : second.page->entries)
    oids.insert(entry.oid);
  CHECK(oids.size() == 4); // both pages together cover the whole graph
}

TEST_CASE("log L17 history_all ignores a reflog-only commit") {
  const auto root = make_repo("otter_git_log_l17");
  commit_all(root, "base", 0);
  commit_all(root, "doomed", 1);
  const std::string doomed_oid = head_oid(root);
  REQUIRE(otter::git::run(root, {"reset", "-q", "--hard", "HEAD~1"},
                          otter::git::k_local_timeout)
              .ok());

  otter::git::Client client;
  client.set_history_all(true);
  const Log_snapshot every_ref =
      settle_log(client.request_log(root, 0, 10).slot);
  REQUIRE(every_ref.page.has_value());
  CHECK(every_ref.page->entries.size() == 1); // base only
  CHECK(std::none_of(every_ref.page->entries.begin(),
                     every_ref.page->entries.end(),
                     [&](const otter::git::Log_entry &entry) {
                       return entry.oid == doomed_oid;
                     }));

  // The commit is still reachable through the reflog: the exclusion is about
  // refs (branches/remotes/tags), not about reachability in general.
  const auto reflog =
      otter::git::run(root, {"reflog", "--format=%H"},
                      otter::git::k_status_timeout);
  REQUIRE(reflog.ok());
  CHECK(reflog.out.find(doomed_oid) != std::string::npos);
}

TEST_CASE("log L18 history_all keeps two commits with the same subject") {
  const auto root = make_repo("otter_git_log_l18");
  commit_all(root, "base", 0);
  const auto branch = otter::git::run(
      root, {"rev-parse", "--abbrev-ref", "HEAD"},
      otter::git::k_status_timeout);
  REQUIRE(branch.ok());
  const std::string main_branch = chomp(branch.out);
  REQUIRE(otter::git::run(root, {"checkout", "-q", "-b", "side"},
                          otter::git::k_local_timeout)
              .ok());
  commit_all(root, "same subject", 1);
  const std::string side_oid = head_oid(root);
  REQUIRE(otter::git::run(root, {"checkout", "-q", main_branch},
                          otter::git::k_local_timeout)
              .ok());
  // A different step writes different bytes: a distinct oid, same subject.
  commit_all(root, "same subject", 2);
  const std::string main_oid = head_oid(root);
  CHECK(side_oid != main_oid);

  otter::git::Client client;
  client.set_history_all(true);
  const Log_snapshot page = settle_log(client.request_log(root, 0, 10).slot);
  REQUIRE(page.page.has_value());
  std::size_t matches = 0;
  bool saw_side = false;
  bool saw_main = false;
  for (const otter::git::Log_entry &entry : page.page->entries) {
    if (entry.subject != "same subject")
      continue;
    ++matches;
    saw_side = saw_side || entry.oid == side_oid;
    saw_main = saw_main || entry.oid == main_oid;
  }
  CHECK(matches == 2); // one row per commit, never collapsed by subject
  CHECK(saw_side);
  CHECK(saw_main);
}

TEST_CASE("log L19 history_all orders by commit time, not topology") {
  const auto root = make_repo("otter_git_log_l19");
  // The parent's timestamps are newer than both children's, so only the
  // default commit-time order prints it before them: a topological walk would
  // put the children first (--topo-order yields side, child, base).
  commit_all(root, "base", 3000);
  const auto branch = otter::git::run(
      root, {"rev-parse", "--abbrev-ref", "HEAD"},
      otter::git::k_status_timeout);
  REQUIRE(branch.ok());
  const std::string main_branch = chomp(branch.out);
  REQUIRE(otter::git::run(root, {"checkout", "-q", "-b", "side"},
                          otter::git::k_local_timeout)
              .ok());
  commit_all(root, "side", 2000);
  REQUIRE(otter::git::run(root, {"checkout", "-q", main_branch},
                          otter::git::k_local_timeout)
              .ok());
  commit_all(root, "child", 1000);

  otter::git::Client client;
  client.set_history_all(true);
  const Log_snapshot page = settle_log(client.request_log(root, 0, 10).slot);
  REQUIRE(page.page.has_value());
  REQUIRE(page.page->entries.size() == 3);
  CHECK(page.page->entries[0].subject == "side");
  CHECK(page.page->entries[1].subject == "base");
  CHECK(page.page->entries[2].subject == "child");
}

TEST_CASE("log L20 history_all covers detached HEAD, remote and tag refs") {
  const auto root = make_repo("otter_git_log_l20");
  commit_all(root, "base", 0);
  const std::string base_oid = head_oid(root);
  const auto branch = otter::git::run(
      root, {"rev-parse", "--abbrev-ref", "HEAD"},
      otter::git::k_status_timeout);
  REQUIRE(branch.ok());
  const std::string main_branch = chomp(branch.out);

  // A detached HEAD commit is reachable only through HEAD itself, and the
  // three explicit ref flags omit HEAD; without the explicit HEAD token the
  // commit would never enter History.
  REQUIRE(otter::git::run(root, {"checkout", "-q", "--detach"},
                          otter::git::k_local_timeout)
              .ok());
  commit_all(root, "detached", 1);
  const std::string detached_oid = head_oid(root);

  otter::git::Client client;
  client.set_history_all(true);
  const auto has_oid = [](const Log_snapshot &snapshot,
                          const std::string &oid) {
    return snapshot.page.has_value() &&
           std::any_of(snapshot.page->entries.begin(),
                       snapshot.page->entries.end(),
                       [&](const otter::git::Log_entry &entry) {
                         return entry.oid == oid;
                       });
  };
  const Log_snapshot detached =
      settle_log(client.request_log(root, 0, 10).slot);
  REQUIRE(detached.page.has_value());
  CHECK(has_oid(detached, detached_oid));
  CHECK(has_oid(detached, base_oid)); // positive control

  // Back on the branch the detached commit lives only in the reflog, which
  // History deliberately ignores.
  REQUIRE(otter::git::run(root, {"checkout", "-q", main_branch},
                          otter::git::k_local_timeout)
              .ok());
  const Log_snapshot after_checkout =
      settle_log(client.request_log(root, 0, 10).slot);
  REQUIRE(after_checkout.page.has_value());
  CHECK_FALSE(has_oid(after_checkout, detached_oid));
  // Positive control: the page is not empty, so the CHECK_FALSE above is a
  // real exclusion rather than an empty answer.
  CHECK(has_oid(after_checkout, base_oid));

  // A branch that survives only as a remote-tracking ref is still History
  // (--remotes), but not in the default HEAD-only scope.
  REQUIRE(otter::git::run(root, {"checkout", "-q", "-b", "temp-only"},
                          otter::git::k_local_timeout)
              .ok());
  commit_all(root, "remote only", 2);
  const std::string remote_oid = head_oid(root);
  REQUIRE(otter::git::run(
              root, {"update-ref", "refs/remotes/origin/only", remote_oid},
              otter::git::k_local_timeout)
              .ok());
  REQUIRE(otter::git::run(root, {"checkout", "-q", main_branch},
                          otter::git::k_local_timeout)
              .ok());
  REQUIRE(otter::git::run(root, {"branch", "-q", "-D", "temp-only"},
                          otter::git::k_local_timeout)
              .ok());

  // A commit that survives only as a tag is History through --tags.
  REQUIRE(otter::git::run(root, {"checkout", "-q", "-b", "temp-tag"},
                          otter::git::k_local_timeout)
              .ok());
  commit_all(root, "tag only", 3);
  const std::string tag_oid = head_oid(root);
  REQUIRE(otter::git::run(root, {"tag", "v-only", tag_oid},
                          otter::git::k_local_timeout)
              .ok());
  REQUIRE(otter::git::run(root, {"checkout", "-q", main_branch},
                          otter::git::k_local_timeout)
              .ok());
  REQUIRE(otter::git::run(root, {"branch", "-q", "-D", "temp-tag"},
                          otter::git::k_local_timeout)
              .ok());

  const Log_snapshot every_ref =
      settle_log(client.request_log(root, 0, 10).slot);
  REQUIRE(every_ref.page.has_value());
  CHECK(has_oid(every_ref, remote_oid));
  CHECK(has_oid(every_ref, tag_oid));
  CHECK(has_oid(every_ref, base_oid)); // positive control

  client.set_history_all(false);
  const Log_snapshot head_only =
      settle_log(client.request_log(root, 0, 10).slot);
  REQUIRE(head_only.page.has_value());
  CHECK_FALSE(has_oid(head_only, remote_oid));
  CHECK_FALSE(has_oid(head_only, tag_oid));
  // Positive control: the page is not empty.
  CHECK(has_oid(head_only, base_oid));
}

TEST_CASE("log L12 log and show classify a non-repository root") {
  const std::filesystem::path dir =
      otter::test::fresh_temp_dir("otter_git_log_nonrepo");
  std::filesystem::create_directories(dir);
  REQUIRE_FALSE(otter::git::run(dir, {"rev-parse", "--show-toplevel"},
                                otter::git::k_status_timeout)
                    .ok());
  otter::git::Client client;
  const Log_snapshot log = settle_log(client.request_log(dir, 0, 2).slot);
  CHECK(log.no_repo);
  CHECK_FALSE(log.failed);
  const Detail_snapshot show =
      settle_detail(client.request_show(dir, std::string(40, 'a')).slot);
  CHECK(show.no_repo);
  CHECK_FALSE(show.failed);
}

TEST_CASE("log L13 a non-hex oid is rejected without spawning git") {
  const auto root = make_repo("otter_git_log_l13");
  commit_all(root, "one", 0);
  otter::git::Client client;
  const Detail_snapshot snapshot =
      settle_detail(client.request_show(root, "not-an-oid").slot);
  CHECK(snapshot.failed);
  CHECK_FALSE(snapshot.detail.has_value());
  CHECK_FALSE(snapshot.error.empty());
}

TEST_CASE("log L14 details dedupe in flight and obey the byte budget") {
  const auto root = make_repo("otter_git_log_l14");
  commit_all(root, "one", 0);
  const std::string first_oid = head_oid(root);
  commit_all(root, "two", 1);
  const std::string second_oid = head_oid(root);

  otter::git::Client client;
  otter::git::Log_cache cache(client);
  cache.bind(root);
  REQUIRE(cache.ensure_detail(first_oid));
  CHECK_FALSE(cache.ensure_detail(first_oid)); // one job per oid
  CHECK(cache.submissions() == 1);
  REQUIRE(
      poll_log_cache(cache, [&] { return cache.detail(first_oid) != nullptr; }));

  // A one-byte budget keeps only the newest detail; the colder oid goes.
  cache.set_detail_budget(1);
  REQUIRE(cache.ensure_detail(second_oid));
  REQUIRE(poll_log_cache(cache,
                         [&] { return cache.detail(second_oid) != nullptr; }));
  CHECK(cache.detail(first_oid) == nullptr);
}

// ---------------------------------------------------------------------------
// Diff model, parser and staging seams (G-K5, R1-R10)
// ---------------------------------------------------------------------------

namespace {

using otter::git::Diff_line;
using otter::git::Diff_range;
using otter::git::File_diff;
using otter::git::Hunk;

constexpr std::size_t kMissing = static_cast<std::size_t>(-1);

struct Diff_snapshot {
  bool cancelled = false;
  bool no_repo = false;
  bool failed = false;
  std::string error;
  std::optional<File_diff> diff;
};

Diff_snapshot settle_diff(
    const std::shared_ptr<otter::git::Diff_slot> &slot) {
  REQUIRE(wait_slot(slot));
  std::lock_guard lock(slot->mutex);
  Diff_snapshot snapshot;
  snapshot.cancelled = slot->cancelled;
  snapshot.no_repo = slot->no_repo;
  snapshot.failed = slot->failed;
  snapshot.error = slot->error;
  snapshot.diff = slot->diff;
  return snapshot;
}

struct Apply_snapshot {
  bool cancelled = false;
  bool failed = false;
  std::string error;
};

Apply_snapshot settle_apply(
    const std::shared_ptr<otter::git::Apply_slot> &slot) {
  REQUIRE(wait_slot(slot));
  std::lock_guard lock(slot->mutex);
  Apply_snapshot snapshot;
  snapshot.cancelled = slot->cancelled;
  snapshot.failed = slot->failed;
  snapshot.error = slot->error;
  return snapshot;
}

// Runs a test-side git command that must succeed and returns its result.
otter::git::Command_result git_ok(const std::filesystem::path &root,
                                  std::vector<std::string> args) {
  const auto result =
      otter::git::run(root, args, otter::git::k_local_timeout);
  REQUIRE(result.ok());
  return result;
}

bool has_diff_line(const File_diff &diff, char kind, std::string_view text) {
  for (const Hunk &hunk : diff.hunks) {
    for (const Diff_line &line : hunk.lines) {
      if (line.kind == kind && line.text == text)
        return true;
    }
  }
  return false;
}

// Scans raw `git diff` text for one body line, exactly (a prefix match would
// confuse "+b" with "+bb").
bool contains_diff_line(std::string_view raw, char kind,
                        std::string_view text) {
  std::size_t pos = 0;
  while (pos < raw.size()) {
    const std::size_t nl = raw.find('\n', pos);
    const std::size_t end = nl == std::string_view::npos ? raw.size() : nl;
    const std::string_view line = raw.substr(pos, end - pos);
    if (!line.empty() && line.front() == kind && line.substr(1) == text)
      return true;
    pos = nl == std::string_view::npos ? raw.size() : nl + 1;
  }
  return false;
}

// The index into hunk.lines of the first line with this kind and text.
std::size_t change_index(const Hunk &hunk, char kind, std::string_view text) {
  for (std::size_t i = 0; i < hunk.lines.size(); ++i) {
    if (hunk.lines[i].kind == kind && hunk.lines[i].text == text)
      return i;
  }
  return kMissing;
}

std::vector<std::size_t> all_change_indices(const Hunk &hunk) {
  std::vector<std::size_t> indices;
  for (std::size_t i = 0; i < hunk.lines.size(); ++i) {
    if (hunk.lines[i].kind == '+' || hunk.lines[i].kind == '-')
      indices.push_back(i);
  }
  return indices;
}

std::size_t patch_file_count(const std::filesystem::path &dir) {
  std::error_code ec;
  std::filesystem::directory_iterator it(dir, ec);
  std::size_t count = 0;
  const std::filesystem::directory_iterator end;
  while (!ec && it != end) {
    ++count;
    it.increment(ec);
  }
  return count;
}

// Points platform::cache_dir() at a fresh directory for one test and puts
// the previous value back when the case ends (REQUIRE unwinds the stack).
struct Scoped_cache_dir {
  std::optional<std::string> previous;
  explicit Scoped_cache_dir(const std::filesystem::path &dir)
      : previous(otter::platform::env_var("OTTER_CACHE_DIR")) {
    otter::test::set_env_var("OTTER_CACHE_DIR", otter::platform::path_to_utf8(dir).c_str());
  }
  ~Scoped_cache_dir() {
    if (previous)
      otter::test::set_env_var("OTTER_CACHE_DIR", previous->c_str());
    else
      otter::test::unset_env_var("OTTER_CACHE_DIR");
  }
  Scoped_cache_dir(const Scoped_cache_dir &) = delete;
  Scoped_cache_dir &operator=(const Scoped_cache_dir &) = delete;
};

} // namespace

TEST_CASE("diff R1 the four ranges each report the same change") {
  const auto root = make_repo("otter_git_diff_r1");
  write_file(root / "a.txt", "line one\nline two\n");
  commit_all(root, "base", 0);
  const std::string first = head_oid(root);

  otter::git::Client client;

  write_file(root / "a.txt", "line one\nchanged\n");
  Diff_snapshot worktree = settle_diff(
      client.request_diff(root, Diff_range::worktree_vs_index, "a.txt").slot);
  REQUIRE(worktree.diff.has_value());
  CHECK_FALSE(worktree.failed);
  CHECK(worktree.diff->old_path == "a.txt");
  CHECK(worktree.diff->new_path == "a.txt");
  CHECK(has_diff_line(*worktree.diff, '-', "line two"));
  CHECK(has_diff_line(*worktree.diff, '+', "changed"));

  git_ok(root, {"add", "a.txt"});
  Diff_snapshot staged = settle_diff(
      client.request_diff(root, Diff_range::index_vs_head, "a.txt").slot);
  REQUIRE(staged.diff.has_value());
  CHECK_FALSE(staged.failed);
  CHECK(has_diff_line(*staged.diff, '-', "line two"));
  CHECK(has_diff_line(*staged.diff, '+', "changed"));

  write_file(root / "a.txt", "line one\nchanged again\n");
  Diff_snapshot head = settle_diff(
      client.request_diff(root, Diff_range::worktree_vs_head, "a.txt").slot);
  REQUIRE(head.diff.has_value());
  CHECK_FALSE(head.failed);
  CHECK(has_diff_line(*head.diff, '-', "line two"));
  CHECK(has_diff_line(*head.diff, '+', "changed again"));

  git_ok(root, {"add", "a.txt"});
  commit_with_date(root, "second", 1);
  const std::string second = head_oid(root);
  Diff_snapshot range = settle_diff(
      client
          .request_diff(root, Diff_range::commit_range, "a.txt", first, second)
          .slot);
  REQUIRE(range.diff.has_value());
  CHECK_FALSE(range.failed);
  CHECK(has_diff_line(*range.diff, '-', "line two"));
  CHECK(has_diff_line(*range.diff, '+', "changed again"));
}

TEST_CASE("diff R2 no-index compares an unsaved snapshot and accepts exit 1") {
  const auto root = make_repo("otter_git_diff_r2");
  write_file(root / "a.txt", "on disk\n");

  const std::filesystem::path temp_dir =
      otter::test::fresh_temp_dir("otter_git_diff_r2_snapshot");
  std::filesystem::create_directories(temp_dir);
  const std::filesystem::path temp = temp_dir / "unsaved.txt";
  write_file(temp, "unsaved\n");

  otter::git::Client client;
  Diff_snapshot snapshot = settle_diff(
      client.request_diff_no_index(root, otter::platform::path_to_utf8(temp), "a.txt").slot);
  CHECK_FALSE(snapshot.cancelled);
  CHECK_FALSE(snapshot.failed);
  REQUIRE(snapshot.diff.has_value());
  CHECK(snapshot.diff->new_path == "a.txt");
  // --no-index treats the first path as the old side: the snapshot is '-'
  // and the on-disk path is '+'.
  CHECK(has_diff_line(*snapshot.diff, '-', "unsaved"));
  CHECK(has_diff_line(*snapshot.diff, '+', "on disk"));
  CHECK(std::filesystem::exists(temp)); // the caller owns the snapshot
}

TEST_CASE("diff R3 the parser tolerates git's boundary shapes") {
  const std::string no_newline =
      "diff --git a/n.txt b/n.txt\n"
      "index 1111111..2222222 100644\n"
      "--- a/n.txt\n"
      "+++ b/n.txt\n"
      "@@ -1 +1 @@\n"
      "-old\n"
      "\\ No newline at end of file\n"
      "+new\n"
      "\\ No newline at end of file\n";
  const auto marker = otter::git::parse_unified_diff(no_newline);
  REQUIRE(marker.ok());
  REQUIRE(marker.diff->hunks.size() == 1);
  const auto &marker_lines = marker.diff->hunks[0].lines;
  REQUIRE(marker_lines.size() == 4);
  CHECK(marker_lines[0].kind == '-');
  CHECK(marker_lines[0].text == "old");
  CHECK(marker_lines[1].kind == '\\');
  CHECK(marker_lines[1].text == " No newline at end of file");
  CHECK(marker_lines[2].kind == '+');
  CHECK(marker_lines[2].text == "new");
  CHECK(marker_lines[3].kind == '\\');

  const std::string binary =
      "diff --git a/img.png b/img.png\n"
      "new file mode 100644\n"
      "index 0000000..1111111\n"
      "Binary files /dev/null and b/img.png differ\n";
  const auto binary_diff = otter::git::parse_unified_diff(binary);
  REQUIRE(binary_diff.ok());
  CHECK(binary_diff.diff->binary);
  CHECK(binary_diff.diff->hunks.empty());
  CHECK(binary_diff.diff->new_path == "img.png");

  const std::string binary_patch =
      "diff --git a/x.bin b/x.bin\n"
      "index 1111111..2222222 100644\n"
      "GIT binary patch\n"
      "literal 3\n"
      "KcmZ?VN0000\n"
      "\n";
  const auto binary_patch_diff = otter::git::parse_unified_diff(binary_patch);
  REQUIRE(binary_patch_diff.ok());
  CHECK(binary_patch_diff.diff->binary);
  CHECK(binary_patch_diff.diff->hunks.empty());

  const std::string rename =
      "diff --git a/old.txt b/new.txt\n"
      "similarity index 100%\n"
      "rename from old.txt\n"
      "rename to new.txt\n";
  const auto renamed = otter::git::parse_unified_diff(rename);
  REQUIRE(renamed.ok());
  CHECK_FALSE(renamed.diff->binary);
  CHECK(renamed.diff->hunks.empty());
  CHECK(renamed.diff->old_path == "old.txt");
  CHECK(renamed.diff->new_path == "new.txt");

  const auto bad_header = otter::git::parse_unified_diff(
      "diff --git a/x b/x\n"
      "--- a/x\n"
      "+++ b/x\n"
      "@@ -1 +x @@\n");
  CHECK_FALSE(bad_header.ok());
  CHECK(bad_header.error.rfind("diff: ", 0) == 0);

  const auto body_before_hunk = otter::git::parse_unified_diff(
      "diff --git a/x b/x\n"
      "--- a/x\n"
      "+++ b/x\n"
      "+loose\n");
  CHECK_FALSE(body_before_hunk.ok());

  const auto truncated = otter::git::parse_unified_diff(
      "diff --git a/x b/x\n"
      "--- a/x\n"
      "+++ b/x\n"
      "@@ -2 +2 @@\n"
      "-only one line\n");
  CHECK_FALSE(truncated.ok());

  CHECK_FALSE(otter::git::parse_unified_diff(std::string_view{}).ok());
}

TEST_CASE("diff R13 a C-quoted header keeps the path bytes") {
  // A Windows snapshot path (backslashes, a drive colon) makes git C-quote
  // the header even with core.quotePath off; either side must decode, and
  // the octet escapes of a non-ASCII name must turn back into its bytes.
  const std::string quoted_old =
      "diff --git \"a/C:\\\\temp\\\\x y.txt\" b/a.txt\n"
      "--- \"a/C:\\\\temp\\\\x y.txt\"\n"
      "+++ b/a.txt\n"
      "@@ -1 +1 @@\n"
      "-unsaved\n"
      "+on disk\n";
  const auto decoded = otter::git::parse_unified_diff(quoted_old);
  REQUIRE(decoded.ok());
  CHECK(decoded.diff->old_path == "C:\\temp\\x y.txt");
  CHECK(decoded.diff->new_path == "a.txt");
  REQUIRE(decoded.diff->hunks.size() == 1);

  const std::string quoted_new =
      "diff --git a/plain.txt \"b/C:\\\\dir\\\\y.txt\"\n"
      "--- a/plain.txt\n"
      "+++ \"b/C:\\\\dir\\\\y.txt\"\n"
      "@@ -1 +1 @@\n"
      "-a\n"
      "+b\n";
  const auto decoded_new = otter::git::parse_unified_diff(quoted_new);
  REQUIRE(decoded_new.ok());
  CHECK(decoded_new.diff->old_path == "plain.txt");
  CHECK(decoded_new.diff->new_path == "C:\\dir\\y.txt");

  const std::string octal =
      "diff --git \"a/x\\346\\226\\207.txt\" \"b/x\\346\\226\\207.txt\"\n"
      "--- \"a/x\\346\\226\\207.txt\"\n"
      "+++ \"b/x\\346\\226\\207.txt\"\n"
      "@@ -1 +1 @@\n"
      "-a\n"
      "+b\n";
  const auto octal_diff = otter::git::parse_unified_diff(octal);
  REQUIRE(octal_diff.ok());
  CHECK(octal_diff.diff->old_path == "x\xE6\x96\x87.txt");
  CHECK(octal_diff.diff->new_path == "x\xE6\x96\x87.txt");
}

TEST_CASE("diff R4 one of two added lines stages alone") {
  const auto root = make_repo("otter_git_diff_r4");
  write_file(root / "f.txt", "a\n");
  commit_all(root, "base", 0);

  write_file(root / "f.txt", "a\nb\nc\n");
  otter::git::Client client;
  Diff_snapshot snapshot = settle_diff(
      client.request_diff(root, Diff_range::worktree_vs_index, "f.txt").slot);
  REQUIRE(snapshot.diff.has_value());
  REQUIRE(snapshot.diff->hunks.size() == 1);
  const Hunk &hunk = snapshot.diff->hunks[0];
  const std::size_t selected = change_index(hunk, '+', "b");
  REQUIRE(selected != kMissing);

  const std::string patch =
      otter::git::build_stage_patch(*snapshot.diff, 0,
                                    std::span<const std::size_t>(&selected, 1));
  CHECK_FALSE(patch.empty());
  Apply_snapshot applied =
      settle_apply(client.request_apply_patch(root, patch, true, false).slot);
  CHECK_FALSE(applied.failed);
  CHECK(applied.error.empty());

  const std::string cached =
      git_ok(root, {"diff", "--cached", "--", "f.txt"}).out;
  CHECK(contains_diff_line(cached, '+', "b"));
  CHECK_FALSE(contains_diff_line(cached, '+', "c"));

  const std::string worktree = git_ok(root, {"diff", "--", "f.txt"}).out;
  CHECK(contains_diff_line(worktree, '+', "c"));
  CHECK_FALSE(contains_diff_line(worktree, '+', "b"));
}

TEST_CASE("diff R5 an unselected deletion becomes context and stays staged") {
  const auto root = make_repo("otter_git_diff_r5");
  write_file(root / "f.txt", "a\nb\nc\n");
  commit_all(root, "base", 0);

  write_file(root / "f.txt", "a\n");
  otter::git::Client client;
  Diff_snapshot snapshot = settle_diff(
      client.request_diff(root, Diff_range::worktree_vs_index, "f.txt").slot);
  REQUIRE(snapshot.diff.has_value());
  REQUIRE(snapshot.diff->hunks.size() == 1);
  const Hunk &hunk = snapshot.diff->hunks[0];
  const std::size_t selected = change_index(hunk, '-', "b");
  REQUIRE(selected != kMissing);

  const std::string patch =
      otter::git::build_stage_patch(*snapshot.diff, 0,
                                    std::span<const std::size_t>(&selected, 1));
  Apply_snapshot applied =
      settle_apply(client.request_apply_patch(root, patch, true, false).slot);
  CHECK_FALSE(applied.failed);

  const std::string cached =
      git_ok(root, {"diff", "--cached", "--", "f.txt"}).out;
  CHECK(contains_diff_line(cached, '-', "b"));
  CHECK_FALSE(contains_diff_line(cached, '-', "c"));

  const std::string worktree = git_ok(root, {"diff", "--", "f.txt"}).out;
  CHECK(contains_diff_line(worktree, '-', "c"));
  CHECK_FALSE(contains_diff_line(worktree, '-', "b"));
}

TEST_CASE("diff R6 a whole-hunk stage reverses back to the index") {
  const auto root = make_repo("otter_git_diff_r6");
  write_file(root / "f.txt", "a\nb\n");
  commit_all(root, "base", 0);

  write_file(root / "f.txt", "a\nB\n");
  otter::git::Client client;
  Diff_snapshot snapshot = settle_diff(
      client.request_diff(root, Diff_range::worktree_vs_index, "f.txt").slot);
  REQUIRE(snapshot.diff.has_value());
  REQUIRE(snapshot.diff->hunks.size() == 1);
  const std::vector<std::size_t> selected =
      all_change_indices(snapshot.diff->hunks[0]);
  REQUIRE(selected.size() == 2);

  const std::string patch =
      otter::git::build_stage_patch(*snapshot.diff, 0, selected);
  REQUIRE_FALSE(patch.empty());
  Apply_snapshot staged =
      settle_apply(client.request_apply_patch(root, patch, true, false).slot);
  CHECK_FALSE(staged.failed);
  CHECK_FALSE(git_ok(root, {"diff", "--cached", "--", "f.txt"}).out.empty());

  Apply_snapshot unstaged =
      settle_apply(client.request_apply_patch(root, patch, true, true).slot);
  CHECK_FALSE(unstaged.failed);
  CHECK(git_ok(root, {"diff", "--cached", "--", "f.txt"}).out.empty());
}

TEST_CASE("diff R7 a line in the second far hunk applies at its offset") {
  const auto root = make_repo("otter_git_diff_r7");
  std::vector<std::string> lines;
  for (int i = 0; i < 50; ++i)
    lines.push_back("l" + std::to_string(i));
  std::string content;
  for (const std::string &line : lines)
    content += line + "\n";
  write_file(root / "f.txt", content);
  commit_all(root, "base", 0);

  lines[2] = "L2";
  lines[40] = "L40";
  content.clear();
  for (const std::string &line : lines)
    content += line + "\n";
  write_file(root / "f.txt", content);

  otter::git::Client client;
  Diff_snapshot snapshot = settle_diff(
      client.request_diff(root, Diff_range::worktree_vs_index, "f.txt").slot);
  REQUIRE(snapshot.diff.has_value());
  REQUIRE(snapshot.diff->hunks.size() == 2);
  const Hunk &second = snapshot.diff->hunks[1];
  const std::size_t selected = change_index(second, '+', "L40");
  REQUIRE(selected != kMissing);

  const std::string patch =
      otter::git::build_stage_patch(*snapshot.diff, 1,
                                    std::span<const std::size_t>(&selected, 1));
  Apply_snapshot applied =
      settle_apply(client.request_apply_patch(root, patch, true, false).slot);
  CHECK_FALSE(applied.failed);
  CHECK(applied.error.empty());

  const std::string cached =
      git_ok(root, {"diff", "--cached", "--", "f.txt"}).out;
  CHECK(contains_diff_line(cached, '+', "L40"));
  CHECK_FALSE(contains_diff_line(cached, '-', "l40"));
  CHECK_FALSE(contains_diff_line(cached, '+', "L2"));

  const std::string worktree = git_ok(root, {"diff", "--", "f.txt"}).out;
  CHECK(contains_diff_line(worktree, '+', "L2"));
  CHECK_FALSE(contains_diff_line(worktree, '+', "L40"));
}

TEST_CASE("diff R8 CRLF bytes survive staging through the patch") {
  const auto root = make_repo("otter_git_diff_r8");
  git_ok(root, {"config", "core.autocrlf", "false"});
  write_file(root / "f.txt", "one\r\ntwo\r\n");
  commit_all(root, "base", 0);

  write_file(root / "f.txt", "one\r\nTWO\r\n");
  otter::git::Client client;
  Diff_snapshot snapshot = settle_diff(
      client.request_diff(root, Diff_range::worktree_vs_index, "f.txt").slot);
  REQUIRE(snapshot.diff.has_value());
  REQUIRE(snapshot.diff->hunks.size() == 1);
  const Hunk &hunk = snapshot.diff->hunks[0];
  CHECK(has_diff_line(*snapshot.diff, '-', "two\r"));
  CHECK(has_diff_line(*snapshot.diff, '+', "TWO\r"));

  const std::vector<std::size_t> selected = all_change_indices(hunk);
  const std::string patch =
      otter::git::build_stage_patch(*snapshot.diff, 0, selected);
  CHECK(patch.find("-two\r\n") != std::string::npos);
  CHECK(patch.find("+TWO\r\n") != std::string::npos);

  Apply_snapshot applied =
      settle_apply(client.request_apply_patch(root, patch, true, false).slot);
  CHECK_FALSE(applied.failed);
  CHECK(git_ok(root, {"show", ":f.txt"}).out == "one\r\nTWO\r\n");
}

TEST_CASE("diff R9 an empty selection builds nothing and applies nothing") {
  const auto root = make_repo("otter_git_diff_r9");
  write_file(root / "f.txt", "a\n");
  commit_all(root, "base", 0);
  write_file(root / "f.txt", "a\nb\n");

  otter::git::Client client;
  Diff_snapshot snapshot = settle_diff(
      client.request_diff(root, Diff_range::worktree_vs_index, "f.txt").slot);
  REQUIRE(snapshot.diff.has_value());
  CHECK(otter::git::build_stage_patch(
            *snapshot.diff, 0, std::span<const std::size_t>{})
            .empty());
  const std::size_t out_of_range = 0;
  CHECK(otter::git::build_stage_patch(
            *snapshot.diff, 99, std::span<const std::size_t>(&out_of_range, 1))
            .empty());

  Apply_snapshot empty =
      settle_apply(client.request_apply_patch(root, "", true, false).slot);
  CHECK(empty.failed);
  CHECK(empty.error == "empty patch");
  CHECK(git_ok(root, {"diff", "--cached", "--", "f.txt"}).out.empty());
}

TEST_CASE("diff R10 an apply removes its temporary patch file") {
  const std::filesystem::path cache =
      otter::test::fresh_temp_dir("otter_git_diff_r10_cache");
  std::filesystem::create_directories(cache);
  Scoped_cache_dir scoped(cache);
  const std::filesystem::path patch_dir = cache / "git-patches";

  const auto root = make_repo("otter_git_diff_r10");
  write_file(root / "f.txt", "a\n");
  commit_all(root, "base", 0);

  otter::git::Client client;

  // A rejected patch still had a temp file: failure must clean it up.
  Apply_snapshot rejected = settle_apply(
      client.request_apply_patch(root, "not a patch\n", true, false).slot);
  CHECK(rejected.failed);
  CHECK(patch_file_count(patch_dir) == 0);

  write_file(root / "f.txt", "a\nb\n");
  Diff_snapshot snapshot = settle_diff(
      client.request_diff(root, Diff_range::worktree_vs_index, "f.txt").slot);
  REQUIRE(snapshot.diff.has_value());
  const std::size_t selected = change_index(snapshot.diff->hunks[0], '+', "b");
  REQUIRE(selected != kMissing);
  const std::string patch =
      otter::git::build_stage_patch(*snapshot.diff, 0,
                                    std::span<const std::size_t>(&selected, 1));

  Apply_snapshot applied =
      settle_apply(client.request_apply_patch(root, patch, true, false).slot);
  CHECK_FALSE(applied.failed);
  CHECK(patch_file_count(patch_dir) == 0);
  CHECK(contains_diff_line(git_ok(root, {"diff", "--cached", "--", "f.txt"}).out,
                           '+', "b"));
}


TEST_CASE("diff R11 a no-newline replacement never corrupts the index") {
  const auto root = make_repo("otter_git_diff_r11");
  write_file(root / "f.txt", "a\nb\n");
  commit_all(root, "base", 0);
  // Replace the last line and drop the trailing newline: the diff carries a
  // marker after each side. Staging only the '+' must not emit the marker
  // after the rewritten '-' context (it would concatenate the lines).
  write_file(root / "f.txt", "a\nc");
  const Scoped_cache_dir cache_dir(
      otter::test::fresh_temp_dir("otter_git_diff_r11_cache"));

  otter::git::Client client;
  const Diff_snapshot snapshot = settle_diff(
      client.request_diff(root, Diff_range::worktree_vs_index, "f.txt").slot);
  REQUIRE(snapshot.diff.has_value());
  REQUIRE(snapshot.diff->hunks.size() == 1);
  const Hunk &hunk = snapshot.diff->hunks[0];
  const std::size_t selected = change_index(hunk, '+', "c");
  REQUIRE(selected != kMissing);
  const std::string patch =
      otter::git::build_stage_patch(*snapshot.diff, 0,
                                    std::span<const std::size_t>(&selected, 1));
  CHECK_FALSE(patch.empty());
  static_cast<void>(
      settle_apply(client.request_apply_patch(root, patch, true, false).slot));

  const std::string index = git_ok(root, {"show", ":f.txt"}).out;
  // The corrupted form was "a\nbc\n" (marker emitted after the rewritten
  // context concatenated the lines). The fixed builder stages c truthfully
  // without a final newline; a failed apply leaving the index untouched is
  // the other safe outcome.
  CHECK(index.find("bc") == std::string::npos);
  CHECK((index == "a\nb\n" || index == "a\nb\nc"));
}

TEST_CASE("diff R12 a UTF-8 path diffs and stages") {
  const auto root = make_repo("otter_git_diff_r12");
  const std::filesystem::path path = root / utf8_path("目录 文档.txt");
  write_file(path, "a\n");
  commit_all(root, "base", 0);
  write_file(path, "a\nb\n");
  const Scoped_cache_dir cache_dir(
      otter::test::fresh_temp_dir("otter_git_diff_r12_cache"));

  otter::git::Client client;
  const Diff_snapshot snapshot = settle_diff(
      client.request_diff(root, Diff_range::worktree_vs_index,
                          "目录 文档.txt")
          .slot);
  REQUIRE(snapshot.diff.has_value());
  CHECK(snapshot.diff->new_path == "目录 文档.txt");
  const Hunk &hunk = snapshot.diff->hunks[0];
  const std::size_t selected = change_index(hunk, '+', "b");
  REQUIRE(selected != kMissing);
  const std::string patch =
      otter::git::build_stage_patch(*snapshot.diff, 0,
                                    std::span<const std::size_t>(&selected, 1));
  const Apply_snapshot applied =
      settle_apply(client.request_apply_patch(root, patch, true, false).slot);
  CHECK_FALSE(applied.failed);
  const std::string cached =
      git_ok(root, {"-c", "core.quotePath=false", "diff", "--cached", "--",
                    "目录 文档.txt"})
          .out;
  CHECK(cached.find("目录") != std::string::npos);
  CHECK(contains_diff_line(cached, '+', "b"));
}

TEST_CASE("diff R13 a partial deletion of a worktree-deleted file keeps it") {
  const auto root = make_repo("otter_git_diff_r13");
  write_file(root / "f.txt", "a\nb\nc\n");
  commit_all(root, "base", 0);
  std::error_code removed_ec;
  std::filesystem::remove(root / "f.txt", removed_ec);
  const Scoped_cache_dir cache_dir(
      otter::test::fresh_temp_dir("otter_git_diff_r13_cache"));

  otter::git::Client client;
  const Diff_snapshot snapshot = settle_diff(
      client.request_diff(root, Diff_range::worktree_vs_index, "f.txt").slot);
  REQUIRE(snapshot.diff.has_value());
  CHECK(snapshot.diff->new_path.empty());
  const Hunk &hunk = snapshot.diff->hunks[0];
  const std::size_t selected = change_index(hunk, '-', "b");
  REQUIRE(selected != kMissing);
  const std::string patch =
      otter::git::build_stage_patch(*snapshot.diff, 0,
                                    std::span<const std::size_t>(&selected, 1));
  CHECK_FALSE(patch.empty());
  // The header must keep b/f.txt: the new side still carries the surviving
  // context lines. A /dev/null header here would delete the whole file.
  CHECK(patch.find("+++ /dev/null") == std::string::npos);
  const Apply_snapshot applied =
      settle_apply(client.request_apply_patch(root, patch, true, false).slot);
  CHECK_FALSE(applied.failed);
  const std::string index = git_ok(root, {"show", ":f.txt"}).out;
  CHECK(index == "a\nc\n");
}

TEST_CASE("diff R14 a clean file yields an ok diff with no patch") {
  const auto root = make_repo("otter_git_diff_r14");
  write_file(root / "f.txt", "a\n");
  commit_all(root, "base", 0);
  otter::git::Client client;
  const Diff_snapshot snapshot = settle_diff(
      client.request_diff(root, Diff_range::worktree_vs_index, "f.txt").slot);
  CHECK_FALSE(snapshot.failed);
  CHECK_FALSE(snapshot.diff.has_value());
}

TEST_CASE("diff R15 a reversed build applies forward and unstages") {
  const auto root = make_repo("otter_git_diff_r15");
  write_file(root / "f.txt", "a\n");
  commit_all(root, "base", 0);
  write_file(root / "f.txt", "a\nb\n");
  git_ok(root, {"add", "f.txt"});
  const Scoped_cache_dir cache_dir(
      otter::test::fresh_temp_dir("otter_git_diff_r15_cache"));

  otter::git::Client client;
  const Diff_snapshot staged = settle_diff(
      client.request_diff(root, Diff_range::index_vs_head, "f.txt").slot);
  REQUIRE(staged.diff.has_value());
  const std::size_t selected = change_index(staged.diff->hunks[0], '+', "b");
  REQUIRE(selected != kMissing);
  const std::string patch = otter::git::build_stage_patch(
      *staged.diff, 0, std::span<const std::size_t>(&selected, 1),
      /*reverse=*/true);
  CHECK_FALSE(patch.empty());
  const Apply_snapshot applied =
      settle_apply(client.request_apply_patch(root, patch, true, false).slot);
  CHECK_FALSE(applied.failed);
  CHECK(git_ok(root, {"diff", "--cached", "--", "f.txt"}).out.empty());
  CHECK(git_ok(root, {"show", ":f.txt"}).out == "a\n");
}

// ---------------------------------------------------------------------------
// Diff view line map (G-V3b)
// ---------------------------------------------------------------------------

namespace {

// One hunk in the shape the diff viewer pairs:
//   @@ -3,4 +3,5 @@   c / -d / +D / +X / e / f
// old 3..6 are c,d,e,f; new 3..7 are c,D,X,e,f.
File_diff context_hunk_diff() {
  File_diff diff;
  diff.old_path = "f.txt";
  diff.new_path = "f.txt";
  Hunk hunk;
  hunk.old_start = 3;
  hunk.old_lines = 4;
  hunk.new_start = 3;
  hunk.new_lines = 5;
  hunk.lines = {
      {' ', "c"}, {'-', "d"}, {'+', "D"}, {'+', "X"}, {' ', "e"}, {' ', "f"},
  };
  diff.hunks.push_back(hunk);
  return diff;
}

// Two hunks whose first one shifts the second by one line:
//   @@ -2,2 +2,3 @@  -b / +B / +X / ' ' c   (delta +1)
//   @@ -8,2 +9,2 @@  -h / +H / ' ' i         (delta  0)
File_diff cumulative_hunks_diff() {
  File_diff diff;
  Hunk first;
  first.old_start = 2;
  first.old_lines = 2;
  first.new_start = 2;
  first.new_lines = 3;
  first.lines = {{'-', "b"}, {'+', "B"}, {'+', "X"}, {' ', "c"}};
  Hunk second;
  second.old_start = 8;
  second.old_lines = 2;
  second.new_start = 9;
  second.new_lines = 2;
  second.lines = {{'-', "h"}, {'+', "H"}, {' ', "i"}};
  diff.hunks = {first, second};
  diff.old_path = "f.txt";
  diff.new_path = "f.txt";
  return diff;
}

} // namespace

TEST_CASE("diff map M1 context pairs and runs map per the hunk walk") {
  const File_diff diff = context_hunk_diff();
  using otter::git::map_line;
  const std::int64_t target = 20; // wide enough to expose the +1 shift
  // Unchanged regions before the hunk shift by nothing.
  CHECK(map_line(diff, true, 1, target) == 1);
  CHECK(map_line(diff, true, 2, target) == 2);
  // Context lines pair 1:1.
  CHECK(map_line(diff, true, 3, target) == 3);
  CHECK(map_line(diff, true, 5, target) == 6);
  CHECK(map_line(diff, true, 6, target) == 7);
  // A deleted old line maps to the new_pos current at its run (the first
  // added line).
  CHECK(map_line(diff, true, 4, target) == 4);
  // Outside after the hunk: cumulative delta +1.
  CHECK(map_line(diff, true, 7, target) == 8);
  CHECK(map_line(diff, true, 10, target) == 11);
}

TEST_CASE("diff map M2 an added new line maps to old_pos at its run") {
  const File_diff diff = context_hunk_diff();
  using otter::git::map_line;
  const std::int64_t target = 20;
  // Context pairs back the other way.
  CHECK(map_line(diff, false, 3, target) == 3);
  CHECK(map_line(diff, false, 6, target) == 5);
  CHECK(map_line(diff, false, 7, target) == 6);
  // Both added lines sit after the deleted run, whose walk left old_pos at
  // the next surviving old line (5).
  CHECK(map_line(diff, false, 4, target) == 5);
  CHECK(map_line(diff, false, 5, target) == 5);
  // Outside after: undo the +1 delta.
  CHECK(map_line(diff, false, 8, target) == 7);
  CHECK(map_line(diff, false, 1, target) == 1);
}

TEST_CASE("diff map M3 multiple hunks accumulate the direction delta") {
  const File_diff diff = cumulative_hunks_diff();
  using otter::git::map_line;
  const std::int64_t target = 21;
  // Old -> new: the first hunk adds a line, so everything after it moves
  // down by one.
  CHECK(map_line(diff, true, 1, target) == 1);
  CHECK(map_line(diff, true, 2, target) == 2); // deleted b -> first new
  CHECK(map_line(diff, true, 3, target) == 4); // context c
  CHECK(map_line(diff, true, 4, target) == 5); // between hunks, +1
  CHECK(map_line(diff, true, 7, target) == 8);
  CHECK(map_line(diff, true, 8, target) == 9); // deleted h -> H
  CHECK(map_line(diff, true, 9, target) == 10);
  CHECK(map_line(diff, true, 10, target) == 11); // after both, +1
  CHECK(map_line(diff, true, 20, target) == 21);
  // New -> old: the same hunks subtract in reverse.
  CHECK(map_line(diff, false, 5, target) == 4);
  // The deleted h advances old_pos first; the added H maps to the current
  // old position (the next surviving old line, 9).
  CHECK(map_line(diff, false, 9, target) == 9);
  CHECK(map_line(diff, false, 10, target) == 9); // context i
  CHECK(map_line(diff, false, 11, target) == 10);
  CHECK(map_line(diff, false, 21, target) == 20);
}

TEST_CASE("diff map M4 a metadata-only diff maps by identity") {
  File_diff diff;
  diff.old_path = "old.txt";
  diff.new_path = "new.txt";
  using otter::git::map_line;
  for (std::int64_t line = 1; line <= 5; ++line) {
    CHECK(map_line(diff, true, line, 5) == line);
    CHECK(map_line(diff, false, line, 5) == line);
  }
}

TEST_CASE("diff map M5 results clamp to the target side's line count") {
  const File_diff diff = context_hunk_diff();
  using otter::git::map_line;
  // An empty side is line 1; a far line clamps at the target's last line.
  CHECK(map_line(diff, true, 10, 1) == 1);
  CHECK(map_line(diff, false, 10, 1) == 1);
  CHECK(map_line(diff, true, 10, 5) == 5);
  CHECK(map_line(diff, false, 1, 3) == 1);
  CHECK(map_line(diff, true, 1, 8) == 1);
  CHECK(map_line(diff, false, 9, 8) == 8);
}

TEST_CASE("diff map M6 parses git's output and maps through it") {
  const std::string raw =
      "diff --git a/x.txt b/x.txt\n"
      "index 1111111..2222222 100644\n"
      "--- a/x.txt\n"
      "+++ b/x.txt\n"
      "@@ -1,3 +1,4 @@\n"
      " one\n"
      " two\n"
      "+inserted\n"
      " three\n";
  const auto parsed = otter::git::parse_unified_diff(raw);
  REQUIRE(parsed.ok());
  using otter::git::map_line;
  const File_diff &diff = *parsed.diff;
  CHECK(map_line(diff, true, 1, 4) == 1);
  CHECK(map_line(diff, true, 3, 4) == 4); // three moved down one
  CHECK(map_line(diff, true, 2, 4) == 2); // two before the insertion
  CHECK(map_line(diff, false, 4, 3) == 3); // three back
  CHECK(map_line(diff, false, 3, 3) == 3); // inserted -> next old line
}

// ---------------------------------------------------------------------------
// Merge state and stage blobs (G-K6)
// ---------------------------------------------------------------------------

namespace {

// Deterministic identity and dates for the commit/merge commands the merge
// fixtures run directly (commit_with_date covers the plain commits).
otter::git::Command_result run_identity(const std::filesystem::path &root,
                                        std::vector<std::string> args,
                                        int step) {
  const std::string date = "@" + std::to_string(kBaseTime + step) + " +0000";
  std::vector<std::string> full{"-c", "user.name=Otter", "-c",
                                "user.email=otter@example.com"};
  for (std::string &arg : args)
    full.push_back(std::move(arg));
  return otter::git::run(
      root, full, otter::git::k_local_timeout, {},
      {{"GIT_AUTHOR_DATE", date}, {"GIT_COMMITTER_DATE", date}});
}

struct Conflict_repo {
  std::filesystem::path root;
  std::string ours_oid;
  std::string theirs_oid;
};

// Builds `trunk` and `theirs` from a common base, each changing the same
// line, then merges theirs into trunk. The merge must stop with exit 1: the
// conflict is the fixture, not a failure to handle.
Conflict_repo make_conflict(const std::string &name,
                            const std::string &rel_path = "a.txt") {
  Conflict_repo repo;
  repo.root = make_repo(name);
  const auto &root = repo.root;
  write_file(root / utf8_path(rel_path), "base\n");
  git_ok(root, {"add", "-A"});
  commit_with_date(root, "base", 0);
  git_ok(root, {"branch", "-m", "trunk"});

  git_ok(root, {"checkout", "-b", "theirs"});
  write_file(root / utf8_path(rel_path), "theirs\n");
  git_ok(root, {"add", "-A"});
  commit_with_date(root, "theirs", 1);
  repo.theirs_oid = head_oid(root);

  git_ok(root, {"checkout", "trunk"});
  write_file(root / utf8_path(rel_path), "ours\n");
  git_ok(root, {"add", "-A"});
  commit_with_date(root, "ours", 2);
  repo.ours_oid = head_oid(root);

  const auto merge = run_identity(
      root, {"merge", "--no-ff", "-m", "merge theirs", "theirs"}, 3);
  REQUIRE(merge.exit_code == 1);
  return repo;
}

// Theirs deletes the file while ours edits it: porcelain reports "UD", the
// base and ours stages exist and theirs (stage 3) is absent.
std::filesystem::path make_delete_modify(const std::string &name) {
  auto root = make_repo(name);
  write_file(root / "a.txt", "base\n");
  git_ok(root, {"add", "-A"});
  commit_with_date(root, "base", 0);
  git_ok(root, {"branch", "-m", "trunk"});

  git_ok(root, {"checkout", "-b", "theirs"});
  git_ok(root, {"rm", "-q", "a.txt"});
  commit_with_date(root, "delete", 1);

  git_ok(root, {"checkout", "trunk"});
  write_file(root / "a.txt", "ours\n");
  git_ok(root, {"add", "-A"});
  commit_with_date(root, "ours", 2);

  const auto merge = run_identity(
      root, {"merge", "--no-ff", "-m", "merge theirs", "theirs"}, 3);
  REQUIRE(merge.exit_code == 1);
  return root;
}

// Replays a conflicting `theirs` onto `trunk`; the rebase stops with exit 1
// and leaves a rebase-merge/ marker but no MERGE_HEAD.
std::filesystem::path make_rebase_conflict(const std::string &name) {
  auto root = make_repo(name);
  write_file(root / "a.txt", "base\n");
  git_ok(root, {"add", "-A"});
  commit_with_date(root, "base", 0);
  git_ok(root, {"branch", "-m", "trunk"});

  git_ok(root, {"checkout", "-b", "theirs"});
  write_file(root / "a.txt", "theirs\n");
  git_ok(root, {"add", "-A"});
  commit_with_date(root, "theirs", 1);

  git_ok(root, {"checkout", "trunk"});
  write_file(root / "a.txt", "ours\n");
  git_ok(root, {"add", "-A"});
  commit_with_date(root, "ours", 2);

  git_ok(root, {"checkout", "theirs"});
  const auto rebase = run_identity(root, {"rebase", "trunk"}, 3);
  REQUIRE(rebase.exit_code == 1);
  return root;
}

struct Merge_snapshot {
  bool cancelled = false;
  bool no_repo = false;
  bool failed = false;
  std::string error;
  std::optional<otter::git::Merge_state> state;
};

Merge_snapshot settle_merge(
    const std::shared_ptr<otter::git::Merge_slot> &slot) {
  REQUIRE(wait_slot(slot));
  std::lock_guard lock(slot->mutex);
  Merge_snapshot snapshot;
  snapshot.cancelled = slot->cancelled;
  snapshot.no_repo = slot->no_repo;
  snapshot.failed = slot->failed;
  snapshot.error = slot->error;
  snapshot.state = slot->state;
  return snapshot;
}

Merge_snapshot fetch_merge_state(otter::git::Client &client,
                                 const std::filesystem::path &root) {
  return settle_merge(client.request_merge_state(root).slot);
}

struct Stage_snapshot {
  bool cancelled = false;
  bool no_repo = false;
  bool failed = false;
  std::string error;
  std::optional<std::string> text;
};

Stage_snapshot settle_stage(
    const std::shared_ptr<otter::git::Stage_slot> &slot) {
  REQUIRE(wait_slot(slot));
  std::lock_guard lock(slot->mutex);
  Stage_snapshot snapshot;
  snapshot.cancelled = slot->cancelled;
  snapshot.no_repo = slot->no_repo;
  snapshot.failed = slot->failed;
  snapshot.error = slot->error;
  snapshot.text = slot->text;
  return snapshot;
}

Stage_snapshot fetch_stage(otter::git::Client &client,
                           const std::filesystem::path &root,
                           std::string path, int stage) {
  return settle_stage(
      client.request_stage_blob(root, std::move(path), stage).slot);
}

// One `git ls-files -u -z` record.
std::string stage_record(std::string_view mode, std::string_view oid,
                         std::string_view stage, std::string_view path) {
  std::string out;
  out.append(mode.data(), mode.size());
  out.push_back(' ');
  out.append(oid.data(), oid.size());
  out.push_back(' ');
  out.append(stage.data(), stage.size());
  out.push_back('\t');
  out.append(path.data(), path.size());
  out.push_back('\0');
  return out;
}

struct Blob_snapshot {
  bool cancelled = false;
  bool no_repo = false;
  bool failed = false;
  std::string error;
  std::string out;
  std::string err;
  int exit_code = -1;
};

Blob_snapshot settle_blob(
    const std::shared_ptr<otter::git::Blob_slot> &slot) {
  REQUIRE(slot != nullptr);
  REQUIRE(wait_slot(slot));
  std::lock_guard lock(slot->mutex);
  Blob_snapshot snapshot;
  snapshot.cancelled = slot->cancelled;
  snapshot.no_repo = slot->no_repo;
  snapshot.failed = slot->failed;
  snapshot.error = slot->error;
  snapshot.out = slot->out;
  snapshot.err = slot->err;
  snapshot.exit_code = slot->exit_code;
  return snapshot;
}

} // namespace

TEST_CASE("merge M1 an in-progress conflict lists the unmerged row") {
  const Conflict_repo repo = make_conflict("otter_git_merge_m1");
  otter::git::Client client;
  const Merge_snapshot snapshot = fetch_merge_state(client, repo.root);

  CHECK_FALSE(snapshot.cancelled);
  CHECK_FALSE(snapshot.no_repo);
  CHECK_FALSE(snapshot.failed);
  REQUIRE(snapshot.state.has_value());
  const otter::git::Merge_state &state = *snapshot.state;
  CHECK(state.in_merge);
  CHECK_FALSE(state.rebasing);
  CHECK_FALSE(state.cherry_picking);
  CHECK(state.merge_head == repo.theirs_oid);
  REQUIRE(state.conflicts.size() == 1);
  CHECK(state.conflicts[0].path == "a.txt");
  CHECK(state.conflicts[0].code == "UU");
  CHECK(state.conflicts[0].has_base);
  CHECK(state.conflicts[0].has_ours);
  CHECK(state.conflicts[0].has_theirs);
}

TEST_CASE("merge M2 stage blobs return base, ours and theirs text") {
  const Conflict_repo repo = make_conflict("otter_git_merge_m2");
  otter::git::Client client;

  const Stage_snapshot base = fetch_stage(client, repo.root, "a.txt", 1);
  REQUIRE_FALSE(base.failed);
  CHECK_FALSE(base.no_repo);
  REQUIRE(base.text.has_value());
  CHECK(*base.text == "base\n");

  const Stage_snapshot ours = fetch_stage(client, repo.root, "a.txt", 2);
  REQUIRE_FALSE(ours.failed);
  REQUIRE(ours.text.has_value());
  CHECK(*ours.text == "ours\n");

  const Stage_snapshot theirs = fetch_stage(client, repo.root, "a.txt", 3);
  REQUIRE_FALSE(theirs.failed);
  REQUIRE(theirs.text.has_value());
  CHECK(*theirs.text == "theirs\n");
}

// EXT19: the buffer-vs-index diff reads the index side through `git show
// :<path>`.
TEST_CASE("index blob B1 reads the index version, not the worktree") {
  const auto root = make_repo("otter_git_blob_b1");
  write_file(root / "a.txt", "one\n");
  git_ok(root, {"add", "a.txt"});
  commit_with_date(root, "base", 0);
  // Stage "two", then leave a different worktree byte: the index must win.
  write_file(root / "a.txt", "two\n");
  git_ok(root, {"add", "a.txt"});
  write_file(root / "a.txt", "three\n");

  otter::git::Client client;
  const Blob_snapshot snapshot =
      settle_blob(client.request_index_blob(root, "a.txt").slot);
  CHECK_FALSE(snapshot.failed);
  CHECK_FALSE(snapshot.no_repo);
  CHECK_FALSE(snapshot.cancelled);
  CHECK(snapshot.exit_code == 0);
  CHECK(snapshot.out == "two\n");
}

TEST_CASE("index blob B2 an absent path fails with git's stderr") {
  const auto root = make_repo("otter_git_blob_b2");
  write_file(root / "a.txt", "one\n");
  git_ok(root, {"add", "a.txt"});
  commit_with_date(root, "base", 0);

  otter::git::Client client;
  const auto request = client.request_index_blob(root, "missing.txt");
  CHECK(request.id != 0);
  const Blob_snapshot snapshot = settle_blob(request.slot);
  CHECK(snapshot.failed);
  CHECK_FALSE(snapshot.no_repo);
  CHECK_FALSE(snapshot.cancelled);
  CHECK(snapshot.exit_code != 0);
  CHECK_FALSE(snapshot.err.empty());
  CHECK(snapshot.error == snapshot.err); // the failure text is git's stderr
  CHECK(snapshot.out.empty());
}

TEST_CASE("index blob B3 rejects bad paths without spawning git") {
  const auto root = make_repo("otter_git_blob_b3");
  otter::git::Client client;
  const auto rejected = [](const Blob_snapshot &snapshot) {
    CHECK(snapshot.failed);
    CHECK_FALSE(snapshot.no_repo);
    CHECK_FALSE(snapshot.cancelled);
    CHECK(snapshot.exit_code == -1);
    CHECK(snapshot.error.rfind("invalid", 0) == 0);
  };

  const auto absolute = client.request_index_blob(root, "/etc/passwd");
  CHECK(absolute.id == 0);
  rejected(settle_blob(absolute.slot));

  const auto empty = client.request_index_blob(root, "");
  CHECK(empty.id == 0);
  rejected(settle_blob(empty.slot));

  const auto nul = client.request_index_blob(root, std::string("a\0b", 3));
  CHECK(nul.id == 0);
  rejected(settle_blob(nul.slot));

  const auto control = client.request_index_blob(root, std::string("a\nb"));
  CHECK(control.id == 0);
  rejected(settle_blob(control.slot));

  // A Windows drive-absolute spelling never reaches git either.
  const auto drive = client.request_index_blob(root, "C:\\repo\\a.txt");
  CHECK(drive.id == 0);
  rejected(settle_blob(drive.slot));

  // `:<path>` leaves the first colon to git: a leading ':' or a stage
  // spelling would select revision syntax instead of the filename.
  const auto colon = client.request_index_blob(root, ":a");
  CHECK(colon.id == 0);
  rejected(settle_blob(colon.slot));
  const auto stage = client.request_index_blob(root, "1:a");
  CHECK(stage.id == 0);
  rejected(settle_blob(stage.slot));
}

TEST_CASE("merge M3 a delete/modify conflict is UD with an absent theirs") {
  const auto root = make_delete_modify("otter_git_merge_m3");
  otter::git::Client client;

  const Merge_snapshot snapshot = fetch_merge_state(client, root);
  REQUIRE_FALSE(snapshot.failed);
  REQUIRE(snapshot.state.has_value());
  REQUIRE(snapshot.state->conflicts.size() == 1);
  const otter::git::Conflict_file &conflict = snapshot.state->conflicts[0];
  CHECK(conflict.path == "a.txt");
  CHECK(conflict.code == "UD");
  CHECK(conflict.has_base);
  CHECK(conflict.has_ours);
  CHECK_FALSE(conflict.has_theirs);

  // An absent stage is an ok slot with no text, never a failure.
  const Stage_snapshot theirs = fetch_stage(client, root, "a.txt", 3);
  CHECK_FALSE(theirs.failed);
  CHECK_FALSE(theirs.cancelled);
  CHECK_FALSE(theirs.text.has_value());

  const Stage_snapshot ours = fetch_stage(client, root, "a.txt", 2);
  REQUIRE_FALSE(ours.failed);
  REQUIRE(ours.text.has_value());
  CHECK(*ours.text == "ours\n");
}

TEST_CASE("merge M4 a clean repository has no operation state") {
  otter::git::Client client;

  SUBCASE("with commits") {
    const auto root = make_repo("otter_git_merge_m4_clean");
    write_file(root / "a.txt", "hello\n");
    git_ok(root, {"add", "-A"});
    commit_with_date(root, "base", 0);

    const Merge_snapshot snapshot = fetch_merge_state(client, root);
    CHECK_FALSE(snapshot.cancelled);
    CHECK_FALSE(snapshot.no_repo);
    CHECK_FALSE(snapshot.failed);
    REQUIRE(snapshot.state.has_value());
    CHECK_FALSE(snapshot.state->in_merge);
    CHECK_FALSE(snapshot.state->rebasing);
    CHECK_FALSE(snapshot.state->cherry_picking);
    CHECK(snapshot.state->merge_head.empty());
    CHECK(snapshot.state->conflicts.empty());
  }

  SUBCASE("no commits") {
    const auto root = make_repo("otter_git_merge_m4_empty");
    const Merge_snapshot snapshot = fetch_merge_state(client, root);
    CHECK_FALSE(snapshot.no_repo);
    CHECK_FALSE(snapshot.failed);
    REQUIRE(snapshot.state.has_value());
    CHECK_FALSE(snapshot.state->in_merge);
    CHECK_FALSE(snapshot.state->rebasing);
    CHECK_FALSE(snapshot.state->cherry_picking);
    CHECK(snapshot.state->merge_head.empty());
    CHECK(snapshot.state->conflicts.empty());
  }
}

TEST_CASE("merge M5 merge --abort clears the state") {
  const Conflict_repo repo = make_conflict("otter_git_merge_m5");
  otter::git::Client client;

  const Merge_snapshot during = fetch_merge_state(client, repo.root);
  REQUIRE(during.state.has_value());
  REQUIRE(during.state->in_merge);

  git_ok(repo.root, {"merge", "--abort"});

  const Merge_snapshot after = fetch_merge_state(client, repo.root);
  CHECK_FALSE(after.failed);
  REQUIRE(after.state.has_value());
  CHECK_FALSE(after.state->in_merge);
  CHECK_FALSE(after.state->rebasing);
  CHECK_FALSE(after.state->cherry_picking);
  CHECK(after.state->merge_head.empty());
  CHECK(after.state->conflicts.empty());
}

TEST_CASE("merge M6 paths with spaces, UTF-8 and a colon keep their bytes") {
  {
    const std::string rel = "dir with space/文 件.txt";
    const Conflict_repo repo = make_conflict("otter_git_merge_m6_space", rel);
    otter::git::Client client;
    const Merge_snapshot snapshot = fetch_merge_state(client, repo.root);
    REQUIRE_FALSE(snapshot.failed);
    REQUIRE(snapshot.state.has_value());
    REQUIRE(snapshot.state->conflicts.size() == 1);
    CHECK(snapshot.state->conflicts[0].path == rel);
    CHECK(snapshot.state->conflicts[0].code == "UU");

    const Stage_snapshot ours = fetch_stage(client, repo.root, rel, 2);
    REQUIRE_FALSE(ours.failed);
    REQUIRE(ours.text.has_value());
    CHECK(*ours.text == "ours\n");
    const Stage_snapshot theirs = fetch_stage(client, repo.root, rel, 3);
    REQUIRE_FALSE(theirs.failed);
    REQUIRE(theirs.text.has_value());
    CHECK(*theirs.text == "theirs\n");
  }

#ifndef _WIN32
  {
    // The `:stage:path` spec puts the path after the second colon, so a colon
    // inside the path itself must survive. ':' is reserved on NTFS, so the
    // on-disk fixture only runs on POSIX.
    const std::string rel = "a:b.txt";
    const Conflict_repo repo = make_conflict("otter_git_merge_m6_colon", rel);
    otter::git::Client client;
    const Merge_snapshot snapshot = fetch_merge_state(client, repo.root);
    REQUIRE_FALSE(snapshot.failed);
    REQUIRE(snapshot.state.has_value());
    REQUIRE(snapshot.state->conflicts.size() == 1);
    CHECK(snapshot.state->conflicts[0].path == rel);

    const Stage_snapshot ours = fetch_stage(client, repo.root, rel, 2);
    REQUIRE_FALSE(ours.failed);
    REQUIRE(ours.text.has_value());
    CHECK(*ours.text == "ours\n");
  }
#endif
}

TEST_CASE("merge M7 a rebase conflict marks rebasing with no merge head") {
  const auto root = make_rebase_conflict("otter_git_merge_m7");
  otter::git::Client client;

  const Merge_snapshot snapshot = fetch_merge_state(client, root);
  CHECK_FALSE(snapshot.failed);
  REQUIRE(snapshot.state.has_value());
  CHECK_FALSE(snapshot.state->in_merge);
  CHECK(snapshot.state->rebasing);
  CHECK_FALSE(snapshot.state->cherry_picking);
  CHECK(snapshot.state->merge_head.empty());
  REQUIRE(snapshot.state->conflicts.size() == 1);
  CHECK(snapshot.state->conflicts[0].path == "a.txt");
  CHECK(snapshot.state->conflicts[0].code == "UU");
  CHECK(snapshot.state->conflicts[0].has_base);
  CHECK(snapshot.state->conflicts[0].has_ours);
  CHECK(snapshot.state->conflicts[0].has_theirs);

  git_ok(root, {"rebase", "--abort"});

  const Merge_snapshot after = fetch_merge_state(client, root);
  REQUIRE(after.state.has_value());
  CHECK_FALSE(after.state->rebasing);
  CHECK_FALSE(after.state->in_merge);
  CHECK(after.state->conflicts.empty());
}

TEST_CASE("merge M8 unmerged-stage parsing folds stages and rejects garbage") {
  // Three rows for one path fold into one entry with every flag.
  const std::string three =
      stage_record("100644", kOid, "1", "a.txt") +
      stage_record("100644", kH1, "2", "a.txt") +
      stage_record("100644", kH2, "3", "a.txt");
  const auto parsed = otter::git::parse_unmerged_stages(three);
  REQUIRE(parsed.ok());
  REQUIRE(parsed.entries->size() == 1);
  CHECK((*parsed.entries)[0].path == "a.txt");
  CHECK((*parsed.entries)[0].has_base);
  CHECK((*parsed.entries)[0].has_ours);
  CHECK((*parsed.entries)[0].has_theirs);

  // A path may contain tabs, newlines and UTF-8: only the first TAB splits.
  const std::string weird_path = "dir/文\t件\n.txt";
  const auto weird = otter::git::parse_unmerged_stages(
      stage_record("100644", kOid, "2", weird_path));
  REQUIRE(weird.ok());
  REQUIRE(weird.entries->size() == 1);
  CHECK((*weird.entries)[0].path == weird_path);
  CHECK((*weird.entries)[0].has_ours);
  CHECK_FALSE((*weird.entries)[0].has_base);

  // Empty input is an ok, empty list.
  const auto empty = otter::git::parse_unmerged_stages(std::string_view{});
  REQUIRE(empty.ok());
  CHECK(empty.entries->empty());

  // Malformed records are errors, never a silent partial.
  CHECK_FALSE(otter::git::parse_unmerged_stages("100644 oid 1 a.txt").ok());
  CHECK_FALSE(otter::git::parse_unmerged_stages(
                  stage_record("100644", kOid, "4", "a.txt"))
                  .ok());
  CHECK_FALSE(
      otter::git::parse_unmerged_stages(stage_record("100644", kOid, "1", ""))
          .ok());
  CHECK_FALSE(
      otter::git::parse_unmerged_stages("100644 oid\ta.txt").ok());
}

TEST_CASE("merge M9 a non-repository root reports no_repo") {
  const std::filesystem::path dir =
      otter::test::fresh_temp_dir("otter_git_merge_m9");
  std::filesystem::create_directories(dir);
  otter::git::Client client;
  const Merge_snapshot snapshot = fetch_merge_state(client, dir);
  CHECK(snapshot.no_repo);
  CHECK_FALSE(snapshot.failed);
}

TEST_CASE("merge M10 stage requests reject bad arguments synchronously") {
  const auto root = make_repo("otter_git_merge_m10");
  otter::git::Client client;
  for (const auto &[path, stage] :
       std::vector<std::pair<std::string, int>>{
           {"a.txt", 0}, {"a.txt", 4}, {"", 2}, {std::string("a\0b", 3), 2}}) {
    const otter::git::Stage_request request =
        client.request_stage_blob(root, path, stage);
    CHECK(request.id == 0);
    const Stage_snapshot snapshot = settle_stage(request.slot);
    CHECK(snapshot.failed);
    CHECK_FALSE(snapshot.text.has_value());
  }
}

TEST_CASE("merge M11 a cherry-pick conflict marks cherry_picking") {
  const auto root = make_repo("otter_git_merge_m11");
  write_file(root / "a.txt", "base\n");
  git_ok(root, {"add", "-A"});
  commit_with_date(root, "base", 0);
  git_ok(root, {"branch", "-m", "trunk"});
  git_ok(root, {"checkout", "-b", "topic"});
  write_file(root / "a.txt", "topic\n");
  git_ok(root, {"add", "-A"});
  commit_with_date(root, "topic", 1);
  const std::string topic = head_oid(root);
  git_ok(root, {"checkout", "trunk"});
  write_file(root / "a.txt", "trunk\n");
  git_ok(root, {"add", "-A"});
  commit_with_date(root, "trunk", 2);

  const auto pick = run_identity(root, {"cherry-pick", topic}, 3);
  REQUIRE(pick.exit_code == 1);
  otter::git::Client client;
  const Merge_snapshot snapshot = fetch_merge_state(client, root);
  REQUIRE(snapshot.state.has_value());
  CHECK(snapshot.state->cherry_picking);
  CHECK_FALSE(snapshot.state->in_merge);
  CHECK(snapshot.state->merge_head.empty());
  REQUIRE(snapshot.state->conflicts.size() == 1);
  CHECK(snapshot.state->conflicts[0].path == "a.txt");
  git_ok(root, {"cherry-pick", "--abort"});
}

TEST_CASE("merge M12 a revert conflict lists its file") {
  const auto root = make_repo("otter_git_merge_m12");
  write_file(root / "a.txt", "a\n");
  git_ok(root, {"add", "-A"});
  commit_with_date(root, "one", 0);
  write_file(root / "a.txt", "b\n");
  git_ok(root, {"add", "-A"});
  commit_with_date(root, "two", 1);
  const std::string second = head_oid(root);
  write_file(root / "a.txt", "c\n");
  git_ok(root, {"add", "-A"});
  commit_with_date(root, "three", 2);

  const auto revert = run_identity(root, {"revert", "--no-edit", second}, 3);
  REQUIRE(revert.exit_code == 1);
  otter::git::Client client;
  const Merge_snapshot snapshot = fetch_merge_state(client, root);
  REQUIRE(snapshot.state.has_value());
  CHECK(snapshot.state->reverting);
  CHECK_FALSE(snapshot.state->in_merge);
  REQUIRE(snapshot.state->conflicts.size() == 1);
  CHECK(snapshot.state->conflicts[0].path == "a.txt");
  git_ok(root, {"revert", "--abort"});
}

namespace {

using otter::git::Branch_entry;
using otter::git::Git_request;
using otter::git::Git_slot;
using otter::git::Remote_entry;
using otter::git::Stash_entry;
using otter::git::Tag_entry;

// One branch record exactly as the format emits it: five NUL-separated
// fields and a newline. An empty upstream leaves a NUL between the HEAD and
// oid fields. The default oid keeps the four-argument calls valid.
std::string branch_record(std::string_view refname, std::string_view short_name,
                          std::string_view head, std::string_view upstream,
                          std::string_view oid =
                              "0123456789abcdef0123456789abcdef01234567") {
  std::string out;
  out.append(refname);
  out.push_back('\0');
  out.append(short_name);
  out.push_back('\0');
  out.append(head);
  out.push_back('\0');
  out.append(upstream);
  out.push_back('\0');
  out.append(oid);
  out.push_back('\n');
  return out;
}

std::string remote_line(std::string_view name, std::string_view url,
                        std::string_view role) {
  std::string out;
  out.append(name);
  out.push_back('\t');
  out.append(url);
  out.append(" (");
  out.append(role);
  out.append(")\n");
  return out;
}

std::string stash_record(std::string_view ref, std::string_view message,
                         std::string_view date) {
  std::string out;
  out.append(ref);
  out.push_back('\0');
  out.append(message);
  out.push_back('\0');
  out.append(date);
  out.push_back('\0');
  return out;
}

std::string tag_record(std::string_view name, std::string_view short_oid) {
  std::string out;
  out.append(name);
  out.push_back('\0');
  out.append(short_oid);
  out.push_back('\n');
  return out;
}

std::string read_text(const std::filesystem::path &path) {
  std::ifstream in(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in),
                     std::istreambuf_iterator<char>());
}

std::string current_branch(const std::filesystem::path &root) {
  const auto result = otter::git::run(root, {"symbolic-ref", "--short", "HEAD"},
                                      otter::git::k_status_timeout);
  return result.ok() ? chomp(result.out) : std::string{};
}

// The symbolic ref names the branch git created, so the tests never assume
// "master" or "main".
std::string default_branch(const std::filesystem::path &root) {
  const auto result = otter::git::run(root, {"symbolic-ref", "--short", "HEAD"},
                                      otter::git::k_status_timeout);
  REQUIRE(result.ok());
  return chomp(result.out);
}

// A network-free remote: update-ref creates the remote-tracking ref a fetch
// would have written, and set-upstream links the local branch to it.
void add_fake_remote(const std::filesystem::path &root,
                     const std::string &name = "origin") {
  const std::string base = default_branch(root);
  git_ok(root, {"remote", "add", name, "https://example.com/" + name + ".git"});
  git_ok(root, {"update-ref", "refs/remotes/" + name + "/" + base, "HEAD"});
  git_ok(root, {"branch", "--set-upstream-to=" + name + "/" + base, base});
}

std::filesystem::path make_commit_repo(const std::string &name,
                                       std::string_view content = "base\n") {
  const auto root = make_repo(name);
  write_file(root / "a.txt", content);
  git_ok(root, {"add", "-A"});
  commit_with_date(root, "base", 0);
  return root;
}

// A bare origin plus two working clones. `first` seeds the branch and pushes
// it; `second` starts from the same tip. Both track origin/main, so a
// fetch/pull/push with an empty remote uses the default.
struct Network_repo {
  std::filesystem::path base;
  std::filesystem::path bare;
  std::filesystem::path first;
  std::filesystem::path second;
};

Network_repo make_network_repo(const std::string &name) {
  Network_repo repo;
  repo.base = otter::test::fresh_temp_dir(name);
  std::filesystem::create_directories(repo.base);
  repo.bare = repo.base / "remote.git";
  repo.first = repo.base / "first";
  repo.second = repo.base / "second";
  REQUIRE(otter::git::run(repo.base,
                          {"init", "--bare", "-q", "-b", "main",
                           otter::platform::path_to_utf8(repo.bare)},
                          otter::git::k_local_timeout)
              .ok());
  REQUIRE(otter::git::run(repo.base,
                          {"clone", "-q", otter::platform::path_to_utf8(repo.bare),
                           otter::platform::path_to_utf8(repo.first)},
                          otter::git::k_local_timeout)
              .ok());
  write_file(repo.first / "a.txt", "base\n");
  git_ok(repo.first, {"add", "-A"});
  commit_with_date(repo.first, "base", 0);
  git_ok(repo.first, {"push", "-q", "-u", "origin", "main"});
  REQUIRE(otter::git::run(repo.base,
                          {"clone", "-q", otter::platform::path_to_utf8(repo.bare),
                           otter::platform::path_to_utf8(repo.second)},
                          otter::git::k_local_timeout)
              .ok());
  // A kernel pull that merges needs a repo-local identity (CI has no global
  // gitconfig); pin autocrlf so merge checkouts are byte-stable.
  for (const auto &work : {repo.first, repo.second}) {
    git_ok(work, {"config", "user.name", "otter"});
    git_ok(work, {"config", "user.email", "otter@test"});
    git_ok(work, {"config", "core.autocrlf", "false"});
  }
  return repo;
}

std::string rev_parse(const std::filesystem::path &root,
                      const std::string &ref) {
  return chomp(git_ok(root, {"rev-parse", ref}).out);
}

const Branch_entry *find_branch(const std::vector<Branch_entry> &branches,
                                std::string_view short_name) {
  for (const Branch_entry &branch : branches) {
    if (std::string_view(branch.short_name) == short_name)
      return &branch;
  }
  return nullptr;
}

const Stash_entry *find_stash(const std::vector<Stash_entry> &stashes,
                              std::string_view ref) {
  for (const Stash_entry &stash : stashes) {
    if (std::string_view(stash.ref) == ref)
      return &stash;
  }
  return nullptr;
}

struct Branch_snapshot {
  bool cancelled = false;
  bool no_repo = false;
  bool failed = false;
  std::string error;
  std::optional<std::vector<Branch_entry>> entries;
};

Branch_snapshot
settle_branches(const std::shared_ptr<otter::git::Branch_slot> &slot) {
  REQUIRE(wait_slot(slot));
  std::lock_guard lock(slot->mutex);
  Branch_snapshot snapshot;
  snapshot.cancelled = slot->cancelled;
  snapshot.no_repo = slot->no_repo;
  snapshot.failed = slot->failed;
  snapshot.error = slot->error;
  snapshot.entries = slot->entries;
  return snapshot;
}

struct Remote_snapshot {
  bool cancelled = false;
  bool no_repo = false;
  bool failed = false;
  std::string error;
  std::optional<std::vector<Remote_entry>> entries;
};

Remote_snapshot
settle_remotes(const std::shared_ptr<otter::git::Remote_slot> &slot) {
  REQUIRE(wait_slot(slot));
  std::lock_guard lock(slot->mutex);
  Remote_snapshot snapshot;
  snapshot.cancelled = slot->cancelled;
  snapshot.no_repo = slot->no_repo;
  snapshot.failed = slot->failed;
  snapshot.error = slot->error;
  snapshot.entries = slot->entries;
  return snapshot;
}

struct Stash_snapshot {
  bool cancelled = false;
  bool no_repo = false;
  bool failed = false;
  std::string error;
  std::optional<std::vector<Stash_entry>> entries;
};

Stash_snapshot
settle_stashes(const std::shared_ptr<otter::git::Stash_slot> &slot) {
  REQUIRE(wait_slot(slot));
  std::lock_guard lock(slot->mutex);
  Stash_snapshot snapshot;
  snapshot.cancelled = slot->cancelled;
  snapshot.no_repo = slot->no_repo;
  snapshot.failed = slot->failed;
  snapshot.error = slot->error;
  snapshot.entries = slot->entries;
  return snapshot;
}

struct Tag_snapshot {
  bool cancelled = false;
  bool no_repo = false;
  bool failed = false;
  std::string error;
  std::optional<std::vector<Tag_entry>> entries;
};

Tag_snapshot settle_tags(const std::shared_ptr<otter::git::Tag_slot> &slot) {
  REQUIRE(wait_slot(slot));
  std::lock_guard lock(slot->mutex);
  Tag_snapshot snapshot;
  snapshot.cancelled = slot->cancelled;
  snapshot.no_repo = slot->no_repo;
  snapshot.failed = slot->failed;
  snapshot.error = slot->error;
  snapshot.entries = slot->entries;
  return snapshot;
}

struct Stash_patch_snapshot {
  bool cancelled = false;
  bool no_repo = false;
  bool failed = false;
  std::string error;
  std::optional<std::string> patch;
};

Stash_patch_snapshot
settle_stash_patch(const std::shared_ptr<otter::git::Stash_patch_slot> &slot) {
  REQUIRE(wait_slot(slot));
  std::lock_guard lock(slot->mutex);
  Stash_patch_snapshot snapshot;
  snapshot.cancelled = slot->cancelled;
  snapshot.no_repo = slot->no_repo;
  snapshot.failed = slot->failed;
  snapshot.error = slot->error;
  snapshot.patch = slot->patch;
  return snapshot;
}

struct Git_snapshot {
  bool cancelled = false;
  bool no_repo = false;
  bool failed = false;
  std::string error;
  std::string out;
  std::string err;
  int exit_code = -1;
  bool timed_out = false;
};

Git_snapshot settle_git(const std::shared_ptr<Git_slot> &slot) {
  REQUIRE(wait_slot(slot));
  std::lock_guard lock(slot->mutex);
  Git_snapshot snapshot;
  snapshot.cancelled = slot->cancelled;
  snapshot.no_repo = slot->no_repo;
  snapshot.failed = slot->failed;
  snapshot.error = slot->error;
  snapshot.out = slot->out;
  snapshot.err = slot->err;
  snapshot.exit_code = slot->exit_code;
  snapshot.timed_out = slot->timed_out;
  return snapshot;
}

} // namespace

TEST_CASE("refs P1 parses five-field branch records and skips pseudo rows") {
  const std::string raw =
      branch_record("refs/heads/feature", "feature", " ", "",
                    "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa") +
      branch_record("refs/heads/main", "main", "*", "origin/main",
                    "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb") +
      branch_record("(HEAD detached at abc1234)",
                    "(HEAD detached at abc1234)", "*", "") +
      branch_record("refs/remotes/origin/HEAD", "origin", " ", "") +
      branch_record("refs/remotes/origin/main", "origin/main", " ", "");
  const auto result = otter::git::parse_branches(raw);
  REQUIRE(result.ok());
  REQUIRE(result.entries->size() == 3);
  const auto &branches = *result.entries;

  const Branch_entry *feature = find_branch(branches, "feature");
  REQUIRE(feature != nullptr);
  CHECK(feature->name == "refs/heads/feature");
  CHECK_FALSE(feature->is_head);
  CHECK(feature->upstream.empty());
  CHECK(feature->oid == "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
  CHECK_FALSE(feature->is_remote);

  const Branch_entry *main = find_branch(branches, "main");
  REQUIRE(main != nullptr);
  CHECK(main->name == "refs/heads/main");
  CHECK(main->is_head);
  CHECK(main->upstream == "origin/main");
  CHECK(main->oid == "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb");
  CHECK_FALSE(main->is_remote);

  const Branch_entry *remote = find_branch(branches, "origin/main");
  REQUIRE(remote != nullptr);
  CHECK(remote->name == "refs/remotes/origin/main");
  CHECK_FALSE(remote->is_head);
  CHECK(remote->is_remote);

  // The detached pseudo row and the remote HEAD symref are skipped.
  CHECK(find_branch(branches, "origin") == nullptr);
  int heads = 0;
  for (const Branch_entry &branch : branches)
    heads += branch.is_head ? 1 : 0;
  CHECK(heads == 1);

  // CRLF framing is stripped before the fields are split.
  std::string crlf = branch_record("refs/heads/main", "main", "*", "");
  crlf.pop_back();
  crlf.append("\r\n");
  const auto parsed_crlf = otter::git::parse_branches(crlf);
  REQUIRE(parsed_crlf.ok());
  REQUIRE(parsed_crlf.entries->size() == 1);
  CHECK((*parsed_crlf.entries)[0].short_name == "main");
}

TEST_CASE("refs P2 dedupes remotes with fetch precedence and rejects garbage") {
  const std::string raw =
      remote_line("origin", "https://example.com/repo.git", "fetch") +
      remote_line("origin", "git@example.com:repo.git", "push") +
      remote_line("upstream", "git@example.com:push.git", "push") +
      remote_line("upstream", "https://example.com/fetch.git", "fetch");
  const auto result = otter::git::parse_remotes(raw);
  REQUIRE(result.ok());
  REQUIRE(result.entries->size() == 2);
  CHECK((*result.entries)[0].name == "origin");
  CHECK((*result.entries)[0].fetch_url == "https://example.com/repo.git");
  CHECK((*result.entries)[1].name == "upstream");
  // The push line came first here; the fetch URL still wins.
  CHECK((*result.entries)[1].fetch_url == "https://example.com/fetch.git");

  const auto no_tab =
      otter::git::parse_remotes("origin https://example.com/repo.git (fetch)\n");
  CHECK_FALSE(no_tab.ok());
  CHECK(no_tab.error.rfind("remote:", 0) == 0);

  const auto no_role = otter::git::parse_remotes("origin\thttps://example.com\n");
  CHECK_FALSE(no_role.ok());
  CHECK(no_role.error.rfind("remote:", 0) == 0);
}

TEST_CASE("refs P3 parses stash groups of three and rejects a bad arity") {
  const std::string raw =
      stash_record("stash@{0}", "On main: WIP", "2026-12-09 06:21:12 +0800") +
      stash_record("stash@{1}", "", "");
  const auto result = otter::git::parse_stashes(raw);
  REQUIRE(result.ok());
  REQUIRE(result.entries->size() == 2);
  CHECK((*result.entries)[0].ref == "stash@{0}");
  CHECK((*result.entries)[0].message == "On main: WIP");
  CHECK((*result.entries)[0].date == "2026-12-09 06:21:12 +0800");
  CHECK((*result.entries)[1].ref == "stash@{1}");
  CHECK((*result.entries)[1].message.empty());
  CHECK((*result.entries)[1].date.empty());

  std::string two_fields;
  two_fields.append("stash@{0}");
  two_fields.push_back('\0');
  two_fields.append("msg");
  two_fields.push_back('\0');
  const auto two = otter::git::parse_stashes(two_fields);
  CHECK_FALSE(two.ok());
  CHECK(two.error.rfind("stash:", 0) == 0);

  std::string bad_ref;
  bad_ref.append("not-a-stash");
  bad_ref.push_back('\0');
  bad_ref.append("msg");
  bad_ref.push_back('\0');
  bad_ref.append("date");
  bad_ref.push_back('\0');
  const auto bad = otter::git::parse_stashes(bad_ref);
  CHECK_FALSE(bad.ok());
  CHECK(bad.error.rfind("stash:", 0) == 0);
}

TEST_CASE("refs P4 parses two-field tag records and rejects a bad arity") {
  const std::string raw = tag_record("v1.0", "abc1234") +
                          tag_record("release/2.0", "def5678");
  const auto result = otter::git::parse_tags(raw);
  REQUIRE(result.ok());
  REQUIRE(result.entries->size() == 2);
  CHECK((*result.entries)[0].name == "v1.0");
  CHECK((*result.entries)[0].short_oid == "abc1234");
  CHECK((*result.entries)[1].name == "release/2.0");
  CHECK((*result.entries)[1].short_oid == "def5678");

  // CRLF framing is stripped before the fields are split.
  std::string crlf = tag_record("v1.0", "abc1234");
  crlf.pop_back();
  crlf.append("\r\n");
  const auto parsed_crlf = otter::git::parse_tags(crlf);
  REQUIRE(parsed_crlf.ok());
  REQUIRE(parsed_crlf.entries->size() == 1);
  CHECK((*parsed_crlf.entries)[0].name == "v1.0");

  std::string three;
  three.append("v1.0");
  three.push_back('\0');
  three.append("abc1234");
  three.push_back('\0');
  three.append("extra");
  three.push_back('\n');
  const auto bad = otter::git::parse_tags(three);
  CHECK_FALSE(bad.ok());
  CHECK(bad.error.rfind("tag:", 0) == 0);
}

TEST_CASE("refs P5 empty input is an empty list and wrong arity is an error") {
  const auto branches = otter::git::parse_branches("");
  REQUIRE(branches.ok());
  CHECK(branches.entries->empty());
  const auto remotes = otter::git::parse_remotes("");
  REQUIRE(remotes.ok());
  CHECK(remotes.entries->empty());
  const auto stashes = otter::git::parse_stashes("");
  REQUIRE(stashes.ok());
  CHECK(stashes.entries->empty());
  const auto tags = otter::git::parse_tags("");
  REQUIRE(tags.ok());
  CHECK(tags.entries->empty());

  std::string four_fields;
  four_fields.append("refs/heads/main");
  four_fields.push_back('\0');
  four_fields.append("main");
  four_fields.push_back('\0');
  four_fields.append("*");
  four_fields.push_back('\0');
  four_fields.append("origin/main");
  four_fields.push_back('\n');
  const auto short_branch = otter::git::parse_branches(four_fields);
  CHECK_FALSE(short_branch.ok());
  CHECK(short_branch.error.rfind("branch:", 0) == 0);

  std::string six_fields =
      branch_record("refs/heads/main", "main", "*", "origin/main");
  six_fields.pop_back();
  six_fields.push_back('\0');
  six_fields.append("extra");
  six_fields.push_back('\n');
  const auto long_branch = otter::git::parse_branches(six_fields);
  CHECK_FALSE(long_branch.ok());
  CHECK(long_branch.error.rfind("branch:", 0) == 0);
}

TEST_CASE("refs L1 lists local, remote and upstream branches with one head") {
  const auto root = make_commit_repo("otter_git_refs_l1");
  git_ok(root, {"branch", "feature"});
  add_fake_remote(root);
  const std::string base = default_branch(root);
  // The remote HEAD symref is a listing, never a branch row.
  git_ok(root, {"symbolic-ref", "refs/remotes/origin/HEAD",
                "refs/remotes/origin/" + base});

  otter::git::Client client;
  const Branch_snapshot snapshot =
      settle_branches(client.request_branches(root).slot);
  REQUIRE(snapshot.entries.has_value());
  CHECK_FALSE(snapshot.failed);
  CHECK_FALSE(snapshot.no_repo);
  CHECK_FALSE(snapshot.cancelled);
  const auto &branches = *snapshot.entries;

  const Branch_entry *head = nullptr;
  int heads = 0;
  for (const Branch_entry &branch : branches) {
    if (branch.is_head) {
      ++heads;
      head = &branch;
    }
  }
  CHECK(heads == 1);
  REQUIRE(head != nullptr);
  CHECK(head->short_name == base);
  CHECK(head->upstream == "origin/" + base);
  CHECK(head->oid == chomp(git_ok(root, {"rev-parse", "HEAD"}).out));
  CHECK_FALSE(head->is_remote);

  const Branch_entry *feature = find_branch(branches, "feature");
  REQUIRE(feature != nullptr);
  CHECK(feature->upstream.empty());
  CHECK(feature->oid ==
        chomp(git_ok(root, {"rev-parse", "refs/heads/feature"}).out));
  CHECK_FALSE(feature->is_remote);
  CHECK_FALSE(feature->is_head);

  const Branch_entry *remote = find_branch(branches, "origin/" + base);
  REQUIRE(remote != nullptr);
  CHECK(remote->is_remote);
  CHECK(remote->name == "refs/remotes/origin/" + base);
  CHECK(find_branch(branches, "origin") == nullptr);
}

TEST_CASE("refs L2 an unborn repository is an ok empty list") {
  const auto root = make_repo("otter_git_refs_l2");
  otter::git::Client client;

  const Branch_snapshot branches =
      settle_branches(client.request_branches(root).slot);
  REQUIRE(branches.entries.has_value());
  CHECK(branches.entries->empty());
  CHECK_FALSE(branches.failed);
  CHECK_FALSE(branches.no_repo);

  const Remote_snapshot remotes =
      settle_remotes(client.request_remotes(root).slot);
  REQUIRE(remotes.entries.has_value());
  CHECK(remotes.entries->empty());
  CHECK_FALSE(remotes.failed);

  const Stash_snapshot stashes =
      settle_stashes(client.request_stashes(root).slot);
  REQUIRE(stashes.entries.has_value());
  CHECK(stashes.entries->empty());
  CHECK_FALSE(stashes.failed);

  const Tag_snapshot tags = settle_tags(client.request_tags(root).slot);
  REQUIRE(tags.entries.has_value());
  CHECK(tags.entries->empty());
  CHECK_FALSE(tags.failed);
}

TEST_CASE("refs L3 a detached head lists no pseudo branch and no head row") {
  const auto root = make_commit_repo("otter_git_refs_l3");
  const std::string base = default_branch(root);
  git_ok(root, {"checkout", "--detach", "HEAD"});

  otter::git::Client client;
  const Branch_snapshot snapshot =
      settle_branches(client.request_branches(root).slot);
  REQUIRE(snapshot.entries.has_value());
  CHECK_FALSE(snapshot.failed);
  for (const Branch_entry &branch : *snapshot.entries) {
    CHECK(branch.name.rfind("refs/", 0) == 0);
    CHECK_FALSE(branch.is_head);
  }
  const Branch_entry *base_branch = find_branch(*snapshot.entries, base);
  REQUIRE(base_branch != nullptr);
  CHECK_FALSE(base_branch->is_head);
}

TEST_CASE("refs L4 a non-repository root reports no_repo for every list") {
  const auto dir = otter::test::fresh_temp_dir("otter_git_refs_l4");
  std::filesystem::create_directories(dir);
  otter::git::Client client;

  const Branch_snapshot branches =
      settle_branches(client.request_branches(dir).slot);
  CHECK(branches.no_repo);
  CHECK_FALSE(branches.failed);
  CHECK_FALSE(branches.cancelled);

  const Remote_snapshot remotes =
      settle_remotes(client.request_remotes(dir).slot);
  CHECK(remotes.no_repo);
  CHECK_FALSE(remotes.failed);

  const Stash_snapshot stashes =
      settle_stashes(client.request_stashes(dir).slot);
  CHECK(stashes.no_repo);
  CHECK_FALSE(stashes.failed);

  const Tag_snapshot tags = settle_tags(client.request_tags(dir).slot);
  CHECK(tags.no_repo);
  CHECK_FALSE(tags.failed);
}

TEST_CASE("write W1 checkout switches on success and reports an exit-1 pathspec") {
  const auto root = make_commit_repo("otter_git_write_w1");
  git_ok(root, {"branch", "feature"});
  otter::git::Client client;

  const Git_snapshot switched =
      settle_git(client.request_checkout(root, "feature").slot);
  CHECK(switched.exit_code == 0);
  CHECK_FALSE(switched.failed);
  CHECK_FALSE(switched.no_repo);
  CHECK(current_branch(root) == "feature");

  const Git_snapshot missing =
      settle_git(client.request_checkout(root, "does-not-exist").slot);
  CHECK(missing.failed);
  CHECK_FALSE(missing.no_repo);
  CHECK(missing.exit_code == 1);
  CHECK(missing.error.find("did not match") != std::string::npos);
}

TEST_CASE("write W2 checkout refuses a branch used by another worktree") {
  const auto root = make_commit_repo("otter_git_write_w2");
  git_ok(root, {"branch", "feature"});
  const std::filesystem::path parent =
      otter::test::fresh_temp_dir("otter_git_write_w2_wt");
  std::filesystem::create_directories(parent);
  const std::filesystem::path worktree = parent / "linked";
  git_ok(root, {"worktree", "add", otter::platform::path_to_utf8(worktree), "feature"});

  otter::git::Client client;
  const Git_snapshot snapshot =
      settle_git(client.request_checkout(root, "feature").slot);
  CHECK(snapshot.failed);
  CHECK_FALSE(snapshot.no_repo);
  CHECK(snapshot.exit_code == 128);
  // Wording differs across git versions; both known variants say "already".
  CHECK(snapshot.error.find("already") != std::string::npos);

  git_ok(root, {"worktree", "remove", "--force", otter::platform::path_to_utf8(worktree)});
}

TEST_CASE("write W3 branch create, rename and -d vs -D on an unmerged branch") {
  const auto root = make_commit_repo("otter_git_write_w3");
  const std::string base = default_branch(root);
  otter::git::Client client;

  // create checks out the new branch; a commit there makes it unmerged.
  const Git_snapshot created =
      settle_git(client.request_branch_create(root, "feature").slot);
  CHECK_FALSE(created.failed);
  CHECK(created.exit_code == 0);
  CHECK(current_branch(root) == "feature");
  write_file(root / "feature.txt", "work\n");
  git_ok(root, {"add", "-A"});
  commit_with_date(root, "feature work", 1);
  git_ok(root, {"checkout", base});

  const Git_snapshot refuse =
      settle_git(client.request_branch_delete(root, "feature", false).slot);
  CHECK(refuse.failed);
  CHECK(refuse.exit_code == 1);
  CHECK(refuse.error.find("not fully merged") != std::string::npos);

  const Git_snapshot forced =
      settle_git(client.request_branch_delete(root, "feature", true).slot);
  CHECK_FALSE(forced.failed);
  CHECK(forced.exit_code == 0);

  const Git_snapshot topic =
      settle_git(client.request_branch_create(root, "topic").slot);
  CHECK_FALSE(topic.failed);
  CHECK(current_branch(root) == "topic");
  const Git_snapshot renamed =
      settle_git(client.request_branch_rename(root, "topic", "topic2").slot);
  CHECK_FALSE(renamed.failed);
  CHECK(current_branch(root) == "topic2");

  const Branch_snapshot branches =
      settle_branches(client.request_branches(root).slot);
  REQUIRE(branches.entries.has_value());
  CHECK(find_branch(*branches.entries, "feature") == nullptr);
  CHECK(find_branch(*branches.entries, "topic") == nullptr);
  CHECK(find_branch(*branches.entries, "topic2") != nullptr);
}

TEST_CASE("write W4 remote add, set-url push, fetch precedence and remove") {
  const auto root = make_commit_repo("otter_git_write_w4");
  otter::git::Client client;

  const Git_snapshot added = settle_git(
      client.request_remote_add(root, "origin", "https://example.com/repo.git")
          .slot);
  CHECK_FALSE(added.failed);
  CHECK(added.exit_code == 0);

  git_ok(root,
         {"remote", "set-url", "--push", "origin", "git@example.com:push.git"});
  const Remote_snapshot remotes =
      settle_remotes(client.request_remotes(root).slot);
  REQUIRE(remotes.entries.has_value());
  REQUIRE(remotes.entries->size() == 1);
  CHECK((*remotes.entries)[0].name == "origin");
  CHECK((*remotes.entries)[0].fetch_url == "https://example.com/repo.git");

  const Git_snapshot removed =
      settle_git(client.request_remote_remove(root, "origin").slot);
  CHECK_FALSE(removed.failed);
  CHECK(removed.exit_code == 0);
  const Remote_snapshot empty =
      settle_remotes(client.request_remotes(root).slot);
  REQUIRE(empty.entries.has_value());
  CHECK(empty.entries->empty());

  const Git_snapshot missing =
      settle_git(client.request_remote_remove(root, "origin").slot);
  CHECK(missing.failed);
  CHECK(missing.exit_code == 2);
  CHECK(missing.error.find("No such remote") != std::string::npos);
}

TEST_CASE("write W5 stash push, apply keeps, drop removes and pop restores") {
  const auto root = make_commit_repo("otter_git_write_w5");
  // Worktree content comparisons below assume LF bytes (Git for Windows
  // defaults to autocrlf=true).
  git_ok(root, {"config", "core.autocrlf", "false"});
  otter::git::Client client;

  write_file(root / "a.txt", "changed\n");
  const Git_snapshot pushed =
      settle_git(client.request_stash_push(root, "WIP one").slot);
  CHECK_FALSE(pushed.failed);
  CHECK(pushed.exit_code == 0);

  Stash_snapshot stashes = settle_stashes(client.request_stashes(root).slot);
  REQUIRE(stashes.entries.has_value());
  REQUIRE(stashes.entries->size() == 1);
  CHECK((*stashes.entries)[0].ref == "stash@{0}");
  CHECK((*stashes.entries)[0].message.find("WIP one") != std::string::npos);

  // apply restores the worktree and keeps the entry.
  const Git_snapshot applied =
      settle_git(client.request_stash_apply(root, 0).slot);
  CHECK_FALSE(applied.failed);
  CHECK(read_text(root / "a.txt") == "changed\n");
  stashes = settle_stashes(client.request_stashes(root).slot);
  REQUIRE(stashes.entries.has_value());
  CHECK(stashes.entries->size() == 1);

  // drop removes it.
  const Git_snapshot dropped =
      settle_git(client.request_stash_drop(root, 0).slot);
  CHECK_FALSE(dropped.failed);
  stashes = settle_stashes(client.request_stashes(root).slot);
  REQUIRE(stashes.entries.has_value());
  CHECK(stashes.entries->empty());

  // push + pop restores the worktree and empties the stack.
  write_file(root / "a.txt", "base\n");
  write_file(root / "a.txt", "restored\n");
  const Git_snapshot again =
      settle_git(client.request_stash_push(root, "TEMP").slot);
  CHECK_FALSE(again.failed);
  const Git_snapshot popped =
      settle_git(client.request_stash_pop(root, 0).slot);
  CHECK_FALSE(popped.failed);
  CHECK(read_text(root / "a.txt") == "restored\n");
  stashes = settle_stashes(client.request_stashes(root).slot);
  REQUIRE(stashes.entries.has_value());
  CHECK(stashes.entries->empty());

  // Two pushes produce refs 0 and 1.
  write_file(root / "a.txt", "first\n");
  CHECK_FALSE(
      settle_git(client.request_stash_push(root, "first").slot).failed);
  write_file(root / "a.txt", "second\n");
  CHECK_FALSE(
      settle_git(client.request_stash_push(root, "second").slot).failed);
  stashes = settle_stashes(client.request_stashes(root).slot);
  REQUIRE(stashes.entries.has_value());
  REQUIRE(stashes.entries->size() == 2);
  REQUIRE(find_stash(*stashes.entries, "stash@{0}") != nullptr);
  REQUIRE(find_stash(*stashes.entries, "stash@{1}") != nullptr);
}

TEST_CASE("write W6 reset moves HEAD softly, hard discards and bad oids "
          "refuse") {
  const auto root = make_commit_repo("otter_git_write_w6");
  git_ok(root, {"config", "core.autocrlf", "false"});
  const std::string base = chomp(git_ok(root, {"rev-parse", "HEAD"}).out);
  write_file(root / "b.txt", "second\n");
  git_ok(root, {"add", "-A"});
  commit_with_date(root, "second", 1);
  REQUIRE(chomp(git_ok(root, {"rev-parse", "HEAD"}).out) != base);
  write_file(root / "a.txt", "dirty\n");
  otter::git::Client client;

  // Soft: HEAD moves, the worktree and the index keep every byte.
  const Git_snapshot soft =
      settle_git(client.request_reset(root, base, false).slot);
  CHECK_FALSE(soft.failed);
  CHECK_FALSE(soft.no_repo);
  CHECK(soft.exit_code == 0);
  CHECK(chomp(git_ok(root, {"rev-parse", "HEAD"}).out) == base);
  CHECK(read_text(root / "a.txt") == "dirty\n");
  CHECK(read_text(root / "b.txt") == "second\n");

  // Hard: HEAD, the index and the worktree all go back to `base`.
  const Git_snapshot hard =
      settle_git(client.request_reset(root, base, true).slot);
  CHECK_FALSE(hard.failed);
  CHECK(hard.exit_code == 0);
  CHECK(chomp(git_ok(root, {"rev-parse", "HEAD"}).out) == base);
  CHECK(read_text(root / "a.txt") == "base\n");
  CHECK_FALSE(std::filesystem::exists(root / "b.txt"));

  // Everything that is not 4..64 hex is refused before a process starts.
  const std::vector<std::string> bad = {"HEAD", "main", "-p", "abc",
                                        std::string(65, 'a')};
  for (const std::string &oid : bad) {
    const otter::git::Git_request request =
        client.request_reset(root, oid, false);
    CHECK(request.id == 0);
    REQUIRE(request.slot != nullptr);
    const Git_snapshot snapshot = settle_git(request.slot);
    CHECK(snapshot.failed);
    CHECK(snapshot.error == "invalid reset target");
    CHECK_FALSE(snapshot.no_repo);
  }

  const auto dir = otter::test::fresh_temp_dir("otter_git_write_w6_nonrepo");
  std::filesystem::create_directories(dir);
  const Git_snapshot outside =
      settle_git(client.request_reset(dir, base, false).slot);
  CHECK(outside.no_repo);
  CHECK_FALSE(outside.failed);
}

TEST_CASE("stash patch S1 a stashed change reads back as raw patch text") {
  const auto root = make_commit_repo("otter_git_stash_patch_s1");
  write_file(root / "a.txt", "stashed line\n");
  git_ok(root, {"stash", "push", "-m", "S1"});

  otter::git::Client client;
  const Stash_patch_snapshot snapshot =
      settle_stash_patch(client.request_stash_patch(root, "stash@{0}").slot);
  CHECK_FALSE(snapshot.failed);
  CHECK_FALSE(snapshot.no_repo);
  CHECK_FALSE(snapshot.cancelled);
  REQUIRE(snapshot.patch.has_value());
  CHECK(snapshot.patch->find("@@") != std::string::npos);
  CHECK(snapshot.patch->find("stashed line") != std::string::npos);
}

TEST_CASE("stash patch S2 a malformed ref settles failed with id zero") {
  const auto root = make_commit_repo("otter_git_stash_patch_s2");
  otter::git::Client client;
  const std::vector<std::string> bad = {"HEAD",      "stash@{0",
                                        "stash@{}",  "stash@{0}x",
                                        "stash@{ 0}", "-p"};
  for (const std::string &ref : bad) {
    const otter::git::Stash_patch_request request =
        client.request_stash_patch(root, ref);
    CHECK(request.id == 0);
    REQUIRE(request.slot != nullptr);
    const Stash_patch_snapshot snapshot = settle_stash_patch(request.slot);
    CHECK(snapshot.failed);
    CHECK_FALSE(snapshot.no_repo);
    CHECK_FALSE(snapshot.cancelled);
    CHECK(snapshot.error == "invalid stash reference");
    CHECK_FALSE(snapshot.patch.has_value());
  }
}

TEST_CASE("stash patch S3 a missing stash is a failure, not a no-repo") {
  const auto root = make_commit_repo("otter_git_stash_patch_s3");
  otter::git::Client client;
  const Stash_patch_snapshot snapshot =
      settle_stash_patch(client.request_stash_patch(root, "stash@{0}").slot);
  CHECK(snapshot.failed);
  CHECK_FALSE(snapshot.no_repo);
  CHECK_FALSE(snapshot.cancelled);
  CHECK_FALSE(snapshot.error.empty());
  CHECK_FALSE(snapshot.patch.has_value());
}

TEST_CASE("stash patch S4 a non-repository root reports no_repo") {
  const auto dir = otter::test::fresh_temp_dir("otter_git_stash_patch_s4");
  std::filesystem::create_directories(dir);
  otter::git::Client client;
  const Stash_patch_snapshot snapshot =
      settle_stash_patch(client.request_stash_patch(dir, "stash@{0}").slot);
  CHECK(snapshot.no_repo);
  CHECK_FALSE(snapshot.failed);
  CHECK_FALSE(snapshot.cancelled);
  CHECK_FALSE(snapshot.patch.has_value());
}

TEST_CASE("stash patch S5 a truncated capture fails") {
  const auto root = make_commit_repo("otter_git_stash_patch_s5");
  // Distinct-enough content above the runner's 8 MiB capture cap: the stored
  // prefix would cut a hunk in half, so the read must fail instead of
  // handing back a partial patch.
  std::string big;
  big.reserve(9 * 1024 * 1024 + 64);
  for (int i = 0; i < 3'000'000; ++i)
    big += "line\n";
  write_file(root / "a.txt", big);
  git_ok(root, {"stash", "push", "-m", "big"});

  otter::git::Client client;
  const Stash_patch_snapshot snapshot =
      settle_stash_patch(client.request_stash_patch(root, "stash@{0}").slot);
  CHECK(snapshot.failed);
  CHECK_FALSE(snapshot.no_repo);
  CHECK_FALSE(snapshot.cancelled);
  CHECK(snapshot.error.find("truncated") != std::string::npos);
  CHECK_FALSE(snapshot.patch.has_value());
}

TEST_CASE("raw text diffs carry the a/ and b/ prefixes, unquoted") {
  // The two display-text consumers (commit detail, stash show) must pin the
  // same shape as the parsed diff: no C-quoted paths and the a//b/ prefixes
  // even when the repository sets diff.noprefix.
  const auto root = make_repo("otter_git_raw_diff_shape");
  git_ok(root, {"config", "diff.noprefix", "true"});
  const std::string name = "\xE4\xB8\xAD\xE6\x96\x87.txt"; // 中文.txt
  write_file(root / utf8_path(name), "one\n");
  git_ok(root, {"add", "-A"});
  commit_with_date(root, "base", 0);
  write_file(root / utf8_path(name), "two\n");
  git_ok(root, {"add", "-A"});
  commit_with_date(root, "change", 1);
  const std::string head = head_oid(root);

  otter::git::Client client;
  const Detail_snapshot detail =
      settle_detail(client.request_show(root, head).slot);
  REQUIRE(detail.detail.has_value());
  CHECK(detail.detail->patch.find("a/" + name) != std::string::npos);
  CHECK(detail.detail->patch.find("b/" + name) != std::string::npos);
  CHECK(detail.detail->patch.find("\"\\") == std::string::npos);

  write_file(root / utf8_path(name), "three\n");
  git_ok(root, {"stash", "push", "-m", "shape"});
  const Stash_patch_snapshot stash =
      settle_stash_patch(client.request_stash_patch(root, "stash@{0}").slot);
  REQUIRE(stash.patch.has_value());
  CHECK(stash.patch->find("a/" + name) != std::string::npos);
  CHECK(stash.patch->find("b/" + name) != std::string::npos);
  CHECK(stash.patch->find("\"\\") == std::string::npos);
}

TEST_CASE("write W6 tag create reports a short oid and a duplicate fails") {
  const auto root = make_commit_repo("otter_git_write_w6");
  const std::string head = head_oid(root);
  otter::git::Client client;

  const Git_snapshot created =
      settle_git(client.request_tag_create(root, "v1.0").slot);
  CHECK_FALSE(created.failed);
  CHECK(created.exit_code == 0);

  const Tag_snapshot tags = settle_tags(client.request_tags(root).slot);
  REQUIRE(tags.entries.has_value());
  REQUIRE(tags.entries->size() == 1);
  CHECK((*tags.entries)[0].name == "v1.0");
  CHECK_FALSE((*tags.entries)[0].short_oid.empty());
  // A lightweight tag names its commit; an annotated tag would report the
  // tag object instead (documented in refs.h).
  CHECK(head.rfind((*tags.entries)[0].short_oid, 0) == 0);

  const Git_snapshot duplicate =
      settle_git(client.request_tag_create(root, "v1.0").slot);
  CHECK(duplicate.failed);
  CHECK(duplicate.exit_code == 128);
  CHECK(duplicate.error.find("already exists") != std::string::npos);
}

TEST_CASE("write W7 invalid names, URLs and messages never start a process") {
  const auto root = make_commit_repo("otter_git_write_w7");
  const std::string head_before = head_oid(root);
  const std::string branch_before = current_branch(root);
  otter::git::Client client;

  const auto rejected = [](const Git_snapshot &snapshot) {
    CHECK(snapshot.failed);
    CHECK_FALSE(snapshot.no_repo);
    CHECK_FALSE(snapshot.cancelled);
    CHECK(snapshot.exit_code == -1);
    CHECK(snapshot.error.rfind("invalid", 0) == 0);
  };

  const Git_request checkout = client.request_checkout(root, "-b");
  CHECK(checkout.id == 0);
  rejected(settle_git(checkout.slot));

  const Git_request create = client.request_branch_create(root, "--orphan");
  CHECK(create.id == 0);
  rejected(settle_git(create.slot));

  const Git_request remove_branch =
      client.request_branch_delete(root, "-D", true);
  CHECK(remove_branch.id == 0);
  rejected(settle_git(remove_branch.slot));

  const Git_request rename = client.request_branch_rename(root, "-m", "x");
  CHECK(rename.id == 0);
  rejected(settle_git(rename.slot));

  const Git_request tag = client.request_tag_create(root, "-x");
  CHECK(tag.id == 0);
  rejected(settle_git(tag.slot));

  const Git_request empty_name = client.request_branch_create(root, "");
  CHECK(empty_name.id == 0);
  rejected(settle_git(empty_name.slot));

  const Git_request empty_remote =
      client.request_remote_add(root, "", "https://example.com/r.git");
  CHECK(empty_remote.id == 0);
  rejected(settle_git(empty_remote.slot));

  const Git_request option_url =
      client.request_remote_add(root, "origin", "-x");
  CHECK(option_url.id == 0);
  rejected(settle_git(option_url.slot));

  const Git_request empty_url = client.request_remote_add(root, "origin", "");
  CHECK(empty_url.id == 0);
  rejected(settle_git(empty_url.slot));

  const Git_request control_name =
      client.request_tag_create(root, std::string("bad\nname"));
  CHECK(control_name.id == 0);
  rejected(settle_git(control_name.slot));

  const Git_request del_name =
      client.request_tag_create(root, std::string("bad\x7fname"));
  CHECK(del_name.id == 0);
  rejected(settle_git(del_name.slot));

  const Git_request bad_destination =
      client.request_branch_rename(root, branch_before, "-x");
  CHECK(bad_destination.id == 0);
  rejected(settle_git(bad_destination.slot));

  const Git_request nul_message =
      client.request_stash_push(root, std::string("a\0b", 3));
  CHECK(nul_message.id == 0);
  rejected(settle_git(nul_message.slot));

  // Everything was rejected before a process started: nothing changed.
  CHECK(head_oid(root) == head_before);
  CHECK(current_branch(root) == branch_before);
  const Tag_snapshot tags = settle_tags(client.request_tags(root).slot);
  REQUIRE(tags.entries.has_value());
  CHECK(tags.entries->empty());
  Remote_snapshot remotes =
      settle_remotes(client.request_remotes(root).slot);
  REQUIRE(remotes.entries.has_value());
  CHECK(remotes.entries->empty());

  // A newline in a URL passes `git remote add` but splits `remote -v`
  // records; the kernel must reject it so one bad write cannot poison the
  // remote list forever.
  const Git_request good_remote =
      client.request_remote_add(root, "good", "https://example.com/r.git");
  REQUIRE(good_remote.id != 0);
  CHECK_FALSE(settle_git(good_remote.slot).failed);
  const Git_request newline_url =
      client.request_remote_add(root, "poison", "https://x/a\nb.git");
  CHECK(newline_url.id == 0);
  rejected(settle_git(newline_url.slot));
  remotes = settle_remotes(client.request_remotes(root).slot);
  REQUIRE(remotes.entries.has_value());
  REQUIRE(remotes.entries->size() == 1);
  CHECK((*remotes.entries)[0].name == "good");
}

TEST_CASE("write W9 tag delete removes the tag and never takes an option") {
  const auto root = make_commit_repo("otter_git_write_w9");
  otter::git::Client client;

  const Git_snapshot created =
      settle_git(client.request_tag_create(root, "v1.0").slot);
  REQUIRE_FALSE(created.failed);

  const Git_snapshot deleted =
      settle_git(client.request_tag_delete(root, "v1.0").slot);
  CHECK_FALSE(deleted.failed);
  CHECK(deleted.exit_code == 0);
  const Tag_snapshot tags = settle_tags(client.request_tags(root).slot);
  REQUIRE(tags.entries.has_value());
  CHECK(tags.entries->empty());

  // A tag that is not there is git's failure, never a silent success.
  const Git_snapshot missing =
      settle_git(client.request_tag_delete(root, "v1.0").slot);
  CHECK(missing.failed);
  CHECK_FALSE(missing.no_repo);
  CHECK_FALSE(missing.cancelled);
  CHECK(missing.exit_code != 0);
  CHECK(missing.error.find("not found") != std::string::npos);

  // Invalid names settle synchronously with id 0: no process starts, so a
  // caller value can never become an option.
  const auto rejected = [](const Git_snapshot &snapshot) {
    CHECK(snapshot.failed);
    CHECK_FALSE(snapshot.no_repo);
    CHECK_FALSE(snapshot.cancelled);
    CHECK(snapshot.exit_code == -1);
    CHECK(snapshot.error == "invalid tag name");
  };

  const Git_request empty = client.request_tag_delete(root, "");
  REQUIRE(empty.slot != nullptr);
  CHECK(empty.id == 0);
  rejected(settle_git(empty.slot));

  const Git_request option = client.request_tag_delete(root, "-x");
  REQUIRE(option.slot != nullptr);
  CHECK(option.id == 0);
  rejected(settle_git(option.slot));

  const Git_request control =
      client.request_tag_delete(root, std::string("bad\nname"));
  REQUIRE(control.slot != nullptr);
  CHECK(control.id == 0);
  rejected(settle_git(control.slot));

  const Git_request del_name =
      client.request_tag_delete(root, std::string("bad\x7fname"));
  REQUIRE(del_name.slot != nullptr);
  CHECK(del_name.id == 0);
  rejected(settle_git(del_name.slot));

  // Nothing was created and nothing was deleted by the rejected calls.
  const Tag_snapshot after = settle_tags(client.request_tags(root).slot);
  REQUIRE(after.entries.has_value());
  CHECK(after.entries->empty());
}

TEST_CASE("write W8 checkout outside a repository reports no_repo") {
  const auto dir = otter::test::fresh_temp_dir("otter_git_write_w8");
  std::filesystem::create_directories(dir);
  otter::git::Client client;
  const Git_snapshot snapshot =
      settle_git(client.request_checkout(dir, "main").slot);
  CHECK(snapshot.no_repo);
  CHECK_FALSE(snapshot.failed);
  CHECK_FALSE(snapshot.cancelled);
  CHECK(snapshot.exit_code == 128);
}

TEST_CASE("network N1 fetch advances the remote-tracking ref") {
  const Network_repo repo = make_network_repo("otter_git_network_n1");
  const std::string before = rev_parse(repo.first, "refs/remotes/origin/main");

  write_file(repo.second / "b.txt", "second\n");
  git_ok(repo.second, {"add", "-A"});
  commit_with_date(repo.second, "second", 1);
  git_ok(repo.second, {"push", "-q", "origin", "main"});
  const std::string tip = rev_parse(repo.second, "HEAD");
  REQUIRE(tip != before);

  otter::git::Client client;
  const Git_snapshot fetched =
      settle_git(client.request_fetch(repo.first, "").slot);
  CHECK_FALSE(fetched.failed);
  CHECK_FALSE(fetched.no_repo);
  CHECK(fetched.exit_code == 0);
  CHECK(rev_parse(repo.first, "refs/remotes/origin/main") == tip);
}

TEST_CASE("network N2 pull fast-forwards HEAD and the worktree") {
  const Network_repo repo = make_network_repo("otter_git_network_n2");
  write_file(repo.second / "a.txt", "pulled\n");
  git_ok(repo.second, {"add", "-A"});
  commit_with_date(repo.second, "from second", 1);
  git_ok(repo.second, {"push", "-q", "origin", "main"});
  const std::string tip = rev_parse(repo.second, "HEAD");

  otter::git::Client client;
  const Git_snapshot pulled =
      settle_git(client.request_pull(repo.first).slot);
  CHECK_FALSE(pulled.failed);
  CHECK(pulled.exit_code == 0);
  CHECK(rev_parse(repo.first, "HEAD") == tip);
  // Compare after folding CRLF: Git for Windows may default to autocrlf=true.
  std::string text = read_text(repo.first / "a.txt");
  text.erase(std::remove(text.begin(), text.end(), '\r'), text.end());
  CHECK(text == "pulled\n");
}

TEST_CASE("network N3 push advances the bare branch") {
  const Network_repo repo = make_network_repo("otter_git_network_n3");
  write_file(repo.first / "c.txt", "pushed\n");
  git_ok(repo.first, {"add", "-A"});
  commit_with_date(repo.first, "local", 1);
  const std::string tip = rev_parse(repo.first, "HEAD");

  otter::git::Client client;
  const Git_snapshot pushed =
      settle_git(client.request_push(repo.first, "").slot);
  CHECK_FALSE(pushed.failed);
  CHECK(pushed.exit_code == 0);
  CHECK(rev_parse(repo.bare, "refs/heads/main") == tip);
}

TEST_CASE("network N4 an invalid remote never spawns git") {
  const auto root = make_commit_repo("otter_git_network_n4");
  otter::git::Client client;

  const Git_request fetch = client.request_fetch(root, "-x");
  REQUIRE(fetch.slot != nullptr);
  CHECK(fetch.id == 0);
  const Git_snapshot rejected_fetch = settle_git(fetch.slot);
  CHECK(rejected_fetch.failed);
  CHECK_FALSE(rejected_fetch.no_repo);
  CHECK(rejected_fetch.exit_code == -1);
  CHECK(rejected_fetch.error == "invalid remote name");

  const Git_request push = client.request_push(root, "-x");
  REQUIRE(push.slot != nullptr);
  CHECK(push.id == 0);
  const Git_snapshot rejected_push = settle_git(push.slot);
  CHECK(rejected_push.failed);
  CHECK(rejected_push.exit_code == -1);
  CHECK(rejected_push.error == "invalid remote name");

  // A control byte is refused the same way.
  const Git_request control =
      client.request_fetch(root, std::string("bad\nname"));
  REQUIRE(control.slot != nullptr);
  CHECK(control.id == 0);
  const Git_snapshot rejected_control = settle_git(control.slot);
  CHECK(rejected_control.failed);
  CHECK(rejected_control.error == "invalid remote name");
}

TEST_CASE("network N5 a diverged pull merges without opening an editor") {
  const Network_repo repo = make_network_repo("otter_git_network_n5");
  // Force the merge integration so the no-edit guard is what keeps the merge
  // commit from waiting on an editor; a user's pull.rebase would not.
  REQUIRE(otter::git::run(repo.first,
                          {"config", "pull.rebase", "false"},
                          otter::git::k_local_timeout)
              .ok());
  write_file(repo.second / "remote.txt", "theirs\n");
  git_ok(repo.second, {"add", "-A"});
  commit_with_date(repo.second, "remote", 1);
  git_ok(repo.second, {"push", "-q", "origin", "main"});
  write_file(repo.first / "local.txt", "ours\n");
  git_ok(repo.first, {"add", "-A"});
  commit_with_date(repo.first, "local", 2);

  otter::git::Client client;
  const Git_snapshot pulled =
      settle_git(client.request_pull(repo.first).slot);
  CHECK_FALSE(pulled.failed);
  CHECK(pulled.exit_code == 0);
  // A merge commit has a second parent; a rebase or a failed editor would
  // not.
  const auto second_parent =
      otter::git::run(repo.first, {"rev-parse", "HEAD^2"},
                      otter::git::k_status_timeout);
  CHECK(second_parent.ok());
  std::string remote_text = read_text(repo.first / "remote.txt");
  remote_text.erase(std::remove(remote_text.begin(), remote_text.end(), '\r'),
                    remote_text.end());
  CHECK(remote_text == "theirs\n");
  std::string local_text = read_text(repo.first / "local.txt");
  local_text.erase(std::remove(local_text.begin(), local_text.end(), '\r'),
                   local_text.end());
  CHECK(local_text == "ours\n");
}

namespace {

using otter::git::Worktree_add_mode;
using otter::git::Worktree_info;
using otter::git::Worktree_slot;

struct Worktree_snapshot {
  bool cancelled = false;
  bool no_repo = false;
  bool failed = false;
  std::string error;
  std::optional<std::vector<Worktree_info>> entries;
};

Worktree_snapshot
settle_worktrees(const std::shared_ptr<Worktree_slot> &slot) {
  REQUIRE(wait_slot(slot));
  std::lock_guard lock(slot->mutex);
  Worktree_snapshot snapshot;
  snapshot.cancelled = slot->cancelled;
  snapshot.no_repo = slot->no_repo;
  snapshot.failed = slot->failed;
  snapshot.error = slot->error;
  snapshot.entries = slot->entries;
  return snapshot;
}

// A fresh parent directory for a repository and its sibling worktrees.
std::filesystem::path fresh_parent(const std::string &name) {
  const std::filesystem::path dir =
      otter::test::fresh_temp_dir(name);
  std::filesystem::create_directories(dir);
  return dir;
}

// One porcelain record from the same field list. `nul` chooses the -z
// framing; either way the terminating record boundary is the extra empty
// token/line.
std::string worktree_record(const std::vector<std::string> &fields, bool nul) {
  std::string out;
  for (const std::string &field : fields) {
    out += field;
    out.push_back(nul ? '\0' : '\n');
  }
  out.push_back(nul ? '\0' : '\n');
  return out;
}

// The same record without its final terminator (the parser must accept it).
std::string worktree_record_unterminated(const std::vector<std::string> &fields,
                                         bool nul) {
  std::string out;
  for (std::size_t i = 0; i < fields.size(); ++i) {
    out += fields[i];
    if (i + 1 < fields.size())
      out.push_back(nul ? '\0' : '\n');
  }
  return out;
}

const Worktree_info *find_worktree(const std::vector<Worktree_info> &entries,
                                   const std::filesystem::path &path) {
  const std::filesystem::path wanted =
      otter::git::canonical_worktree_path(path);
  for (const Worktree_info &entry : entries) {
    if (otter::git::canonical_worktree_path(entry.path) == wanted)
      return &entry;
  }
  return nullptr;
}

int count_main(const std::vector<Worktree_info> &entries) {
  int count = 0;
  for (const Worktree_info &entry : entries)
    count += entry.is_main ? 1 : 0;
  return count;
}

std::string utf8_arg(const std::filesystem::path &path) {
  const std::u8string bytes = path.u8string();
  return std::string(reinterpret_cast<const char *>(bytes.data()),
                     bytes.size());
}

void remove_worktree_force(const std::filesystem::path &root,
                           const std::filesystem::path &path) {
  (void)otter::git::run(root,
                        {"worktree", "remove", "--force", utf8_arg(path)},
                        otter::git::k_local_timeout);
}

} // namespace

TEST_CASE("worktree P1 NUL and line framing parse identically") {
  const std::vector<std::vector<std::string>> records = {
      {"worktree /repos/main", "HEAD aaaa1111", "branch refs/heads/main"},
      {"worktree /repos/linked", "HEAD bbbb2222", "branch refs/heads/topic"},
      {"worktree /repos/detached", "HEAD cccc3333", "detached"},
      {"worktree /repos/locked", "HEAD dddd4444", "branch refs/heads/locked",
       "locked held by build"},
      {"worktree /repos/bare", "bare"},
      {"worktree /repos/gone", "HEAD eeee5555", "branch refs/heads/gone",
       "prunable gitdir file points to non-existent location"},
      {"worktree /repos/other", "HEAD ffff6666", "branch refs/heads/other",
       "future-label ignored"},
  };

  std::string nul_raw;
  std::string line_raw;
  for (const auto &fields : records) {
    nul_raw += worktree_record(fields, true);
    line_raw += worktree_record(fields, false);
  }

  const auto nul = otter::git::parse_worktrees(nul_raw);
  const auto line = otter::git::parse_worktrees(line_raw);
  REQUIRE(nul.ok());
  REQUIRE(line.ok());
  REQUIRE(nul.entries->size() == 6);
  REQUIRE(line.entries->size() == nul.entries->size());
  for (std::size_t i = 0; i < nul.entries->size(); ++i) {
    const Worktree_info &a = (*nul.entries)[i];
    const Worktree_info &b = (*line.entries)[i];
    CHECK(a.path == b.path);
    CHECK(a.branch == b.branch);
    CHECK(a.commit_hash == b.commit_hash);
    CHECK(a.is_main == b.is_main);
    CHECK(a.is_locked == b.is_locked);
    CHECK(a.is_prunable == b.is_prunable);
    CHECK(a.lock_reason == b.lock_reason);
  }

  const auto &entries = *nul.entries;
  CHECK(entries[0].path.generic_string() == "/repos/main");
  CHECK(entries[0].is_main);
  CHECK(entries[0].branch == "main");
  CHECK(entries[0].commit_hash == "aaaa1111");
  CHECK(count_main(entries) == 1);

  CHECK(entries[1].path.generic_string() == "/repos/linked");
  CHECK(entries[1].branch == "topic");
  CHECK_FALSE(entries[1].is_main);

  CHECK(entries[2].path.generic_string() == "/repos/detached");
  CHECK(entries[2].branch.empty());
  CHECK(entries[2].commit_hash == "cccc3333");

  CHECK(entries[3].path.generic_string() == "/repos/locked");
  CHECK(entries[3].is_locked);
  CHECK(entries[3].lock_reason == "held by build");

  CHECK(entries[4].path.generic_string() == "/repos/gone");
  CHECK(entries[4].is_prunable);
  CHECK(entries[4].branch == "gone");

  // The unknown label is ignored and the bare record was skipped.
  CHECK(entries[5].path.generic_string() == "/repos/other");
  CHECK(find_worktree(entries, "/repos/bare") == nullptr);

  // A missing final terminator still yields the last record.
  const auto unterminated_nul = otter::git::parse_worktrees(
      worktree_record_unterminated(records[1], true));
  REQUIRE(unterminated_nul.ok());
  REQUIRE(unterminated_nul.entries->size() == 1);
  CHECK((*unterminated_nul.entries)[0].branch == "topic");
  const auto unterminated_line = otter::git::parse_worktrees(
      worktree_record_unterminated(records[1], false));
  REQUIRE(unterminated_line.ok());
  REQUIRE(unterminated_line.entries->size() == 1);
  CHECK((*unterminated_line.entries)[0].branch == "topic");

  // A non-bare record without HEAD is a hard error in either framing.
  const auto missing_line =
      otter::git::parse_worktrees("worktree /repos/x\nbranch refs/heads/main\n\n");
  CHECK_FALSE(missing_line.ok());
  CHECK(missing_line.error == "worktree: record without HEAD");
  std::string missing_nul;
  missing_nul.append("worktree /repos/x");
  missing_nul.push_back('\0');
  missing_nul.append("branch refs/heads/main");
  missing_nul.push_back('\0');
  missing_nul.push_back('\0');
  const auto missing = otter::git::parse_worktrees(missing_nul);
  CHECK_FALSE(missing.ok());
  CHECK(missing.error == "worktree: record without HEAD");

  const auto empty = otter::git::parse_worktrees("");
  REQUIRE(empty.ok());
  CHECK(empty.entries->empty());

  // The prefix test is component-wise: /a/bc is not inside /a/b.
  CHECK(otter::git::path_is_within("/a/b", "/a"));
  CHECK(otter::git::path_is_within("/a", "/a"));
  CHECK_FALSE(otter::git::path_is_within("/a/bc", "/a/b"));
  CHECK_FALSE(otter::git::path_is_within("/a", "/a/b"));
  CHECK_FALSE(otter::git::path_is_within("/a/b", ""));
}

TEST_CASE("worktree K1 a single main worktree is listed as current") {
  const auto root = make_commit_repo("otter_git_wt_k1");
  otter::git::Client client;

  const Worktree_snapshot snapshot =
      settle_worktrees(client.request_worktrees(root).slot);
  REQUIRE(snapshot.entries.has_value());
  CHECK_FALSE(snapshot.failed);
  CHECK_FALSE(snapshot.no_repo);
  CHECK_FALSE(snapshot.cancelled);
  REQUIRE(snapshot.entries->size() == 1);

  const Worktree_info &main = (*snapshot.entries)[0];
  CHECK(main.is_main);
  CHECK(main.is_current);
  CHECK_FALSE(main.is_dirty);
  CHECK_FALSE(main.has_unpushed);
  CHECK_FALSE(main.is_locked);
  CHECK_FALSE(main.is_prunable);
  CHECK(main.branch == default_branch(root));
  CHECK(main.commit_hash == head_oid(root));
  CHECK(otter::git::canonical_worktree_path(main.path) ==
        otter::git::canonical_worktree_path(root));

  const auto outside = fresh_parent("otter_git_wt_k1_outside");
  const Worktree_snapshot none =
      settle_worktrees(client.request_worktrees(outside).slot);
  CHECK(none.no_repo);
  CHECK_FALSE(none.failed);
  CHECK_FALSE(none.cancelled);
}

TEST_CASE("worktree K2 linked and detached worktrees mark the queried root") {
  const auto root = make_commit_repo("otter_git_wt_k2");
  const auto parent = fresh_parent("otter_git_wt_k2_parent");
  const auto linked = parent / "linked";
  const auto detached = parent / "detached";
  git_ok(root, {"branch", "topic"});

  otter::git::Client client;
  const Git_snapshot linked_add = settle_git(
      client
          .request_worktree_add(root, linked,
                                Worktree_add_mode::existing_branch, "topic")
          .slot);
  CHECK_FALSE(linked_add.failed);
  CHECK(linked_add.exit_code == 0);
  const Git_snapshot detached_add = settle_git(
      client
          .request_worktree_add(root, detached, Worktree_add_mode::detached)
          .slot);
  CHECK_FALSE(detached_add.failed);
  CHECK(detached_add.exit_code == 0);

  const Worktree_snapshot from_main =
      settle_worktrees(client.request_worktrees(root).slot);
  REQUIRE(from_main.entries.has_value());
  REQUIRE(from_main.entries->size() == 3);
  CHECK(count_main(*from_main.entries) == 1);

  const Worktree_info *main = find_worktree(*from_main.entries, root);
  REQUIRE(main != nullptr);
  CHECK(main->is_main);
  CHECK(main->is_current);

  const Worktree_info *linked_entry =
      find_worktree(*from_main.entries, linked);
  REQUIRE(linked_entry != nullptr);
  CHECK_FALSE(linked_entry->is_main);
  CHECK_FALSE(linked_entry->is_current);
  CHECK(linked_entry->branch == "topic");

  const Worktree_info *detached_entry =
      find_worktree(*from_main.entries, detached);
  REQUIRE(detached_entry != nullptr);
  CHECK_FALSE(detached_entry->is_main);
  CHECK(detached_entry->branch.empty());

  // Querying the linked root marks that worktree, not the main one.
  const Worktree_snapshot from_linked =
      settle_worktrees(client.request_worktrees(linked).slot);
  REQUIRE(from_linked.entries.has_value());
  const Worktree_info *linked_current =
      find_worktree(*from_linked.entries, linked);
  REQUIRE(linked_current != nullptr);
  CHECK(linked_current->is_current);
  const Worktree_info *main_not_current =
      find_worktree(*from_linked.entries, root);
  REQUIRE(main_not_current != nullptr);
  CHECK_FALSE(main_not_current->is_current);

  // A workspace root in a subdirectory of the worktree still matches it.
  const auto subdirectory = linked / "sub";
  std::filesystem::create_directories(subdirectory);
  const Worktree_snapshot from_sub =
      settle_worktrees(client.request_worktrees(subdirectory).slot);
  REQUIRE(from_sub.entries.has_value());
  const Worktree_info *sub_current =
      find_worktree(*from_sub.entries, linked);
  REQUIRE(sub_current != nullptr);
  CHECK(sub_current->is_current);

  remove_worktree_force(root, linked);
  remove_worktree_force(root, detached);
}

TEST_CASE("worktree K3 only a dirty linked worktree reports dirty") {
  const auto root = make_commit_repo("otter_git_wt_k3");
  const auto parent = fresh_parent("otter_git_wt_k3_parent");
  const auto linked = parent / "linked";
  git_ok(root, {"branch", "topic"});
  git_ok(root, {"worktree", "add", otter::platform::path_to_utf8(linked), "topic"});

  write_file(linked / "a.txt", "dirty\n");

  otter::git::Client client;
  const Worktree_snapshot snapshot =
      settle_worktrees(client.request_worktrees(root).slot);
  REQUIRE(snapshot.entries.has_value());
  REQUIRE(snapshot.entries->size() == 2);
  const Worktree_info *main = find_worktree(*snapshot.entries, root);
  const Worktree_info *linked_entry =
      find_worktree(*snapshot.entries, linked);
  REQUIRE(main != nullptr);
  REQUIRE(linked_entry != nullptr);
  CHECK_FALSE(main->is_dirty);
  CHECK(linked_entry->is_dirty);
  CHECK_FALSE(linked_entry->has_unpushed);

  remove_worktree_force(root, linked);
}

TEST_CASE("worktree K4 unpushed is per branch upstream") {
  const auto root = make_commit_repo("otter_git_wt_k4");
  add_fake_remote(root); // the default branch now tracks origin/<base>
  commit_all(root, "ahead of upstream", 1);

  const auto parent = fresh_parent("otter_git_wt_k4_parent");
  const auto linked = parent / "linked";
  git_ok(root, {"branch", "topic"});
  git_ok(root, {"worktree", "add", otter::platform::path_to_utf8(linked), "topic"});

  otter::git::Client client;
  const Worktree_snapshot snapshot =
      settle_worktrees(client.request_worktrees(root).slot);
  REQUIRE(snapshot.entries.has_value());
  REQUIRE(snapshot.entries->size() == 2);

  const Worktree_info *main = find_worktree(*snapshot.entries, root);
  REQUIRE(main != nullptr);
  CHECK(main->branch == default_branch(root));
  CHECK(main->has_unpushed);

  const Worktree_info *linked_entry =
      find_worktree(*snapshot.entries, linked);
  REQUIRE(linked_entry != nullptr);
  CHECK(linked_entry->branch == "topic");
  CHECK_FALSE(linked_entry->has_unpushed); // no upstream at all

  remove_worktree_force(root, linked);
}

TEST_CASE("worktree K5 lock and unlock carry the reason") {
  const auto root = make_commit_repo("otter_git_wt_k5");
  const auto parent = fresh_parent("otter_git_wt_k5_parent");
  const auto linked = parent / "linked";
  git_ok(root, {"branch", "topic"});
  git_ok(root, {"worktree", "add", otter::platform::path_to_utf8(linked), "topic"});

  otter::git::Client client;
  const Git_snapshot lock = settle_git(
      client.request_worktree_lock(root, linked, "held for tests").slot);
  CHECK_FALSE(lock.failed);
  CHECK(lock.exit_code == 0);

  Worktree_snapshot snapshot =
      settle_worktrees(client.request_worktrees(root).slot);
  REQUIRE(snapshot.entries.has_value());
  const Worktree_info *locked = find_worktree(*snapshot.entries, linked);
  REQUIRE(locked != nullptr);
  CHECK(locked->is_locked);
  CHECK(locked->lock_reason == "held for tests");

  const Git_snapshot unlock =
      settle_git(client.request_worktree_unlock(root, linked).slot);
  CHECK_FALSE(unlock.failed);
  snapshot = settle_worktrees(client.request_worktrees(root).slot);
  REQUIRE(snapshot.entries.has_value());
  const Worktree_info *unlocked = find_worktree(*snapshot.entries, linked);
  REQUIRE(unlocked != nullptr);
  CHECK_FALSE(unlocked->is_locked);
  CHECK(unlocked->lock_reason.empty());

  remove_worktree_force(root, linked);
}

TEST_CASE("worktree K6 remove refuses a dirty or unpushed worktree") {
  const auto root = make_commit_repo("otter_git_wt_k6");
  const auto parent = fresh_parent("otter_git_wt_k6_parent");
  const auto linked = parent / "linked";
  git_ok(root, {"branch", "topic"});
  git_ok(root, {"worktree", "add", otter::platform::path_to_utf8(linked), "topic"});

  otter::git::Client client;
  write_file(linked / "a.txt", "changed\n");
  const Git_snapshot dirty =
      settle_git(client.request_worktree_remove(root, linked, false).slot);
  CHECK(dirty.failed);
  CHECK(dirty.error.find("local changes") != std::string::npos);

  // Clean the worktree, point the branch at a remote-tracking ref and make
  // one local commit: the branch now has something unpushed.
  git_ok(linked, {"checkout", "--", "a.txt"});
  git_ok(root, {"remote", "add", "origin", "https://example.com/k6.git"});
  const std::string head = head_oid(root);
  git_ok(root, {"update-ref", "refs/remotes/origin/topic", head});
  git_ok(root, {"config", "branch.topic.remote", "origin"});
  git_ok(root, {"config", "branch.topic.merge", "refs/heads/topic"});
  write_file(linked / "b.txt", "local\n");
  git_ok(linked, {"add", "-A"});
  commit_with_date(linked, "local only", 3);

  const Git_snapshot unpushed =
      settle_git(client.request_worktree_remove(root, linked, false).slot);
  CHECK(unpushed.failed);
  CHECK(unpushed.error.find("unpushed commits") != std::string::npos);

  const Git_snapshot forced =
      settle_git(client.request_worktree_remove(root, linked, true).slot);
  CHECK_FALSE(forced.failed);
  CHECK(forced.exit_code == 0);

  const Worktree_snapshot snapshot =
      settle_worktrees(client.request_worktrees(root).slot);
  REQUIRE(snapshot.entries.has_value());
  CHECK(snapshot.entries->size() == 1);
}

TEST_CASE("worktree K7 remove refuses a locked worktree even with force") {
  const auto root = make_commit_repo("otter_git_wt_k7");
  const auto parent = fresh_parent("otter_git_wt_k7_parent");
  const auto linked = parent / "linked";
  git_ok(root, {"branch", "topic"});
  git_ok(root, {"worktree", "add", otter::platform::path_to_utf8(linked), "topic"});
  git_ok(root, {"worktree", "lock", "--reason", "keep", otter::platform::path_to_utf8(linked)});

  otter::git::Client client;
  const Git_snapshot refused =
      settle_git(client.request_worktree_remove(root, linked, true).slot);
  CHECK(refused.failed);
  CHECK(refused.error.find("locked") != std::string::npos);
  CHECK(std::filesystem::exists(linked));

  const Git_snapshot unlock =
      settle_git(client.request_worktree_unlock(root, linked).slot);
  CHECK_FALSE(unlock.failed);
  const Git_snapshot removed =
      settle_git(client.request_worktree_remove(root, linked, true).slot);
  CHECK_FALSE(removed.failed);
  CHECK(removed.exit_code == 0);
}

TEST_CASE("worktree K8 nested paths and duplicate branches are refused") {
  const auto root = make_commit_repo("otter_git_wt_k8");
  const auto parent = fresh_parent("otter_git_wt_k8_parent");
  otter::git::Client client;

  // The main worktree itself is not a valid add destination.
  const Git_snapshot equal =
      settle_git(client
                     .request_worktree_add(root, root,
                                           Worktree_add_mode::detached)
                     .slot);
  CHECK(equal.failed);
  CHECK(equal.error == "path is already a worktree");

  // A path inside any listed worktree is refused, and nothing is created.
  const auto nested = root / "nested" / "wt";
  const Git_snapshot inside =
      settle_git(client
                     .request_worktree_add(root, nested,
                                           Worktree_add_mode::detached)
                     .slot);
  CHECK(inside.failed);
  CHECK(inside.error == "path is inside an existing worktree");
  CHECK_FALSE(std::filesystem::exists(nested));

  // A branch checked out in one worktree cannot be added again, whether by
  // its existing name or as a new branch of the same name.
  git_ok(root, {"branch", "feature"});
  const auto first = parent / "first";
  const Git_snapshot added = settle_git(
      client
          .request_worktree_add(root, first,
                                Worktree_add_mode::existing_branch, "feature")
          .slot);
  CHECK_FALSE(added.failed);

  const auto second = parent / "second";
  const Git_snapshot duplicate = settle_git(
      client
          .request_worktree_add(root, second,
                                Worktree_add_mode::existing_branch, "feature")
          .slot);
  CHECK(duplicate.failed);
  CHECK(duplicate.error == "branch is already checked out in another worktree");
  CHECK_FALSE(std::filesystem::exists(second));

  const auto third = parent / "third";
  const Git_snapshot duplicate_new = settle_git(
      client
          .request_worktree_add(root, third, Worktree_add_mode::new_branch,
                                "feature")
          .slot);
  CHECK(duplicate_new.failed);
  CHECK(duplicate_new.error ==
        "branch is already checked out in another worktree");
  CHECK_FALSE(std::filesystem::exists(third));

  // A branch name that merely exists (not checked out anywhere) is refused
  // by git itself, and no directory is left behind.
  git_ok(root, {"branch", "solo"});
  const auto solo = parent / "solo-new";
  const Git_snapshot existing_name = settle_git(
      client
          .request_worktree_add(root, solo, Worktree_add_mode::new_branch,
                                "solo")
          .slot);
  CHECK(existing_name.failed);
  CHECK(existing_name.error.find("already exists") != std::string::npos);
  CHECK_FALSE(std::filesystem::exists(solo));

  const Worktree_snapshot snapshot =
      settle_worktrees(client.request_worktrees(root).slot);
  REQUIRE(snapshot.entries.has_value());
  CHECK(snapshot.entries->size() == 2);

  remove_worktree_force(root, first);
}

TEST_CASE("worktree K10 a relative add path is refused before any process") {
  const auto root = make_commit_repo("otter_git_wt_k10");
  otter::git::Client client;

  const std::filesystem::path relative{"relative-wt"};
  const Git_request request =
      client.request_worktree_add(root, relative, Worktree_add_mode::detached);
  CHECK(request.id == 0);
  const Git_snapshot snapshot = settle_git(request.slot);
  CHECK(snapshot.failed);
  CHECK(snapshot.error == "invalid worktree path");
  CHECK_FALSE(std::filesystem::exists(relative));
  CHECK_FALSE(std::filesystem::exists(root.parent_path() / relative));
}

TEST_CASE("worktree K9 move, repair and prune follow the repository") {
  const auto root = make_commit_repo("otter_git_wt_k9");
  const auto parent = fresh_parent("otter_git_wt_k9_parent");
  git_ok(root, {"branch", "topic"});
  git_ok(root, {"branch", "topic2"});

  otter::git::Client client;
  const auto first = parent / "first";
  const auto moved = parent / "moved";
  git_ok(root, {"worktree", "add", otter::platform::path_to_utf8(first), "topic"});

  const Git_snapshot move =
      settle_git(client.request_worktree_move(root, first, moved).slot);
  CHECK_FALSE(move.failed); // a NON-current linked worktree still moves
  CHECK(move.exit_code == 0);
  Worktree_snapshot snapshot =
      settle_worktrees(client.request_worktrees(root).slot);
  REQUIRE(snapshot.entries.has_value());
  CHECK(find_worktree(*snapshot.entries, moved) != nullptr);
  CHECK(find_worktree(*snapshot.entries, first) == nullptr);

  // The current worktree cannot move itself. The discriminating signal is
  // the failed flag plus the exact pre-flight text: git refuses to move the
  // main worktree too, so the absent destination below would also hold
  // without the guard and proves nothing by itself.
  const auto root_self = parent / "root-self";
  const Git_snapshot current_rejected =
      settle_git(client.request_worktree_move(root, root, root_self).slot);
  CHECK(current_rejected.failed);
  CHECK(current_rejected.error == "cannot move the current worktree");
  CHECK_FALSE(std::filesystem::exists(root_self)); // not discriminating

  // Precedence: with the source being the current worktree AND the
  // destination being an existing worktree, the current-worktree refusal
  // wins — it runs before the destination checks, so it never depends on
  // the order `git worktree list` happens to report.
  const Git_snapshot precedence =
      settle_git(client.request_worktree_move(root, root, moved).slot);
  CHECK(precedence.failed);
  CHECK(precedence.error == "cannot move the current worktree");
  CHECK(std::filesystem::exists(moved)); // nothing moved

  // A repository root inside a linked worktree still counts as that worktree
  // being current: it cannot move itself either.
  std::filesystem::create_directories(moved / "sub");
  const auto linked_self = parent / "linked-self";
  const Git_snapshot linked_rejected = settle_git(
      client.request_worktree_move(moved / "sub", moved, linked_self).slot);
  CHECK(linked_rejected.failed);
  CHECK(linked_rejected.error == "cannot move the current worktree");
  CHECK_FALSE(std::filesystem::exists(linked_self));
  std::filesystem::remove(moved / "sub");

  // The main worktree seen from one of its own subdirectories: repo_root
  // inside it still counts as current. Again the failed flag and the exact
  // text are the discriminating signals.
  std::filesystem::create_directories(root / "sub");
  const auto main_self = parent / "main-self";
  const Git_snapshot main_rejected = settle_git(
      client.request_worktree_move(root / "sub", root, main_self).slot);
  CHECK(main_rejected.failed);
  CHECK(main_rejected.error == "cannot move the current worktree");
  // Not discriminating: git refuses to move the main worktree itself, so the
  // destination would stay absent without the guard too.
  CHECK_FALSE(std::filesystem::exists(main_self));
  std::filesystem::remove(root / "sub");

  // A destination that is already a worktree is refused by the pre-flight:
  // the main worktree is listed too, so moving onto it fails before any
  // process starts.
  const Git_snapshot collision =
      settle_git(client.request_worktree_move(root, moved, root).slot);
  CHECK(collision.failed);
  CHECK(collision.error == "destination is already a worktree");
  CHECK(std::filesystem::exists(moved));

  // Rename the checkout by hand (the admin gitdir still points at the old
  // path). A bare repair reports the broken gitdir but does NOT reconnect a
  // moved worktree; the new path must be passed explicitly.
  const auto renamed = parent / "renamed";
  std::filesystem::rename(moved, renamed);
  const Git_snapshot bare =
      settle_git(client.request_worktree_repair(root).slot);
  CHECK_FALSE(bare.failed);
  CHECK(bare.exit_code == 0);
  snapshot = settle_worktrees(client.request_worktrees(root).slot);
  REQUIRE(snapshot.entries.has_value());
  CHECK(find_worktree(*snapshot.entries, renamed) == nullptr);
  const Worktree_info *stale_after_bare =
      find_worktree(*snapshot.entries, moved);
  REQUIRE(stale_after_bare != nullptr);
  CHECK(stale_after_bare->is_prunable);

  const Git_snapshot repair = settle_git(
      client.request_worktree_repair(root, {renamed}).slot);
  CHECK_FALSE(repair.failed);
  CHECK(repair.exit_code == 0);
  snapshot = settle_worktrees(client.request_worktrees(root).slot);
  REQUIRE(snapshot.entries.has_value());
  CHECK(find_worktree(*snapshot.entries, renamed) != nullptr);
  CHECK(find_worktree(*snapshot.entries, moved) == nullptr);
  remove_worktree_force(root, renamed);

  // Deleting a linked worktree's directory leaves a prunable record; prune
  // removes it.
  const auto second = parent / "second";
  git_ok(root, {"worktree", "add", otter::platform::path_to_utf8(second), "topic2"});
  std::filesystem::remove_all(second);

  const Worktree_snapshot before =
      settle_worktrees(client.request_worktrees(root).slot);
  REQUIRE(before.entries.has_value());
  REQUIRE(before.entries->size() == 2); // still listed before prune
  const Worktree_info *stale = find_worktree(*before.entries, second);
  REQUIRE(stale != nullptr);
  CHECK(stale->is_prunable);

  const Git_snapshot prune =
      settle_git(client.request_worktree_prune(root).slot);
  CHECK_FALSE(prune.failed);
  CHECK(prune.exit_code == 0);
  const Worktree_snapshot after =
      settle_worktrees(client.request_worktrees(root).slot);
  REQUIRE(after.entries.has_value());
  CHECK(after.entries->size() == 1);
}

TEST_CASE("worktree K10 a rebase recovers the branch for both backends") {
  const auto root = make_commit_repo("otter_git_wt_k10");
  const std::string base = default_branch(root);
  git_ok(root, {"branch", "topic"});
  git_ok(root, {"checkout", "topic"});
  write_file(root / "a.txt", "topic\n");
  git_ok(root, {"add", "-A"});
  commit_with_date(root, "topic side", 1);
  git_ok(root, {"checkout", base});
  write_file(root / "a.txt", "main\n");
  git_ok(root, {"add", "-A"});
  commit_with_date(root, "main side", 2);

  const auto parent = fresh_parent("otter_git_wt_k10_parent");
  const auto linked = parent / "linked";
  git_ok(root, {"worktree", "add", otter::platform::path_to_utf8(linked), "topic"});

  otter::git::Client client;

  // Merge backend: .git/worktrees/<id>/rebase-merge/head-name.
  const auto merge_rebase = otter::git::run(
      linked, {"-c", "rebase.backend=merge", "rebase", base},
      otter::git::k_local_timeout);
  REQUIRE(merge_rebase.exit_code == 1); // conflict, rebase in progress
  Worktree_snapshot snapshot =
      settle_worktrees(client.request_worktrees(linked).slot);
  REQUIRE(snapshot.entries.has_value());
  const Worktree_info *recovered = find_worktree(*snapshot.entries, linked);
  REQUIRE(recovered != nullptr);
  CHECK(recovered->branch == "topic");
  CHECK(recovered->is_current);
  CHECK(recovered->is_dirty); // the conflicted index
  git_ok(linked, {"rebase", "--abort"});

  // Apply backend: .git/worktrees/<id>/rebase-apply/head-name.
  const auto apply_rebase =
      otter::git::run(linked, {"rebase", "--apply", base},
                      otter::git::k_local_timeout);
  REQUIRE(apply_rebase.exit_code == 1);
  snapshot = settle_worktrees(client.request_worktrees(linked).slot);
  REQUIRE(snapshot.entries.has_value());
  const Worktree_info *apply_recovered =
      find_worktree(*snapshot.entries, linked);
  REQUIRE(apply_recovered != nullptr);
  CHECK(apply_recovered->branch == "topic");
  CHECK(apply_recovered->is_dirty);
  git_ok(linked, {"rebase", "--abort"});

  remove_worktree_force(root, linked);
}

TEST_CASE("worktree K11 a UTF-8 path with a space survives and is current") {
  const auto root = make_commit_repo("otter_git_wt_k11");
  const auto parent = fresh_parent("otter_git_wt_k11_parent");
  const auto linked = parent / utf8_path("linked worktree \xc3\xbc");
  git_ok(root, {"branch", "topic"});

  otter::git::Client client;
  const Git_snapshot added = settle_git(
      client
          .request_worktree_add(root, linked,
                                Worktree_add_mode::existing_branch, "topic")
          .slot);
  REQUIRE_FALSE(added.failed);
  REQUIRE(added.exit_code == 0);

  const Worktree_snapshot snapshot =
      settle_worktrees(client.request_worktrees(linked).slot);
  REQUIRE(snapshot.entries.has_value());
  const Worktree_info *entry = find_worktree(*snapshot.entries, linked);
  REQUIRE(entry != nullptr);
  CHECK(entry->branch == "topic");
  CHECK(entry->is_current);
  // Compare UTF-8 bytes: generic_string() would re-encode through the ANSI
  // code page on Windows.
  CHECK(utf8_arg(entry->path).find("linked worktree \xc3\xbc") !=
        std::string::npos);

  remove_worktree_force(root, linked);
}


TEST_CASE("worktree K12 a new-branch add creates and checks it out") {
  const auto root = make_commit_repo("otter_git_wt_k12");
  const auto parent = fresh_parent("otter_git_wt_k12_parent");
  const auto linked = parent / "linked";
  const auto linked_base = parent / "linked-base";
  const std::string base = head_oid(root);
  otter::git::Client client;

  const Git_snapshot added = settle_git(client.request_worktree_add(
                                         root, linked,
                                         otter::git::Worktree_add_mode::
                                             new_branch,
                                         "feature-k12")
                                         .slot);
  CHECK_FALSE(added.failed);

  Worktree_snapshot list =
      settle_worktrees(client.request_worktrees(root).slot);
  REQUIRE(list.entries.has_value());
  const Worktree_info *entry = find_worktree(*list.entries, linked);
  REQUIRE(entry != nullptr);
  CHECK(entry->branch == "feature-k12");

  // The optional base commit must be honoured (the -b + -- + positional
  // composition the duplicate-refusal path never exercises).
  const Git_snapshot with_base = settle_git(
      client.request_worktree_add(root, linked_base,
                                  otter::git::Worktree_add_mode::new_branch,
                                  "feature-k12-b", base)
          .slot);
  CHECK_FALSE(with_base.failed);
  list = settle_worktrees(client.request_worktrees(root).slot);
  REQUIRE(list.entries.has_value());
  const Worktree_info *based = find_worktree(*list.entries, linked_base);
  REQUIRE(based != nullptr);
  CHECK(based->branch == "feature-k12-b");
  CHECK(based->commit_hash == base);

  remove_worktree_force(root, linked);
  remove_worktree_force(root, linked_base);
}

// ---------------------------------------------------------------------------
// raw transport (G-K9)
// ---------------------------------------------------------------------------

TEST_CASE("raw R1 runs the argv untouched and keeps stdout intact") {
  const auto root = make_repo("otter_git_raw_ok");
  otter::git::Client client;
  const otter::git::Git_request request = client.request_raw(
      root, {"rev-parse", "--is-inside-work-tree"});
  CHECK(request.id > 0);
  REQUIRE(request.slot != nullptr);
  const Git_snapshot snapshot = settle_git(request.slot);
  CHECK_FALSE(snapshot.failed);
  CHECK_FALSE(snapshot.no_repo);
  CHECK_FALSE(snapshot.cancelled);
  CHECK(snapshot.exit_code == 0);
  CHECK(snapshot.out == "true\n");
}

TEST_CASE("raw R2 rejects an empty argv and embedded NULs without spawning") {
  const auto root = make_repo("otter_git_raw_invalid");
  otter::git::Client client;

  const otter::git::Git_request empty = client.request_raw(root, {});
  CHECK(empty.id == 0);
  REQUIRE(empty.slot != nullptr);
  const Git_snapshot empty_snapshot = settle_git(empty.slot);
  CHECK(empty_snapshot.failed);
  CHECK(empty_snapshot.error == "empty argv");

  const std::string with_nul("sta\0tus", 6);
  const otter::git::Git_request nul =
      client.request_raw(root, {"status", with_nul});
  CHECK(nul.id == 0);
  const Git_snapshot nul_snapshot = settle_git(nul.slot);
  CHECK(nul_snapshot.failed);
  CHECK(nul_snapshot.error == "argument contains a null byte");

  const otter::git::Git_request no_line = client.request_shell(root, "");
  CHECK(no_line.id == 0);
  const Git_snapshot no_line_snapshot = settle_git(no_line.slot);
  CHECK(no_line_snapshot.failed);
  CHECK(no_line_snapshot.error == "empty command line");

  const std::string nul_line("echo a\0b", 8);
  const otter::git::Git_request line_nul =
      client.request_shell(root, nul_line);
  CHECK(line_nul.id == 0);
  const Git_snapshot line_nul_snapshot = settle_git(line_nul.slot);
  CHECK(line_nul_snapshot.failed);
  CHECK(line_nul_snapshot.error == "command line contains a null byte");
}

TEST_CASE("raw R3 the shell captures flushed stdout") {
  const auto root = make_repo("otter_git_raw_shell");
  otter::git::Client client;
  const otter::git::Git_request request =
      client.request_shell(root, "echo otter-raw-shell");
  CHECK(request.id > 0);
  REQUIRE(request.slot != nullptr);
  const Git_snapshot snapshot = settle_git(request.slot);
  CHECK_FALSE(snapshot.failed);
  CHECK(snapshot.exit_code == 0);
  CHECK(snapshot.out.find("otter-raw-shell") != std::string::npos);
}

TEST_CASE("raw R4 a short timeout settles the shell timed_out") {
  const auto root = make_repo("otter_git_raw_timeout");
  otter::git::Client client;
  // cat-file --batch blocks on stdin (never half-closed by the runner): only
  // the deadline can end it, on both the POSIX shell and cmd.exe.
  const otter::git::Git_request request = client.request_shell(
      root, "git cat-file --batch", std::chrono::milliseconds(10));
  REQUIRE(request.slot != nullptr);
  const Git_snapshot snapshot = settle_git(request.slot);
  CHECK(snapshot.timed_out);
  CHECK_FALSE(snapshot.cancelled);
  CHECK(snapshot.failed);
  CHECK(snapshot.error == "git command timed out");
}

TEST_CASE("raw R5 shutdown while a shell runs settles cancelled") {
  const auto root = make_repo("otter_git_raw_shutdown");
  otter::git::Client client;
  // The marker makes "the child is running" deterministic: once the file
  // exists, the shell has reached the blocking command. Both /bin/sh and
  // cmd.exe parse the redirection and `&&`.
  const otter::git::Git_request request =
      client.request_shell(root, "echo started>raw-marker && git cat-file --batch");
  REQUIRE(request.slot != nullptr);
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (!std::filesystem::exists(root / "raw-marker")) {
    REQUIRE_MESSAGE(std::chrono::steady_clock::now() < deadline,
                    "the shell never reached the blocking command");
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  client.shutdown();
  const Git_snapshot snapshot = settle_git(request.slot);
  CHECK(snapshot.cancelled);
  CHECK_FALSE(snapshot.timed_out);
}

// ---------------------------------------------------------------------------
// Interactive GIT_EDITOR bridge (G-K10): session protocol, accept/reject,
// timeout, shutdown and the startup sweep. Every case points
// OTTER_CACHE_DIR at its own directory so the shared harness cache is never
// touched.
// ---------------------------------------------------------------------------

namespace {

struct Editor_snapshot {
  bool cancelled = false;
  bool timed_out = false;
  bool failed = false;
  std::string error;
  std::string out;
  std::string err;
  int exit_code = -1;
};

Editor_snapshot settle_editor(
    const std::shared_ptr<otter::git::Editor_slot> &slot) {
  REQUIRE(wait_slot(slot));
  std::lock_guard lock(slot->mutex);
  Editor_snapshot snapshot;
  snapshot.cancelled = slot->cancelled;
  snapshot.timed_out = slot->timed_out;
  snapshot.failed = slot->failed;
  snapshot.error = slot->error;
  snapshot.out = slot->out;
  snapshot.err = slot->err;
  snapshot.exit_code = slot->exit_code;
  return snapshot;
}

std::filesystem::path editor_dir(
    const std::shared_ptr<otter::git::Editor_slot> &slot) {
  std::lock_guard lock(slot->mutex);
  return slot->dir;
}

// Waits until the helper has published the request marker, then returns the
// session directory. Empty on the deadline.
std::filesystem::path wait_editor_request(
    const otter::git::Editor_request &request,
    std::chrono::milliseconds timeout = std::chrono::seconds(10)) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  for (;;) {
    const std::filesystem::path dir = editor_dir(request.slot);
    if (!dir.empty() && otter::git::request_present(dir))
      return dir;
    if (std::chrono::steady_clock::now() >= deadline)
      return {};
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
}

// Identity flags plus gpg signing off, so the case does not depend on the
// machine's global git config.
std::vector<std::string> editor_identity_args() {
  return {"-c", "user.name=Otter", "-c", "user.email=otter@example.com",
          "-c", "commit.gpgsign=false"};
}

// The repository has one commit and one staged change, so `commit` reaches
// the editor deterministically.
std::filesystem::path staged_repo(const std::string &name) {
  const auto root = make_repo(name);
  commit_all(root, "base", 0);
  write_file(root / "staged.txt", "staged change\n");
  git_ok(root, {"add", "staged.txt"});
  return root;
}

} // namespace

TEST_CASE("editor E1 an accepted message runs the commit") {
  const Scoped_cache_dir cache(
      otter::test::fresh_temp_dir("otter_git_editor_accept_cache"));
  const auto root = make_repo("otter_git_editor_accept");
  write_file(root / "a.txt", "hello\n");
  git_ok(root, {"add", "a.txt"});

  otter::git::Client client;
  std::vector<std::string> args = editor_identity_args();
  args.push_back("commit");
  const otter::git::Editor_request request =
      client.request_editor(root, std::move(args));
  REQUIRE(request.id > 0);
  REQUIRE(request.slot != nullptr);

  const std::filesystem::path dir = wait_editor_request(request);
  REQUIRE_FALSE(dir.empty());
  CHECK(otter::git::request_present(request.slot));
  REQUIRE(std::filesystem::exists(dir / "message.txt"));

  CHECK(otter::git::complete(dir, true, "subject line\n"));
  const Editor_snapshot snapshot = settle_editor(request.slot);
  CHECK_FALSE(snapshot.cancelled);
  CHECK_FALSE(snapshot.timed_out);
  CHECK_FALSE(snapshot.failed);
  CHECK(snapshot.exit_code == 0);
  // %B reproduces the stored body; git's record terminator adds one '\n'.
  CHECK(git_ok(root, {"log", "-1", "--format=%B"}).out == "subject line\n\n");
  CHECK_FALSE(std::filesystem::exists(dir));
}

TEST_CASE("editor E2 a rejected message fails the commit and keeps HEAD") {
  const Scoped_cache_dir cache(
      otter::test::fresh_temp_dir("otter_git_editor_reject_cache"));
  const auto root = staged_repo("otter_git_editor_reject");
  const std::string head = head_oid(root);

  otter::git::Client client;
  std::vector<std::string> args = editor_identity_args();
  args.push_back("commit");
  const otter::git::Editor_request request =
      client.request_editor(root, std::move(args));
  REQUIRE(request.id > 0);
  const std::filesystem::path dir = wait_editor_request(request);
  REQUIRE_FALSE(dir.empty());

  CHECK(otter::git::complete(dir, false));
  const Editor_snapshot snapshot = settle_editor(request.slot);
  CHECK_FALSE(snapshot.cancelled);
  CHECK_FALSE(snapshot.timed_out);
  CHECK(snapshot.failed);
  CHECK(snapshot.exit_code != 0);
  CHECK(head_oid(root) == head);
  CHECK_FALSE(std::filesystem::exists(dir));
}

TEST_CASE("editor E3 a UTF-8 message round-trips byte for byte") {
  const Scoped_cache_dir cache(
      otter::test::fresh_temp_dir("otter_git_editor_utf8_cache"));
  const auto root = make_repo("otter_git_editor_utf8");
  write_file(root / "a.txt", "hello\n");
  git_ok(root, {"add", "a.txt"});

  otter::git::Client client;
  std::vector<std::string> args = editor_identity_args();
  args.push_back("commit");
  const otter::git::Editor_request request =
      client.request_editor(root, std::move(args));
  REQUIRE(request.id > 0);
  const std::filesystem::path dir = wait_editor_request(request);
  REQUIRE_FALSE(dir.empty());

  const std::string message =
      "\xE7\x89\x88\xE6\x9C\xAC: \xE4\xBF\xAE\xE5\xA4\x8D \xC3\xA9 "
      "\xE2\x80\x94\n\nbody line\n";
  CHECK(otter::git::complete(dir, true, message));
  const Editor_snapshot snapshot = settle_editor(request.slot);
  CHECK_FALSE(snapshot.failed);
  CHECK(snapshot.exit_code == 0);
  CHECK(git_ok(root, {"log", "-1", "--format=%B"}).out == message + "\n");
}

TEST_CASE("editor E4 an empty argv or a NUL is rejected synchronously") {
  const Scoped_cache_dir cache(
      otter::test::fresh_temp_dir("otter_git_editor_invalid_cache"));
  const auto root = make_repo("otter_git_editor_invalid");
  otter::git::Client client;

  const otter::git::Editor_request empty = client.request_editor(root, {});
  CHECK(empty.id == 0);
  CHECK(empty.slot == nullptr);

  const std::string with_nul("comm\0it", 7);
  const otter::git::Editor_request nul =
      client.request_editor(root, {"commit", with_nul});
  CHECK(nul.id == 0);
  CHECK(nul.slot == nullptr);
}

TEST_CASE("editor E5 rebase -i drops the middle commit") {
  const Scoped_cache_dir cache(
      otter::test::fresh_temp_dir("otter_git_editor_rebase_cache"));
  const auto root = make_repo("otter_git_editor_rebase");
  commit_all(root, "one", 0);
  commit_all(root, "two", 1);
  const std::string middle_oid = head_oid(root); // the commit to drop
  commit_all(root, "three", 2);

  otter::git::Client client;
  std::vector<std::string> args = editor_identity_args();
  args.insert(args.end(), {"rebase", "-i", "HEAD~2"});
  const otter::git::Editor_request request =
      client.request_editor(root, std::move(args));
  REQUIRE(request.id > 0);
  const std::filesystem::path dir = wait_editor_request(request);
  REQUIRE_FALSE(dir.empty());

  const std::string todo = read_text(dir / "message.txt");
  REQUIRE(todo.find("pick ") != std::string::npos);
  REQUIRE(todo.find(middle_oid.substr(0, 7)) != std::string::npos);

  // Keep every line except the accepted middle commit's pick.
  std::string filtered;
  bool dropped = false;
  std::size_t start = 0;
  while (start < todo.size()) {
    std::size_t end = todo.find('\n', start);
    if (end == std::string::npos)
      end = todo.size();
    const std::string line = todo.substr(start, end - start);
    start = end + 1;
    if (!dropped && line.rfind("pick ", 0) == 0 &&
        line.find(middle_oid.substr(0, 7)) != std::string::npos) {
      dropped = true;
      continue;
    }
    filtered += line;
    filtered.push_back('\n');
  }
  REQUIRE(dropped);

  CHECK(otter::git::complete(dir, true, filtered));
  const Editor_snapshot snapshot = settle_editor(request.slot);
  CHECK_FALSE(snapshot.cancelled);
  CHECK_FALSE(snapshot.timed_out);
  CHECK_FALSE(snapshot.failed);
  CHECK(snapshot.exit_code == 0);
  CHECK(git_ok(root, {"log", "--format=%s"}).out == "three\none\n");
  CHECK_FALSE(std::filesystem::exists(root / "commit-1.txt"));
  CHECK(std::filesystem::exists(root / "commit-0.txt"));
  CHECK(std::filesystem::exists(root / "commit-2.txt"));
  CHECK_FALSE(std::filesystem::exists(dir));
}

TEST_CASE("editor E6 a short timeout settles timed_out and keeps HEAD") {
  const Scoped_cache_dir cache(
      otter::test::fresh_temp_dir("otter_git_editor_timeout_cache"));
  const auto root = staged_repo("otter_git_editor_timeout");
  const std::string head = head_oid(root);

  otter::git::Client client;
  std::vector<std::string> args = editor_identity_args();
  args.push_back("commit");
  const otter::git::Editor_request request =
      client.request_editor(root, std::move(args),
                            std::chrono::milliseconds(300));
  REQUIRE(request.id > 0);
  // The session directory is published before git starts, so cleanup is
  // asserted without racing the 300ms deadline for the request marker.
  const Editor_snapshot snapshot = settle_editor(request.slot);
  CHECK_FALSE(snapshot.cancelled);
  CHECK(snapshot.timed_out);
  CHECK(snapshot.failed);
  CHECK(snapshot.error.find("timed out") != std::string::npos);
  const std::filesystem::path dir = editor_dir(request.slot);
  CHECK_FALSE(dir.empty());
  CHECK_FALSE(std::filesystem::exists(dir));
  CHECK(head_oid(root) == head);
}

TEST_CASE("editor E7 shutdown cancels a waiting editor") {
  const Scoped_cache_dir cache(
      otter::test::fresh_temp_dir("otter_git_editor_shutdown_cache"));
  const auto root = staged_repo("otter_git_editor_shutdown");
  const std::string head = head_oid(root);

  otter::git::Client client;
  std::vector<std::string> args = editor_identity_args();
  args.push_back("commit");
  const otter::git::Editor_request request =
      client.request_editor(root, std::move(args));
  REQUIRE(request.id > 0);
  const std::filesystem::path dir = wait_editor_request(request);
  REQUIRE_FALSE(dir.empty());

  client.shutdown();
  const Editor_snapshot snapshot = settle_editor(request.slot);
  CHECK(snapshot.cancelled);
  CHECK_FALSE(snapshot.timed_out);
  CHECK_FALSE(snapshot.failed);
  CHECK(head_oid(root) == head);
  CHECK_FALSE(std::filesystem::exists(dir));
}

TEST_CASE("editor E8 the sweep removes only stale session directories") {
  const std::filesystem::path cache_root =
      otter::test::fresh_temp_dir("otter_git_editor_sweep_cache");
  const Scoped_cache_dir cache(cache_root);
  const std::filesystem::path base = cache_root / "git-editor";
  std::filesystem::create_directories(base / "git-edit-old");
  std::filesystem::create_directories(base / "git-edit-fresh");
  std::filesystem::create_directories(base / "unrelated");
  const auto old_time =
      std::filesystem::file_time_type::clock::now() - std::chrono::hours(2);
  std::filesystem::last_write_time(base / "git-edit-old", old_time);

  CHECK(otter::git::sweep_stale_editor_dirs() == 1);
  CHECK_FALSE(std::filesystem::exists(base / "git-edit-old"));
  CHECK(std::filesystem::exists(base / "git-edit-fresh"));
  CHECK(std::filesystem::exists(base / "unrelated"));
}

TEST_CASE("editor E9 a reword rebase drives two editor rounds") {
  const Scoped_cache_dir cache(
      otter::test::fresh_temp_dir("otter_git_editor_reword_cache"));
  const auto root = make_repo("otter_git_editor_reword");
  for (const auto &[file, msg, step] :
       std::vector<std::tuple<std::string, std::string, int>>{
           {"one.txt", "one", 0}, {"two.txt", "two", 1},
           {"three.txt", "three", 2}}) {
    write_file(root / file, msg + "\n");
    git_ok(root, {"add", "-A"});
    commit_with_date(root, msg, step);
  }

  otter::git::Client client;
  std::vector<std::string> args = editor_identity_args();
  for (const char *extra : {"rebase", "-i", "HEAD~2"})
    args.emplace_back(extra);
  const otter::git::Editor_request request =
      client.request_editor(root, std::move(args));
  REQUIRE(request.id > 0);

  const std::filesystem::path dir = wait_editor_request(request);
  REQUIRE_FALSE(dir.empty());
  std::string todo = read_text(dir / "message.txt");
  // Lines are "pick <short-oid> <subject>": reword the "three" commit.
  std::size_t line = 0;
  bool rewound = false;
  while (line < todo.size()) {
    const std::size_t end = todo.find('\n', line);
    const std::string_view row(todo.data() + line,
                               (end == std::string::npos ? todo.size() : end) -
                                   line);
    if (row.find(" three") != std::string_view::npos &&
        row.rfind("pick ", 0) == 0) {
      todo.replace(line, 4, "reword");
      rewound = true;
      break;
    }
    if (end == std::string::npos)
      break;
    line = end + 1;
  }
  REQUIRE(rewound);
  CHECK(otter::git::complete(dir, true, todo));

  // reword opens a SECOND round for the commit message. Wait for the helper
  // to consume round one first: writing the next message while the old
  // request marker is still visible would overwrite the todo being read.
  const auto consumed = std::chrono::steady_clock::now() +
                        std::chrono::seconds(10);
  while (otter::git::request_present(dir) &&
         std::chrono::steady_clock::now() < consumed)
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  const std::filesystem::path second = wait_editor_request(request);
  REQUIRE_FALSE(second.empty());
  CHECK(otter::git::complete(second, true, "reworded three\n"));

  const Editor_snapshot snapshot = settle_editor(request.slot);
  CHECK_FALSE(snapshot.failed);
  CHECK(snapshot.exit_code == 0);
  CHECK(git_ok(root, {"log", "-1", "--format=%s"}).out == "reworded three\n");
  CHECK(git_ok(root, {"rev-list", "--count", "HEAD"}).out == "3\n");
}

TEST_CASE("editor E10 a missing cache directory fails the session") {
  const std::filesystem::path blocker =
      otter::test::fresh_temp_dir("otter_git_editor_nocache");
  {
    std::ofstream out(blocker, std::ios::binary);
    out << "not a directory";
  }
  const otter::test::Scoped_env_var cache("OTTER_CACHE_DIR",
                                          otter::platform::path_to_utf8(blocker).c_str());
  const auto root = make_repo("otter_git_editor_nocache_repo");
  otter::git::Client client;
  std::vector<std::string> args = editor_identity_args();
  args.push_back("commit");
  const otter::git::Editor_request request =
      client.request_editor(root, std::move(args));
  REQUIRE(request.id > 0);
  const Editor_snapshot snapshot = settle_editor(request.slot);
  CHECK(snapshot.failed);
  CHECK_FALSE(snapshot.timed_out);
  CHECK_FALSE(snapshot.error.empty());
}

TEST_CASE("editor E11 complete refuses a removed session directory") {
  const std::filesystem::path dir =
      otter::test::fresh_temp_dir("otter_git_editor_gone");
  std::filesystem::create_directories(dir);
  CHECK(otter::git::complete(dir, true, "x"));
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  CHECK_FALSE(otter::git::complete(dir, true, "x"));
}

TEST_CASE("editor E12 the client destructor sweeps an unsettled session") {
  const std::filesystem::path cache_root =
      otter::test::fresh_temp_dir("otter_git_editor_dtor_cache");
  const Scoped_cache_dir cache(cache_root);
  const auto root = make_repo("otter_git_editor_dtor");
  write_file(root / "a.txt", "hello\n");
  git_ok(root, {"add", "a.txt"});

  std::filesystem::path dir;
  // A hand-made sibling in the same parent: the destructor may only remove
  // the sessions this client created, never the whole directory.
  const std::filesystem::path handmade = cache_root / "git-editor" /
                                         "git-edit-handmade";
  // A recorded leftover whose task never settles: the live session below
  // settles as cancelled during the join and removes its own directory, so
  // only this one makes the destructor sweep the failing mechanism.
  const std::filesystem::path leftover =
      cache_root / "git-editor" / "git-edit-leftover";
  {
    otter::git::Client client;
    std::vector<std::string> args = editor_identity_args();
    args.push_back("commit");
    const otter::git::Editor_request request =
        client.request_editor(root, std::move(args));
    REQUIRE(request.id > 0);
    dir = wait_editor_request(request);
    REQUIRE_FALSE(dir.empty());
    std::filesystem::create_directories(handmade);
    std::filesystem::create_directories(leftover);
    client.record_editor_dir_for_test(leftover);
    // The session stays unsettled: no complete(), no shutdown().
  } // ~Client joins the lanes, then sweeps what it still owns
  CHECK_FALSE(std::filesystem::exists(dir));
  CHECK_FALSE(std::filesystem::exists(leftover));
  CHECK(std::filesystem::exists(handmade));
}

// ---------------------------------------------------------------------------
// Git panel rows (G-V2a)
// ---------------------------------------------------------------------------

namespace {

otter::git::File_status panel_file(std::string path, otter::git::Change index,
                                   otter::git::Change worktree,
                                   bool unmerged = false,
                                   std::string orig = {}) {
  otter::git::File_status file;
  file.path = std::move(path);
  file.index = index;
  file.worktree = worktree;
  file.unmerged = unmerged;
  file.orig_path = std::move(orig);
  return file;
}

} // namespace

TEST_CASE("git panel rows group by stage and sort by path") {
  using otter::git::Change;
  otter::git::Repo_status status;
  status.files = {
      panel_file("z-staged.txt", Change::modified, Change::none),
      panel_file("a-staged.txt", Change::added, Change::modified), // AM
      panel_file("m-work.txt", Change::none, Change::modified),
      panel_file("b-new.txt", Change::none, Change::untracked),
      panel_file("c-conflict.txt", Change::unmerged, Change::unmerged, true),
      panel_file("old.txt", Change::renamed, Change::none, false, "orig.txt"),
  };
  const auto rows = otter::git::build_git_panel_rows(status);
  REQUIRE(rows.size() == 9);
  CHECK(rows[0].kind == otter::git::Git_panel_row::Kind::header);
  CHECK(rows[0].text == "Staged (3)");
  CHECK(rows[1].text == "AM a-staged.txt"); // the index owns an AM row
  CHECK(rows[2].text == "R  old.txt <- orig.txt");
  CHECK(rows[2].path == "old.txt");
  CHECK(rows[3].text == "M  z-staged.txt");
  CHECK(rows[4].text == "Unstaged (2)");
  CHECK(rows[5].text == " ? b-new.txt");
  CHECK(rows[6].text == " M m-work.txt");
  CHECK(rows[7].text == "Conflicts (1)");
  CHECK(rows[8].text == "UU c-conflict.txt");
  CHECK(rows[8].index == 'U');
  CHECK(rows[1].index == 'A');
  CHECK(rows[1].worktree == 'M');
}

TEST_CASE("git panel rows carry no header for empty groups") {
  using otter::git::Change;
  otter::git::Repo_status status;
  status.files = {panel_file("only.txt", Change::none, Change::untracked)};
  const auto rows = otter::git::build_git_panel_rows(status);
  REQUIRE(rows.size() == 2);
  CHECK(rows[0].text == "Unstaged (1)");
  CHECK(rows[1].text == " ? only.txt");
}

TEST_CASE("git panel rows are empty for a clean snapshot") {
  otter::git::Repo_status status;
  CHECK(otter::git::build_git_panel_rows(status).empty());
}

// -- merge markers (G-V4) --------------------------------------------------

TEST_CASE("merge markers: one region parses labels and accepts each side") {
  using otter::git::Accept_side;
  const std::string text = "before\n"
                           "<<<<<<< HEAD\n"
                           "our line\n"
                           "=======\n"
                           "their line\n"
                           ">>>>>>> feature\n"
                           "after\n";
  const auto regions = otter::git::find_conflict_regions(text);
  REQUIRE(regions.size() == 1);
  const otter::git::Conflict_region &region = regions.front();
  const std::size_t start_line = text.find("<<<<<<<");
  const std::size_t separator_line = text.find("=======");
  const std::size_t end_line = text.find(">>>>>>>");
  const std::size_t after_end = text.find('\n', end_line) + 1;
  CHECK(region.begin == start_line);
  CHECK(region.ours_end == separator_line);
  CHECK(region.separator == separator_line);
  CHECK(region.end == after_end);
  CHECK(region.ours_label == "HEAD");
  CHECK(region.theirs_label == "feature");
  CHECK(otter::git::has_conflict_markers(text));
  CHECK(otter::git::accept_replacement(text, region, Accept_side::ours) ==
        "our line\n");
  CHECK(otter::git::accept_replacement(text, region, Accept_side::theirs) ==
        "their line\n");
  CHECK(otter::git::accept_replacement(text, region, Accept_side::both) ==
        "our line\ntheir line\n");
}

TEST_CASE("merge markers: diff3 base is excluded from the accepted sides") {
  using otter::git::Accept_side;
  const std::string text = "<<<<<<< HEAD\n"
                           "ours\n"
                           "||||||| base\n"
                           "base\n"
                           "=======\n"
                           "theirs\n"
                           ">>>>>>> topic\n";
  const auto regions = otter::git::find_conflict_regions(text);
  REQUIRE(regions.size() == 1);
  const otter::git::Conflict_region &region = regions.front();
  CHECK(region.ours_end == text.find("|||||||"));
  CHECK(region.separator == text.find("======="));
  CHECK(region.end == text.size());
  CHECK(region.ours_label == "HEAD");
  CHECK(region.theirs_label == "topic");
  CHECK(otter::git::accept_replacement(text, region, Accept_side::ours) ==
        "ours\n");
  CHECK(otter::git::accept_replacement(text, region, Accept_side::theirs) ==
        "theirs\n");
  CHECK(otter::git::accept_replacement(text, region, Accept_side::both) ==
        "ours\ntheirs\n");
}

TEST_CASE("merge markers: malformed sequences yield no region") {
  // Empty input.
  CHECK(otter::git::find_conflict_regions("").empty());
  CHECK_FALSE(otter::git::has_conflict_markers(""));
  // Unclosed: no separator, no end.
  CHECK(otter::git::find_conflict_regions("<<<<<<< HEAD\nours\n").empty());
  // No separator.
  CHECK(otter::git::find_conflict_regions(
            "<<<<<<< HEAD\nours\n>>>>>>> topic\n")
            .empty());
  // No end marker.
  CHECK(otter::git::find_conflict_regions(
            "<<<<<<< HEAD\nours\n=======\ntheirs\n")
            .empty());
  // Misordered: the end marker precedes the separator.
  CHECK(otter::git::find_conflict_regions(
            "<<<<<<< HEAD\nours\n>>>>>>> topic\n=======\ntheirs\n")
            .empty());
  // Eight '<' is ordinary text, not the 7-character prefix.
  CHECK(otter::git::find_conflict_regions(
            "<<<<<<<< HEAD\nours\n=======\ntheirs\n>>>>>>> topic\n")
            .empty());
  // Marker characters not at a line start are ordinary text.
  CHECK(otter::git::find_conflict_regions(
            "x <<<<<<< HEAD\nours\n=======\ntheirs\n>>>>>>> topic\n")
            .empty());
}

TEST_CASE("merge markers: multiple regions stay ordered and disjoint") {
  using otter::git::Accept_side;
  const std::string text = "a\n"
                           "<<<<<<< A\n"
                           "one\n"
                           "=======\n"
                           "two\n"
                           ">>>>>>> B\n"
                           "mid\n"
                           "<<<<<<< C\n"
                           "three\n"
                           "=======\n"
                           "four\n"
                           ">>>>>>> D\n"
                           "z\n";
  const auto regions = otter::git::find_conflict_regions(text);
  REQUIRE(regions.size() == 2);
  CHECK(regions[0].begin < regions[0].end);
  CHECK(regions[0].end <= regions[1].begin);
  CHECK(regions[0].ours_label == "A");
  CHECK(regions[0].theirs_label == "B");
  CHECK(regions[1].ours_label == "C");
  CHECK(regions[1].theirs_label == "D");
  CHECK(otter::git::accept_replacement(text, regions[0], Accept_side::ours) ==
        "one\n");
  CHECK(otter::git::accept_replacement(text, regions[1],
                                       Accept_side::theirs) == "four\n");
}

TEST_CASE("merge markers: CRLF offsets, labels and replacements") {
  using otter::git::Accept_side;
  const std::string text = "<<<<<<< HEAD\r\n"
                           "ours\r\n"
                           "=======\r\n"
                           "theirs\r\n"
                           ">>>>>>> feature\r\n";
  const auto regions = otter::git::find_conflict_regions(text);
  REQUIRE(regions.size() == 1);
  const otter::git::Conflict_region &region = regions.front();
  CHECK(region.begin == 0);
  CHECK(region.ours_end == text.find("======="));
  CHECK(region.end == text.size());
  CHECK(region.ours_label == "HEAD");
  CHECK(region.theirs_label == "feature");
  CHECK(otter::git::accept_replacement(text, region, Accept_side::ours) ==
        "ours\r\n");
  CHECK(otter::git::accept_replacement(text, region, Accept_side::theirs) ==
        "theirs\r\n");
  CHECK(otter::git::accept_replacement(text, region, Accept_side::both) ==
        "ours\r\ntheirs\r\n");
}

TEST_CASE("merge markers: empty sides accept as empty bytes") {
  using otter::git::Accept_side;
  const std::string empty_ours = "<<<<<<< O\n=======\nT\n>>>>>>> X\n";
  auto regions = otter::git::find_conflict_regions(empty_ours);
  REQUIRE(regions.size() == 1);
  CHECK(otter::git::accept_replacement(empty_ours, regions.front(),
                                       Accept_side::ours) == "");
  CHECK(otter::git::accept_replacement(empty_ours, regions.front(),
                                       Accept_side::theirs) == "T\n");
  CHECK(otter::git::accept_replacement(empty_ours, regions.front(),
                                       Accept_side::both) == "T\n");

  const std::string empty_theirs = "<<<<<<< O\nO\n=======\n>>>>>>> X\n";
  regions = otter::git::find_conflict_regions(empty_theirs);
  REQUIRE(regions.size() == 1);
  CHECK(otter::git::accept_replacement(empty_theirs, regions.front(),
                                       Accept_side::ours) == "O\n");
  CHECK(otter::git::accept_replacement(empty_theirs, regions.front(),
                                       Accept_side::theirs) == "");
  CHECK(otter::git::accept_replacement(empty_theirs, regions.front(),
                                       Accept_side::both) == "O\n");

  const std::string empty_both = "<<<<<<< O\n=======\n>>>>>>> X\n";
  regions = otter::git::find_conflict_regions(empty_both);
  REQUIRE(regions.size() == 1);
  CHECK(otter::git::accept_replacement(empty_both, regions.front(),
                                       Accept_side::both) == "");
  // The 7-byte prefix needs no separator space; the label follows it.
  const std::string tight =
      "<<<<<<<O\nO\n=======\nT\n>>>>>>>X\n";
  regions = otter::git::find_conflict_regions(tight);
  REQUIRE(regions.size() == 1);
  CHECK(regions.front().ours_label == "O");
  CHECK(regions.front().theirs_label == "X");
}

TEST_CASE("merge markers: boundary lines and a nested start") {
  using otter::git::Accept_side;
  using otter::git::accept_replacement;
  using otter::git::find_conflict_regions;
  using otter::git::has_conflict_markers;

  // An end marker at EOF with no trailing newline still closes the region
  // and the theirs side excludes the marker line.
  const std::string eof_text = "<<<<<<< A\nx\n=======\ny\n>>>>>>> B";
  auto regions = find_conflict_regions(eof_text);
  REQUIRE(regions.size() == 1);
  CHECK(regions.front().end == eof_text.size());
  CHECK(accept_replacement(eof_text, regions.front(), Accept_side::theirs) ==
        "y\n");

  // Eight '<', '=' or '>' are ordinary text, never markers.
  const std::string eight = "<<<<<<<< nope\n=======\ny\n>>>>>>>> nope\n";
  CHECK(find_conflict_regions(eight).empty());
  CHECK_FALSE(has_conflict_markers(eight));

  // A separator as the final line opens nothing (no end marker).
  CHECK(find_conflict_regions("<<<<<<< A\nx\n=======\n").empty());

  // A nested start inside the theirs section closes nothing of its own; the
  // outer candidate is discarded and the inner markers form their own
  // region (hand-edited input, but the regions must never overlap).
  const std::string nested =
      "<<<<<<< A\nx\n=======\ny\n<<<<<<< B\nz\n=======\nw\n>>>>>>> D\n";
  regions = find_conflict_regions(nested);
  REQUIRE(regions.size() == 1);
  CHECK(regions.front().ours_label == "B");
  CHECK(regions.front().theirs_label == "D");
  CHECK(accept_replacement(nested, regions.front(), Accept_side::both) ==
        "z\nw\n");

  // A second separator discards the candidate: never a partial region.
  CHECK(find_conflict_regions(
            "<<<<<<< A\nx\n=======\ny\n=======\nz\n>>>>>>> B\n")
            .empty());
}

// ---------------------------------------------------------------------------
// G-L3: the overwrite verdict (pure truth table)
// ---------------------------------------------------------------------------

namespace {

otter::git::File_status
overwrite_row(std::string path, otter::git::Change index,
              otter::git::Change worktree, bool unmerged = false,
              std::string orig = {}) {
  otter::git::File_status row;
  row.path = std::move(path);
  row.index = index;
  row.worktree = worktree;
  row.unmerged = unmerged;
  row.orig_path = std::move(orig);
  return row;
}

otter::git::Repo_status
status_with(std::vector<otter::git::File_status> files) {
  otter::git::Repo_status status;
  status.files = std::move(files);
  return status;
}

std::vector<std::string> paths_of(std::initializer_list<const char *> items) {
  std::vector<std::string> out;
  for (const char *item : items)
    out.push_back(item);
  return out;
}

} // namespace

TEST_CASE("merge markers: a chunked scan matches the whole-buffer scan") {
  // The draw path feeds this scanner the Document's chunk views; a chunk
  // boundary may split a 7-byte prefix, the eighth-repeat check or a CRLF
  // at any byte. Every chunk size must reproduce the whole-buffer regions
  // exactly (labels stay empty on the streaming path).
  const std::string texts[] = {
      "zero\n<<<<<<< HEAD\nours\n=======\ntheirs\n>>>>>>> feature\nlast\n",
      "a\n<<<<<<< HEAD\nours\n||||||| base\nbase\n=======\ntheirs\n"
      ">>>>>>> feature\n",
      "<<<<<<< A\r\nours\r\n=======\r\ntheirs\r\n>>>>>>> B\r\n",
      "<<<<<<< A\nx\n=======\ny\n>>>>>>> B", // no trailing newline
      "<<<<<<< A\n",
      "title\n=======\nbody\n",
      "<<<<<<<< nope\n=======\n",
      "x\n<<<<<<< A\n=======\n=======\n>>>>>>> B\n",
      "<<<<<<< A\nx\n<<<<<<< B\nz\n=======\nw\n>>>>>>> D\n",
      "",
  };
  const std::size_t sizes[] = {1, 2, 3, 7, 8, 9, 4096};
  for (const std::string &text : texts) {
    const auto expected = otter::git::find_conflict_regions(text);
    for (const std::size_t size : sizes) {
      otter::git::Conflict_scan scan;
      std::vector<otter::git::Conflict_region> got;
      for (std::size_t offset = 0; offset < text.size(); offset += size) {
        scan.feed(offset, std::string_view(text).substr(offset, size));
        for (auto &region : scan.take())
          got.push_back(std::move(region));
      }
      scan.finish();
      for (auto &region : scan.take())
        got.push_back(std::move(region));
      REQUIRE(got.size() == expected.size());
      for (std::size_t i = 0; i < got.size(); ++i) {
        CHECK(got[i].begin == expected[i].begin);
        CHECK(got[i].ours_end == expected[i].ours_end);
        CHECK(got[i].separator == expected[i].separator);
        CHECK(got[i].end == expected[i].end);
        CHECK(got[i].theirs_begin == expected[i].theirs_begin);
        CHECK(got[i].ours_label.empty());
        CHECK(got[i].theirs_label.empty());
      }
    }
  }
}

TEST_CASE("overwrite O1 a clean tree never overwrites") {
  const Repo_status status = status_with({});
  const std::vector<std::string> touched = paths_of({"a.txt"});
  const std::vector<std::string> tracked = paths_of({"a.txt"});
  const auto verdict = otter::git::evaluate_overwrite(
      status, touched, tracked, {}, "feature", otter::git::Overwrite_op::checkout);
  CHECK(verdict.kind == otter::git::Overwrite_kind::clean);
  CHECK(verdict.exit_code() == 0);
  CHECK(verdict.paths.empty());
}

TEST_CASE("overwrite O2 a dirty path the target does not touch is clean") {
  const Repo_status status = status_with(
      {overwrite_row("b.txt", otter::git::Change::none,
                     otter::git::Change::modified)});
  const std::vector<std::string> touched = paths_of({"a.txt"});
  const auto verdict = otter::git::evaluate_overwrite(
      status, touched, {}, {}, "feature", otter::git::Overwrite_op::checkout);
  CHECK(verdict.kind == otter::git::Overwrite_kind::clean);
}

TEST_CASE("overwrite O3 a dirty overlap is an overwrite") {
  const Repo_status status = status_with(
      {overwrite_row("a.txt", otter::git::Change::none,
                     otter::git::Change::modified)});
  const std::vector<std::string> touched = paths_of({"a.txt"});
  const auto verdict = otter::git::evaluate_overwrite(
      status, touched, {}, {}, "feature", otter::git::Overwrite_op::checkout);
  CHECK(verdict.kind == otter::git::Overwrite_kind::would_overwrite);
  CHECK(verdict.exit_code() == 1);
  REQUIRE(verdict.paths.size() == 1);
  CHECK(verdict.paths[0] == "a.txt");
  CHECK(verdict.payload() == "a.txt");
}

TEST_CASE("overwrite O4 a staged-only change and an unmerged row count") {
  const std::vector<std::string> touched = paths_of({"a.txt", "b.txt"});
  const Repo_status staged = status_with(
      {overwrite_row("a.txt", otter::git::Change::modified,
                     otter::git::Change::none)});
  auto verdict = otter::git::evaluate_overwrite(
      staged, touched, {}, {}, "feature", otter::git::Overwrite_op::checkout);
  CHECK(verdict.kind == otter::git::Overwrite_kind::would_overwrite);

  const Repo_status unmerged = status_with({overwrite_row(
      "b.txt", otter::git::Change::unmerged, otter::git::Change::unmerged,
      true)});
  verdict = otter::git::evaluate_overwrite(
      unmerged, touched, {}, {}, "feature", otter::git::Overwrite_op::checkout);
  CHECK(verdict.kind == otter::git::Overwrite_kind::would_overwrite);
  REQUIRE(verdict.paths.size() == 1);
  CHECK(verdict.paths[0] == "b.txt");
}

TEST_CASE("overwrite O5 an untracked collision with a target-tracked path "
          "counts") {
  const Repo_status status = status_with(
      {overwrite_row("a.txt", otter::git::Change::none,
                     otter::git::Change::untracked)});
  const std::vector<std::string> touched; // the target does not change a.txt
  const std::vector<std::string> tracked = paths_of({"a.txt", "b.txt"});
  auto verdict = otter::git::evaluate_overwrite(
      status, touched, tracked, {}, "feature",
      otter::git::Overwrite_op::checkout);
  CHECK(verdict.kind == otter::git::Overwrite_kind::would_overwrite);
  REQUIRE(verdict.paths.size() == 1);
  CHECK(verdict.paths[0] == "a.txt");

  const Repo_status unrelated = status_with(
      {overwrite_row("other.txt", otter::git::Change::none,
                     otter::git::Change::untracked)});
  verdict = otter::git::evaluate_overwrite(
      unrelated, touched, tracked, {}, "feature",
      otter::git::Overwrite_op::checkout);
  CHECK(verdict.kind == otter::git::Overwrite_kind::clean);
}

TEST_CASE("overwrite O6 a deletion in the target collides with a local "
          "modification") {
  const Repo_status status = status_with(
      {overwrite_row("gone.txt", otter::git::Change::none,
                     otter::git::Change::modified)});
  const std::vector<std::string> touched = paths_of({"gone.txt"});
  const auto verdict = otter::git::evaluate_overwrite(
      status, touched, {}, {}, "feature", otter::git::Overwrite_op::checkout);
  CHECK(verdict.kind == otter::git::Overwrite_kind::would_overwrite);
}

TEST_CASE("overwrite O7 either side of a rename collides") {
  const Repo_status status = status_with({overwrite_row(
      "new.txt", otter::git::Change::renamed, otter::git::Change::none, false,
      "old.txt")});
  auto verdict = otter::git::evaluate_overwrite(
      status, paths_of({"old.txt"}), {}, {}, "feature",
      otter::git::Overwrite_op::checkout);
  CHECK(verdict.kind == otter::git::Overwrite_kind::would_overwrite);
  verdict = otter::git::evaluate_overwrite(
      status, paths_of({"new.txt"}), {}, {}, "feature",
      otter::git::Overwrite_op::checkout);
  CHECK(verdict.kind == otter::git::Overwrite_kind::would_overwrite);
  verdict = otter::git::evaluate_overwrite(
      status, paths_of({"elsewhere.txt"}), {}, {}, "feature",
      otter::git::Overwrite_op::checkout);
  CHECK(verdict.kind == otter::git::Overwrite_kind::clean);
}

TEST_CASE("overwrite O8 ignored rows never count") {
  const Repo_status status = status_with(
      {overwrite_row("a.txt", otter::git::Change::none,
                     otter::git::Change::ignored),
       overwrite_row("b.txt", otter::git::Change::ignored,
                     otter::git::Change::none)});
  const std::vector<std::string> touched = paths_of({"a.txt", "b.txt"});
  const std::vector<std::string> tracked = paths_of({"a.txt", "b.txt"});
  const auto verdict = otter::git::evaluate_overwrite(
      status, touched, tracked, {}, "feature",
      otter::git::Overwrite_op::checkout);
  CHECK(verdict.kind == otter::git::Overwrite_kind::clean);
}

TEST_CASE("overwrite O9 a merge uses the same overlap but never reports a "
          "worktree") {
  otter::git::Worktree_info elsewhere;
  elsewhere.branch = "feature";
  elsewhere.is_current = false;
  elsewhere.path = "/tmp/somewhere";
  const std::vector<otter::git::Worktree_info> worktrees{elsewhere};
  const Repo_status status = status_with(
      {overwrite_row("a.txt", otter::git::Change::none,
                     otter::git::Change::modified)});

  // A branch checked out elsewhere is legal to merge: no exit 2.
  auto verdict = otter::git::evaluate_overwrite(
      status, paths_of({"b.txt"}), {}, worktrees, "feature",
      otter::git::Overwrite_op::merge);
  CHECK(verdict.kind == otter::git::Overwrite_kind::clean);

  verdict = otter::git::evaluate_overwrite(
      status, paths_of({"a.txt"}), {}, worktrees, "feature",
      otter::git::Overwrite_op::merge);
  CHECK(verdict.kind == otter::git::Overwrite_kind::would_overwrite);

  // A checkout does report it, before any dirtiness is considered.
  verdict = otter::git::evaluate_overwrite(
      status, paths_of({"a.txt"}), {}, worktrees, "feature",
      otter::git::Overwrite_op::checkout);
  CHECK(verdict.kind == otter::git::Overwrite_kind::worktree_elsewhere);
  CHECK(verdict.exit_code() == 2);
}

TEST_CASE("overwrite O10 the current worktree branch is a clean checkout") {
  otter::git::Worktree_info current;
  current.branch = "feature";
  current.is_current = true;
  const Repo_status status = status_with(
      {overwrite_row("a.txt", otter::git::Change::none,
                     otter::git::Change::modified)});
  const std::vector<otter::git::Worktree_info> worktrees{current};
  const auto verdict = otter::git::evaluate_overwrite(
      status, paths_of({"a.txt"}), {}, worktrees, "feature",
      otter::git::Overwrite_op::checkout);
  CHECK(verdict.kind == otter::git::Overwrite_kind::clean);
}

TEST_CASE("overwrite O11 paths are sorted, deduped and capped at 50") {
  std::vector<otter::git::File_status> files;
  std::vector<std::string> touched;
  for (int i = 0; i < 60; ++i) {
    char name[16];
    std::snprintf(name, sizeof(name), "f%02d.txt", i);
    files.push_back(overwrite_row(name, otter::git::Change::none,
                                  otter::git::Change::modified));
    touched.push_back(name);
  }
  // A duplicate in both the dirty set and the touched set (rename source)
  // must collapse.
  files.push_back(overwrite_row("b.txt", otter::git::Change::none,
                                otter::git::Change::modified));
  touched.push_back("b.txt");
  touched.push_back("b.txt");
  const auto verdict = otter::git::evaluate_overwrite(
      status_with(std::move(files)), touched, {}, {}, "feature",
      otter::git::Overwrite_op::checkout);
  CHECK(verdict.kind == otter::git::Overwrite_kind::would_overwrite);
  REQUIRE(verdict.paths.size() == 50);
  CHECK(std::is_sorted(verdict.paths.begin(), verdict.paths.end()));
  CHECK(std::adjacent_find(verdict.paths.begin(), verdict.paths.end()) ==
        verdict.paths.end());
}

// ---------------------------------------------------------------------------
// G-L3: the client probe (end to end)
// ---------------------------------------------------------------------------

TEST_CASE("overwrite W1 the client probe reports clean for a matching tree") {
  const auto root = make_commit_repo("otter_git_overwrite_clean");
  const std::string base = current_branch(root);
  git_ok(root, {"branch", "feature"});
  otter::git::Client client;

  auto snapshot = settle_git(client
                                 .request_would_overwrite(
                                     root, "feature",
                                     otter::git::Overwrite_op::checkout)
                                 .slot);
  CHECK_FALSE(snapshot.failed);
  CHECK_FALSE(snapshot.no_repo);
  CHECK(snapshot.exit_code == 0);
  CHECK(snapshot.out.empty());
  CHECK_FALSE(base.empty());
}

TEST_CASE("overwrite W2 the client probe reports an overlap and an untracked "
          "collision") {
  const auto root = make_commit_repo("otter_git_overwrite_dirty");
  const std::string base = current_branch(root);
  git_ok(root, {"checkout", "-q", "-b", "feature"});
  write_file(root / "a.txt", "feature\n");
  write_file(root / "c.txt", "tracked in feature\n");
  git_ok(root, {"add", "-A"});
  commit_with_date(root, "feature edit", 1);
  git_ok(root, {"checkout", "-q", base});

  // One local modification on a path the target changes.
  write_file(root / "a.txt", "local\n");
  otter::git::Client client;
  auto snapshot = settle_git(client
                                 .request_would_overwrite(
                                     root, "feature",
                                     otter::git::Overwrite_op::checkout)
                                 .slot);
  CHECK_FALSE(snapshot.failed);
  CHECK(snapshot.exit_code == 1);
  CHECK(snapshot.out == "a.txt");

  // An untracked path the target adds: checkout would refuse to clobber it.
  git_ok(root, {"checkout", "-q", "--", "a.txt"});
  write_file(root / "c.txt", "untracked local\n");
  snapshot = settle_git(client
                            .request_would_overwrite(
                                root, "feature",
                                otter::git::Overwrite_op::checkout)
                            .slot);
  CHECK_FALSE(snapshot.failed);
  CHECK(snapshot.exit_code == 1);
  CHECK(snapshot.out == "c.txt");
}

TEST_CASE("overwrite W2b a rename in the target attributes both sides") {
  const auto root = make_commit_repo("otter_git_overwrite_rename");
  const std::string base = current_branch(root);
  git_ok(root, {"checkout", "-q", "-b", "feature"});
  git_ok(root, {"mv", "a.txt", "renamed.txt"});
  commit_with_date(root, "feature rename", 1);
  git_ok(root, {"checkout", "-q", base});

  // The local modification sits on the rename SOURCE: the -z name-status
  // record must contribute both sides for the intersection to see it.
  write_file(root / "a.txt", "local\n");
  otter::git::Client client;
  const auto snapshot = settle_git(client
                                       .request_would_overwrite(
                                           root, "feature",
                                           otter::git::Overwrite_op::checkout)
                                       .slot);
  CHECK_FALSE(snapshot.failed);
  CHECK(snapshot.exit_code == 1);
  CHECK(snapshot.out == "a.txt");
}

TEST_CASE("overwrite W3 the client probe reports a linked worktree") {  const auto root = make_commit_repo("otter_git_overwrite_worktree");
  const std::string base = current_branch(root);
  git_ok(root, {"branch", "feature"});
  const std::filesystem::path parent =
      otter::test::fresh_temp_dir("otter_git_overwrite_wt");
  std::filesystem::create_directories(parent);
  const std::filesystem::path linked = parent / "linked";
  git_ok(root, {"worktree", "add", otter::platform::path_to_utf8(linked), "feature"});

  otter::git::Client client;
  const auto snapshot = settle_git(
      client
          .request_would_overwrite(root, "feature",
                                   otter::git::Overwrite_op::checkout)
          .slot);
  CHECK_FALSE(snapshot.failed);
  CHECK(snapshot.exit_code == 2);
  // git spells worktree paths with forward slashes; compare in that form so
  // the expectation matches on Windows too.
  const std::u8string bytes = linked.generic_u8string();
  CHECK(snapshot.out ==
        std::string(reinterpret_cast<const char *>(bytes.data()),
                    bytes.size()));
  CHECK(current_branch(root) == base);
  git_ok(root, {"worktree", "remove", "--force", otter::platform::path_to_utf8(linked)});
}

TEST_CASE("overwrite W4 the client probe reports a merge already up to date "
          "and a merge overlap") {
  const auto root = make_commit_repo("otter_git_overwrite_merge");
  const std::string base = current_branch(root);
  git_ok(root, {"branch", "feature"});
  otter::git::Client client;

  // feature == HEAD: the merge is "Already up to date".
  auto snapshot = settle_git(
      client
          .request_would_overwrite(root, "feature",
                                   otter::git::Overwrite_op::merge)
          .slot);
  CHECK_FALSE(snapshot.failed);
  CHECK(snapshot.exit_code == 0);

  // feature changes b.txt; a local edit on b.txt overlaps.
  git_ok(root, {"checkout", "-q", "feature"});
  write_file(root / "b.txt", "feature\n");
  git_ok(root, {"add", "-A"});
  commit_with_date(root, "feature b", 1);
  git_ok(root, {"checkout", "-q", base});
  write_file(root / "b.txt", "local\n");
  snapshot = settle_git(
      client
          .request_would_overwrite(root, "feature",
                                   otter::git::Overwrite_op::merge)
          .slot);
  CHECK_FALSE(snapshot.failed);
  CHECK(snapshot.exit_code == 1);
  CHECK(snapshot.out == "b.txt");
}

TEST_CASE("overwrite W5 the client probe rejects an invalid target without a "
          "process") {
  const auto root = make_commit_repo("otter_git_overwrite_invalid");
  otter::git::Client client;
  for (const char *bad : {"", "-x", std::string("\x01").c_str()}) {
    const auto request = client.request_would_overwrite(
        root, bad, otter::git::Overwrite_op::checkout);
    CHECK(request.id == 0);
    const auto snapshot = settle_git(request.slot);
    CHECK(snapshot.failed);
    CHECK(snapshot.exit_code == -1);
  }
  const std::string with_nul("a\0b", 3);
  const auto request = client.request_would_overwrite(
      root, with_nul, otter::git::Overwrite_op::checkout);
  CHECK(request.id == 0);
  const auto snapshot = settle_git(request.slot);
  CHECK(snapshot.failed);
}

// ---------------------------------------------------------------------------
// G18-EXT5: the untracked enumeration (-unormal / -uall)
// ---------------------------------------------------------------------------

TEST_CASE("status untracked mode: normal aggregates a nested dir, all lists "
          "its files") {
  const auto root = make_commit_repo("otter_git_untracked_mode");
  std::filesystem::create_directories(root / "nest" / "b");
  write_file(root / "nest" / "a.txt", "a\n");
  write_file(root / "nest" / "b" / "c.txt", "c\n");

  const auto untracked_paths = [](otter::git::Client &client,
                                  const std::filesystem::path &repo) {
    auto request = client.request_status(repo);
    REQUIRE(wait_slot(request.slot));
    std::lock_guard lock(request.slot->mutex);
    REQUIRE_FALSE(request.slot->failed);
    REQUIRE(request.slot->status.has_value());
    std::vector<std::string> paths;
    for (const auto &file : request.slot->status->files)
      if (file.index == otter::git::Change::untracked ||
          file.worktree == otter::git::Change::untracked)
        paths.push_back(file.path);
    return paths;
  };

  otter::git::Client client;
  CHECK(client.untracked_mode() == otter::git::Untracked_mode::normal);
  // The default (-unormal) reports the whole directory as one row.
  auto paths = untracked_paths(client, root);
  REQUIRE(paths.size() == 1);
  CHECK(paths[0] == "nest/");

  client.set_untracked_mode(otter::git::Untracked_mode::all);
  CHECK(client.untracked_mode() == otter::git::Untracked_mode::all);
  paths = untracked_paths(client, root);
  REQUIRE(paths.size() == 2);
  CHECK(std::find(paths.begin(), paths.end(), "nest/a.txt") != paths.end());
  CHECK(std::find(paths.begin(), paths.end(), "nest/b/c.txt") != paths.end());
}

TEST_CASE("overwrite W6 the untracked mode reaches the overwrite probe") {
  const auto root = make_commit_repo("otter_git_overwrite_untracked_mode");
  const std::string base = current_branch(root);
  git_ok(root, {"checkout", "-q", "-b", "feature"});
  std::filesystem::create_directories(root / "nest");
  write_file(root / "nest" / "a.txt", "feature\n");
  git_ok(root, {"add", "-A"});
  commit_with_date(root, "feature nest", 1);
  git_ok(root, {"checkout", "-q", base});

  // The same path is untracked locally, nested in a directory. Under
  // -unormal status reports one "nest/" row, which matches no tracked path,
  // so the probe stays clean; -uall reports the file and the collision is
  // seen.
  std::filesystem::create_directories(root / "nest");
  write_file(root / "nest" / "a.txt", "local\n");

  otter::git::Client client;
  auto snapshot = settle_git(client.request_would_overwrite(
      root, "feature", otter::git::Overwrite_op::checkout).slot);
  CHECK_FALSE(snapshot.failed);
  CHECK(snapshot.exit_code == 0);

  client.set_untracked_mode(otter::git::Untracked_mode::all);
  snapshot = settle_git(client.request_would_overwrite(
      root, "feature", otter::git::Overwrite_op::checkout).slot);
  CHECK_FALSE(snapshot.failed);
  CHECK(snapshot.exit_code == 1);
  CHECK(snapshot.out.find("nest/a.txt") != std::string::npos);
}

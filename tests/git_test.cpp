#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN

#include "doctest.h"

#include "env_helper.h"
#include "git/client.h"
#include "git/command.h"
#include "git/executor.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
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

std::filesystem::path make_repo(const std::string &name) {
  const std::filesystem::path dir = otter::test::fresh_temp_dir(name);
  std::filesystem::create_directories(dir);
  REQUIRE(otter::git::run(dir, {"init", "-q"}, otter::git::k_local_timeout)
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
                           linked.string()},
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

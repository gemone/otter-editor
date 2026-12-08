#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN

#include "doctest.h"

#include "env_helper.h"
#include "git/command.h"
#include "git/executor.h"

#include <chrono>
#include <filesystem>
#include <map>
#include <string>
#include <system_error>
#include <thread>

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

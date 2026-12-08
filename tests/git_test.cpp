#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN

#include "doctest.h"

#include "env_helper.h"
#include "git/command.h"

#include <chrono>
#include <filesystem>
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

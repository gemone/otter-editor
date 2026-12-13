#define DOCTEST_CONFIG_IMPLEMENT

#include "doctest.h"

#include "env_helper.h"
#include "platform/config.h"
#include "process/process.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#else
#include <unistd.h>
#endif

namespace {

// The test binary doubles as the child: these modes run before doctest so
// the parent exercises a real process on both platforms. Raw fd I/O, not
// stdio: fread would block until its buffer fills, so a short write from
// the parent would never be echoed back.
int echo_child(bool with_stderr, int exit_code) {
#ifdef _WIN32
  const int in_fd = ::_fileno(stdin);
  const int out_fd = ::_fileno(stdout);
  (void)::_setmode(in_fd, _O_BINARY);
  (void)::_setmode(out_fd, _O_BINARY);
  (void)::_setmode(::_fileno(stderr), _O_BINARY);
#else
  const int in_fd = STDIN_FILENO;
  const int out_fd = STDOUT_FILENO;
#endif
  if (with_stderr) {
    std::fputs("child-stderr\n", stderr);
    std::fflush(stderr);
  }
  char buffer[8192];
  for (;;) {
#ifdef _WIN32
    const int got = ::_read(in_fd, buffer, sizeof buffer);
#else
    const ssize_t got = ::read(in_fd, buffer, sizeof buffer);
#endif
    if (got <= 0)
      break;
    int offset = 0;
    while (offset < got) {
#ifdef _WIN32
      const int written = ::_write(out_fd, buffer + offset, got - offset);
#else
      const ssize_t written = ::write(out_fd, buffer + offset,
                                      static_cast<std::size_t>(got - offset));
#endif
      if (written <= 0)
        return 1;
      offset += written;
    }
  }
  return exit_code;
}

// The environment probe: echoes the value of one variable, or "<unset>" so
// an inherited variable and a set-but-empty one stay distinguishable.
int env_child(const char *name) {
#ifdef _WIN32
  // The cases compare exact bytes: text mode would turn the trailing newline
  // into CRLF and every expectation would miss on Windows only.
  (void)::_setmode(::_fileno(stdout), _O_BINARY);
#endif
  const char *value = std::getenv(name);
  std::fputs(value != nullptr ? value : "<unset>", stdout);
  std::fputc('\n', stdout);
  std::fflush(stdout);
  return 0;
}

struct Capture {
  mutable std::mutex mtx;
  std::string out;
  std::string err;

  void add_out(std::string_view bytes) {
    std::lock_guard lock(mtx);
    out.append(bytes);
  }
  void add_err(std::string_view bytes) {
    std::lock_guard lock(mtx);
    err.append(bytes);
  }
  std::size_t out_size() const {
    std::lock_guard lock(mtx);
    return out.size();
  }
  std::size_t err_size() const {
    std::lock_guard lock(mtx);
    return err.size();
  }
  std::string out_copy() const {
    std::lock_guard lock(mtx);
    return out;
  }
  std::string err_copy() const {
    std::lock_guard lock(mtx);
    return err;
  }
};

std::string self_path() {
  std::filesystem::path path = otter::platform::executable_dir();
#ifdef _WIN32
  path /= "test_process.exe";
#else
  path /= "test_process";
#endif
  return path.string();
}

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

otter::process::Spawn_options
options_for_command(Capture &capture, std::string command,
                    std::vector<std::string> args) {
  otter::process::Spawn_options options;
  options.command = std::move(command);
  options.args = std::move(args);
  options.on_stdout = [&capture](std::string_view bytes) {
    capture.add_out(bytes);
  };
  options.on_stderr = [&capture](std::string_view bytes) {
    capture.add_err(bytes);
  };
  return options;
}

otter::process::Spawn_options options_for(Capture &capture,
                                          std::vector<std::string> args) {
  return options_for_command(capture, self_path(), std::move(args));
}

otter::process::Spawn_options
options_for_env(Capture &capture, std::vector<std::string> args,
                std::vector<std::pair<std::string, std::string>> env) {
  auto options = options_for(capture, std::move(args));
  options.env = std::move(env);
  return options;
}

} // namespace

// The bulk writer: dumps a payload far larger than a pipe buffer and exits,
// so the reader cannot have finished in one read when the parent stops it.
int bulk_child(int bytes) {
#ifdef _WIN32
  const int out_fd = ::_fileno(stdout);
  (void)::_setmode(out_fd, _O_BINARY);
#else
  const int out_fd = STDOUT_FILENO;
#endif
  constexpr int k_chunk = 8192;
  const std::string block(k_chunk, 'x');
  int remaining = bytes;
  while (remaining > 0) {
    const std::size_t want =
        remaining > k_chunk ? k_chunk : static_cast<std::size_t>(remaining);
#ifdef _WIN32
    const int written =
        ::_write(out_fd, block.data(), static_cast<unsigned>(want));
#else
    const ssize_t written = ::write(out_fd, block.data(), want);
#endif
    if (written <= 0)
      return 1;
    remaining -= static_cast<int>(written);
  }
  return 0;
}

int main(int argc, char **argv) {
  if (argc >= 2 && std::strcmp(argv[1], "--echo-child") == 0)
    return echo_child(false, 0);
  if (argc >= 2 && std::strcmp(argv[1], "--stderr-child") == 0)
    return echo_child(true, 0);
  if (argc >= 3 && std::strcmp(argv[1], "--exit-child") == 0)
    return std::atoi(argv[2]);
  if (argc >= 3 && std::strcmp(argv[1], "--env-child") == 0)
    return env_child(argv[2]);
  if (argc >= 3 && std::strcmp(argv[1], "--bulk-child") == 0)
    return bulk_child(std::atoi(argv[2]));

  doctest::Context context;
  context.applyCommandLine(argc, argv);
  return context.run();
}

TEST_CASE("process echoes stdin to stdout") {
  Capture capture;
  auto child = otter::process::spawn(options_for(capture, {"--echo-child"}));
  REQUIRE(child);
  REQUIRE(child->write("hello\n"));
  REQUIRE(wait_until([&] { return capture.out_size() >= 6; }));
  CHECK(capture.out_copy() == "hello\n");
  child->stop();
  CHECK_FALSE(child->alive());
  CHECK(child->exit_code() == 0);
}

TEST_CASE("process moves a payload larger than the pipe buffer") {
  Capture capture;
  auto child = otter::process::spawn(options_for(capture, {"--echo-child"}));
  REQUIRE(child);
  std::string payload(1024 * 1024, 'x');
  for (std::size_t i = 0; i < payload.size(); i += 4093)
    payload[i] = static_cast<char>('a' + (i / 4093) % 26);
  REQUIRE(child->write(payload));
  REQUIRE(wait_until([&] { return capture.out_size() == payload.size(); },
                     std::chrono::seconds(15)));
  CHECK(capture.out_copy() == payload);
  child->stop();
}

TEST_CASE("process forwards stderr") {
  Capture capture;
  auto child = otter::process::spawn(options_for(capture, {"--stderr-child"}));
  REQUIRE(child);
  REQUIRE(wait_until([&] { return capture.err_size() >= 13; }));
  CHECK(capture.err_copy().find("child-stderr") != std::string::npos);
  child->stop();
  CHECK(child->exit_code() == 0);
}

TEST_CASE("process reports the exit code") {
  Capture capture;
  auto child =
      otter::process::spawn(options_for(capture, {"--exit-child", "7"}));
  REQUIRE(child);
  REQUIRE(wait_until([&] { return !child->alive(); }));
  CHECK(child->exit_code() == 7);
  child->stop();
}

TEST_CASE("stop terminates a child that waits for input") {
  Capture capture;
  auto child = otter::process::spawn(options_for(capture, {"--echo-child"}));
  REQUIRE(child);
  CHECK(child->alive());
  child->stop();
  CHECK_FALSE(child->alive());
  CHECK(child->exit_code() == 0);
}

TEST_CASE("process injects an environment variable") {
  Capture capture;
  auto child = otter::process::spawn(options_for_env(
      capture, {"--env-child", "OTTER_PROCESS_INJECTED"},
      {{"OTTER_PROCESS_INJECTED", "injected"}}));
  REQUIRE(child);
  REQUIRE(wait_until([&] { return capture.out_size() >= 9; }));
  CHECK(capture.out_copy() == "injected\n");
  child->stop();
  CHECK(child->exit_code() == 0);
}

TEST_CASE("an environment override wins over the inherited value") {
  otter::test::set_env_var("OTTER_PROCESS_OVERRIDE", "inherited");
  Capture capture;
  auto child = otter::process::spawn(options_for_env(
      capture, {"--env-child", "OTTER_PROCESS_OVERRIDE"},
      {{"OTTER_PROCESS_OVERRIDE", "overridden"}}));
  REQUIRE(child);
  REQUIRE(wait_until([&] { return capture.out_size() >= 11; }));
  CHECK(capture.out_copy() == "overridden\n");
  child->stop();
  CHECK(child->exit_code() == 0);
  otter::test::unset_env_var("OTTER_PROCESS_OVERRIDE");
}

TEST_CASE("stop still delivers everything the child wrote") {
  // The payload cannot be drained in one read, so a capture that gives up as
  // soon as stop() is called loses the tail — and the child it is reaping is
  // exactly the fast-exit case git's command runner hits.
  constexpr std::size_t k_bytes = 1 << 20;
  Capture capture;
  auto child = otter::process::spawn(
      options_for(capture, {"--bulk-child", std::to_string(k_bytes)}));
  REQUIRE(child);
  child->stop();
  CHECK(child->exit_code() == 0);
  CHECK(capture.out_size() == k_bytes);
}

TEST_CASE("a child that exits at once still has its output captured") {
  // Capture must not race the reap: a caller that waits for the exit and only
  // then reads (git's command runner does exactly that) used to see exit 0
  // with empty output when the child finished before the reader thread was
  // scheduled.
  int empty = 0;
  for (int i = 0; i < 100; ++i) {
    Capture capture;
    auto child = otter::process::spawn(
        options_for_env(capture, {"--env-child", "OTTER_PROCESS_FAST"},
                        {{"OTTER_PROCESS_FAST", "fast"}}));
    REQUIRE(child);
    while (child->alive())
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    child->stop();
    if (child->exit_code() != 0 || capture.out_copy() != "fast\n")
      ++empty;
  }
  CHECK(empty == 0);
}

TEST_CASE("unrelated variables are still inherited when overrides apply") {
  otter::test::set_env_var("OTTER_PROCESS_INHERITED", "kept");
  Capture capture;
  auto child = otter::process::spawn(options_for_env(
      capture, {"--env-child", "OTTER_PROCESS_INHERITED"},
      {{"OTTER_PROCESS_UNRELATED", "other"}}));
  REQUIRE(child);
  REQUIRE(wait_until([&] { return capture.out_size() >= 5; }));
  CHECK(capture.out_copy() == "kept\n");
  child->stop();
  CHECK(child->exit_code() == 0);
  otter::test::unset_env_var("OTTER_PROCESS_INHERITED");
}

TEST_CASE("an empty override list inherits the environment unchanged") {
  otter::test::set_env_var("OTTER_PROCESS_PLAIN", "plain");
  Capture capture;
  auto child =
      otter::process::spawn(options_for(capture, {"--env-child", "OTTER_PROCESS_PLAIN"}));
  REQUIRE(child);
  REQUIRE(wait_until([&] { return capture.out_size() >= 6; }));
  CHECK(capture.out_copy() == "plain\n");
  child->stop();
  CHECK(child->exit_code() == 0);
  otter::test::unset_env_var("OTTER_PROCESS_PLAIN");
}

#ifndef _WIN32
TEST_CASE("an overridden PATH resolves a bare command") {
  const std::filesystem::path dir =
      otter::test::fresh_temp_dir("otter_process_path");
  std::filesystem::create_directories(dir);
  const std::filesystem::path script = dir / "otter-path-probe";
  {
    std::ofstream out(script);
    out << "#!/bin/sh\necho path-hit\n";
  }
  std::filesystem::permissions(
      script, std::filesystem::perms::owner_exec |
                  std::filesystem::perms::owner_read |
                  std::filesystem::perms::owner_write,
      std::filesystem::perm_options::add);

  Capture capture;
  otter::process::Spawn_options options;
  options.command = "otter-path-probe";
  options.env = {{"PATH", dir.string()}};
  options.on_stdout = [&capture](std::string_view bytes) {
    capture.add_out(bytes);
  };
  auto child = otter::process::spawn(std::move(options));
  REQUIRE(child);
  REQUIRE(wait_until([&] { return !child->alive(); }));
  CHECK(child->exit_code() == 0);
  CHECK(capture.out_copy() == "path-hit\n");
  child->stop();
}

TEST_CASE("a missing command exits 127 like execvp") {
  otter::process::Spawn_options options;
  options.command = "otter-no-such-command-xyz";
  options.env = {{"PATH", "/nonexistent-otter-dir"}};
  auto child = otter::process::spawn(std::move(options));
  REQUIRE(child); // fork succeeds; the exec is what fails
  REQUIRE(wait_until([&] { return !child->alive(); }));
  CHECK(child->exit_code() == 127);
  child->stop();
}
#else
TEST_CASE("a missing command fails to spawn on Windows") {
  otter::process::Spawn_options options;
  options.command = "otter-no-such-command-xyz";
  CHECK_FALSE(otter::process::spawn(std::move(options)));
}
#endif

#ifndef _WIN32
TEST_CASE("another child does not hold this child's stdin open") {
  Capture first_capture;
  Capture second_capture;
  auto first =
      otter::process::spawn(options_for(first_capture, {"--echo-child"}));
  REQUIRE(first);
  auto second =
      otter::process::spawn(options_for(second_capture, {"--echo-child"}));
  REQUIRE(second);
  // An echo proves the second child has execed, so it has already closed the
  // pipe ends it inherited from the first spawn (were they not close-on-exec).
  REQUIRE(second->write("ready\n"));
  REQUIRE(wait_until([&] { return second_capture.out_size() >= 6; }));
  first->stop();
  // Exit code 0 means EOF; -1 means stop() escalated to SIGTERM.
  CHECK(first->exit_code() == 0);
  second->stop();
}
#endif

#ifdef _WIN32
namespace {

std::filesystem::path write_echo_shim(const std::filesystem::path &dir,
                                      const std::string &name) {
  std::filesystem::create_directories(dir);
  const std::filesystem::path path = dir / name;
  std::ofstream out(path);
  out << "@echo off\r\n\"" << self_path() << "\" --echo-child\r\n";
  return path;
}

} // namespace

TEST_CASE("process runs a .cmd shim") {
  const auto dir =
      std::filesystem::temp_directory_path() / "otter_process_shim";
  std::filesystem::remove_all(dir);
  const auto shim = write_echo_shim(dir, "echo_child.cmd");

  Capture capture;
  auto child =
      otter::process::spawn(options_for_command(capture, shim.string(), {}));
  REQUIRE(child);
  REQUIRE(child->write("shim\n"));
  REQUIRE(wait_until([&] { return capture.out_size() >= 5; }));
  CHECK(capture.out_copy() == "shim\n");
  child->stop();
  CHECK(child->exit_code() == 0);
  std::filesystem::remove_all(dir);
}

TEST_CASE("stop kills the whole process tree") {
  const auto dir =
      std::filesystem::temp_directory_path() / "otter_process_tree";
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  const auto marker = dir / "alive.txt";
  const auto shim = dir / "tree.cmd";
  {
    std::ofstream out(shim);
    out << "@echo off\r\n"
        << "start \"\" /b cmd /c \"ping -n 3 127.0.0.1 >nul & echo alive > "
           "alive.txt\"\r\n"
        << "ping -n 60 127.0.0.1 >nul\r\n";
  }

  Capture capture;
  auto options = options_for_command(capture, shim.string(), {});
  options.cwd = dir.string();
  auto child = otter::process::spawn(std::move(options));
  REQUIRE(child);
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  child->stop();
  // The grandchild would write the marker after ~2 s if it survived.
  std::this_thread::sleep_for(std::chrono::seconds(4));
  CHECK_FALSE(std::filesystem::exists(marker));
  std::filesystem::remove_all(dir);
}

TEST_CASE("process resolves a bare .cmd name on PATH") {
  const auto dir =
      std::filesystem::temp_directory_path() / "otter_process_path";
  std::filesystem::remove_all(dir);
  (void)write_echo_shim(dir, "otter_echo_shim.cmd");

  const char *old_path = std::getenv("PATH");
  const std::string saved_path = old_path != nullptr ? old_path : "";
  otter::test::set_env_var("PATH", (dir.string() + ";" + saved_path).c_str());

  Capture capture;
  auto child = otter::process::spawn(
      options_for_command(capture, "otter_echo_shim", {}));
  otter::test::set_env_var("PATH", saved_path.c_str()); // resolution is done

  REQUIRE(child);
  REQUIRE(child->write("path\n"));
  REQUIRE(wait_until([&] { return capture.out_size() >= 5; }));
  CHECK(capture.out_copy() == "path\n");
  child->stop();
  CHECK(child->exit_code() == 0);
  std::filesystem::remove_all(dir);
}
#endif

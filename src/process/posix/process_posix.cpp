#include "process/process.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <mutex>
#include <poll.h>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

// The live environment block (glibc/macOS declare it in libc, not in a
// header). Declared at global scope: inside a namespace it would name a
// different symbol.
extern char **environ;

namespace otter::process {

namespace {

void set_nonblocking(int fd) {
  const int flags = fcntl(fd, F_GETFL, 0);
  if (flags >= 0)
    (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

// No pipe2 on macOS. The child's dup2 clears the flag on fds 0/1/2, so this
// only keeps one server's pipe ends out of every other server's process.
void set_cloexec(int fd) {
  const int flags = fcntl(fd, F_GETFD, 0);
  if (flags >= 0)
    (void)fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
}

bool make_pipe(int fds[2]) {
  if (::pipe(fds) != 0)
    return false;
  set_cloexec(fds[0]);
  set_cloexec(fds[1]);
  return true;
}

bool write_all(int fd, std::string_view bytes) {
  std::size_t offset = 0;
  while (offset < bytes.size()) {
    const ssize_t written =
        ::write(fd, bytes.data() + offset, bytes.size() - offset);
    if (written > 0) {
      offset += static_cast<std::size_t>(written);
      continue;
    }
    if (written < 0 && errno == EINTR)
      continue;
    if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      pollfd p{fd, POLLOUT, 0};
      if (::poll(&p, 1, 2000) > 0)
        continue;
    }
    return false;
  }
  return true;
}

// execvpe does not exist on macOS, and execvp cannot take an explicit
// block, so the program is resolved against the effective PATH in the
// parent — before fork, where allocation is still safe. A name containing a
// slash is passed through verbatim (execvp semantics: relative to the
// child's cwd after chdir).
std::string resolve_program(
    const std::string &command,
    const std::vector<std::pair<std::string, std::string>> &overrides,
    const std::string &cwd) {
  if (command.empty() || command.find('/') != std::string::npos)
    return command;

  const std::string *path_override = nullptr;
  for (const auto &[name, value] : overrides) {
    if (name == "PATH")
      path_override = &value; // last override wins, matching execve
  }
  std::string path;
  if (path_override != nullptr) {
    path = *path_override;
  } else if (const char *inherited = std::getenv("PATH")) {
    path = inherited;
  }
  if (path.empty())
    path = "/usr/local/bin:/usr/bin:/bin";

  std::size_t start = 0;
  while (start <= path.size()) {
    std::size_t end = path.find(':', start);
    if (end == std::string::npos)
      end = path.size();
    std::string dir = path.substr(start, end - start);
    if (dir.empty())
      dir = "."; // an empty PATH element means the current directory
    // A relative PATH entry names a location under the CHILD's working
    // directory, not the parent's: execvp resolves after chdir. Join the
    // target cwd here so the pre-fork access() check tests the same file
    // execve will run.
    std::string base = dir;
    if (!cwd.empty() && dir.front() != '/') {
      base = cwd;
      if (base.back() != '/')
        base.push_back('/');
      base += dir;
    }
    const std::string candidate = base + "/" + command;
    struct stat info {};
    if (::stat(candidate.c_str(), &info) == 0 && S_ISREG(info.st_mode) &&
        ::access(candidate.c_str(), X_OK) == 0)
      return candidate;
    if (end == path.size())
      break;
    start = end + 1;
  }
  // Not found: execve fails and the child exits 127, the same outcome an
  // execvp miss gives.
  return command;
}

// Merges overrides over the inherited environ. Both vectors are filled in
// the parent; the child only reads the stable pointers and calls execve,
// never allocating after fork.
void build_environment(
    const std::vector<std::pair<std::string, std::string>> &overrides,
    std::vector<std::string> &storage, std::vector<char *> &pointers) {
  // Last override wins, matching resolve_program's PATH scan: a duplicated
  // name must not leave two entries whose getenv order disagrees with the
  // program actually resolved.
  std::vector<std::pair<std::string, std::string>> effective;
  effective.reserve(overrides.size());
  for (const auto &entry : overrides) {
    bool replaced = false;
    for (auto &existing : effective) {
      if (existing.first == entry.first) {
        existing.second = entry.second;
        replaced = true;
        break;
      }
    }
    if (!replaced)
      effective.push_back(entry);
  }
  const auto overridden = [&effective](std::string_view name) {
    for (const auto &override_entry : effective) {
      if (override_entry.first == name)
        return true;
    }
    return false;
  };
  for (char **entry = environ; entry != nullptr && *entry != nullptr;
       ++entry) {
    const std::string_view text(*entry);
    const std::size_t eq = text.find('=');
    if (eq != std::string_view::npos && overridden(text.substr(0, eq)))
      continue;
    storage.emplace_back(text);
  }
  for (const auto &override_entry : effective) {
    std::string entry = override_entry.first;
    entry.push_back('=');
    entry += override_entry.second;
    storage.push_back(std::move(entry));
  }
  pointers.reserve(storage.size() + 1);
  for (std::string &entry : storage)
    pointers.push_back(entry.data());
  pointers.push_back(nullptr);
}

} // namespace

class Child_posix final : public Child {
public:
  explicit Child_posix(Spawn_options options) : options_(std::move(options)) {
    ok_ = start();
  }
  ~Child_posix() override { stop(); }

  Child_posix(const Child_posix &) = delete;
  Child_posix &operator=(const Child_posix &) = delete;

  bool ok() const { return ok_; }

  bool write(std::string_view bytes) override {
    if (!alive_.load() || stdin_fd_ < 0)
      return false;
    std::lock_guard lock(write_mtx_);
    if (!write_all(stdin_fd_, bytes)) {
      alive_ = false;
      return false;
    }
    return true;
  }

  bool alive() override {
    if (!alive_.load())
      return false;
    std::lock_guard lock(state_mtx_);
    if (pid_ <= 0 || reaped_)
      return alive_.load();
    int status = 0;
    const pid_t reaped = ::waitpid(pid_, &status, WNOHANG);
    if (reaped == pid_) {
      exit_code_ = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
      reaped_ = true;
      alive_ = false;
    }
    return alive_.load();
  }

  int exit_code() const override {
    std::lock_guard lock(state_mtx_);
    return exit_code_;
  }

  void stop() override {
    if (stopped_)
      return;
    stopped_ = true;
    alive_ = false;
    if (stdin_fd_ >= 0) {
      ::close(stdin_fd_); // the child sees EOF on stdin
      stdin_fd_ = -1;
    }

    {
      std::lock_guard lock(state_mtx_);
      if (pid_ > 0 && !reaped_) {
        int status = 0;
        bool done = false;
        for (int i = 0; i < 50 && !done; ++i) {
          if (::waitpid(pid_, &status, WNOHANG) == pid_)
            done = true;
          else
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (!done) {
          ::kill(pid_, SIGTERM);
          for (int i = 0; i < 30 && !done; ++i) {
            if (::waitpid(pid_, &status, WNOHANG) == pid_)
              done = true;
            else
              std::this_thread::sleep_for(std::chrono::milliseconds(10));
          }
        }
        if (!done) {
          ::kill(pid_, SIGKILL);
          (void)::waitpid(pid_, &status, 0);
        }
        exit_code_ = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        reaped_ = true;
        pid_ = -1;
      }
    }
    // The child is gone, so no more bytes can appear: the reader may now do
    // its final drain and finish. Reaping first is what makes the capture
    // complete — a fast child (git rev-parse exits in a few milliseconds)
    // writes and exits while the reader thread may not have been scheduled
    // yet, and stopping the reader before the reap dropped those bytes,
    // yielding exit 0 with empty output.
    stopping_ = true;
    if (reader_.joinable())
      reader_.join();
    if (stdout_fd_ >= 0) {
      ::close(stdout_fd_);
      stdout_fd_ = -1;
    }
    if (stderr_fd_ >= 0) {
      ::close(stderr_fd_);
      stderr_fd_ = -1;
    }
  }

private:
  bool start() {
    int in[2] = {-1, -1};
    int out[2] = {-1, -1};
    int err[2] = {-1, -1};
    if (!make_pipe(in))
      return false;
    if (!make_pipe(out)) {
      ::close(in[0]);
      ::close(in[1]);
      return false;
    }
    if (!make_pipe(err)) {
      ::close(in[0]);
      ::close(in[1]);
      ::close(out[0]);
      ::close(out[1]);
      return false;
    }

    // A child that dies mid-write must surface as a write error, not as a
    // process-killing SIGPIPE.
    std::signal(SIGPIPE, SIG_IGN);

    // Built before fork: in the child another thread may hold the malloc lock,
    // so the child must not allocate. The string pointers are stable members.
    std::vector<char *> argv;
    argv.reserve(options_.args.size() + 2);
    argv.push_back(const_cast<char *>(options_.command.c_str()));
    for (const auto &arg : options_.args)
      argv.push_back(const_cast<char *>(arg.c_str()));
    argv.push_back(nullptr);

    // The same no-allocation-after-fork rule applies to the environment:
    // the merged block and the PATH resolution happen here. With no
    // overrides the child keeps plain execvp, preserving its exact
    // semantics.
    const bool inject_env = !options_.env.empty();
    std::string resolved_program;
    std::vector<std::string> env_storage;
    std::vector<char *> env_pointers;
    if (inject_env) {
      resolved_program =
          resolve_program(options_.command, options_.env, options_.cwd);
      build_environment(options_.env, env_storage, env_pointers);
    }

    const pid_t pid = ::fork();
    if (pid < 0) {
      ::close(in[0]);
      ::close(in[1]);
      ::close(out[0]);
      ::close(out[1]);
      ::close(err[0]);
      ::close(err[1]);
      return false;
    }
    if (pid == 0) {
      ::dup2(in[0], STDIN_FILENO);
      ::dup2(out[1], STDOUT_FILENO);
      ::dup2(err[1], STDERR_FILENO);
      ::close(in[0]);
      ::close(in[1]);
      ::close(out[0]);
      ::close(out[1]);
      ::close(err[0]);
      ::close(err[1]);
      if (!options_.cwd.empty() && ::chdir(options_.cwd.c_str()) != 0)
        ::_exit(126);
      if (inject_env)
        ::execve(resolved_program.c_str(), argv.data(), env_pointers.data());
      else
        ::execvp(options_.command.c_str(), argv.data());
      ::_exit(127);
    }

    ::close(in[0]);
    ::close(out[1]);
    ::close(err[1]);
    pid_ = pid;
    stdin_fd_ = in[1];
    stdout_fd_ = out[0];
    stderr_fd_ = err[0];
    set_nonblocking(stdin_fd_);
    set_nonblocking(stdout_fd_);
    set_nonblocking(stderr_fd_);
    alive_ = true;
    reader_ = std::thread([this] { reader_loop(); });
    return true;
  }

  void reader_loop() {
    char buffer[8192];
    bool stdout_open = true;
    bool stderr_open = true;
    // The loop runs to EOF; stopping_ only ever asks for one last drain, so
    // bytes buffered while the reader was being scheduled are never dropped.
    while (stdout_open || stderr_open) {
      const bool finishing = stopping_.load();
      pollfd fds[2] = {{stdout_open ? stdout_fd_ : -1, POLLIN, 0},
                       {stderr_open ? stderr_fd_ : -1, POLLIN, 0}};
      const int ready = ::poll(fds, 2, finishing ? 0 : 100);
      if (ready < 0) {
        if (errno == EINTR)
          continue;
        break;
      }
      if (ready == 0) {
        if (finishing)
          break; // stop() asked to finish and nothing was left to drain
        continue;
      }
      bool progressed = false;
      if (stdout_open && (fds[0].revents & (POLLIN | POLLHUP)) != 0) {
        const ssize_t got = ::read(stdout_fd_, buffer, sizeof buffer);
        if (got > 0) {
          if (options_.on_stdout)
            options_.on_stdout({buffer, static_cast<std::size_t>(got)});
          progressed = true;
        } else if (got == 0 || (errno != EAGAIN && errno != EWOULDBLOCK &&
                                errno != EINTR)) {
          stdout_open = false;
        }
      }
      if (stderr_open && (fds[1].revents & (POLLIN | POLLHUP)) != 0) {
        const ssize_t got = ::read(stderr_fd_, buffer, sizeof buffer);
        if (got > 0) {
          if (options_.on_stderr)
            options_.on_stderr({buffer, static_cast<std::size_t>(got)});
          progressed = true;
        } else if (got == 0 || (errno != EAGAIN && errno != EWOULDBLOCK &&
                                errno != EINTR)) {
          stderr_open = false;
        }
      }
      if (finishing && !progressed)
        break; // the pipe is drained: nothing more can arrive
    }
  }

  Spawn_options options_;
  bool ok_ = false;
  bool stopped_ = false;
  pid_t pid_ = -1;
  int stdin_fd_ = -1;
  int stdout_fd_ = -1;
  int stderr_fd_ = -1;
  std::thread reader_;
  std::atomic<bool> alive_{false};
  std::atomic<bool> stopping_{false};
  mutable std::mutex state_mtx_;
  bool reaped_ = false;
  int exit_code_ = -1;
  std::mutex write_mtx_;
};

std::unique_ptr<Child> spawn(Spawn_options options) {
  auto child = std::make_unique<Child_posix>(std::move(options));
  if (!child->ok())
    return nullptr;
  return child;
}

} // namespace otter::process

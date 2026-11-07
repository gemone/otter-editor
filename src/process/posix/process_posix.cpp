#include "process/process.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <fcntl.h>
#include <mutex>
#include <poll.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>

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
    stopping_ = true;
    alive_ = false;
    if (stdin_fd_ >= 0) {
      ::close(stdin_fd_); // the child sees EOF on stdin
      stdin_fd_ = -1;
    }
    if (reader_.joinable())
      reader_.join();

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
    while (!stopping_ && (stdout_open || stderr_open)) {
      pollfd fds[2] = {{stdout_open ? stdout_fd_ : -1, POLLIN, 0},
                       {stderr_open ? stderr_fd_ : -1, POLLIN, 0}};
      const int ready = ::poll(fds, 2, 100);
      if (ready < 0) {
        if (errno == EINTR)
          continue;
        break;
      }
      if (ready == 0)
        continue;
      if (stdout_open && (fds[0].revents & (POLLIN | POLLHUP)) != 0) {
        const ssize_t got = ::read(stdout_fd_, buffer, sizeof buffer);
        if (got > 0) {
          if (options_.on_stdout)
            options_.on_stdout({buffer, static_cast<std::size_t>(got)});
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
        } else if (got == 0 || (errno != EAGAIN && errno != EWOULDBLOCK &&
                                errno != EINTR)) {
          stderr_open = false;
        }
      }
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

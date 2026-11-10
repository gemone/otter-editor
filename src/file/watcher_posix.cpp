// Linux inotify backend. The whole translation unit is guarded so the file
// target still compiles on Windows/macOS (where create() returns the
// polling backend). One watch per parent directory; a per-directory name
// set filters out the atomic-save temp files.

#include "file/watcher.h"

#if defined(__linux__)

#include <sys/inotify.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <string>
#include <utility>

namespace otter::file {

namespace {

// Every event type the open-document watching needs. IN_Q_OVERFLOW is a
// global event, not a watch mask bit, and is always reported.
constexpr std::uint32_t kWatchMask = IN_MODIFY | IN_ATTRIB | IN_CLOSE_WRITE |
                                     IN_MOVED_FROM | IN_MOVED_TO | IN_CREATE |
                                     IN_DELETE | IN_DELETE_SELF | IN_MOVE_SELF;

struct Dir {
  int wd = -1;
  std::filesystem::path path;
  std::set<std::string> names;
};

class Inotify_watcher final : public Watcher_base {
public:
  explicit Inotify_watcher(int fd) : fd_(fd) {}
  ~Inotify_watcher() override {
    if (fd_ >= 0)
      ::close(fd_);
  }

  bool native() const override { return fallback_ == nullptr; }

  std::vector<Watch_event> poll() override {
    // A resource-limit fallback replays registrations into the poller; the
    // native watches are gone, so this is the only source.
    if (fallback_)
      return fallback_->poll();

    std::vector<Watch_event> events;
    // MOVED_FROM/MOVED_TO pairing across all reads of this poll() call:
    // a rename between two WATCHED names becomes one "renamed" event.
    std::map<std::uint32_t, std::filesystem::path> moved_from;
    alignas(struct inotify_event) char buffer[64 * 1024];
    for (;;) {
      const ssize_t n = ::read(fd_, buffer, sizeof(buffer));
      if (n < 0) {
        if (errno == EINTR)
          continue;
        break; // EAGAIN/EWOULDBLOCK: the queue is drained
      }
      if (n == 0)
        break;
      for (ssize_t off = 0;
           off + static_cast<ssize_t>(sizeof(struct inotify_event)) <= n;) {
        const auto *event =
            reinterpret_cast<const struct inotify_event *>(buffer + off);
        off += static_cast<ssize_t>(sizeof(struct inotify_event)) + event->len;

        if (event->mask & IN_Q_OVERFLOW) {
          // Events were dropped: keep the registrations, tell the caller to
          // re-read the open document once.
          degraded_ = true;
          continue;
        }
        const auto wd_it = wd_to_dir_.find(event->wd);
        if (wd_it == wd_to_dir_.end())
          continue;
        const auto dir_it = dirs_.find(wd_it->second);
        if (dir_it == dirs_.end())
          continue;
        Dir &dir = dir_it->second;

        if (event->mask & IN_IGNORED) {
          // The kernel dropped this watch (rm_watch or the dir vanished):
          // forget the mapping without inventing events.
          drop_dir(wd_it->first);
          continue;
        }
        if (event->mask & (IN_DELETE_SELF | IN_MOVE_SELF)) {
          // The watched directory itself is gone: every name in it with it.
          for (const auto &name : dir.names)
            events.push_back({Watch_kind::deleted, dir.path / name});
          drop_dir(wd_it->first);
          continue;
        }
        if (event->len == 0 || event->name[0] == '\0')
          continue;
        const std::string name(event->name);
        if (!dir.names.contains(name))
          continue; // a save temp or a sibling: not one of ours
        const std::filesystem::path full = dir.path / name;
        if (event->mask & IN_MOVED_FROM) {
          // Hold it until the batch end (or a matching MOVED_TO) so a
          // rename between watched names is not reported as delete+create.
          moved_from[event->cookie] = full;
        } else if (event->mask & IN_MOVED_TO) {
          const auto paired = moved_from.find(event->cookie);
          if (paired != moved_from.end()) {
            events.push_back({Watch_kind::renamed, full});
            moved_from.erase(paired);
          } else {
            // An external atomic save renames a temp over the watched name:
            // the temp's MOVED_FROM was filtered out, so this is a create.
            events.push_back({Watch_kind::created, full});
          }
        } else if (event->mask & IN_DELETE) {
          events.push_back({Watch_kind::deleted, full});
        } else if (event->mask & IN_CREATE) {
          events.push_back({Watch_kind::created, full});
        } else if (event->mask & (IN_MODIFY | IN_CLOSE_WRITE | IN_ATTRIB)) {
          events.push_back({Watch_kind::modified, full});
        }
      }
    }
    // An unpaired MOVED_FROM is a real removal from the watched tree.
    for (const auto &[cookie, path] : moved_from)
      events.push_back({Watch_kind::deleted, path});
    return events;
  }

protected:
  bool add_target(const Target &target) override {
    if (fallback_) {
      fallback_->watch_file(target.path);
      return true;
    }
    const std::string parent = target.parent.native();
    auto dir = dirs_.find(parent);
    if (dir == dirs_.end()) {
      const int wd = ::inotify_add_watch(fd_, parent.c_str(), kWatchMask);
      if (wd < 0) {
        const int err = errno;
        // Watch-table exhaustion: preserve the registration by falling back
        // to polling for the WHOLE watcher (mixed backends would hide events
        // from the directories that did register).
        if (err == ENOSPC || err == EMFILE || err == ENFILE) {
          degrade();
          return true;
        }
        return false; // missing parent, permissions, ...
      }
      dir = dirs_.emplace(parent, Dir{wd, target.parent, {}}).first;
      wd_to_dir_[wd] = parent;
    }
    dir->second.names.insert(target.path.filename().native());
    return true;
  }

  void remove_target(const Target &target) override {
    if (fallback_) {
      fallback_->unwatch(target.path);
      return;
    }
    const auto dir = dirs_.find(target.parent.native());
    if (dir == dirs_.end())
      return;
    dir->second.names.erase(target.path.filename().native());
    if (dir->second.names.empty()) {
      const int wd = dir->second.wd;
      ::inotify_rm_watch(fd_, wd);
      wd_to_dir_.erase(wd);
      dirs_.erase(dir);
    }
  }

  void clear_targets() override {
    if (fallback_) {
      fallback_->unwatch_all();
      return;
    }
    for (const auto &[key, dir] : dirs_)
      if (dir.wd >= 0)
        ::inotify_rm_watch(fd_, dir.wd);
    dirs_.clear();
    wd_to_dir_.clear();
  }

private:
  void drop_dir(std::uint32_t wd) {
    const auto it = wd_to_dir_.find(wd);
    if (it == wd_to_dir_.end())
      return;
    dirs_.erase(it->second);
    wd_to_dir_.erase(it);
  }

  void degrade() {
    degraded_ = true;
    if (fallback_)
      return;
    auto poll = make_poll_watcher();
    if (!poll)
      return;
    // Replay every registration (the base inserted the failing target
    // before calling add_target, so it is already in targets()).
    for (const auto &[key, target] : targets())
      poll->watch_file(target.path);
    fallback_ = std::move(poll);
    for (const auto &[key, dir] : dirs_)
      if (dir.wd >= 0)
        ::inotify_rm_watch(fd_, dir.wd);
    dirs_.clear();
    wd_to_dir_.clear();
  }

  int fd_ = -1;
  // parent path (native string) -> watch state
  std::map<std::string, Dir> dirs_;
  // watch descriptor -> parent path key
  std::map<int, std::string> wd_to_dir_;
  // Non-null once a resource limit forced the polling fallback.
  std::unique_ptr<File_watcher> fallback_;
};

} // namespace

std::unique_ptr<File_watcher> make_inotify_watcher() {
  const int fd = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
  if (fd < 0)
    return nullptr;
  return std::make_unique<Inotify_watcher>(fd);
}

} // namespace otter::file

#endif // defined(__linux__)

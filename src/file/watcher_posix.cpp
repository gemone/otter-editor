// Linux inotify backend. The whole translation unit is guarded so the file
// target still compiles on Windows/macOS (where create() returns the
// polling backend). One watch per directory; file targets filter events by
// a per-directory name set (skipping atomic-save temps), dir targets
// report every name inside their directory.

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

// A MOVED_FROM held for cookie pairing: where the entry moved FROM, and
// whether its directory reported every name (a dir target's listing — the
// held source must still leave it, even when the rename pairs).
struct Held_move {
  std::filesystem::path path;
  bool from_all_names = false;
};

// Every event type the open-document watching needs. IN_Q_OVERFLOW is a
// global event, not a watch mask bit, and is always reported.
constexpr std::uint32_t kWatchMask = IN_MODIFY | IN_ATTRIB | IN_CLOSE_WRITE |
                                     IN_MOVED_FROM | IN_MOVED_TO | IN_CREATE |
                                     IN_DELETE | IN_DELETE_SELF | IN_MOVE_SELF;

struct Dir {
  int wd = -1;
  std::filesystem::path path;
  std::set<std::string> names;
  // True when a watch_dir target uses this watch: every entry name inside
  // is reported (the tree model re-lists idempotently, so no save-temp
  // exclusion applies).
  bool all_names = false;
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
    // a rename between two watched names becomes one "renamed" event; a
    // dir target's source side also reports the removal from its listing
    // (Held_move).
    std::map<std::uint32_t, Held_move> moved_from;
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
          // The watched directory itself is gone: every file target in it
          // with it, plus one deleted event for a dir target naming the
          // watched directory itself.
          for (const auto &name : dir.names)
            events.push_back({Watch_kind::deleted, dir.path / name});
          if (dir.all_names)
            events.push_back({Watch_kind::deleted, dir.path});
          drop_dir(wd_it->first);
          continue;
        }
        if (event->len == 0 || event->name[0] == '\0')
          continue;
        const std::string name(event->name);
        if (!dir.all_names && !dir.names.contains(name))
          continue; // a save temp or a sibling: not one of ours
        const std::filesystem::path full = dir.path / name;
        if (event->mask & IN_MOVED_FROM) {
          // Hold it until the batch end (or a matching MOVED_TO) so a
          // rename between watched names is not reported as delete+create.
          // The source side's dir mode is captured at hold time: by pairing
          // time the dir may have been dropped.
          moved_from[event->cookie] = {full, dir.all_names};
        } else if (event->mask & IN_MOVED_TO) {
          const auto paired = moved_from.find(event->cookie);
          if (paired != moved_from.end()) {
            // The file-watch filter wants only the dest name; a dir
            // target's SOURCE listing must also re-read, or the moved-away
            // entry would linger there forever.
            events.push_back({Watch_kind::renamed, full});
            if (paired->second.from_all_names)
              events.push_back({Watch_kind::deleted, paired->second.path});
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
    for (const auto &[cookie, held] : moved_from)
      events.push_back({Watch_kind::deleted, held.path});
    return events;
  }

protected:
  bool add_target(const Target &target) override {
    if (fallback_) {
      if (target.dir)
        fallback_->watch_dir(target.path);
      else
        fallback_->watch_file(target.path);
      return true;
    }
    if (target.dir) {
      // watch_dir's contract: only a real directory registers —
      // inotify_add_watch would happily take a regular file.
      std::error_code ec;
      if (!std::filesystem::is_directory(target.path, ec) || ec)
        return false;
    }
    // A dir target watches the directory itself; a file target watches its
    // parent. One inotify watch per directory serves both.
    const std::filesystem::path watched_dir =
        target.dir ? target.path : target.parent;
    const std::string dir_key = watched_dir.native();
    auto dir = dirs_.find(dir_key);
    if (dir == dirs_.end()) {
      const int wd = ::inotify_add_watch(fd_, dir_key.c_str(), kWatchMask);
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
      dir = dirs_.emplace(dir_key, Dir{wd, watched_dir, {}, false}).first;
      wd_to_dir_[wd] = dir_key;
    }
    if (target.dir)
      dir->second.all_names = true;
    else
      dir->second.names.insert(target.path.filename().native());
    return true;
  }

  void remove_target(const Target &target) override {
    if (fallback_) {
      fallback_->unwatch(target.path);
      return;
    }
    const std::filesystem::path watched_dir =
        target.dir ? target.path : target.parent;
    const auto dir = dirs_.find(watched_dir.native());
    if (dir == dirs_.end())
      return;
    if (target.dir)
      dir->second.all_names = false;
    else
      dir->second.names.erase(target.path.filename().native());
    if (dir->second.names.empty() && !dir->second.all_names) {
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
    // before calling add_target, so it is already in targets()); dir
    // targets replay through the poller's child sweep and ride along.
    for (const auto &[key, target] : targets())
      poll->watch_file(target.path);
    for (const auto &[key, target] : dir_targets())
      poll->watch_dir(target.path);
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

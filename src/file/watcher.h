// Filesystem watching for open documents. SDL-free and dependency-free, so
// the file target (and its tests) build without a window or a logger.
//
// The Linux backend uses inotify and watches the PARENT directory of every
// registered file, filtering events by exact name: an atomic save
// (temp + rename) therefore shows up as an event for the real name, and the
// save temp itself is never reported. Other platforms poll: the backend
// snapshots (exists, mtime, size) at registration and diffs on every
// poll(). poll() itself never sleeps; the caller owns the cadence (App
// polls native backends every loop iteration and the polling backend once a
// second), which keeps tests free of long sleeps.
//
// Errors are silent values: watch_file() returns false for an unreadable or
// non-existent parent, and every path is normalized with error_code
// overloads. No exception crosses this boundary.

#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace otter::file {

enum class Watch_kind { modified, deleted, created, renamed };

struct Watch_event {
  Watch_kind kind;
  std::filesystem::path path;
};

class File_watcher {
public:
  virtual ~File_watcher() = default;

  // inotify on Linux; polling elsewhere (or when inotify cannot start).
  // Null means this platform has no watcher at all (never happens today,
  // but App degrades to no watching when it does).
  static std::unique_ptr<File_watcher> create();

  // Watch the parent directory of `path` and report events for its name.
  // `path` may not exist yet (the created transition is then reported).
  // Relative paths are resolved against the process cwd. Returns false
  // silently when the parent cannot be watched (missing, not a directory,
  // permissions).
  // watch_file is idempotent for a path already registered; unwatch of an
  // unregistered path is a no-op.
  virtual bool watch_file(const std::filesystem::path &path) = 0;
  virtual void unwatch(const std::filesystem::path &path) = 0;
  virtual void unwatch_all() = 0;
  // True while `path` is registered (same normalization as watch_file).
  virtual bool watching(const std::filesystem::path &path) const = 0;

  // Drain pending events without blocking or sleeping. An empty vector means
  // "nothing happened"; the caller decides how often to call this.
  virtual std::vector<Watch_event> poll() = 0;

  // True when events come from a kernel notification API (inotify) rather
  // than polling. False after a resource-limit fallback to polling.
  virtual bool native() const = 0;
  // True when the watcher lost fidelity: an inotify queue overflow (events
  // were dropped; registrations stay), or a fallback to polling after
  // ENOSPC/EMFILE. The caller should re-read the open file once.
  virtual bool degraded() const = 0;
};

// Shared registration: absolute-path normalization, parent/name splitting,
// deduplication and the backend hooks. Subclasses only implement the
// backend-specific add/remove/clear and poll.
class Watcher_base : public File_watcher {
public:
  bool watch_file(const std::filesystem::path &path) override;
  void unwatch(const std::filesystem::path &path) override;
  void unwatch_all() override;
  bool watching(const std::filesystem::path &path) const override;
  bool degraded() const override { return degraded_; }

protected:
  struct Target {
    std::filesystem::path path;   // absolute, lexically normalized
    std::filesystem::path parent; // absolute parent directory
  };

  // Backend hooks. add_target returns false when registration is impossible
  // for a reason other than a resource limit; the base then drops the entry.
  // A resource-limit failure must be handled inside the backend (switch to
  // polling) and reported as success so the registration survives.
  virtual bool add_target(const Target &target) = 0;
  virtual void remove_target(const Target &target) = 0;
  virtual void clear_targets() = 0;

  const std::map<std::filesystem::path, Target> &targets() const {
    return targets_;
  }
  bool degraded_ = false;

private:
  std::map<std::filesystem::path, Target> targets_;
};

// Testing/fallback factories: the concrete backends are chosen explicitly.
std::unique_ptr<File_watcher> make_poll_watcher();
#if defined(__linux__)
std::unique_ptr<File_watcher> make_inotify_watcher();
#endif

} // namespace otter::file

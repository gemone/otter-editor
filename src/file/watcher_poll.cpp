// Portable watcher backend: stat snapshots diffed on every poll(), plus the
// shared registration base and the platform factory. Always compiled.

#include "file/watcher.h"

#include <cstdint>
#include <system_error>
#include <utility>

namespace otter::file {

namespace {

// Absolute, lexically normalized form; nullopt on a path the OS rejects
// (never on a merely missing file — absolute() does not touch the disk).
std::optional<std::filesystem::path>
normalize(const std::filesystem::path &path) {
  if (path.empty())
    return std::nullopt;
  std::error_code ec;
  auto absolute = std::filesystem::absolute(path, ec);
  if (ec)
    return std::nullopt;
  return absolute.lexically_normal();
}

struct Snapshot {
  bool exists = false;
  std::filesystem::file_time_type mtime{};
  std::uintmax_t size = 0;
};

Snapshot snapshot_of(const std::filesystem::path &path) {
  Snapshot out;
  std::error_code ec;
  out.exists = std::filesystem::exists(path, ec);
  if (!out.exists || ec)
    return out;
  out.mtime = std::filesystem::last_write_time(path, ec);
  if (ec)
    out.mtime = std::filesystem::file_time_type{};
  out.size = std::filesystem::file_size(path, ec);
  if (ec)
    out.size = 0;
  return out;
}

class Poll_watcher final : public Watcher_base {
public:
  bool native() const override { return false; }

  std::vector<Watch_event> poll() override {
    std::vector<Watch_event> events;
    for (auto &[path, before] : snapshots_) {
      const Snapshot now = snapshot_of(path);
      if (!before.exists && now.exists)
        events.push_back({Watch_kind::created, path});
      else if (before.exists && !now.exists)
        events.push_back({Watch_kind::deleted, path});
      else if (before.exists && now.exists &&
               (before.mtime != now.mtime || before.size != now.size))
        events.push_back({Watch_kind::modified, path});
      before = now;
    }
    return events;
  }

protected:
  bool add_target(const Target &target) override {
    // The parent must be a readable directory; an unreadable or missing one
    // is skipped silently, matching the inotify backend.
    std::error_code ec;
    if (!std::filesystem::is_directory(target.parent, ec) || ec)
      return false;
    snapshots_[target.path] = snapshot_of(target.path);
    return true;
  }
  void remove_target(const Target &target) override {
    snapshots_.erase(target.path);
  }
  void clear_targets() override { snapshots_.clear(); }

private:
  std::map<std::filesystem::path, Snapshot> snapshots_;
};

} // namespace

bool Watcher_base::watch_file(const std::filesystem::path &path) {
  const auto normalized = normalize(path);
  if (!normalized)
    return false;
  Target target{*normalized, normalized->parent_path()};
  if (target.path.filename().empty())
    return false;
  // Already registered: idempotent, no re-snapshot (which would hide a
  // change that happened since the first registration).
  if (targets_.contains(target.path))
    return true;
  // Insert BEFORE add_target: a backend that degrades to polling replays
  // every registration, including this new one.
  const auto [it, inserted] = targets_.emplace(target.path, target);
  (void)inserted;
  if (!add_target(it->second)) {
    targets_.erase(it);
    return false;
  }
  return true;
}

void Watcher_base::unwatch(const std::filesystem::path &path) {
  const auto normalized = normalize(path);
  if (!normalized)
    return;
  const auto it = targets_.find(*normalized);
  if (it == targets_.end())
    return;
  remove_target(it->second);
  targets_.erase(it);
}

bool Watcher_base::watching(const std::filesystem::path &path) const {
  const auto normalized = normalize(path);
  return normalized && targets_.contains(*normalized);
}

void Watcher_base::unwatch_all() {
  clear_targets();
  targets_.clear();
}

std::unique_ptr<File_watcher> File_watcher::create() {
#if defined(__linux__)
  if (auto inotify = make_inotify_watcher())
    return inotify;
#endif
  return make_poll_watcher();
}

std::unique_ptr<File_watcher> make_poll_watcher() {
  return std::make_unique<Poll_watcher>();
}

} // namespace otter::file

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

// Keyed by the child's full path (the fixed, normalized dir + entry name),
// so a diff across polls never re-normalizes. Snapshot is shared with the
// file-table sweep — the child's `exists` is implied by the listing, but
// the stat fallbacks (unreadable mtime/size) are the same code.
using Child_map = std::map<std::filesystem::path, Snapshot>;

// Per-dir-target state: whether the directory existed at the last poll and
// the child snapshot map from then. `present` starts true (add_target only
// registers existing directories), flips false on a vanished dir, and a
// later re-appearance re-arms silently with a fresh baseline.
struct Dir_snapshots {
  bool present = false;
  Child_map children;
};

// snapshot_of() per direct child of `dir`, empty when the directory cannot
// be listed. O(direct children) per call.
Child_map child_snapshots(const std::filesystem::path &dir) {
  Child_map out;
  std::error_code ec;
  std::filesystem::directory_iterator it(dir, ec);
  if (ec)
    return out;
  const std::filesystem::directory_iterator end;
  for (; it != end; it.increment(ec)) {
    if (ec)
      break;
    out.emplace((*it).path(), snapshot_of((*it).path()));
  }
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
    // Dir targets: a child sweep per watched directory — O(direct children)
    // per poll. The tree model's max_entries_per_dir cap is not plumbed
    // into the watcher, so an over-cap directory is swept in full.
    for (auto &[path, watched] : dir_children_) {
      std::error_code ec;
      const bool present = std::filesystem::is_directory(path, ec) && !ec;
      if (!present) {
        if (watched.present) {
          events.push_back({Watch_kind::deleted, path});
          watched.present = false;
          watched.children.clear();
        }
        continue;
      }
      if (!watched.present) {
        // Silently re-arm: the baseline rebuilds without inventing a
        // created event for every child (mirrors a fresh registration).
        watched.present = true;
        watched.children = child_snapshots(path);
        continue;
      }
      const Child_map now = child_snapshots(path);
      for (const auto &[child, after] : now) {
        const auto before = watched.children.find(child);
        if (before == watched.children.end())
          events.push_back({Watch_kind::created, child});
        else if (before->second.mtime != after.mtime ||
                 before->second.size != after.size)
          events.push_back({Watch_kind::modified, child});
      }
      for (const auto &[child, before] : watched.children)
        if (!now.contains(child))
          events.push_back({Watch_kind::deleted, child});
      watched.children = std::move(now);
    }
    return events;
  }

protected:
  bool add_target(const Target &target) override {
    std::error_code ec;
    if (target.dir) {
      // The directory itself must be readable; an unreadable or missing one
      // is skipped silently, matching the inotify backend.
      if (!std::filesystem::is_directory(target.path, ec) || ec)
        return false;
      dir_children_.emplace(target.path,
                            Dir_snapshots{true, child_snapshots(target.path)});
      return true;
    }
    // The parent must be a readable directory; an unreadable or missing one
    // is skipped silently, matching the inotify backend.
    if (!std::filesystem::is_directory(target.parent, ec) || ec)
      return false;
    snapshots_[target.path] = snapshot_of(target.path);
    return true;
  }
  void remove_target(const Target &target) override {
    if (target.dir)
      dir_children_.erase(target.path);
    else
      snapshots_.erase(target.path);
  }
  void clear_targets() override {
    snapshots_.clear();
    dir_children_.clear();
  }

private:
  std::map<std::filesystem::path, Snapshot> snapshots_;
  std::map<std::filesystem::path, Dir_snapshots> dir_children_;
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

bool Watcher_base::watch_dir(const std::filesystem::path &path) {
  const auto normalized = normalize(path);
  if (!normalized)
    return false;
  // parent_path() would be dead weight here: dir targets are keyed off the
  // dir path itself (see Target::parent).
  Target target{*normalized, {}, /*dir=*/true};
  if (target.path.filename().empty())
    return false;
  // Already registered: idempotent, no re-baseline (which would hide a
  // change that happened since the first registration), matching
  // watch_file's contract.
  if (dir_targets_.contains(target.path))
    return true;
  // Insert BEFORE add_target: the same replay contract as watch_file.
  const auto [it, inserted] = dir_targets_.emplace(target.path, target);
  (void)inserted;
  if (!add_target(it->second)) {
    dir_targets_.erase(it);
    return false;
  }
  return true;
}

void Watcher_base::unwatch(const std::filesystem::path &path) {
  const auto normalized = normalize(path);
  if (!normalized)
    return;
  // A dir registration wins on a shared string: the tables are separate,
  // and the App never registers one string both ways.
  if (auto it = dir_targets_.find(*normalized); it != dir_targets_.end()) {
    remove_target(it->second);
    dir_targets_.erase(it);
    return;
  }
  const auto it = targets_.find(*normalized);
  if (it == targets_.end())
    return;
  remove_target(it->second);
  targets_.erase(it);
}

bool Watcher_base::watching(const std::filesystem::path &path) const {
  const auto normalized = normalize(path);
  return normalized &&
         (targets_.contains(*normalized) || dir_targets_.contains(*normalized));
}

void Watcher_base::unwatch_all() {
  clear_targets();
  targets_.clear();
  dir_targets_.clear();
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

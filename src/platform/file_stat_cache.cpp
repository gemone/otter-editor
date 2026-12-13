#include "platform/file_stat_cache.h"
#include "platform/path.h"

#include <vector>

namespace otter::platform {

File_stat_cache::File_stat_cache(std::size_t max_entries,
                                 std::chrono::milliseconds ttl)
    : max_entries_(max_entries == 0 ? 1 : max_entries), ttl_(ttl) {}

bool File_stat_cache::expired(const Entry &entry) const {
  return std::chrono::steady_clock::now() - entry.cached_at > ttl_;
}

std::string
File_stat_cache::key_for(const std::filesystem::path &path) const {
  std::string key = platform::path_to_utf8(path.lexically_normal());
#ifdef _WIN32
  // Windows names compare case-insensitively. ASCII-only folding: folding
  // UTF-8 continuation bytes would corrupt the name.
  for (char &ch : key) {
    if (ch >= 'A' && ch <= 'Z')
      ch = static_cast<char>(ch - 'A' + 'a');
  }
#endif
  return key;
}

void File_stat_cache::touch_locked(
    std::unordered_map<std::string, Entry>::iterator position) {
  lru_.splice(lru_.begin(), lru_, position->second.lru);
}

void File_stat_cache::store_locked(const std::string &key,
                                   const File_stat &stat) {
  const auto position = cache_.find(key);
  if (position != cache_.end()) {
    position->second.stat = stat;
    position->second.cached_at = std::chrono::steady_clock::now();
    touch_locked(position);
    return;
  }
  lru_.push_front(key);
  cache_.emplace(key, Entry{stat, std::chrono::steady_clock::now(),
                            lru_.begin()});
  while (cache_.size() > max_entries_) {
    cache_.erase(lru_.back());
    lru_.pop_back();
  }
}

void File_stat_cache::erase_locked(
    std::unordered_map<std::string, Entry>::iterator position) {
  lru_.erase(position->second.lru);
  cache_.erase(position);
}

std::optional<File_stat> File_stat_cache::get(const std::filesystem::path &path) {
  const std::string key = key_for(path);
  {
    std::lock_guard lock(mutex_);
    const auto position = cache_.find(key);
    if (position != cache_.end() && !expired(position->second)) {
      touch_locked(position);
      ++hits_;
      return position->second.stat;
    }
    if (position != cache_.end())
      erase_locked(position); // expired: drop before the fresh query
    ++misses_;
  }
  // stat outside the lock: a slow filesystem must not block watcher
  // invalidations. A concurrent miss may store the same key first; the
  // second store overwrites with an equally fresh value.
  const std::optional<File_stat> fresh = stat(path);
  if (!fresh)
    return std::nullopt;
  {
    std::lock_guard lock(mutex_);
    store_locked(key, *fresh);
  }
  return fresh;
}

std::unordered_map<std::string, File_stat> File_stat_cache::get_batch(
    std::span<const std::filesystem::path> paths) {
  std::unordered_map<std::string, File_stat> out;
  std::vector<std::filesystem::path> missing;
  std::vector<std::string> missing_keys;
  {
    std::lock_guard lock(mutex_);
    out.reserve(paths.size());
    for (const std::filesystem::path &path : paths) {
      const std::string key = key_for(path);
      const auto position = cache_.find(key);
      if (position != cache_.end() && !expired(position->second)) {
        touch_locked(position);
        ++hits_;
        out.emplace(platform::path_to_utf8(path), position->second.stat);
        continue;
      }
      if (position != cache_.end())
        erase_locked(position);
      missing.push_back(path);
      missing_keys.push_back(key);
    }
    misses_ += missing.size();
  }
  if (missing.empty())
    return out;

  // One directory pass per parent directory, not one stat per child.
  std::vector<Stat_batch_request> requests;
  std::unordered_map<std::string, std::size_t> by_parent;
  for (const std::filesystem::path &path : missing) {
    const std::filesystem::path parent = path.parent_path();
    const std::string key = platform::path_to_utf8(parent);
    const auto position = by_parent.find(key);
    if (position == by_parent.end()) {
      by_parent.emplace(key, requests.size());
      requests.push_back(Stat_batch_request{parent, {}});
      requests.back().children.push_back(path);
    } else {
      requests[position->second].children.push_back(path);
    }
  }
  const auto found = stat_batch(requests);
  if (found.empty())
    return out;

  std::lock_guard lock(mutex_);
  for (std::size_t index = 0; index < missing.size(); ++index) {
    const auto position = found.find(platform::path_to_utf8(missing[index]));
    if (position == found.end())
      continue;
    store_locked(missing_keys[index], position->second);
    out.emplace(platform::path_to_utf8(missing[index]), position->second);
  }
  return out;
}

void File_stat_cache::invalidate(const std::filesystem::path &path) {
  const std::string key = key_for(path);
  std::lock_guard lock(mutex_);
  const auto position = cache_.find(key);
  if (position != cache_.end())
    erase_locked(position);
}

void File_stat_cache::invalidate_dir(const std::filesystem::path &dir) {
  const std::string dir_key = key_for(dir);
  std::lock_guard lock(mutex_);
  for (auto it = cache_.begin(); it != cache_.end();) {
    if (platform::path_to_utf8(
            platform::path_from_utf8(it->first).parent_path()) == dir_key) {
      lru_.erase(it->second.lru);
      it = cache_.erase(it);
    } else {
      ++it;
    }
  }
}

void File_stat_cache::invalidate_prefix(const std::filesystem::path &prefix) {
  const std::string prefix_key = key_for(prefix);
  std::lock_guard lock(mutex_);
  for (auto it = cache_.begin(); it != cache_.end();) {
    if (it->first.rfind(prefix_key, 0) == 0) {
      lru_.erase(it->second.lru);
      it = cache_.erase(it);
    } else {
      ++it;
    }
  }
}

void File_stat_cache::invalidate_all() {
  std::lock_guard lock(mutex_);
  cache_.clear();
  lru_.clear();
}

std::size_t File_stat_cache::entry_count() const {
  std::lock_guard lock(mutex_);
  return cache_.size();
}

std::size_t File_stat_cache::hit_count() const {
  std::lock_guard lock(mutex_);
  return hits_;
}

std::size_t File_stat_cache::miss_count() const {
  std::lock_guard lock(mutex_);
  return misses_;
}

} // namespace otter::platform

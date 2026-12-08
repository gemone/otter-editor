// Metadata cache: TTL plus explicit invalidation, LRU-bounded.
//
// The cache exists for repeated queries over the same tree (file-tree
// refreshes, status marks). The TTL is only the fallback for a missed
// watcher event — the normal invalidation path is explicit, driven by the
// file watcher and by the writer that just touched the file.
//
// Keys are lexical only (lexically_normal + Windows case folding): no
// system call, so a cache hit stays cheaper than the stat it saves. That
// means two spellings of the same file through different symlinks cache
// separately — a hit-rate cost, never a correctness one.
//
// Threading: one mutex. A hit updates the LRU order, so a shared read lock
// would have to be upgraded anyway; the contention (UI lookups, watcher
// invalidations) is negligible.
//
// The batch query only stats what is missing, and it stats it through the
// directory form (stat_batch), one directory pass per parent.

#pragma once

#include "platform/config.h"
#include "platform/file_stat.h"

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <list>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>

namespace otter::platform {

class File_stat_cache {
public:
  explicit File_stat_cache(
      std::size_t max_entries = limits::k_file_stat_cache_max_entries,
      std::chrono::milliseconds ttl = limits::k_file_stat_cache_ttl);

  // A hit returns the cached value without touching the filesystem.
  std::optional<File_stat> get(const std::filesystem::path &path);

  // Result keyed by the caller's path spelling. Only misses hit the disk.
  std::unordered_map<std::string, File_stat>
  get_batch(std::span<const std::filesystem::path> paths);

  void invalidate(const std::filesystem::path &path);
  void invalidate_dir(const std::filesystem::path &dir); // cached children
  void invalidate_prefix(const std::filesystem::path &prefix);
  void invalidate_all();

  std::size_t entry_count() const;
  std::size_t hit_count() const;
  std::size_t miss_count() const;

private:
  struct Entry {
    File_stat stat;
    std::chrono::steady_clock::time_point cached_at;
    std::list<std::string>::iterator lru;
  };

  bool expired(const Entry &entry) const;
  void touch_locked(
      std::unordered_map<std::string, Entry>::iterator position);
  void store_locked(const std::string &key, const File_stat &stat);
  void erase_locked(
      std::unordered_map<std::string, Entry>::iterator position);
  std::string key_for(const std::filesystem::path &path) const;

  mutable std::mutex mutex_;
  std::unordered_map<std::string, Entry> cache_;
  std::list<std::string> lru_; // front = most recently used
  std::size_t max_entries_;
  std::chrono::milliseconds ttl_;
  std::size_t hits_ = 0;
  std::size_t misses_ = 0;
};

} // namespace otter::platform

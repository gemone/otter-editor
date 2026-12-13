// File metadata: one struct, one single query, one batched query.
//
// The batched form exists for the case that dominates a file tree refresh:
// "the metadata of every entry in this directory". Windows answers it with
// one FindFirstFileW/FindNextFileW pass (the attributes ride along with the
// names); POSIX walks readdir once and stats each name through the
// directory's own fd. The single-query path never opens a file handle.
//
// Semantics worth pinning:
//   - symlinks are reported as themselves (lstat / no reparse-point
//     resolution), so a link to a directory has is_symlink set and is_dir
//     clear — callers decide whether to traverse;
//   - ctime_ns is the Unix change time on POSIX and the creation time on
//     Windows — the Windows-only field name is deliberate;
//   - stat_batch keys the result by the child path's exact UTF-8 string form
//     (the caller's spelling, not a canonicalized one) and simply omits
//     children that could not be read.

#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace otter::platform {

struct File_stat {
  std::uint64_t size = 0;
  std::uint64_t mtime_ns = 0; // Unix epoch, nanoseconds
  std::uint64_t ctime_ns = 0; // POSIX change time / Windows creation time
  bool is_dir = false;
  bool is_symlink = false;
  bool is_regular = false;
  std::uint32_t attributes = 0; // Windows FILE_ATTRIBUTE_*; POSIX 0
};

// nullopt when the path cannot be read (missing, permissions, bad name).
std::optional<File_stat> stat(const std::filesystem::path &path);

// As stat(), but follows symbolic links: the reported size/mtime are the
// TARGET's (a symlinked document is checked against the bytes its reader
// actually consumed). nullopt when the path or its target cannot be read.
std::optional<File_stat> stat_follow(const std::filesystem::path &path);

struct Stat_batch_request {
  std::filesystem::path dir;
  std::vector<std::filesystem::path> children;
};

// Keyed by the child's UTF-8 string form as the caller spelled it. A child
// missing from the directory (or unreadable) is absent from the map.
std::unordered_map<std::string, File_stat>
stat_batch(std::span<const Stat_batch_request> requests);

} // namespace otter::platform

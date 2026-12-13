#include "platform/file_stat.h"
#include "platform/path.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace otter::platform {

namespace {

std::uint64_t to_ns(std::int64_t seconds, long nanoseconds) {
  if (seconds < 0)
    return 0; // pre-epoch timestamps clamp instead of wrapping
  return static_cast<std::uint64_t>(seconds) * 1'000'000'000ULL +
         static_cast<std::uint64_t>(nanoseconds);
}

File_stat from_stat(const struct stat &st) {
  File_stat out;
  out.size = st.st_size > 0 ? static_cast<std::uint64_t>(st.st_size) : 0;
  out.is_dir = S_ISDIR(st.st_mode);
  out.is_symlink = S_ISLNK(st.st_mode);
  out.is_regular = S_ISREG(st.st_mode);
  // ctime is the inode CHANGE time on POSIX, not the creation time — the
  // header spells that out because the Windows field means creation.
#ifdef __APPLE__
  out.mtime_ns = to_ns(st.st_mtimespec.tv_sec, st.st_mtimespec.tv_nsec);
  out.ctime_ns = to_ns(st.st_ctimespec.tv_sec, st.st_ctimespec.tv_nsec);
#else
  out.mtime_ns = to_ns(st.st_mtim.tv_sec, st.st_mtim.tv_nsec);
  out.ctime_ns = to_ns(st.st_ctim.tv_sec, st.st_ctim.tv_nsec);
#endif
  return out;
}

} // namespace

std::optional<File_stat> stat(const std::filesystem::path &path) {
  struct stat st{};
  // lstat: a symlink is reported as itself, never as its target.
  if (::lstat(path.c_str(), &st) != 0)
    return std::nullopt;
  return from_stat(st);
}

std::optional<File_stat> stat_follow(const std::filesystem::path &path) {
  struct stat st{};
  // stat (not lstat): follow a symlink to the file the reader opened.
  if (::stat(path.c_str(), &st) != 0)
    return std::nullopt;
  return from_stat(st);
}

std::unordered_map<std::string, File_stat>
stat_batch(std::span<const Stat_batch_request> requests) {
  std::unordered_map<std::string, File_stat> out;
  for (const Stat_batch_request &request : requests) {
    DIR *dir = ::opendir(request.dir.c_str());
    if (dir == nullptr)
      continue;
    const int fd = ::dirfd(dir);

    // File name -> every spelling the caller used for it (a batch may name
    // the same file twice under different strings).
    std::unordered_multimap<std::string, std::string> wanted;
    wanted.reserve(request.children.size());
    for (const std::filesystem::path &child : request.children) {
      const std::string name = platform::path_to_utf8(child.filename());
      if (!name.empty())
        wanted.emplace(name, platform::path_to_utf8(child));
    }

    while (const dirent *entry = ::readdir(dir)) {
      const std::string_view name = entry->d_name;
      if (name == "." || name == "..")
        continue;
      const auto range = wanted.equal_range(std::string(name));
      if (range.first == range.second)
        continue;
      struct stat st{};
      // fstatat through the directory's fd: the directory path is resolved
      // once by opendir, not once per entry.
      if (::fstatat(fd, entry->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0)
        continue;
      const File_stat info = from_stat(st);
      for (auto it = range.first; it != range.second; ++it)
        out.emplace(it->second, info);
    }
    ::closedir(dir);
  }
  return out;
}

} // namespace otter::platform

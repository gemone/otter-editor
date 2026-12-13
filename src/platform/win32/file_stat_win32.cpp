#include "platform/file_stat.h"

#include "platform/path.h"
#include "platform/win32/win32_string.h"

#include <cstdint>
#include <cwctype>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace otter::platform {

namespace {

// FILETIME counts 100 ns ticks from 1601-01-01; the Unix epoch is that many
// ticks later.
constexpr std::uint64_t k_filetime_epoch = 116'444'736'000'000'000ULL;

std::uint64_t filetime_to_ns(const FILETIME &filetime) {
  ULARGE_INTEGER value;
  value.LowPart = filetime.dwLowDateTime;
  value.HighPart = filetime.dwHighDateTime;
  if (value.QuadPart <= k_filetime_epoch)
    return 0;
  return (value.QuadPart - k_filetime_epoch) * 100ULL;
}

File_stat from_data(const WIN32_FILE_ATTRIBUTE_DATA &data) {
  File_stat out;
  out.attributes = data.dwFileAttributes;
  out.is_dir = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
  out.is_symlink =
      (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
  out.is_regular = !out.is_dir && !out.is_symlink;
  out.size = (static_cast<std::uint64_t>(data.nFileSizeHigh) << 32) |
             static_cast<std::uint64_t>(data.nFileSizeLow);
  out.mtime_ns = filetime_to_ns(data.ftLastWriteTime);
  out.ctime_ns = filetime_to_ns(data.ftCreationTime);
  return out;
}

File_stat from_find_data(const WIN32_FIND_DATAW &data) {
  File_stat out;
  out.attributes = data.dwFileAttributes;
  out.is_dir = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
  out.is_symlink =
      (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
  out.is_regular = !out.is_dir && !out.is_symlink;
  out.size = (static_cast<std::uint64_t>(data.nFileSizeHigh) << 32) |
             static_cast<std::uint64_t>(data.nFileSizeLow);
  out.mtime_ns = filetime_to_ns(data.ftLastWriteTime);
  out.ctime_ns = filetime_to_ns(data.ftCreationTime);
  return out;
}

// Windows file names compare case-insensitively; the caller's spelling may
// differ from the on-disk casing the directory pass reports.
std::wstring lower(std::wstring_view text) {
  std::wstring out(text);
  for (wchar_t &ch : out)
    ch = static_cast<wchar_t>(::towlower(ch));
  return out;
}

} // namespace

std::optional<File_stat> stat(const std::filesystem::path &path) {
  WIN32_FILE_ATTRIBUTE_DATA data{};
  const std::wstring wide = long_path(path).wstring();
  if (!::GetFileAttributesExW(wide.c_str(), GetFileExInfoStandard, &data))
    return std::nullopt;
  return from_data(data);
}

std::optional<File_stat> stat_follow(const std::filesystem::path &path) {
  // CreateFileW without FILE_FLAG_OPEN_REPARSE_POINT follows a symlink (or a
  // junction): the handle names the target, which is what the reader opened.
  // FILE_FLAG_BACKUP_SEMANTICS keeps directories readable.
  const std::wstring wide = long_path(path).wstring();
  const HANDLE handle = ::CreateFileW(
      wide.c_str(), FILE_READ_ATTRIBUTES,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (handle == INVALID_HANDLE_VALUE)
    return std::nullopt;
  BY_HANDLE_FILE_INFORMATION info{};
  const BOOL ok = ::GetFileInformationByHandle(handle, &info);
  ::CloseHandle(handle);
  if (!ok)
    return std::nullopt;
  File_stat out;
  out.attributes = info.dwFileAttributes;
  out.is_dir = (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
  out.is_symlink = false; // followed: the target is reported
  out.is_regular = !out.is_dir;
  out.size = (static_cast<std::uint64_t>(info.nFileSizeHigh) << 32) |
             static_cast<std::uint64_t>(info.nFileSizeLow);
  out.mtime_ns = filetime_to_ns(info.ftLastWriteTime);
  out.ctime_ns = filetime_to_ns(info.ftCreationTime);
  return out;
}

std::unordered_map<std::string, File_stat>
stat_batch(std::span<const Stat_batch_request> requests) {
  std::unordered_map<std::string, File_stat> out;
  for (const Stat_batch_request &request : requests) {
    std::unordered_multimap<std::wstring, std::string> wanted;
    wanted.reserve(request.children.size());
    for (const std::filesystem::path &child : request.children) {
      const std::wstring name = lower(child.filename().wstring());
      if (!name.empty())
        wanted.emplace(name, platform::path_to_utf8(child));
    }
    if (wanted.empty())
      continue;

    const std::wstring pattern = long_path(request.dir).wstring() + L"\\*";
    WIN32_FIND_DATAW data{};
    const HANDLE find = ::FindFirstFileW(pattern.c_str(), &data);
    if (find == INVALID_HANDLE_VALUE)
      continue;
    do {
      const std::wstring_view name(data.cFileName);
      if (name == L"." || name == L"..")
        continue;
      const auto range = wanted.equal_range(lower(name));
      if (range.first == range.second)
        continue;
      const File_stat info = from_find_data(data);
      for (auto it = range.first; it != range.second; ++it)
        out.emplace(it->second, info);
    } while (::FindNextFileW(find, &data));
    ::FindClose(find);
  }
  return out;
}

} // namespace otter::platform

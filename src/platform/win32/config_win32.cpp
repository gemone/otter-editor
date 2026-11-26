// Windows implementation of the platform directory resolution: the
// OTTER_*_DIR overrides first, then %APPDATA%\otter for config and
// %LOCALAPPDATA%\otter for data (cache under otter\cache), per the
// platform document. Values arrive via GetEnvironmentVariableW (W-API
// surface per the encoding rules — non-ASCII user names must survive)
// and convert to UTF-8 internally.

#include "platform/config.h"

#include "platform/win32/win32_string.h"

#include <string>

namespace otter::platform {

namespace {

// Env var as UTF-8; unset and empty both return {} (empty counts as
// unset, matching the posix implementation's XDG semantics).
std::string env_utf8(const char *name) {
  return env_var(name).value_or(std::string{}); // unset and errors alike
}

// One purpose: OTTER_<X>_DIR first, then the well-known base env var +
// the otter leaf; nothing usable means the empty path. Windows has no
// HOME fallback — a missing %APPDATA% is the degenerate case and the
// caller degrades, exactly like the posix no-base shape.
std::filesystem::path resolve_dir(const char *otter_env, const char *base_env,
                                  const char *leaf) {
  if (std::string custom = env_utf8(otter_env); !custom.empty())
    return canon_or_same(custom);
  const std::string base = env_utf8(base_env);
  if (base.empty())
    return {};
  return canon_or_same(std::filesystem::path{base} / leaf);
}

} // namespace

std::optional<std::string> env_var(const char *name) {
  const std::wstring wname = utf8_to_utf16(name);
  const DWORD need = ::GetEnvironmentVariableW(wname.c_str(), nullptr, 0);
  if (need == 0)
    return std::nullopt;
  std::wstring value(static_cast<std::size_t>(need), L'\0');
  ::GetEnvironmentVariableW(wname.c_str(), value.data(),
                            static_cast<DWORD>(value.size()));
  value.resize(need - 1); // the count includes the terminating NUL
  return utf16_to_utf8(value);
}

std::filesystem::path executable_dir() {
  std::wstring buffer(MAX_PATH, L'\0');
  for (;;) {
    const DWORD written = ::GetModuleFileNameW(
        nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (written == 0)
      return {};
    if (written < buffer.size()) {
      buffer.resize(written);
      break;
    }
    buffer.resize(buffer.size() * 2); // truncated: grow and retry
  }
  return canon_or_same(std::filesystem::path(utf16_to_utf8(buffer)))
      .parent_path();
}

Result<File_metadata> file_metadata(const std::string &path) {
  const std::wstring wide = utf8_to_utf16(path);
  const HANDLE handle =
      ::CreateFileW(wide.c_str(), FILE_READ_ATTRIBUTES,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (handle == INVALID_HANDLE_VALUE)
    return std::unexpected(
        Error{Error_code::io, path, static_cast<int>(::GetLastError())});
  BY_HANDLE_FILE_INFORMATION info{};
  const BOOL ok = ::GetFileInformationByHandle(handle, &info);
  const DWORD error = ok ? 0 : ::GetLastError();
  ::CloseHandle(handle);
  if (!ok)
    return std::unexpected(
        Error{Error_code::io, path, static_cast<int>(error)});

  File_metadata out;
  out.size = (static_cast<std::uint64_t>(info.nFileSizeHigh) << 32) |
             static_cast<std::uint64_t>(info.nFileSizeLow);
  // FILETIME ticks are 100 ns since 1601-01-01; the Unix epoch is
  // 11644473600 s later.
  const std::uint64_t ticks =
      (static_cast<std::uint64_t>(info.ftLastWriteTime.dwHighDateTime) << 32) |
      static_cast<std::uint64_t>(info.ftLastWriteTime.dwLowDateTime);
  constexpr std::uint64_t kUnixEpochTicks = 116444736000000000ull;
  out.mtime_ns =
      ticks > kUnixEpochTicks
          ? static_cast<std::int64_t>((ticks - kUnixEpochTicks) * 100)
          : 0;
  out.id = std::to_string(info.dwVolumeSerialNumber) + ":" +
           std::to_string(info.nFileIndexHigh) + ":" +
           std::to_string(info.nFileIndexLow);
  return out;
}

std::filesystem::path config_dir() {
  return resolve_dir("OTTER_CONFIG_DIR", "APPDATA", "otter");
}

std::filesystem::path data_dir() {
  return resolve_dir("OTTER_DATA_DIR", "LOCALAPPDATA", "otter");
}

std::filesystem::path cache_dir() {
  return resolve_dir("OTTER_CACHE_DIR", "LOCALAPPDATA", "otter/cache");
}

// OTTER_RESOURCE_DIR as UTF-8 converted to a path; unset and empty both
// give the empty path (the caller falls back to the executable
// directory). Canonicalized like every other env dir (resolve_dir
// without the well-known-base fallback).
std::filesystem::path resource_dir() {
  const std::string custom = env_utf8("OTTER_RESOURCE_DIR");
  if (custom.empty())
    return {};
  return canon_or_same(custom);
}

} // namespace otter::platform

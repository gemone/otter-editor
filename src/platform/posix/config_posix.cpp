// POSIX implementation of the platform directory resolution. Linux and
// macOS share the XDG layout (2026-11-03 ruling: XDG everywhere on
// POSIX, one implementation covers both; win32 lands with its
// consumers).

#include "platform/config.h"

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <sys/stat.h>

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

namespace otter::platform {

namespace {

// An environment value, empty counting as unset (XDG spec: an empty
// base directory is not a usable base).
std::string env_value(const char *name) {
  const auto value = env_var(name);
  return value && !value->empty() ? *value : std::string{};
}

// One purpose: OTTER_<X>_DIR first, then the same-purpose XDG base,
// then $HOME + the XDG default, then the "otter" leaf; nothing usable
// means the empty path.
std::filesystem::path resolve_dir(const char *otter_env, const char *xdg_env,
                                  const char *xdg_default, const char *leaf) {
  if (const std::string custom = env_value(otter_env); !custom.empty())
    return canon_or_same(custom);
  std::filesystem::path base;
  if (const std::string xdg = env_value(xdg_env); !xdg.empty())
    base = xdg;
  else if (const std::string home = env_value("HOME"); !home.empty())
    base = std::filesystem::path{home} / xdg_default;
  if (base.empty())
    return {};
  return canon_or_same(base / leaf);
}

} // namespace

std::optional<std::string> env_var(const char *name) {
  const char *v = std::getenv(name);
  return v ? std::optional<std::string>(v) : std::nullopt;
}

std::filesystem::path executable_dir() {
#if defined(__APPLE__)
  // macOS has no /proc; dyld knows the running executable's path.
  uint32_t size = 0;
  if (::_NSGetExecutablePath(nullptr, &size) == 0 || size == 0)
    return {};
  std::string buffer(size, '\0');
  if (::_NSGetExecutablePath(buffer.data(), &size) != 0)
    return {};
  return canon_or_same(buffer.c_str()).parent_path();
#else
  std::error_code ec;
  const auto exe = std::filesystem::canonical("/proc/self/exe", ec);
  if (ec)
    return {};
  return exe.parent_path();
#endif
}

// OTTER_RESOURCE_DIR as a path; unset and empty both give the empty
// path (the caller falls back to the executable directory). The explicit
// empty guard matches the win32 sibling instead of relying on
// weakly_canonical("") behavior. Canonicalized so relative env values
// resolve against the cwd like every other dir.
std::filesystem::path resource_dir() {
  const std::string custom = env_value("OTTER_RESOURCE_DIR");
  if (custom.empty())
    return {};
  return canon_or_same(custom);
}

Result<File_metadata> file_metadata(const std::string &path) {
  struct stat st{};
  if (::stat(path.c_str(), &st) != 0)
    return std::unexpected(Error{Error_code::io, path, errno});
  if (st.st_size < 0)
    return std::unexpected(Error{Error_code::io, path, 0, "negative size"});
  File_metadata out;
  out.size = static_cast<std::uint64_t>(st.st_size);
#if defined(__APPLE__)
  out.mtime_ns =
      static_cast<std::int64_t>(st.st_mtimespec.tv_sec) * 1000000000 +
      st.st_mtimespec.tv_nsec;
#else
  out.mtime_ns = static_cast<std::int64_t>(st.st_mtim.tv_sec) * 1000000000 +
                 st.st_mtim.tv_nsec;
#endif
  out.id = std::to_string(static_cast<unsigned long long>(st.st_dev)) + ":" +
           std::to_string(static_cast<unsigned long long>(st.st_ino));
  return out;
}

std::filesystem::path config_dir() {
  return resolve_dir("OTTER_CONFIG_DIR", "XDG_CONFIG_HOME", ".config", "otter");
}

std::filesystem::path data_dir() {
  return resolve_dir("OTTER_DATA_DIR", "XDG_DATA_HOME", ".local/share",
                     "otter");
}

std::filesystem::path cache_dir() {
  return resolve_dir("OTTER_CACHE_DIR", "XDG_CACHE_HOME", ".cache", "otter");
}

} // namespace otter::platform

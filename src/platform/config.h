// Platform directory resolution: where Otter keeps config, data and
// cache files. Parse-only by design — the returned path is never
// created (the write site calls ensure_dir) and resolution never
// throws, so the read path (init.lua discovery) stays side-effect free.
//
// This is the first piece of the platform abstraction layer: business
// code includes platform interfaces only; platform-specific files live
// in posix/ vs win32/ and are chosen at build time (zero #ifdef in
// business code).

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <system_error>
#include "platform/path.h"

namespace otter::platform {

enum class Error_code {
  io,               // directory/file operation failed
  lock_busy,        // another owner holds the lock
  lock_unavailable, // the lock file cannot be opened/created
  library,          // a shared library failed to load (Dynamic_library)
  toolchain         // a C compiler probe or compile failed (c_toolchain)
};

struct Error {
  Error_code code = Error_code::io;
  std::filesystem::path path;
  int system_error = 0; // errno / GetLastError; 0 when not from the OS
  std::string detail;
};

template <class T> using Result = std::expected<T, Error>;

// Hard limits for the I/O layer (the Windows I/O document's step 9). A
// limit is a backstop, never a tuning knob: exceeding one degrades
// gracefully (LRU evict, truncate, clamp) instead of growing without bound.
namespace limits {

inline constexpr std::size_t k_file_stat_cache_max_entries = 100'000;
inline constexpr std::chrono::milliseconds k_file_stat_cache_ttl{5'000};
inline constexpr std::size_t k_io_executor_threads = 4;
inline constexpr int k_atomic_rename_max_retries = 5;
inline constexpr std::chrono::milliseconds k_atomic_rename_initial_retry{10};

} // namespace limits

inline std::string message(const Error &error) {
  const char *what = "cannot create directory: ";
  switch (error.code) {
  case Error_code::io:
    break;
  case Error_code::lock_busy:
    what = "in use: ";
    break;
  case Error_code::lock_unavailable:
    what = "cannot lock: ";
    break;
  case Error_code::library:
    what = "cannot load: ";
    break;
  case Error_code::toolchain:
    // The detail carries the full sentence (probe failure, compiler
    // output); no path prefix fits.
    return error.detail;
  }
  std::string out = what;
  out += otter::platform::path_to_utf8(error.path);
  if (error.system_error != 0)
    out += ": " + std::system_category().message(error.system_error);
  else if (!error.detail.empty())
    out += ": " + error.detail;
  return out;
}

// The user's config/data/cache directories (the "otter" leaf beneath
// the per-purpose base). Resolution order: OTTER_<PURPOSE>_DIR
// environment variable first, then the XDG base directory of the same
// purpose (empty counts as unset, per the XDG spec), then $HOME + the
// XDG default. No usable base (no HOME, no XDG) returns the empty
// path; callers degrade (skip loading / skip persisting). Linux and
// macOS share the XDG layout — one posix implementation covers both.
std::filesystem::path config_dir();
std::filesystem::path data_dir();
std::filesystem::path cache_dir();

// An environment variable's value as UTF-8; nullopt when unset. Uses the
// W-API on Windows so non-ASCII values survive, getenv on POSIX. On POSIX
// an explicitly empty value is still a value (""); the Windows API cannot
// represent that and reports it as unset, so callers must treat "" and
// nullopt alike.
std::optional<std::string> env_var(const char *name);

// Directory containing the running executable: the lookup root for
// shipped runtime assets (grammar query files). Empty when the platform
// cannot report it (the caller then falls back to the cwd).
std::filesystem::path executable_dir();

// The install-time resource root (asset-ownership B): OTTER_RESOURCE_DIR
// when set, else the EMPTY path — the caller falls back to the
// executable directory itself (mirrors resolve_dir without any home
// fallback; parse-only, never throws).
std::filesystem::path resource_dir();

// Identity of a file for the undo journal's cheap anchor check: size,
// modification time in Unix nanoseconds, and an opaque id (device+inode on
// POSIX, volume+file index on Windows). Values are only ever compared with
// values this same API stored, so precision differences between platforms
// do not matter.
struct File_metadata {
  std::uint64_t size = 0;
  std::int64_t mtime_ns = 0;
  std::string id;
};

[[nodiscard]] Result<File_metadata> file_metadata(const std::string &path);

// Shared implementation helper (both posix/ and win32/ use it):
// weakly canonicalize so relative paths from the environment resolve
// against the process cwd; on resolution failure (deleted cwd,
// permissions) return the input as it is. Never throws.
inline std::filesystem::path canon_or_same(const std::filesystem::path &in) {
  std::error_code ec;
  const std::filesystem::path out = std::filesystem::weakly_canonical(in, ec);
  return ec ? in : out;
}

// Platform-independent (std::filesystem covers every OS): make sure the
// directory exists, creating parents as needed. Success when the
// directory is usable afterwards (already existed counts). The empty
// path and creation failures are values — the caller degrades to
// in-memory operation.
inline Result<void> ensure_dir(const std::filesystem::path &dir) {
  if (dir.empty())
    return std::unexpected(Error{Error_code::io, dir, 0, "empty path"});
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  if (ec)
    return std::unexpected(Error{Error_code::io, dir, 0, ec.message()});
  return {};
}

} // namespace otter::platform

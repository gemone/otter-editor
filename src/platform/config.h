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

#include <filesystem>
#include <system_error>

namespace otter::platform {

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
// directory exists, creating parents as needed. True when the directory
// is usable afterwards (already existed counts). False on failure
// (parent unwritable, the path is a regular file) or for the empty path
// — the caller degrades to in-memory operation.
inline bool ensure_dir(const std::filesystem::path &dir) {
  if (dir.empty())
    return false;
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  return !ec;
}

} // namespace otter::platform

// POSIX implementation of the platform directory resolution. Linux and
// macOS share the XDG layout (2026-11-03 ruling: XDG everywhere on
// POSIX, one implementation covers both; win32 lands with its
// consumers).

#include "platform/config.h"

#include <cstdlib>

namespace otter::platform {

namespace {

// Empty counts as unset (XDG spec).
const char *env_set(const char *name) {
  const char *v = std::getenv(name);
  return (v && *v) ? v : nullptr;
}

// Relative paths from the environment resolve against the process cwd;
// on resolution failure (deleted cwd, permissions) return the input as
// it is. Never throws.
std::filesystem::path canon_or_same(const std::filesystem::path &in) {
  std::error_code ec;
  const std::filesystem::path out = std::filesystem::weakly_canonical(in, ec);
  return ec ? in : out;
}

// One purpose: OTTER_<X>_DIR first, then the same-purpose XDG base,
// then $HOME + the XDG default, then the "otter" leaf; nothing usable
// means the empty path.
std::filesystem::path resolve_dir(const char *otter_env, const char *xdg_env,
                                  const char *xdg_default, const char *leaf) {
  if (const char *custom = env_set(otter_env))
    return canon_or_same(custom);
  std::filesystem::path base;
  if (const char *xdg = env_set(xdg_env))
    base = xdg;
  else if (const char *home = env_set("HOME"))
    base = std::filesystem::path{home} / xdg_default;
  if (base.empty())
    return {};
  return canon_or_same(base / leaf);
}

} // namespace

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

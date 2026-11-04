// POSIX implementation of the platform directory resolution. Linux and
// macOS share the XDG layout (2026-11-03 ruling: XDG everywhere on
// POSIX, one implementation covers both; win32 lands with its
// consumers).

#include "platform/config.h"

#include <cstdlib>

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

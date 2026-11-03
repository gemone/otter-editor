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

std::filesystem::path config_dir() {
  return resolve_dir("OTTER_CONFIG_DIR", "APPDATA", "otter");
}

std::filesystem::path data_dir() {
  return resolve_dir("OTTER_DATA_DIR", "LOCALAPPDATA", "otter");
}

std::filesystem::path cache_dir() {
  return resolve_dir("OTTER_CACHE_DIR", "LOCALAPPDATA", "otter/cache");
}

} // namespace otter::platform

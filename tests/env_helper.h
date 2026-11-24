// Process-environment helper shared by the app/config tests: setenv on
// POSIX, _putenv_s on Windows (an empty value removes the variable in
// the UCRT). OTTER_NO_SESSION=1 rides along in the headless env: the App
// side treats "" and unset alike (the platform env contract), so only an
// explicit OTTER_NO_SESSION=1 turns the session file off.

#pragma once

#include <stdlib.h>

#include <filesystem>
#include <string>

#ifdef _WIN32
#include <windows.h>

#include <vector>
#endif

namespace otter::test {

// A file under the system temp directory (/tmp on POSIX, %TEMP% on
// Windows) — tests must not assume a POSIX root. Returned CANONICALIZED:
// macOS returns /var/folders/... which is a symlink to /private/var, and
// the app records the resolved path, so a raw expectation never matches.
inline std::string temp_path(const std::string &name) {
  const std::filesystem::path path =
      std::filesystem::temp_directory_path() / name;
  std::error_code ec;
  const auto canonical = std::filesystem::weakly_canonical(path, ec);
  std::string out = ec ? path.string() : canonical.string();
#ifdef _WIN32
  // temp_directory_path() hands out the 8.3 short form ("ADMINI~1") while
  // the app records long paths; expand it so expectations match.
  std::vector<wchar_t> wide(32768);
  const DWORD n = ::GetLongPathNameW(
      std::filesystem::path(out).wstring().c_str(), wide.data(),
      static_cast<DWORD>(wide.size()));
  if (n != 0 && n < wide.size())
    out = std::filesystem::path(std::wstring(wide.data(), n)).string();
#endif
  return out;
}

// A fresh directory for a test: drop anything left by a previous run.
inline std::string fresh_temp_dir(const std::string &name) {
  const std::string path = temp_path(name);
  std::filesystem::remove_all(path);
  return path;
}

inline void set_env_var(const char *name, const char *value) {
#ifdef _WIN32
  ::_putenv_s(name, value);
#else
  ::setenv(name, value, 1);
#endif
}

inline void unset_env_var(const char *name) {
#ifdef _WIN32
  ::_putenv_s(name, "");
#else
  ::unsetenv(name);
#endif
}

// The headless App environment, shared by the app-level suites: SDL dummy
// drivers, no user config or plugin (modal cases load the plugin
// explicitly), and a fresh OTTER_DATA_DIR per suite — undo journals must
// never land in the developer's real data dir, and every run starts clean
// (a leftover journal could replay old edits). Meant for a namespace-scope
// initializer: `const bool g_env = headless_app_env("...");`.
inline bool headless_app_env(const char *data_dir_name) {
  set_env_var("SDL_VIDEODRIVER", "dummy");
  set_env_var("SDL_AUDIODRIVER", "dummy");
  set_env_var("OTTER_NO_CONFIG", "1");
  set_env_var("OTTER_NO_PLUGIN", "1");
  // The session file's restore and save are off in tests: no suite touches
  // the developer's real config dir, and a pre-existing session file must
  // not reshape a suite's expected tab list. session_test opts out.
  set_env_var("OTTER_NO_SESSION", "1");
  const std::string data_dir = fresh_temp_dir(data_dir_name);
  set_env_var("OTTER_DATA_DIR", data_dir.c_str());
  return true;
}

} // namespace otter::test

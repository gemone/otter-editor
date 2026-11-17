// Process-environment helper shared by the app/config tests: setenv on
// POSIX, _putenv_s on Windows (an empty value removes the variable in
// the UCRT).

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

} // namespace otter::test

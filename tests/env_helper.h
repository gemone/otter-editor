// Process-environment helper shared by the app/config tests: setenv on
// POSIX, _putenv_s on Windows (an empty value removes the variable in
// the UCRT). OTTER_NO_SESSION=1 rides along in the headless env: the App
// side treats "" and unset alike (the platform env contract), so only an
// explicit OTTER_NO_SESSION=1 turns the session file off.

#pragma once

#include <stdlib.h>

#include <cstdlib>
#include <filesystem>
#include <string>

#ifdef __linux__
#include <fstream>
#endif

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX // windows.h's min/max macros break std::min/std::max callsites
#endif
#include <windows.h>

#include <psapi.h>

#include <vector>
#elif defined(__APPLE__)
#include <mach/mach.h>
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

// Current resident set size in KiB (0 when the platform query is
// unavailable). Linux reads VmRSS directly; /proc/self/statm would report
// pages and assume a 4 KiB page size. macOS uses phys_footprint (Activity
// Monitor's number), Windows the process working set.
inline std::size_t rss_kb() {
#ifdef __linux__
  std::ifstream in("/proc/self/status");
  std::string line;
  while (std::getline(in, line))
    if (line.rfind("VmRSS:", 0) == 0)
      return static_cast<std::size_t>(
          std::strtoull(line.c_str() + 6, nullptr, 10));
#elif defined(_WIN32)
  PROCESS_MEMORY_COUNTERS info{};
  if (::GetProcessMemoryInfo(::GetCurrentProcess(), &info, sizeof info))
    return static_cast<std::size_t>(info.WorkingSetSize / 1024);
#elif defined(__APPLE__)
  task_vm_info_data_t info{};
  mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
  if (::task_info(mach_task_self(), TASK_VM_INFO,
                  reinterpret_cast<task_info_t>(&info), &count) == KERN_SUCCESS)
    return static_cast<std::size_t>(info.phys_footprint / 1024);
#endif
  return 0;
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

// RAII for an env-var window: the ctor sets one variable (nullptr unsets)
// and the dtor restores the PREVIOUS state, so a throwing test body — or a
// failed REQUIRE, which unwinds — cannot leak the override into the rest
// of the suite. Shared by the app reload tests and the git seam cases.
class Scoped_env_var {
public:
  Scoped_env_var(const char *name, const char *value) : name_(name) {
    if (const char *prev = std::getenv(name)) {
      had_value_ = true;
      previous_ = prev;
    }
    if (value != nullptr)
      set_env_var(name, value);
    else
      unset_env_var(name);
  }
  ~Scoped_env_var() {
    if (had_value_)
      set_env_var(name_, previous_.c_str());
    else
      unset_env_var(name_);
  }
  Scoped_env_var(const Scoped_env_var &) = delete;
  Scoped_env_var &operator=(const Scoped_env_var &) = delete;

private:
  const char *name_;
  bool had_value_ = false;
  std::string previous_;
};

// The headless App environment, shared by the app-level suites: SDL dummy
// drivers, no user config or plugin (modal cases load the plugin
// explicitly), quiet logging, no session file, and a fresh OTTER_DATA_DIR
// per suite — undo journals must never land in the developer's real data
// dir, and every run starts clean (a leftover journal could replay old
// edits). An OTTER_LOG_LEVEL already in the environment wins over the
// default `none`, so ASan triage can still read `startup failed:` lines
// (docs/asan-lane.md). Meant for a namespace-scope initializer:
// `const bool g_env = headless_app_env("...");`.
inline bool headless_app_env(const char *data_dir_name) {
  set_env_var("SDL_VIDEODRIVER", "dummy");
  set_env_var("SDL_AUDIODRIVER", "dummy");
  set_env_var("OTTER_NO_CONFIG", "1");
  set_env_var("OTTER_NO_PLUGIN", "1");
  // Test runs must not fill the harness's output pipe: a chatty suite whose
  // output the runner has not drained yet deadlocks on the 64 KiB pipe buffer
  // (the save-failure cases log every retry). Behaviour is asserted through
  // notices/state, never through log text. An explicit OTTER_LOG_LEVEL in
  // the environment still wins: docs/asan-lane.md triage greps stderr for
  // `startup failed:` lines, which `none` would swallow.
  if (std::getenv("OTTER_LOG_LEVEL") == nullptr)
    set_env_var("OTTER_LOG_LEVEL", "none");
  // The session file's restore and save are off in tests: no suite touches
  // the developer's real config dir, and a pre-existing session file must
  // not reshape a suite's expected tab list. session_test opts out.
  set_env_var("OTTER_NO_SESSION", "1");
  // The git kernel is off in the headless env: every App construction would
  // otherwise queue a rev-parse discovery, so ~300 app-level cases would
  // spawn subprocesses and threads they never assert on. The git wiring
  // cases opt out per case.
  set_env_var("OTTER_NO_GIT", "1");
  // The startup dashboard is off in tests: suites pin layouts, focus and
  // editor geometry against the default startup tree. The dashboard suite
  // opts out of this opt-out.
  set_env_var("OTTER_NO_DASHBOARD", "1");
  // Workspace plugins (phase 20) are opt-in: the headless suites must not
  // scan whatever workspace the test binary happens to run in. The
  // workspace-plugin cases opt out with Scoped_env_var.
  set_env_var("OTTER_NO_WORKSPACE_PLUGINS", "1");
  unset_env_var("OTTER_TRUST_WORKSPACE");
  const std::string data_dir = fresh_temp_dir(data_dir_name);
  set_env_var("OTTER_DATA_DIR", data_dir.c_str());
  return true;
}

} // namespace otter::test

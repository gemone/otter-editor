// The platform directory layer: OTTER_*_DIR override wins on every
// platform, then the per-platform base (XDG on Linux/macOS shared by
// one posix implementation; %APPDATA%/%LOCALAPPDATA% on Windows via
// the W-API surface). Every case pins the whole env first — the process
// environment is global and cases run in declaration order.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "env_helper.h"
#include "platform/config.h"

#include <stdlib.h>

#include <filesystem>
#include <fstream>
#include <optional>
#include <string>

namespace fs = std::filesystem;

namespace {

// Empty value means unset (matches the implementations' semantics).
#ifdef _WIN32
// UCRT: an empty value in _putenv_s removes the variable; it also
// mirrors into the process env block our W-API reads.
void set_env(const char *name, const std::string &value) {
  ::_putenv_s(name, value.c_str());
}
#else
void set_env(const char *name, const std::string &value) {
  if (value.empty())
    ::unsetenv(name);
  else
    ::setenv(name, value.c_str(), 1);
}
#endif

// Unset every variable either implementation reads, so cases cannot
// leak into each other.
void reset_env() {
  set_env("OTTER_CONFIG_DIR", "");
  set_env("OTTER_DATA_DIR", "");
  set_env("OTTER_CACHE_DIR", "");
  set_env("XDG_CONFIG_HOME", "");
  set_env("XDG_DATA_HOME", "");
  set_env("XDG_CACHE_HOME", "");
  set_env("HOME", "");
  set_env("APPDATA", "");
  set_env("LOCALAPPDATA", "");
}

// The directory-resolution cases point at absolute, NON-EXISTENT paths:
// canon_or_same leaves those untouched, so expectations are exact
// regardless of what exists on the test machine.
const char *kOverride = "/otter_plat_override";

#ifndef _WIN32
const char *kXdg = "/otter_plat_xdg";
const char *kHome = "/otter_plat_home";
#else
const char *kBase = "C:/otter_plat_base";
#endif

} // namespace

// -- shared shapes (every platform) -----------------------------------------

TEST_CASE("OTTER_CONFIG_DIR overrides the platform base") {
  reset_env();
  set_env("OTTER_CONFIG_DIR", kOverride);
  set_env("APPDATA", "C:/junk_base");
  set_env("XDG_CONFIG_HOME", "/junk_xdg");
  CHECK(otter::platform::config_dir() == fs::path{kOverride});
}

TEST_CASE("OTTER_DATA_DIR and OTTER_CACHE_DIR override too") {
  reset_env();
  set_env("OTTER_DATA_DIR", kOverride);
  set_env("APPDATA", "C:/junk_base");
  set_env("LOCALAPPDATA", "C:/junk_base");
  CHECK(otter::platform::data_dir() == fs::path{kOverride});
  set_env("OTTER_DATA_DIR", "");
  set_env("OTTER_CACHE_DIR", kOverride);
  CHECK(otter::platform::cache_dir() == fs::path{kOverride});
}

TEST_CASE("env_var: set, empty and unset") {
  reset_env();
  CHECK_FALSE(otter::platform::env_var("OTTER_TEST_ENV").has_value());
  set_env("OTTER_TEST_ENV", "value");
  CHECK(otter::platform::env_var("OTTER_TEST_ENV") ==
        std::optional<std::string>("value"));
#ifndef _WIN32
  // POSIX keeps an explicitly empty value; the Windows API reports it as
  // unset (and _putenv_s removes it), so this shape is POSIX-only. The
  // helper's "" means unset, hence the raw setenv here.
  ::setenv("OTTER_TEST_ENV", "", 1);
  CHECK(otter::platform::env_var("OTTER_TEST_ENV") ==
        std::optional<std::string>(""));
#endif
  set_env("OTTER_TEST_ENV", "");
}

TEST_CASE("ensure_dir creates nested directories") {
  const fs::path base = otter::test::temp_path("otter_platform_test");
  fs::remove_all(base);
  const fs::path nested = base / "a" / "b";
  CHECK(otter::platform::ensure_dir(nested));
  CHECK(fs::is_directory(nested));
  fs::remove_all(base);
}

TEST_CASE("ensure_dir accepts an existing directory and rejects a file") {
  const fs::path base = otter::test::temp_path("otter_platform_test");
  fs::remove_all(base);
  fs::create_directories(base);
  CHECK(otter::platform::ensure_dir(base)); // already exists counts
  CHECK(!otter::platform::ensure_dir({}));  // the empty path is not usable
  {
    std::ofstream f(base / "regular");
    f << "x";
  }
  CHECK(!otter::platform::ensure_dir(base / "regular"));
  fs::remove_all(base);
}

// -- posix shapes (Linux + macOS, one XDG implementation) -------------------

#ifndef _WIN32

TEST_CASE("XDG base decides, otter leaf appended") {
  reset_env();
  set_env("XDG_CONFIG_HOME", kXdg);
  set_env("HOME", kHome);
  CHECK(otter::platform::config_dir() == fs::path{kXdg} / "otter");
}

TEST_CASE("HOME + XDG default fallback") {
  reset_env();
  set_env("HOME", kHome);
  CHECK(otter::platform::config_dir() == fs::path{kHome} / ".config" / "otter");
  CHECK(otter::platform::data_dir() ==
        fs::path{kHome} / ".local/share" / "otter");
  CHECK(otter::platform::cache_dir() == fs::path{kHome} / ".cache" / "otter");
}

TEST_CASE("empty-string env values count as unset") {
  reset_env();
  ::setenv("OTTER_CONFIG_DIR", "", 1);
  ::setenv("XDG_CONFIG_HOME", kXdg, 1);
  ::setenv("HOME", kHome, 1);
  CHECK(otter::platform::config_dir() == fs::path{kXdg} / "otter");
  ::setenv("OTTER_DATA_DIR", "", 1);
  ::setenv("XDG_DATA_HOME", "", 1);
  CHECK(otter::platform::data_dir() ==
        fs::path{kHome} / ".local/share" / "otter");
}

TEST_CASE("no usable base returns the empty path") {
  reset_env();
  CHECK(otter::platform::config_dir().empty());
  CHECK(otter::platform::data_dir().empty());
  CHECK(otter::platform::cache_dir().empty());
}

#else

TEST_CASE("APPDATA decides the config base") {
  reset_env();
  set_env("APPDATA", kBase);
  CHECK(otter::platform::config_dir() == fs::path{kBase} / "otter");
}

TEST_CASE("LOCALAPPDATA decides data; cache nests under otter") {
  reset_env();
  set_env("LOCALAPPDATA", kBase);
  CHECK(otter::platform::data_dir() == fs::path{kBase} / "otter");
  CHECK(otter::platform::cache_dir() == fs::path{kBase} / "otter" / "cache");
}

TEST_CASE("no usable base returns the empty path") {
  reset_env();
  CHECK(otter::platform::config_dir().empty());
  CHECK(otter::platform::data_dir().empty());
  CHECK(otter::platform::cache_dir().empty());
}

#endif

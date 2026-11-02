// The platform directory layer: OTTER_* override wins, XDG resolution
// with empty-counts-as-unset, HOME fallback, the no-base empty path,
// and ensure_dir's create/exist/file cases. Every case pins the whole
// env first — the process environment is global and cases run in
// declaration order.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "platform/config.h"

#include <stdlib.h>

#include <filesystem>
#include <fstream>
#include <string>

namespace fs = std::filesystem;

namespace {

// Empty value means unset (matches the implementation's XDG semantics).
void set_env(const char *name, const std::string &value) {
  if (value.empty())
    ::unsetenv(name);
  else
    ::setenv(name, value.c_str(), 1);
}

// Unset every variable the resolution reads, so cases cannot leak into
// each other.
void reset_env() {
  set_env("OTTER_CONFIG_DIR", "");
  set_env("OTTER_DATA_DIR", "");
  set_env("OTTER_CACHE_DIR", "");
  set_env("XDG_CONFIG_HOME", "");
  set_env("XDG_DATA_HOME", "");
  set_env("XDG_CACHE_HOME", "");
  set_env("HOME", "");
}

// The directory-resolution cases point at absolute, NON-EXISTENT paths:
// weakly_canonical leaves those untouched, so expectations are exact
// regardless of what exists on the test machine (no /tmp symlink risk).
const char *kOverride = "/otter_plat_override";
const char *kXdg = "/otter_plat_xdg";
const char *kHome = "/otter_plat_home";

} // namespace

TEST_CASE("OTTER_CONFIG_DIR overrides XDG and HOME") {
  reset_env();
  set_env("OTTER_CONFIG_DIR", kOverride);
  set_env("XDG_CONFIG_HOME", kXdg);
  set_env("HOME", kHome);
  CHECK(otter::platform::config_dir() == fs::path{kOverride});
}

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

TEST_CASE("data_dir and cache_dir override/XDG shapes") {
  reset_env();
  set_env("OTTER_DATA_DIR", kOverride);
  set_env("XDG_DATA_HOME", kXdg);
  CHECK(otter::platform::data_dir() == fs::path{kOverride});
  set_env("OTTER_CACHE_DIR", kOverride);
  set_env("XDG_CACHE_HOME", kXdg);
  CHECK(otter::platform::cache_dir() == fs::path{kOverride});
}

TEST_CASE("ensure_dir creates nested directories") {
  const fs::path base = "/tmp/otter_platform_test";
  fs::remove_all(base);
  const fs::path nested = base / "a" / "b";
  CHECK(otter::platform::ensure_dir(nested));
  CHECK(fs::is_directory(nested));
  fs::remove_all(base);
}

TEST_CASE("ensure_dir accepts an existing directory and rejects a file") {
  const fs::path base = "/tmp/otter_platform_test";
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

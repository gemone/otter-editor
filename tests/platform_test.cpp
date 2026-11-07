// The platform directory layer: OTTER_*_DIR override wins on every
// platform, then the per-platform base (XDG on Linux/macOS shared by
// one posix implementation; %APPDATA%/%LOCALAPPDATA% on Windows via
// the W-API surface). Every case pins the whole env first — the process
// environment is global and cases run in declaration order.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "env_helper.h"
#include "platform/config.h"
#include "platform/mmap.h"
#include "platform/uri.h"
#ifdef _WIN32
#include "platform/win32/win32_string.h"
#endif

#include <stdlib.h>

#include <filesystem>
#include <fstream>
#include <optional>
#include <string>

namespace fs = std::filesystem;

using otter::platform::path_to_uri;
using otter::platform::uri_to_path;

namespace {

// Empty value means unset (matches the implementations' semantics); the
// platform split lives in env_helper.
void set_env(const char *name, const std::string &value) {
  if (value.empty())
    otter::test::unset_env_var(name);
  else
    otter::test::set_env_var(name, value.c_str());
}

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

TEST_CASE("executable_dir finds the running test binary") {
  const fs::path dir = otter::platform::executable_dir();
  REQUIRE(!dir.empty());
  CHECK(fs::is_directory(dir));
  const fs::path exe = dir / "test_platform";
  CHECK((fs::exists(exe) || fs::exists(exe.string() + ".exe")));
}

TEST_CASE("ensure_dir creates nested directories") {
  const fs::path base = otter::test::temp_path("otter_platform_test");
  fs::remove_all(base);
  const fs::path nested = base / "a" / "b";
  CHECK(otter::platform::ensure_dir(nested).has_value());
  CHECK(fs::is_directory(nested));
  fs::remove_all(base);
}

TEST_CASE("ensure_dir accepts an existing directory and rejects a file") {
  const fs::path base = otter::test::temp_path("otter_platform_test");
  fs::remove_all(base);
  fs::create_directories(base);
  CHECK(otter::platform::ensure_dir(base).has_value()); // existing counts
  CHECK_FALSE(otter::platform::ensure_dir({})); // empty path is not usable
  {
    std::ofstream f(base / "regular");
    f << "x";
  }
  CHECK_FALSE(otter::platform::ensure_dir(base / "regular"));
  fs::remove_all(base);
}

TEST_CASE("file_metadata reports size, mtime and a stable id") {
  const std::string path = otter::test::temp_path("otter_metadata_test.bin");
  {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << "hello";
  }
  const auto first = otter::platform::file_metadata(path);
  REQUIRE(first.has_value());
  CHECK(first->size == 5);
  CHECK_FALSE(first->id.empty());

  const auto second = otter::platform::file_metadata(path);
  REQUIRE(second.has_value());
  CHECK(second->size == first->size);
  CHECK(second->mtime_ns == first->mtime_ns);
  CHECK(second->id == first->id);

  {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << "hello!";
  }
  const auto third = otter::platform::file_metadata(path);
  REQUIRE(third.has_value());
  CHECK(third->size == 6);
  CHECK(third->id == first->id); // same file, same identity

  fs::remove(path);
  CHECK_FALSE(otter::platform::file_metadata(path).has_value());
}

// Same shape on every platform: no base anywhere means the empty path.
TEST_CASE("no usable base returns the empty path") {
  reset_env();
  CHECK(otter::platform::config_dir().empty());
  CHECK(otter::platform::data_dir().empty());
  CHECK(otter::platform::cache_dir().empty());
}

// -- read-only file mapping -------------------------------------------------

TEST_CASE("Mapped_file maps a file and clamps views") {
  const std::string path = otter::test::temp_path("otter_mmap_test.bin");
  {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << "hello\nworld";
  }
  auto mapped = otter::platform::Mapped_file::open(path);
  REQUIRE(mapped.has_value());
  CHECK(mapped->size() == 11);
  CHECK(mapped->view(0, 5) == "hello");
  CHECK(mapped->view(5, 1) == "\n");
  CHECK(mapped->view(6, 100) == "world"); // clamped to the file end
  CHECK(mapped->view(11, 1).empty());
  CHECK(mapped->view(20, 1).empty());
  mapped->drop_cache(0, 11); // must not crash / must stay readable
  CHECK(mapped->view(0, 11) == "hello\nworld");
  fs::remove(path);
}

TEST_CASE("Mapped_file handles an empty file") {
  const std::string path = otter::test::temp_path("otter_mmap_empty.bin");
  {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
  }
  auto mapped = otter::platform::Mapped_file::open(path);
  REQUIRE(mapped.has_value());
  CHECK(mapped->size() == 0);
  CHECK(mapped->view(0, 0).empty());
  CHECK(mapped->view(0, 8).empty());
  fs::remove(path);
}

TEST_CASE("Mapped_file reports an unreadable path") {
  const std::string path = otter::test::temp_path("otter_mmap_missing.bin");
  fs::remove(path);
  CHECK_FALSE(otter::platform::Mapped_file::open(path).has_value());
}

TEST_CASE("Mapped_file opens a UTF-8 path") {
  const std::string path = otter::test::temp_path("otter_mmap_中文.bin");
  // ofstream's narrow filename goes through the ANSI code page on Windows;
  // build the wide path explicitly so the name on disk is the UTF-8 one
  // Mapped_file::open receives.
#ifdef _WIN32
  const std::filesystem::path file_path(otter::platform::utf8_to_utf16(path));
#else
  const std::filesystem::path file_path(path);
#endif
  {
    std::ofstream out(file_path, std::ios::binary | std::ios::trunc);
    out << "utf8";
  }
  auto mapped = otter::platform::Mapped_file::open(path);
  REQUIRE(mapped.has_value());
  CHECK(mapped->view(0, 4) == "utf8");
  fs::remove(file_path);
}

TEST_CASE("file URIs round-trip and escape") {
  const auto dir =
      std::filesystem::weakly_canonical(std::filesystem::temp_directory_path());
  const auto path = dir / "otter uri test.cpp";
  const std::string uri = path_to_uri(path);
  CHECK(uri.starts_with("file:///"));
  CHECK(uri.find(' ') == std::string::npos);
  CHECK(uri.find("%20") != std::string::npos);
  CHECK(uri_to_path(uri) == path);

  CHECK(uri_to_path("file:///home/user/a%20b.cpp") ==
        std::filesystem::path("/home/user/a b.cpp"));
  CHECK(uri_to_path("not a uri").empty());
}

#ifdef _WIN32
TEST_CASE("Windows file URIs keep non-ASCII paths intact") {
  // path(std::string) would convert through the ANSI code page; the round
  // trip must go through UTF-16 explicitly. The directory does not exist, so
  // weakly_canonical keeps the spelling verbatim.
  const std::filesystem::path path =
      otter::platform::utf8_to_utf16("C:/otter-uri-测试/file name.cpp");
  const std::string uri = path_to_uri(path);
  CHECK(uri.starts_with("file:///C%3A/otter-uri-"));
  CHECK(uri.find("%E6%B5%8B%E8%AF%95") != std::string::npos); // UTF-8 bytes
  CHECK(uri.find(' ') == std::string::npos);
  CHECK(uri_to_path(uri) == path);
}
#endif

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

#endif

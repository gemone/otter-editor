// File operations for the tree panel: create / rename / remove / copy.
// No Document, no SDL — plain disk round trips under a fresh temp dir.
// Every failure is a value (file::Result), so these cases assert the error
// code and the human-readable message the status bar would show.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "env_helper.h"
#include "file/file.h"
#include "file/operations.h"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

namespace {

namespace fs = std::filesystem;
using otter::file::Error_code;

// One disposable directory per case, removed on scope exit.
struct Temp_dir {
  explicit Temp_dir(const std::string &name)
      : root(otter::test::fresh_temp_dir(name)) {
    std::error_code ec;
    fs::create_directories(root, ec);
  }
  ~Temp_dir() {
    std::error_code ec;
    fs::remove_all(root, ec);
  }
  Temp_dir(const Temp_dir &) = delete;
  Temp_dir &operator=(const Temp_dir &) = delete;

  std::string path(const std::string &name) const {
    return (root / name).string();
  }
  void file(const std::string &name, const std::string &text) const {
    std::ofstream out(root / name, std::ios::binary);
    out << text;
  }
  void dir(const std::string &name) const {
    std::error_code ec;
    fs::create_directories(root / name, ec);
  }

  fs::path root;
};

std::string read_back(const std::string &path) {
  std::ifstream in(path, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(in)), {});
}

} // namespace

TEST_CASE("create_file writes an empty file and refuses to overwrite") {
  Temp_dir dir("otter_ops_create_file");
  const std::string file = dir.path("new.txt");

  REQUIRE(otter::file::create_file(file));
  CHECK(fs::is_regular_file(file));
  CHECK(read_back(file).empty());

  const auto again = otter::file::create_file(file);
  REQUIRE_FALSE(again);
  CHECK(again.error().code == Error_code::already_exists);
  CHECK(otter::file::message(again.error()).find("already exists") !=
        std::string::npos);
}

TEST_CASE("create_directory makes one level and refuses an existing name") {
  Temp_dir dir("otter_ops_create_dir");
  const std::string sub = dir.path("sub");

  REQUIRE(otter::file::create_directory(sub));
  CHECK(fs::is_directory(sub));

  const auto again = otter::file::create_directory(sub);
  REQUIRE_FALSE(again);
  CHECK(again.error().code == Error_code::already_exists);

  // A missing parent is a failure, not a silently created chain.
  const auto deep = otter::file::create_directory(dir.path("a/b"));
  REQUIRE_FALSE(deep);
  CHECK(deep.error().code == Error_code::create_failed);
}

TEST_CASE("rename moves the entry and refuses to overwrite") {
  Temp_dir dir("otter_ops_rename");
  const std::string source = dir.path("old.txt");
  const std::string target = dir.path("new.txt");
  {
    std::ofstream out(source, std::ios::binary);
    out << "payload";
  }

  REQUIRE(otter::file::rename(source, target));
  CHECK_FALSE(fs::exists(source));
  CHECK(read_back(target) == "payload");

  // Destination taken: the source must survive untouched.
  const std::string other = dir.path("other.txt");
  dir.file("other.txt", "other");
  const auto blocked = otter::file::rename(target, other);
  REQUIRE_FALSE(blocked);
  CHECK(blocked.error().code == Error_code::already_exists);
  CHECK(read_back(other) == "other");
  CHECK(read_back(target) == "payload");

  // Missing source.
  const auto missing =
      otter::file::rename(dir.path("nope.txt"), dir.path("x.txt"));
  REQUIRE_FALSE(missing);
  CHECK(missing.error().code == Error_code::not_found);
  CHECK(otter::file::message(missing.error()).find("not found") !=
        std::string::npos);
}

TEST_CASE("remove_file deletes a file and rejects a directory") {
  Temp_dir dir("otter_ops_remove_file");
  const std::string file = dir.path("gone.txt");
  dir.file("gone.txt", "x");

  REQUIRE(otter::file::remove_file(file));
  CHECK_FALSE(fs::exists(file));

  const auto missing = otter::file::remove_file(file);
  REQUIRE_FALSE(missing);
  CHECK(missing.error().code == Error_code::not_found);

  dir.dir("sub");
  const auto directory = otter::file::remove_file(dir.path("sub"));
  REQUIRE_FALSE(directory);
  CHECK(directory.error().code == Error_code::not_a_file);
}

TEST_CASE("remove_directory is empty-only and refuses files") {
  Temp_dir dir("otter_ops_remove_dir");
  dir.dir("empty");
  REQUIRE(otter::file::remove_directory(dir.path("empty")));
  CHECK_FALSE(fs::exists(dir.path("empty")));

  dir.dir("full");
  dir.file("full/child.txt", "child");
  const auto non_empty = otter::file::remove_directory(dir.path("full"));
  REQUIRE_FALSE(non_empty);
  CHECK(non_empty.error().code == Error_code::not_empty);
  CHECK(otter::file::message(non_empty.error()).find("not empty") !=
        std::string::npos);
  CHECK(fs::exists(dir.path("full/child.txt")));

  dir.file("plain.txt", "x");
  const auto file = otter::file::remove_directory(dir.path("plain.txt"));
  REQUIRE_FALSE(file);
  CHECK(file.error().code == Error_code::not_a_directory);

  const auto missing = otter::file::remove_directory(dir.path("nope"));
  REQUIRE_FALSE(missing);
  CHECK(missing.error().code == Error_code::not_found);
}

TEST_CASE("copy_file copies bytes and rejects directories/overwrites") {
  Temp_dir dir("otter_ops_copy");
  const std::string source = dir.path("src.txt");
  const std::string target = dir.path("dst.txt");
  dir.file("src.txt", "copied bytes\n");

  REQUIRE(otter::file::copy_file(source, target));
  CHECK(read_back(target) == "copied bytes\n");
  CHECK(read_back(source) == "copied bytes\n"); // source untouched

  const auto again = otter::file::copy_file(source, target);
  REQUIRE_FALSE(again);
  CHECK(again.error().code == Error_code::already_exists);

  // Directories are rejected outright, never walked.
  dir.dir("subdir");
  const auto directory =
      otter::file::copy_file(dir.path("subdir"), dir.path("copy_of_dir"));
  REQUIRE_FALSE(directory);
  CHECK(directory.error().code == Error_code::not_a_file);
  CHECK(otter::file::message(directory.error())
            .find("directories cannot be copied") != std::string::npos);

  const auto missing =
      otter::file::copy_file(dir.path("nope.txt"), dir.path("x.txt"));
  REQUIRE_FALSE(missing);
  CHECK(missing.error().code == Error_code::not_found);
  CHECK_FALSE(otter::file::message(missing.error()).empty());
}

TEST_CASE("operations reject an empty path") {
  CHECK(otter::file::create_file("").error().code == Error_code::invalid_path);
  CHECK(otter::file::create_directory("").error().code ==
        Error_code::invalid_path);
  CHECK(otter::file::rename("", "x").error().code == Error_code::invalid_path);
  CHECK(otter::file::remove_file("").error().code == Error_code::invalid_path);
  CHECK(otter::file::remove_directory("").error().code ==
        Error_code::invalid_path);
  CHECK(otter::file::copy_file("", "x").error().code ==
        Error_code::invalid_path);
}

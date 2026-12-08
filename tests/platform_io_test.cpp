#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN

#include "doctest.h"

#include "env_helper.h"
#include "platform/file_stat.h"

#include <array>
#include <filesystem>
#include <fstream>
#include <string>

namespace {

std::filesystem::path make_dir(const std::string &name) {
  const std::filesystem::path dir = otter::test::fresh_temp_dir(name);
  std::filesystem::create_directories(dir);
  return dir;
}

void write_file(const std::filesystem::path &path, const std::string &text) {
  std::ofstream out(path, std::ios::binary);
  out << text;
}

} // namespace

TEST_CASE("stat reports a regular file") {
  const std::filesystem::path dir = make_dir("otter_stat_file");
  const std::filesystem::path file = dir / "notes.txt";
  write_file(file, "hello");

  const auto info = otter::platform::stat(file);
  REQUIRE(info.has_value());
  CHECK(info->is_regular);
  CHECK_FALSE(info->is_dir);
  CHECK_FALSE(info->is_symlink);
  CHECK(info->size == 5);
  CHECK(info->mtime_ns > 0); // after 1970 on every machine running tests
}

TEST_CASE("stat reports a directory") {
  const std::filesystem::path dir = make_dir("otter_stat_dir");
  const auto info = otter::platform::stat(dir);
  REQUIRE(info.has_value());
  CHECK(info->is_dir);
  CHECK_FALSE(info->is_regular);
}

TEST_CASE("stat reports a missing path as nothing") {
  const std::filesystem::path dir = make_dir("otter_stat_missing");
  CHECK_FALSE(otter::platform::stat(dir / "does-not-exist").has_value());
}

#ifndef _WIN32
TEST_CASE("stat reports a symlink as itself") {
  const std::filesystem::path dir = make_dir("otter_stat_link");
  const std::filesystem::path target = dir / "target.txt";
  write_file(target, "target");
  const std::filesystem::path link = dir / "link.txt";
  std::filesystem::create_symlink(target, link);

  const auto info = otter::platform::stat(link);
  REQUIRE(info.has_value());
  CHECK(info->is_symlink);
  CHECK_FALSE(info->is_regular);
  CHECK_FALSE(info->is_dir);
}
#endif

TEST_CASE("stat_batch matches the single query") {
  const std::filesystem::path dir = make_dir("otter_stat_batch");
  write_file(dir / "a.txt", "alpha");
  write_file(dir / "b.txt", "beta!");

  otter::platform::Stat_batch_request request;
  request.dir = dir;
  request.children = {dir / "a.txt", dir / "b.txt", dir / "missing.txt"};
  const std::array<otter::platform::Stat_batch_request, 1> requests{request};
  const auto batch = otter::platform::stat_batch(requests);

  REQUIRE(batch.contains((dir / "a.txt").string()));
  REQUIRE(batch.contains((dir / "b.txt").string()));
  CHECK_FALSE(batch.contains((dir / "missing.txt").string()));

  for (const char *name : {"a.txt", "b.txt"}) {
    const auto single = otter::platform::stat(dir / name);
    REQUIRE(single.has_value());
    const auto &batched = batch.at((dir / name).string());
    CHECK(batched.size == single->size);
    CHECK(batched.mtime_ns == single->mtime_ns);
    CHECK(batched.is_regular == single->is_regular);
    CHECK(batched.is_dir == single->is_dir);
  }
}

TEST_CASE("stat_batch spans several directories") {
  const std::filesystem::path first = make_dir("otter_stat_batch_first");
  const std::filesystem::path second = make_dir("otter_stat_batch_second");
  write_file(first / "one.txt", "1");
  write_file(second / "two.txt", "22");

  otter::platform::Stat_batch_request a;
  a.dir = first;
  a.children = {first / "one.txt"};
  otter::platform::Stat_batch_request b;
  b.dir = second;
  b.children = {second / "two.txt"};
  const std::array<otter::platform::Stat_batch_request, 2> requests{a, b};
  const auto batch = otter::platform::stat_batch(requests);

  REQUIRE(batch.contains((first / "one.txt").string()));
  REQUIRE(batch.contains((second / "two.txt").string()));
  CHECK(batch.at((first / "one.txt").string()).size == 1);
  CHECK(batch.at((second / "two.txt").string()).size == 2);
}

TEST_CASE("stat_batch handles an empty request set") {
  const std::span<const otter::platform::Stat_batch_request> none;
  CHECK(otter::platform::stat_batch(none).empty());
  otter::platform::Stat_batch_request empty;
  empty.dir = make_dir("otter_stat_batch_empty");
  const std::array<otter::platform::Stat_batch_request, 1> requests{empty};
  CHECK(otter::platform::stat_batch(requests).empty());
}

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN

#include "doctest.h"

#include "env_helper.h"
#include "platform/atomic_write.h"
#include "platform/file.h"
#include "platform/file_lock.h"
#include "platform/file_stat.h"
#include "platform/file_stat_cache.h"
#include "platform/io_executor.h"
#include "platform/path.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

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

std::vector<std::byte> bytes_of(std::string_view text) {
  std::vector<std::byte> out(text.size());
  if (!text.empty())
    std::memcpy(out.data(), text.data(), text.size());
  return out;
}

std::string read_text(const std::filesystem::path &path) {
  std::ifstream in(path, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(in)),
                     std::istreambuf_iterator<char>());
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

TEST_CASE("a file writes, syncs, reopens and reads back") {
  const std::filesystem::path dir = make_dir("otter_file_roundtrip");
  const std::filesystem::path path = dir / "data.bin";

  auto file =
      otter::platform::File::open(path, otter::platform::File::Mode::write);
  REQUIRE(file);
  CHECK(file->valid());
  CHECK(file->write("hello", 5) == 5);
  file->sync();
  file->close();
  CHECK_FALSE(file->valid());

  file = otter::platform::File::open(path, otter::platform::File::Mode::read);
  REQUIRE(file);
  CHECK(file->size() == 5);
  char buffer[16]{};
  CHECK(file->read(buffer, sizeof buffer) == 5);
  CHECK(std::string_view(buffer, 5) == "hello");
}

TEST_CASE("pread and pwrite address the file without moving the position") {
  const std::filesystem::path dir = make_dir("otter_file_random");
  const std::filesystem::path path = dir / "digits.bin";

  auto file =
      otter::platform::File::open(path, otter::platform::File::Mode::write);
  REQUIRE(file);
  REQUIRE(file->write("0123456789", 10) == 10);
  file->close();

  file = otter::platform::File::open(
      path, otter::platform::File::Mode::read_write);
  REQUIRE(file);
  CHECK(file->pwrite("AB", 2, 4) == 2);
  CHECK(file->size() == 10);
  char buffer[4]{};
  CHECK(file->pread(buffer, 2, 4) == 2);
  CHECK(std::string_view(buffer, 2) == "AB");
  // The sequential position was never touched by pread/pwrite.
  CHECK(file->read(buffer, sizeof buffer) == 4);
  CHECK(std::string_view(buffer, 4) == "0123");
}

TEST_CASE("append mode lands every write at the end") {
  const std::filesystem::path dir = make_dir("otter_file_append");
  const std::filesystem::path path = dir / "log.txt";

  auto file =
      otter::platform::File::open(path, otter::platform::File::Mode::write);
  REQUIRE(file);
  REQUIRE(file->write("one", 3) == 3);
  file->close();

  file =
      otter::platform::File::open(path, otter::platform::File::Mode::append);
  REQUIRE(file);
  REQUIRE(file->write("two", 3) == 3);
  file->close();

  file = otter::platform::File::open(path, otter::platform::File::Mode::read);
  REQUIRE(file);
  CHECK(file->size() == 6);
  char buffer[8]{};
  CHECK(file->read(buffer, sizeof buffer) == 6);
  CHECK(std::string_view(buffer, 6) == "onetwo");
}

TEST_CASE("opening a missing file for reading fails") {
  const std::filesystem::path dir = make_dir("otter_file_missing");
  CHECK_FALSE(
      otter::platform::File::open(dir / "nope.bin",
                                  otter::platform::File::Mode::read));
  CHECK_FALSE(
      otter::platform::File::open(dir / "nope.bin",
                                  otter::platform::File::Mode::read_write));
}

TEST_CASE("a missing file can be created in write mode") {
  const std::filesystem::path dir = make_dir("otter_file_create");
  const std::filesystem::path path = dir / "new.bin";
  auto file =
      otter::platform::File::open(path, otter::platform::File::Mode::write);
  REQUIRE(file);
  CHECK(file->size() == 0);
}

#ifdef _WIN32
TEST_CASE("the share mask lets another handle rename an open file") {
  const std::filesystem::path dir = make_dir("otter_file_share");
  const std::filesystem::path path = dir / "shared.bin";
  {
    auto seed =
        otter::platform::File::open(path, otter::platform::File::Mode::write);
    REQUIRE(seed);
    REQUIRE(seed->write("x", 1) == 1);
  }
  auto held = otter::platform::File::open(
      path, otter::platform::File::Mode::read,
      otter::platform::File::Share::read |
          otter::platform::File::Share::write |
          otter::platform::File::Share::delete_);
  REQUIRE(held);
  std::error_code ec;
  std::filesystem::rename(path, dir / "renamed.bin", ec);
  CHECK_FALSE(ec); // the open handle did not block the rename
}
#endif

TEST_CASE("long_path is the identity on POSIX") {
#ifndef _WIN32
  const std::filesystem::path path = make_dir("otter_path_plain");
  CHECK(otter::platform::long_path(path) == path);
#endif
}

TEST_CASE("atomic_write creates and then replaces a file whole") {
  const std::filesystem::path dir = make_dir("otter_atomic_write");
  const std::filesystem::path path = dir / "state.json";

  REQUIRE(otter::platform::atomic_write(path, bytes_of("first")));
  CHECK(read_text(path) == "first");
  CHECK_FALSE(std::filesystem::exists(otter::platform::atomic_temp_path(path)));

  REQUIRE(otter::platform::atomic_write(path, bytes_of("second version")));
  CHECK(read_text(path) == "second version");
  CHECK_FALSE(std::filesystem::exists(otter::platform::atomic_temp_path(path)));
}

TEST_CASE("atomic_write fails cleanly when the target directory is missing") {
  const std::filesystem::path dir = make_dir("otter_atomic_missing");
  const std::filesystem::path path = dir / "gone" / "state.json";
  CHECK_FALSE(otter::platform::atomic_write(path, bytes_of("x")));
  CHECK_FALSE(std::filesystem::exists(otter::platform::atomic_temp_path(path)));
}

TEST_CASE("atomic_rename replaces the target and removes the source") {
  const std::filesystem::path dir = make_dir("otter_atomic_rename");
  const std::filesystem::path from = dir / "from.txt";
  const std::filesystem::path to = dir / "to.txt";
  write_file(from, "new");
  write_file(to, "old");

  REQUIRE(otter::platform::atomic_rename(from, to));
  CHECK(read_text(to) == "new");
  CHECK_FALSE(std::filesystem::exists(from));

  CHECK_FALSE(
      otter::platform::atomic_rename(dir / "missing.txt", to));
}

TEST_CASE("a shared lock admits readers and refuses a writer") {
  const std::filesystem::path dir = make_dir("otter_lock_modes");
  const std::filesystem::path path = dir / "workspace.lock";

  otter::platform::File_lock writer;
  REQUIRE(writer.try_acquire(path)); // exclusive by default
  otter::platform::File_lock reader;
  const auto busy = reader.try_acquire(path, otter::platform::Lock_mode::shared);
  REQUIRE_FALSE(busy.has_value());
  CHECK(busy.error().code == otter::platform::Error_code::lock_busy);

  writer.release();
  REQUIRE(reader.try_acquire(path, otter::platform::Lock_mode::shared));
  otter::platform::File_lock second_reader;
  REQUIRE(second_reader.try_acquire(path,
                                    otter::platform::Lock_mode::shared));
  otter::platform::File_lock late_writer;
  const auto refused = late_writer.try_acquire(path);
  CHECK_FALSE(refused.has_value());
}

TEST_CASE("normalize_for_comparison resolves a symlink") {
#ifndef _WIN32
  const std::filesystem::path dir = make_dir("otter_path_link");
  const std::filesystem::path target = dir / "target.txt";
  write_file(target, "x");
  const std::filesystem::path link = dir / "link.txt";
  std::filesystem::create_symlink(target, link);
  CHECK(otter::platform::normalize_for_comparison(link) ==
        otter::platform::normalize_for_comparison(target));
#endif
}

#ifdef _WIN32
TEST_CASE("long_path prefixes an absolute path once") {
  const std::filesystem::path plain = "C:\\dir\\file.txt";
  const std::filesystem::path prefixed = otter::platform::long_path(plain);
  CHECK(prefixed.wstring() == L"\\\\?\\C:\\dir\\file.txt");
  CHECK(otter::platform::long_path(prefixed) == prefixed);
}

TEST_CASE("long_path maps a UNC path to the UNC prefix form") {
  const std::filesystem::path unc = "\\\\server\\share\\file.txt";
  CHECK(otter::platform::long_path(unc).wstring() ==
        L"\\\\?\\UNC\\server\\share\\file.txt");
}
#endif

TEST_CASE("the stat cache serves a second read without touching the disk") {
  const std::filesystem::path dir = make_dir("otter_cache_hit");
  const std::filesystem::path path = dir / "notes.txt";
  write_file(path, "aaaa");

  otter::platform::File_stat_cache cache;
  const auto first = cache.get(path);
  REQUIRE(first.has_value());
  CHECK(first->size == 4);
  CHECK(cache.miss_count() == 1);

  write_file(path, "bbbbbb"); // the file changed behind the cache's back
  const auto second = cache.get(path);
  REQUIRE(second.has_value());
  CHECK(second->size == 4); // still the cached value
  CHECK(cache.hit_count() == 1);

  cache.invalidate(path);
  const auto third = cache.get(path);
  REQUIRE(third.has_value());
  CHECK(third->size == 6);
}

TEST_CASE("the stat cache's TTL expires a stale entry") {
  const std::filesystem::path dir = make_dir("otter_cache_ttl");
  const std::filesystem::path path = dir / "notes.txt";
  write_file(path, "a");

  otter::platform::File_stat_cache cache(100, std::chrono::milliseconds(20));
  REQUIRE(cache.get(path).has_value());
  write_file(path, "ab");
  std::this_thread::sleep_for(std::chrono::milliseconds(40));
  const auto fresh = cache.get(path);
  REQUIRE(fresh.has_value());
  CHECK(fresh->size == 2);
}

TEST_CASE("the batch query stats only the misses") {
  const std::filesystem::path dir = make_dir("otter_cache_batch");
  const std::filesystem::path first = dir / "a.txt";
  const std::filesystem::path second = dir / "b.txt";
  write_file(first, "1");
  write_file(second, "22");

  otter::platform::File_stat_cache cache;
  const std::vector<std::filesystem::path> paths{first, second};
  const std::span<const std::filesystem::path> span(paths);
  const auto cold = cache.get_batch(span);
  REQUIRE(cold.size() == 2);
  CHECK(cold.at(first.string()).size == 1);
  CHECK(cold.at(second.string()).size == 2);
  CHECK(cache.miss_count() == 2);
  CHECK(cache.hit_count() == 0);

  const auto warm = cache.get_batch(span);
  REQUIRE(warm.size() == 2);
  CHECK(cache.hit_count() == 2);
  CHECK(cache.miss_count() == 2); // no new disk query
}

TEST_CASE("invalidate_dir drops only that directory's children") {
  const std::filesystem::path first_dir = make_dir("otter_cache_dir_a");
  const std::filesystem::path second_dir = make_dir("otter_cache_dir_b");
  const std::filesystem::path first = first_dir / "a.txt";
  const std::filesystem::path second = second_dir / "b.txt";
  write_file(first, "1");
  write_file(second, "2");

  otter::platform::File_stat_cache cache;
  REQUIRE(cache.get(first).has_value());
  REQUIRE(cache.get(second).has_value());
  REQUIRE(cache.entry_count() == 2);

  cache.invalidate_dir(first_dir);
  CHECK(cache.entry_count() == 1);
  REQUIRE(cache.get(second).has_value());
  CHECK(cache.hit_count() == 1); // still cached
  REQUIRE(cache.get(first).has_value());
  CHECK(cache.miss_count() == 3); // re-stat'ed after the invalidation
}

TEST_CASE("invalidate_prefix drops every key beneath it") {
  const std::filesystem::path dir = make_dir("otter_cache_prefix");
  write_file(dir / "a.txt", "1");
  write_file(dir / "ab.txt", "2");
  otter::platform::File_stat_cache cache;
  REQUIRE(cache.get(dir / "a.txt").has_value());
  REQUIRE(cache.get(dir / "ab.txt").has_value());
  REQUIRE(cache.entry_count() == 2);
  cache.invalidate_prefix(dir / "a");
  CHECK(cache.entry_count() == 0);
}

TEST_CASE("the LRU bound evicts the oldest entry") {  const std::filesystem::path dir = make_dir("otter_cache_lru");
  const std::filesystem::path first = dir / "first.txt";
  const std::filesystem::path second = dir / "second.txt";
  const std::filesystem::path third = dir / "third.txt";
  write_file(first, "1");
  write_file(second, "2");
  write_file(third, "3");

  otter::platform::File_stat_cache cache(2);
  REQUIRE(cache.get(first).has_value());
  REQUIRE(cache.get(second).has_value());
  REQUIRE(cache.get(third).has_value());
  CHECK(cache.entry_count() == 2); // first was evicted

  write_file(first, "changed-size");
  const auto reloaded = cache.get(first);
  REQUIRE(reloaded.has_value());
  CHECK(reloaded->size == 12); // a fresh stat, not the evicted entry
}

TEST_CASE("the I/O pool runs a task and fulfils its future") {
  auto &pool = otter::platform::Io_executor::instance();
  auto future = pool.submit([] { return 42; });
  CHECK(future.get() == 42);
}

TEST_CASE("a submitted callback waits for the main-thread tick") {
  auto &pool = otter::platform::Io_executor::instance();
  std::atomic<bool> work_done = false;
  std::atomic<bool> callback_ran = false;
  pool.submit_with_callback([&work_done] { work_done = true; },
                            [&callback_ran] { callback_ran = true; });
  pool.wait_all();
  CHECK(work_done.load());
  CHECK_FALSE(callback_ran.load()); // the pool never runs it
  pool.tick();
  CHECK(callback_ran.load());
}

TEST_CASE("wait_all blocks until every task finished") {
  auto &pool = otter::platform::Io_executor::instance();
  std::atomic<int> finished = 0;
  for (int index = 0; index < 8; ++index) {
    pool.submit([&finished] {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
      ++finished;
    });
  }
  pool.wait_all();
  CHECK(finished.load() == 8);
  CHECK(pool.queued() == 0);
}

TEST_CASE("a callback may submit more work without deadlocking") {
  auto &pool = otter::platform::Io_executor::instance();
  std::atomic<bool> follow_up = false;
  pool.submit_with_callback([] {},
                            [&pool, &follow_up] {
                              pool.submit([&follow_up] { follow_up = true; });
                            });
  pool.wait_all();
  pool.tick(); // runs the callback, which submits the follow-up
  pool.wait_all();
  CHECK(follow_up.load());
}

// File watcher backends: the portable polling snapshots (all platforms) and
// the native inotify path (Linux only). SDL-free and self-cleaning: every
// test owns a temp directory that is removed at scope exit.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "file/watcher.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using otter::file::File_watcher;
using otter::file::make_poll_watcher;
using otter::file::Watch_event;
using otter::file::Watch_kind;

namespace {

struct Temp_dir {
  fs::path path;
  explicit Temp_dir(const std::string &name) {
    path = fs::temp_directory_path() / ("otter_watch_" + name);
    std::error_code ec;
    fs::remove_all(path, ec);
    fs::create_directories(path, ec);
  }
  ~Temp_dir() {
    std::error_code ec;
    fs::remove_all(path, ec);
  }
  fs::path operator/(const std::string &name) const { return path / name; }
};

void write_file(const fs::path &path, const std::string &content) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out << content;
}

bool has_kind(const std::vector<Watch_event> &events, Watch_kind kind) {
  for (const auto &event : events)
    if (event.kind == kind)
      return true;
  return false;
}

} // namespace

TEST_CASE("poll watcher reports modified, deleted and created") {
  Temp_dir dir("poll_basic");
  const fs::path file = dir / "a.txt";
  write_file(file, "one");

  auto watcher = make_poll_watcher();
  REQUIRE(watcher);
  CHECK_FALSE(watcher->native());
  CHECK_FALSE(watcher->degraded());
  REQUIRE(watcher->watch_file(file));
  CHECK(watcher->poll().empty()); // baseline: no event for the snapshot

  write_file(file, "a longer body"); // size changes -> modified
  auto events = watcher->poll();
  REQUIRE(events.size() == 1);
  CHECK(events[0].kind == Watch_kind::modified);
  CHECK(events[0].path.filename() == file.filename());

  fs::remove(file);
  events = watcher->poll();
  REQUIRE(events.size() == 1);
  CHECK(events[0].kind == Watch_kind::deleted);

  write_file(file, "back");
  events = watcher->poll();
  REQUIRE(events.size() == 1);
  CHECK(events[0].kind == Watch_kind::created);
}

TEST_CASE("poll watcher follows a nested file by its parent directory") {
  Temp_dir dir("poll_nested");
  const fs::path nested = dir / "sub" / "deep";
  fs::create_directories(nested);
  const fs::path file = nested / "n.txt";
  write_file(file, "short");

  auto watcher = make_poll_watcher();
  REQUIRE(watcher);
  REQUIRE(watcher->watch_file(file));
  write_file(file, "a much longer body");
  const auto events = watcher->poll();
  REQUIRE(events.size() == 1);
  CHECK(events[0].kind == Watch_kind::modified);
  CHECK(events[0].path.filename() == "n.txt");
}

TEST_CASE("unwatch stops events for that path") {
  Temp_dir dir("poll_unwatch");
  const fs::path file = dir / "u.txt";
  write_file(file, "one");

  auto watcher = make_poll_watcher();
  REQUIRE(watcher);
  REQUIRE(watcher->watch_file(file));
  watcher->unwatch(file);
  write_file(file, "changed size");
  CHECK(watcher->poll().empty());
}

TEST_CASE("unwatch_all clears every registration") {
  Temp_dir dir("poll_unwatch_all");
  const fs::path a = dir / "a.txt";
  const fs::path b = dir / "b.txt";
  write_file(a, "one");
  write_file(b, "two");

  auto watcher = make_poll_watcher();
  REQUIRE(watcher);
  REQUIRE(watcher->watch_file(a));
  REQUIRE(watcher->watch_file(b));
  watcher->unwatch_all();
  write_file(a, "changed a");
  write_file(b, "changed b");
  CHECK(watcher->poll().empty());
}

TEST_CASE("a file moved into a watched name reports created") {
  Temp_dir dir("poll_move_in");
  const fs::path source = dir / "source.txt";
  const fs::path target = dir / "target.txt";
  write_file(source, "payload");

  auto watcher = make_poll_watcher();
  REQUIRE(watcher);
  REQUIRE(watcher->watch_file(target)); // the name does not exist yet
  CHECK(watcher->poll().empty());
  fs::rename(source, target);
  const auto events = watcher->poll();
  REQUIRE(events.size() == 1);
  CHECK(events[0].kind == Watch_kind::created);
  CHECK(events[0].path.filename() == "target.txt");
}

#if defined(__linux__)

namespace {

// Drain events until one of `kind` shows up (or the deadline passes). The
// kernel notification is immediate, but allow a little slack for a loaded
// CI machine.
std::vector<Watch_event> drain_until(File_watcher &watcher, Watch_kind kind,
                                     int timeout_ms = 2000) {
  std::vector<Watch_event> all;
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    auto batch = watcher.poll();
    all.insert(all.end(), batch.begin(), batch.end());
    if (has_kind(batch, kind))
      return all;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return all;
}

} // namespace

TEST_CASE("Linux create() is native and reports disk events") {
  Temp_dir dir("inotify");
  const fs::path file = dir / "w.txt";
  write_file(file, "one");

  auto watcher = File_watcher::create();
  REQUIRE(watcher);
  CHECK(watcher->native());
  CHECK_FALSE(watcher->degraded());
  REQUIRE(watcher->watch_file(file));

  write_file(file, "a longer body");
  CHECK(has_kind(drain_until(*watcher, Watch_kind::modified),
                 Watch_kind::modified));

  fs::remove(file);
  CHECK(has_kind(drain_until(*watcher, Watch_kind::deleted),
                 Watch_kind::deleted));

  // A move into a watched (not yet existing) name is a created event.
  const fs::path source = dir / "moved_src.txt";
  const fs::path target = dir / "moved_dst.txt";
  write_file(source, "payload");
  REQUIRE(watcher->watch_file(target));
  fs::rename(source, target);
  CHECK(has_kind(drain_until(*watcher, Watch_kind::created),
                 Watch_kind::created));
}

#endif // defined(__linux__)

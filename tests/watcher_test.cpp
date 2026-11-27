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

// True when some event names `path` with `kind` (the dir-target contract:
// an event for the watched directory itself is distinguishable from its
// children's events).
bool has_path_kind(const std::vector<Watch_event> &events, Watch_kind kind,
                   const fs::path &path) {
  for (const auto &event : events)
    if (event.kind == kind && event.path == path)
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

// -- dir watching (poll backend) --------------------------------------------

TEST_CASE("poll watch_dir reports child create, modify and delete") {
  Temp_dir dir("poll_dir_basic");
  const fs::path sub = dir / "sub";
  fs::create_directory(sub);
  write_file(sub / "a.txt", "one");

  auto watcher = make_poll_watcher();
  REQUIRE(watcher);
  REQUIRE(watcher->watch_dir(sub));
  CHECK(watcher->watching(sub));
  CHECK(watcher->poll().empty()); // baseline: no event for the snapshot

  write_file(sub / "b.txt", "new");
  auto events = watcher->poll();
  REQUIRE(events.size() == 1);
  CHECK(events[0].kind == Watch_kind::created);
  CHECK(events[0].path.filename() == "b.txt");

  {
    std::ofstream out(sub / "b.txt", std::ios::binary | std::ios::trunc);
    out << "a longer body";
  }
  events = watcher->poll();
  REQUIRE(events.size() == 1);
  CHECK(events[0].kind == Watch_kind::modified);
  CHECK(events[0].path.filename() == "b.txt");

  fs::remove(sub / "b.txt");
  events = watcher->poll();
  REQUIRE(events.size() == 1);
  CHECK(events[0].kind == Watch_kind::deleted);
  CHECK(events[0].path.filename() == "b.txt");
}

TEST_CASE("watch_dir coexists with watch_file; unwatch(dir) spares the file") {
  Temp_dir dir("poll_dir_coexist");
  const fs::path sub = dir / "sub";
  fs::create_directory(sub);
  const fs::path a = sub / "a.txt";
  write_file(a, "one");

  auto watcher = make_poll_watcher();
  REQUIRE(watcher);
  REQUIRE(watcher->watch_file(a));
  REQUIRE(watcher->watch_dir(sub));
  CHECK(watcher->poll().empty());

  write_file(a, "size changed");
  // Both tables saw the change: the file's own snapshot and the dir's
  // child sweep each report it once.
  auto events = watcher->poll();
  REQUIRE(events.size() == 2);
  CHECK(events[0].kind == Watch_kind::modified);
  CHECK(events[0].path.filename() == "a.txt");
  CHECK(events[1].kind == Watch_kind::modified);
  CHECK(events[1].path.filename() == "a.txt");

  watcher->unwatch(sub);
  CHECK_FALSE(watcher->watching(sub));
  CHECK(watcher->watching(a)); // the file watch survived the dir unwatch

  write_file(a, "another change");
  events = watcher->poll();
  REQUIRE(events.size() == 1);
  CHECK(events[0].kind == Watch_kind::modified);
  CHECK(events[0].path.filename() == "a.txt");
}

TEST_CASE("watch_dir: a vanished dir reports deleted for the dir once") {
  Temp_dir dir("poll_dir_vanish");
  const fs::path sub = dir / "sub";
  fs::create_directory(sub);
  write_file(sub / "a.txt", "one");

  auto watcher = make_poll_watcher();
  REQUIRE(watcher);
  REQUIRE(watcher->watch_dir(sub));
  CHECK(watcher->poll().empty());

  std::error_code ec;
  fs::remove_all(sub, ec);
  REQUIRE_FALSE(ec);
  auto events = watcher->poll();
  REQUIRE(events.size() == 1);
  CHECK(events[0].kind == Watch_kind::deleted);
  CHECK(events[0].path == sub);   // the dir itself, not its children
  CHECK(watcher->poll().empty()); // no repeat on the next poll
}

TEST_CASE("poll watch_dir re-arms silently after the dir re-appears") {
  Temp_dir dir("poll_dir_rearm");
  const fs::path sub = dir / "sub";
  fs::create_directory(sub);
  write_file(sub / "a.txt", "one");

  auto watcher = make_poll_watcher();
  REQUIRE(watcher);
  REQUIRE(watcher->watch_dir(sub));
  CHECK(watcher->poll().empty());

  std::error_code ec;
  fs::remove_all(sub, ec);
  REQUIRE_FALSE(ec);
  REQUIRE(has_path_kind(watcher->poll(), Watch_kind::deleted, sub));

  // The dir is back: the baseline rebuilds WITHOUT invented created
  // events, mirroring a fresh registration.
  fs::create_directory(sub, ec);
  REQUIRE_FALSE(ec);
  write_file(sub / "late.txt", "back");
  CHECK(watcher->poll().empty());

  // ... and the rebuilt baseline tracks changes again.
  write_file(sub / "late.txt", "changed");
  const auto events = watcher->poll();
  REQUIRE(events.size() == 1);
  CHECK(has_path_kind(events, Watch_kind::modified, sub / "late.txt"));
}

TEST_CASE("watch_dir is idempotent: a re-watch does not re-baseline") {
  Temp_dir dir("poll_dir_idempotent");
  const fs::path sub = dir / "sub";
  fs::create_directory(sub);
  write_file(sub / "a.txt", "one");

  auto watcher = make_poll_watcher();
  REQUIRE(watcher);
  REQUIRE(watcher->watch_dir(sub));
  write_file(sub / "a.txt", "changed since registration");
  REQUIRE(watcher->watch_dir(sub)); // idempotent
  auto events = watcher->poll();
  REQUIRE(events.size() == 1);
  CHECK(events[0].kind == Watch_kind::modified);
  CHECK(events[0].path.filename() == "a.txt");
}

TEST_CASE("watch_dir refuses a non-directory") {
  Temp_dir dir("poll_dir_reject");
  auto watcher = make_poll_watcher();
  REQUIRE(watcher);
  CHECK_FALSE(watcher->watch_dir(dir / "missing"));
  {
    std::ofstream out(dir / "plain.txt", std::ios::binary);
    out << "x";
  }
  CHECK_FALSE(watcher->watch_dir(dir / "plain.txt"));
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

TEST_CASE("Linux watch_dir reports entries and its own deletion") {
  Temp_dir dir("inotify_dir");
  const fs::path sub = dir / "sub";
  fs::create_directory(sub);
  write_file(sub / "a.txt", "one");

  auto watcher = File_watcher::create();
  REQUIRE(watcher);
  CHECK(watcher->native());
  REQUIRE(watcher->watch_dir(sub));

  // A child created inside the watched dir shows up with its full path.
  write_file(sub / "b.txt", "new");
  const auto created = drain_until(*watcher, Watch_kind::created);
  CHECK(has_path_kind(created, Watch_kind::created, sub / "b.txt"));

  write_file(sub / "a.txt", "changed");
  CHECK(has_kind(drain_until(*watcher, Watch_kind::modified),
                 Watch_kind::modified));

  fs::remove(sub / "b.txt");
  CHECK(has_kind(drain_until(*watcher, Watch_kind::deleted),
                 Watch_kind::deleted));

  // The watched dir itself is removed: one deleted event names the dir
  // (IN_DELETE_SELF). The App-level apply unwatchs the dead registration,
  // then a re-created dir is re-watchable with fresh events.
  std::error_code ec;
  fs::remove_all(sub, ec);
  CHECK(has_path_kind(drain_until(*watcher, Watch_kind::deleted),
                      Watch_kind::deleted, sub));

  watcher->unwatch(sub);
  CHECK_FALSE(watcher->watching(sub));
  fs::create_directory(sub, ec);
  REQUIRE(watcher->watch_dir(sub));
  write_file(sub / "late.txt", "again");
  CHECK(has_path_kind(drain_until(*watcher, Watch_kind::created),
                      Watch_kind::created, sub / "late.txt"));
}

TEST_CASE("Linux watch_dir refuses a non-directory") {
  Temp_dir dir("inotify_dir_reject");
  auto watcher = File_watcher::create();
  REQUIRE(watcher);
  CHECK(watcher->native());
  {
    std::ofstream out(dir / "plain.txt", std::ios::binary);
    out << "x";
  }
  CHECK_FALSE(watcher->watch_dir(dir / "missing"));
  CHECK_FALSE(watcher->watch_dir(dir / "plain.txt"));
}

TEST_CASE("Linux unwatch(dir) spares the file watch sharing the wd") {
  Temp_dir dir("inotify_dir_shared_wd");
  const fs::path sub = dir / "sub";
  fs::create_directory(sub);
  const fs::path a = sub / "a.txt";
  write_file(a, "one");

  auto watcher = File_watcher::create();
  REQUIRE(watcher);
  CHECK(watcher->native());
  // watch_file(a) registers sub with names={a.txt}; watch_dir(sub) flips
  // all_names on the SAME inotify watch.
  REQUIRE(watcher->watch_file(a));
  REQUIRE(watcher->watch_dir(sub));
  watcher->unwatch(sub);

  // The dir registration is gone but the shared watch survives for the
  // file target: the file keeps reporting.
  CHECK_FALSE(watcher->watching(sub));
  CHECK(watcher->watching(a));
  write_file(a, "changed");
  CHECK(has_kind(drain_until(*watcher, Watch_kind::modified),
                 Watch_kind::modified));
}

TEST_CASE("Linux a paired move also deletes the source from a dir target") {
  Temp_dir dir("inotify_dir_move_pair");
  const fs::path from = dir / "from";
  const fs::path to = dir / "to";
  fs::create_directory(from);
  fs::create_directory(to);
  write_file(from / "gone.txt", "one");

  auto watcher = File_watcher::create();
  REQUIRE(watcher);
  CHECK(watcher->native());
  REQUIRE(watcher->watch_dir(from));
  REQUIRE(watcher->watch_dir(to));

  // One rename, one cookie: the source's dir target must ALSO see the
  // removal (renamed names the dest only), or its listing lingers.
  fs::rename(from / "gone.txt", to / "arrived.txt");
  const auto events = drain_until(*watcher, Watch_kind::renamed);
  CHECK(has_path_kind(events, Watch_kind::renamed, to / "arrived.txt"));
  CHECK(has_path_kind(events, Watch_kind::deleted, from / "gone.txt"));
}

TEST_CASE("Linux a same-dir rename reports renamed plus the source's deletion") {
  Temp_dir dir("inotify_dir_same_dir_rename");
  const fs::path watched = dir / "w";
  fs::create_directory(watched);
  write_file(watched / "old.txt", "one");

  auto watcher = File_watcher::create();
  REQUIRE(watcher);
  CHECK(watcher->native());
  REQUIRE(watcher->watch_dir(watched));

  // One cookie, both sides inside ONE dir target: the source's listing
  // must drop the old name while the dest arrives.
  fs::rename(watched / "old.txt", watched / "new.txt");
  const auto events = drain_until(*watcher, Watch_kind::renamed);
  CHECK(has_path_kind(events, Watch_kind::renamed, watched / "new.txt"));
  CHECK(has_path_kind(events, Watch_kind::deleted, watched / "old.txt"));
}

TEST_CASE("Linux a move out to an unwatched location reports the deletion only") {
  Temp_dir dir("inotify_dir_move_out");
  const fs::path watched = dir / "w";
  fs::create_directory(watched);
  write_file(watched / "gone.txt", "one");
  const fs::path outside = dir / "outside";
  fs::create_directory(outside);

  auto watcher = File_watcher::create();
  REQUIRE(watcher);
  CHECK(watcher->native());
  REQUIRE(watcher->watch_dir(watched));

  // No MOVED_TO partner anywhere in the watched set: the held MOVED_FROM
  // lands as the batch's unpaired deletion.
  fs::rename(watched / "gone.txt", outside / "arrived.txt");
  const auto events = drain_until(*watcher, Watch_kind::deleted);
  CHECK(has_path_kind(events, Watch_kind::deleted, watched / "gone.txt"));
}

#endif // defined(__linux__)

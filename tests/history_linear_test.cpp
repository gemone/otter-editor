// Linear histories: the navigation timeline (dedupe, forward truncation,
// bounded growth), the recency log (move-to-end) and their JSON/text
// persistence (round trip, malformed input).

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "env_helper.h"
#include "history/linear_history.h"
#include "history/nav_entry.h"
#include "history/navigable_timeline.h"
#include "history/recency_log.h"
#include "history/recent_file.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>

using namespace otter::history;

TEST_CASE("timeline: push dedupes the current point and truncates forward") {
  NavigableTimeline<NavEntry> timeline;
  const NavEntry a{"a.txt", 1, 0};
  const NavEntry b{"b.txt", 2, 3};
  const NavEntry c{"c.txt", 3, 4};
  CHECK(timeline.push(a));
  CHECK_FALSE(timeline.push(a)); // same as current: no second row
  CHECK(timeline.push(b));
  CHECK(timeline.push(c));
  CHECK(timeline.size() == 3);

  const NavEntry *point = timeline.back();
  REQUIRE(point != nullptr);
  CHECK(*point == b);
  point = timeline.back();
  REQUIRE(point != nullptr);
  CHECK(*point == a);
  CHECK_FALSE(timeline.can_back());
  CHECK(timeline.back() == nullptr);

  // A new jump after going back drops the old forward tail.
  CHECK(timeline.push(b));
  CHECK(timeline.size() == 2);
  CHECK(timeline.current() != nullptr);
  CHECK(*timeline.current() == b);
  CHECK_FALSE(timeline.can_forward());
}

TEST_CASE("timeline: forward walks back toward the newest point") {
  NavigableTimeline<int> timeline;
  timeline.push(1);
  timeline.push(2);
  timeline.push(3);
  const int *point = timeline.back();
  REQUIRE(point != nullptr);
  CHECK(*point == 2);
  point = timeline.back();
  REQUIRE(point != nullptr);
  CHECK(*point == 1);
  point = timeline.forward();
  REQUIRE(point != nullptr);
  CHECK(*point == 2);
  point = timeline.forward();
  REQUIRE(point != nullptr);
  CHECK(*point == 3);
  CHECK(timeline.forward() == nullptr);
}

TEST_CASE("timeline: max size drops the oldest and shifts the cursor") {
  NavigableTimeline<int> timeline{2};
  timeline.push(1);
  timeline.push(2);
  timeline.push(3);
  CHECK(timeline.size() == 2);
  CHECK(*timeline.current() == 3);
  timeline.set_max_size(1);
  CHECK(timeline.size() == 1);
  CHECK(*timeline.current() == 3);

  timeline.restore({7, 8, 9}, 99);
  CHECK(timeline.size() == 1); // max size still applies
  CHECK(*timeline.current() == 9);
}

TEST_CASE("recency: touch moves to the end and drops the oldest") {
  RecencyLog<std::string> log{2};
  log.touch("a");
  log.touch("b");
  log.touch("a"); // move-to-end, no duplicate
  CHECK(log.size() == 2);
  REQUIRE(log.from_end(0) != nullptr);
  CHECK(*log.from_end(0) == "a");
  REQUIRE(log.from_end(1) != nullptr);
  CHECK(*log.from_end(1) == "b");
  CHECK(log.from_end(2) == nullptr);

  log.touch("c"); // "b" falls off
  CHECK(log.size() == 2);
  CHECK(*log.from_end(0) == "c");
  CHECK(*log.from_end(1) == "a");
}

TEST_CASE("navigation persists entries and the cursor") {
  const std::string dir = otter::test::fresh_temp_dir("otter_nav_history");
  const std::string path = dir + "/navigation.json";
  NavigableTimeline<NavEntry> saved;
  saved.push({"one.txt", 3, 7});
  saved.push({"two.txt", 9, 1});
  saved.back(); // cursor points at one.txt
  REQUIRE(save_navigation(saved, path));

  NavigableTimeline<NavEntry> loaded;
  REQUIRE(load_navigation(loaded, path));
  REQUIRE(loaded.size() == 2);
  CHECK(loaded.cursor() == 0);
  CHECK(loaded.items()[0] == NavEntry{"one.txt", 3, 7});
  CHECK(loaded.items()[1] == NavEntry{"two.txt", 9, 1});
}

TEST_CASE("recent files persist and dedupe by path") {
  const std::string dir = otter::test::fresh_temp_dir("otter_recent_history");
  const std::string path = dir + "/recent.json";
  RecencyLog<RecentFile> saved;
  saved.touch({"a.txt", 100});
  saved.touch({"b.txt", 200});
  saved.touch({"a.txt", 300});
  REQUIRE(save_recent(saved, path));

  RecencyLog<RecentFile> loaded;
  REQUIRE(load_recent(loaded, path));
  REQUIRE(loaded.size() == 2);
  CHECK(loaded.from_end(0)->path == "a.txt");
  CHECK(loaded.from_end(0)->last_opened_unix == 300);
  CHECK(loaded.from_end(1)->path == "b.txt");
}

TEST_CASE("command history is one name per line") {
  const std::string dir = otter::test::fresh_temp_dir("otter_cmd_history");
  const std::string path = dir + "/command_history";
  RecencyLog<std::string> saved;
  saved.touch("save_file");
  saved.touch("undo");
  saved.touch("save_file");
  REQUIRE(save_commands(saved, path));

  RecencyLog<std::string> loaded;
  REQUIRE(load_commands(loaded, path));
  REQUIRE(loaded.size() == 2);
  CHECK(*loaded.from_end(0) == "save_file");
  CHECK(*loaded.from_end(1) == "undo");
}

TEST_CASE("malformed history files load as empty") {
  const std::string dir = otter::test::fresh_temp_dir("otter_bad_history");
  const std::string nav = dir + "/navigation.json";
  {
    std::ofstream out(nav);
    out << "{ not json";
  }
  NavigableTimeline<NavEntry> timeline;
  CHECK_FALSE(load_navigation(timeline, nav));
  CHECK(timeline.size() == 0);

  RecencyLog<RecentFile> recent;
  CHECK_FALSE(load_recent(recent, dir + "/missing.json"));
  CHECK(recent.size() == 0);
}

TEST_CASE("recency restore keeps the last duplicate and honours max size") {
  RecencyLog<std::string> log{2};
  log.restore({"a", "b", "a", "c", "b"});
  REQUIRE(log.size() == 2);
  CHECK(*log.from_end(0) == "b"); // last b is newest
  CHECK(*log.from_end(1) == "c");
}

TEST_CASE("navigation restore clamps a bad cursor") {
  NavigableTimeline<NavEntry> timeline;
  timeline.restore({{"a", 0, 0}, {"b", 1, 0}}, 99);
  CHECK(timeline.cursor() == 1);
  CHECK(*timeline.current() == NavEntry{"b", 1, 0});
  timeline.restore({{"a", 0, 0}}, 0);
  CHECK(*timeline.current() == NavEntry{"a", 0, 0});
  timeline.clear();
  CHECK(timeline.size() == 0);
  CHECK(timeline.back() == nullptr);
}

TEST_CASE("replace history escapes tabs and newlines") {
  const std::string dir = otter::test::fresh_temp_dir("otter_replace_history");
  const std::string path = dir + "/replace_history";
  RecencyLog<ReplacePair> saved;
  saved.touch({"a\tb", "x\ny"});
  saved.touch({"plain", "value\\tail"});
  REQUIRE(save_replace(saved, path));

  RecencyLog<ReplacePair> loaded;
  REQUIRE(load_replace(loaded, path));
  REQUIRE(loaded.size() == 2);
  CHECK(loaded.from_end(1)->find == "a\tb");
  CHECK(loaded.from_end(1)->replace == "x\ny");
  CHECK(loaded.from_end(0)->find == "plain");
  CHECK(loaded.from_end(0)->replace == "value\\tail");
}

TEST_CASE("search history uses the one-per-line format") {
  const std::string dir = otter::test::fresh_temp_dir("otter_search_history");
  const std::string path = dir + "/search_history";
  RecencyLog<std::string> saved;
  saved.touch("foo");
  saved.touch("bar");
  REQUIRE(save_search(saved, path));
  RecencyLog<std::string> loaded;
  REQUIRE(load_search(loaded, path));
  CHECK(loaded.size() == 2);
  CHECK(*loaded.from_end(0) == "bar");
}

namespace {

// Reference models for the randomized checks. They mirror the documented
// contracts (push truncates the forward tail, trim shifts the cursor;
// touch moves to the end and keeps the LAST duplicate on restore).
struct Timeline_model {
  std::vector<int> items;
  std::size_t cursor = 0;
  std::size_t max_size = 8;

  void trim() {
    if (items.size() <= max_size)
      return;
    const std::size_t drop = items.size() - max_size;
    items.erase(items.begin(), items.begin() + drop);
    cursor = cursor >= drop ? cursor - drop : 0;
  }
  void push(int value) {
    if (!items.empty() && items[cursor] == value)
      return;
    if (!items.empty())
      items.resize(cursor + 1);
    items.push_back(value);
    cursor = items.size() - 1;
    trim();
  }
  bool back() {
    if (cursor == 0)
      return false;
    --cursor;
    return true;
  }
  bool forward() {
    if (cursor + 1 >= items.size())
      return false;
    ++cursor;
    return true;
  }
  void restore(std::vector<int> next, std::size_t at) {
    items = std::move(next);
    cursor = items.empty() ? 0 : std::min(at, items.size() - 1);
    trim();
  }
};

struct Recency_model {
  std::vector<int> items;
  std::size_t max_size = 8;

  void trim() {
    if (items.size() <= max_size)
      return;
    items.erase(items.begin(), items.begin() + (items.size() - max_size));
  }
  void touch(int value) {
    const auto it = std::find(items.begin(), items.end(), value);
    if (it != items.end())
      items.erase(it);
    items.push_back(value);
    trim();
  }
  void restore(std::vector<int> next) {
    std::vector<int> unique;
    for (auto it = next.rbegin(); it != next.rend(); ++it)
      if (std::find(unique.begin(), unique.end(), *it) == unique.end())
        unique.push_back(*it);
    items.assign(unique.rbegin(), unique.rend());
    trim();
  }
};

} // namespace

TEST_CASE("timeline matches its reference model under random operations") {
  std::mt19937 rng(20261112u);
  NavigableTimeline<int> timeline{8};
  Timeline_model model;
  for (int step = 0; step < 4000; ++step) {
    switch (rng() % 10) {
    case 0:
    case 1:
    case 2: {
      const int value = static_cast<int>(rng() % 5);
      CHECK(timeline.push(value) == ([&] {
              const std::vector<int> before = model.items;
              const std::size_t cursor_before = model.cursor;
              model.push(value);
              return !(model.items == before && model.cursor == cursor_before);
            }()));
      break;
    }
    case 3:
    case 4: {
      const int *value = timeline.back();
      const bool moved = model.back();
      CHECK((value != nullptr) == moved);
      if (value != nullptr && moved)
        CHECK(*value == model.items[model.cursor]);
      break;
    }
    case 5:
    case 6: {
      const int *value = timeline.forward();
      const bool moved = model.forward();
      CHECK((value != nullptr) == moved);
      if (value != nullptr && moved)
        CHECK(*value == model.items[model.cursor]);
      break;
    }
    case 7: {
      const std::size_t limit = 1 + rng() % 10;
      timeline.set_max_size(limit);
      model.max_size = limit;
      model.trim();
      break;
    }
    case 8: {
      std::vector<int> items;
      const std::size_t count = rng() % 6;
      for (std::size_t i = 0; i < count; ++i)
        items.push_back(static_cast<int>(rng() % 5));
      const std::size_t at = rng() % 9;
      timeline.restore(items, at);
      model.restore(std::move(items), at);
      break;
    }
    default:
      timeline.clear();
      model.items.clear();
      model.cursor = 0;
      break;
    }
    REQUIRE(timeline.size() == model.items.size());
    REQUIRE(timeline.cursor() == model.cursor);
    CHECK(timeline.items() == model.items);
  }
}

TEST_CASE("recency log matches its reference model") {
  std::mt19937 rng(7u);
  RecencyLog<int> log{8};
  Recency_model model;
  for (int step = 0; step < 4000; ++step) {
    if (rng() % 3 == 0) {
      const std::size_t limit = 1 + rng() % 10;
      log.set_max_size(limit);
      model.max_size = limit;
      model.trim();
    } else if (rng() % 5 == 0) {
      std::vector<int> items;
      const std::size_t count = rng() % 10;
      for (std::size_t i = 0; i < count; ++i)
        items.push_back(static_cast<int>(rng() % 5));
      log.restore(items);
      model.restore(std::move(items));
    } else {
      const int value = static_cast<int>(rng() % 5);
      log.touch(value);
      model.touch(value);
    }
    REQUIRE(log.size() == model.items.size());
    CHECK(log.items() == model.items);
    for (std::size_t i = 0; i < 3; ++i) {
      const int *value = log.from_end(i);
      if (i < model.items.size())
        REQUIRE(value != nullptr);
      else
        REQUIRE(value == nullptr);
      if (value != nullptr)
        CHECK(*value == model.items[model.items.size() - 1 - i]);
    }
  }
}

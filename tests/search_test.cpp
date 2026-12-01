// Literal search model: match discovery, case folding, navigation and the
// selection-to-match mapping used by replace-one.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "editor/regex.h"
#include "editor/search.h"
#include "editor/search_engine.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace otter::editor;

TEST_CASE("find_all returns non-overlapping matches left to right") {
  const auto matches = find_all("aaaa", "aa", true);
  REQUIRE(matches.size() == 2);
  CHECK(matches[0].start == 0);
  CHECK(matches[0].end == 2);
  CHECK(matches[1].start == 2);
  CHECK(matches[1].end == 4);
}

TEST_CASE("find_all is ASCII case-insensitive by default") {
  const auto matches = find_all("Foo foo FOO", "foo");
  REQUIRE(matches.size() == 3);
  CHECK(matches[0].start == 0);
  CHECK(matches[2].start == 8);
  CHECK(find_all("Foo", "foo", /*case_sensitive=*/true).empty());
}

TEST_CASE("chars_equal follows the case mode") {
  CHECK(chars_equal('A', 'a', false));
  CHECK(chars_equal('a', 'a', false));
  CHECK_FALSE(chars_equal('A', 'a', true));
  CHECK_FALSE(chars_equal('a', 'b', false));
  CHECK(chars_equal('-', '-', true));
}

TEST_CASE("smart case keys off any ASCII upper-case letter") {
  CHECK_FALSE(has_upper_ascii("foo"));
  CHECK_FALSE(has_upper_ascii("foo123_-"));
  CHECK(has_upper_ascii("Foo"));
  CHECK(has_upper_ascii("fooBar"));
  const auto exact = find_all("foo Foo", "Foo", true);
  REQUIRE(exact.size() == 1);
  CHECK(exact[0].start == 4);
}

TEST_CASE("find_all handles empty queries and short texts") {
  CHECK(find_all("abc", "").empty());
  CHECK(find_all("ab", "abc").empty());
  CHECK(find_all("", "a").empty());
  CHECK(find_all("abc", "bc").size() == 1);
}

TEST_CASE("next_match_index walks forward and wraps") {
  const auto matches = find_all("a a a", "a");
  REQUIRE(matches.size() == 3);
  CHECK(next_match_index(matches, 0, true) == 0);
  CHECK(next_match_index(matches, 1, true) == 1);
  CHECK(next_match_index(matches, 4, true) == 2);
  CHECK(next_match_index(matches, 5, true) == 0); // wrap
}

TEST_CASE("next_match_index walks backward and wraps") {
  const auto matches = find_all("a a a", "a");
  REQUIRE(matches.size() == 3);
  CHECK(next_match_index(matches, 5, false) == 2);
  CHECK(next_match_index(matches, 4, false) == 1);
  CHECK(next_match_index(matches, 0, false) == 2); // wrap
  CHECK_FALSE(next_match_index({}, 0, true));
}

TEST_CASE("current_match_index prefers the selected range") {
  const auto matches = find_all("x foo y foo", "foo");
  REQUIRE(matches.size() == 2);
  // Exactly selected: the selection names the match.
  CHECK(current_match_index(matches, 2, 5) == 0);
  CHECK(current_match_index(matches, 8, 11) == 1);
  // No selection at the second match: it is the first at/after the caret.
  CHECK(current_match_index(matches, 9, 9) == 1);
  CHECK(current_match_index(matches, 4, 4) == 0);
}

TEST_CASE("whole-word matches reject word-character neighbours") {
  const std::string text = "foo foobar foo_bar barfoo foo";
  const auto all = find_all(text, "foo");
  CHECK(all.size() == 5);
  const auto whole = find_all(text, "foo", false, /*whole_word=*/true);
  REQUIRE(whole.size() == 2);
  CHECK(whole[0].start == 0);
  CHECK(whole[1].start == 26);
}

namespace {

std::vector<Search_match> naive_find_all(const std::string &text,
                                         const std::string &query,
                                         bool case_sensitive, bool whole_word) {
  std::vector<Search_match> out;
  if (query.empty() || text.size() < query.size())
    return out;
  const auto word = [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
  };
  std::size_t at = 0;
  while (at + query.size() <= text.size()) {
    bool equal = true;
    for (std::size_t i = 0; i < query.size(); ++i) {
      const char a = text[at + i];
      const char b = query[i];
      const bool same = case_sensitive
                            ? a == b
                            : std::tolower(static_cast<unsigned char>(a)) ==
                                  std::tolower(static_cast<unsigned char>(b));
      if (!same) {
        equal = false;
        break;
      }
    }
    const std::size_t end = at + query.size();
    const bool boundary =
        !whole_word || ((at == 0 || !word(text[at - 1])) &&
                        (end == text.size() || !word(text[end])));
    if (equal && boundary) {
      out.push_back({at, end});
      at = end;
      continue;
    }
    ++at;
  }
  return out;
}

} // namespace

TEST_CASE("find_all matches a naive reference on random inputs") {
  std::mt19937 rng(424242u);
  const std::string alphabet = "abAB _-.";
  for (int round = 0; round < 500; ++round) {
    std::string text;
    const std::size_t length = rng() % 40;
    for (std::size_t i = 0; i < length; ++i)
      text += alphabet[rng() % alphabet.size()];
    std::string query;
    const std::size_t qlen = 1 + rng() % 4;
    for (std::size_t i = 0; i < qlen; ++i)
      query += alphabet[rng() % alphabet.size()];
    for (const bool cs : {false, true}) {
      for (const bool ww : {false, true}) {
        const auto actual = find_all(text, query, cs, ww);
        const auto expected = naive_find_all(text, query, cs, ww);
        REQUIRE(actual.size() == expected.size());
        for (std::size_t i = 0; i < actual.size(); ++i) {
          CHECK(actual[i].start == expected[i].start);
          CHECK(actual[i].end == expected[i].end);
        }
      }
    }
  }
}

using namespace std::chrono_literals;

TEST_CASE("regex finds matches and honours case mode") {
  const auto digits = find_all_regex("a1 bb 22", R"(\d+)", true, false, 100ms);
  REQUIRE(digits.error.empty());
  CHECK_FALSE(digits.timed_out);
  REQUIRE(digits.matches.size() == 2);
  CHECK(digits.matches[0].start == 1);
  CHECK(digits.matches[0].end == 2);
  CHECK(digits.matches[1].start == 6);
  CHECK(digits.matches[1].end == 8);

  CHECK(find_all_regex("Foo foo", "foo", false, false, 100ms).matches.size() ==
        2);
  CHECK(find_all_regex("Foo foo", "foo", true, false, 100ms).matches.size() ==
        1);
}

TEST_CASE("regex whole-word applies ASCII boundaries") {
  const auto result =
      find_all_regex("foo foobar foo_bar barfoo foo", "\\w+", true,
                     /*whole_word=*/true, 100ms);
  REQUIRE(result.error.empty());
  REQUIRE(result.matches.size() == 5); // words only, not the punctuation
  CHECK(result.matches[0].start == 0);
  CHECK(result.matches[4].start == 26);
}

TEST_CASE("regex whole-word checks the characters outside the match") {
  // The documented rule looks at the neighbours; wrapping the pattern in
  // \b would wrongly accept a non-word match between two letters.
  const auto joined =
      find_all_regex("a-b", "-", true, /*whole_word=*/true, 100ms);
  REQUIRE(joined.error.empty());
  CHECK(joined.matches.empty());
  const auto spaced =
      find_all_regex("a - b", "-", true, /*whole_word=*/true, 100ms);
  REQUIRE(spaced.matches.size() == 1);
  CHECK(spaced.matches[0].start == 2);
}

TEST_CASE("an invalid regex reports an error instead of throwing") {
  const auto result = find_all_regex("abc", "(", true, false, 100ms);
  CHECK_FALSE(result.error.empty());
  CHECK(result.matches.empty());
  CHECK_FALSE(result.timed_out);
}

TEST_CASE("zero-length regex matches advance and terminate") {
  const auto result = find_all_regex("abc", "x*", true, false, 100ms);
  REQUIRE(result.error.empty());
  REQUIRE(result.matches.size() == 4); // positions 0,1,2,3
  for (const auto &match : result.matches)
    CHECK(match.start == match.end);
}

TEST_CASE("a catastrophic regex aborts on the deadline") {
  // The trailing 'b' makes the end anchor fail; the engine must explore an
  // exponential number of splits before concluding it.
  std::string text(500, 'a'); // the search takes ~100x the deadline
  text += 'b';
  const auto started = std::chrono::steady_clock::now();
  const auto result = find_all_regex(text, "(a+)+$", true, false, 1ms);
  const auto elapsed = std::chrono::steady_clock::now() - started;
  CHECK(result.timed_out);
  CHECK(elapsed < std::chrono::seconds(2));
}

TEST_CASE("the compiled-pattern memo survives repeated calls") {
  for (int round = 0; round < 3; ++round) {
    const auto result = find_all_regex("foo bar", "fo+", true, false, 100ms);
    REQUIRE(result.error.empty());
    REQUIRE(result.matches.size() == 1);
    CHECK(result.matches[0].start == 0);
    CHECK(result.matches[0].end == 3);
  }
}

TEST_CASE("regex captures fill the replacement slots") {
  // \0 is the whole match, \1..\9 the groups; an unset group stays marked.
  const auto result = find_all_regex("key=value other=none", R"((\w+)=(\w+))",
                                     true, false, 100ms);
  REQUIRE(result.error.empty());
  REQUIRE(result.matches.size() == 2);
  REQUIRE(result.captures.size() == 2);
  CHECK(result.captures[0].span[0] ==
        std::pair{std::size_t{0}, std::size_t{9}});
  CHECK(result.captures[0].span[1] ==
        std::pair{std::size_t{0}, std::size_t{3}});
  CHECK(result.captures[0].span[2] ==
        std::pair{std::size_t{4}, std::size_t{9}});
  CHECK(result.captures[1].span[0] ==
        std::pair{std::size_t{10}, std::size_t{20}});

  // An optional group that did not participate stays unset; one that did
  // carries its own span ("xyz" captures y, "xz" leaves it unset).
  const auto mixed = find_all_regex("xz xyz", R"(x(y)?z)", true, false, 100ms);
  REQUIRE(mixed.matches.size() == 2);
  CHECK(mixed.captures[0].span[1].first == otter::editor::k_no_group);
  CHECK(mixed.captures[1].span[1].first == std::size_t{4});
  CHECK(mixed.captures[1].span[1].second == std::size_t{5});
}

TEST_CASE("a groupless regex leaves the capture vector empty") {
  const auto result = find_all_regex("foo bar foo", "fo+", true, false, 100ms);
  REQUIRE(result.matches.size() == 2);
  CHECK(result.captures.empty());
}

TEST_CASE("capture slots beyond nine are out of replacement reach") {
  const auto result = find_all_regex(
      "ab", "(a)(b)(c)?(d)?(e)?(f)?(g)?(h)?(i)?(j)?", true, false, 100ms);
  REQUIRE(result.error.empty());
  REQUIRE(result.matches.size() == 1);
  REQUIRE(result.captures.size() == 1);
  CHECK(result.captures[0].span[1] ==
        std::pair{std::size_t{0}, std::size_t{1}});
  CHECK(result.captures[0].span[2] ==
        std::pair{std::size_t{1}, std::size_t{2}});
  CHECK(result.captures[0].span[9].first == otter::editor::k_no_group);
}

// -- the background engine --------------------------------------------------

namespace {

// Drive one job to completion through the public API: the same window
// geometry the App uses, scanned inline so the test needs no timing.
Search_engine::Snapshot run_engine_job(Search_query query,
                                       std::string_view text) {
  Search_engine engine;
  engine.set_worker_count(1);
  engine.start(query, text.size());
  const std::size_t chunks = engine.chunk_count();
  const std::size_t overlap = engine.overlap();
  for (std::size_t k = 0; k < chunks; ++k) {
    const std::size_t start = k * Search_engine::kChunk_bytes;
    const std::size_t end = engine.chunk_end(k);
    const std::size_t window_start = start > overlap ? start - overlap : 0;
    const std::size_t window_end = std::min(end + overlap, text.size());
    engine.feed(std::string(text.substr(window_start, window_end - window_start)),
                start, end, window_start, k, /*inline_scan=*/true);
  }
  Search_engine::Snapshot snapshot;
  for (int i = 0; i < 2000; ++i) {
    engine.poll(snapshot);
    if (!snapshot.running)
      break;
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return snapshot;
}

} // namespace

TEST_CASE("engine: chunked scan matches the whole-text scan") {
  // Needles at the start, right across a chunk boundary, and at the end.
  std::string text(3 * Search_engine::kChunk_bytes + 3, '.');
  text.replace(0, 4, "need");
  text.replace(Search_engine::kChunk_bytes - 2, 4, "need");
  text.replace(text.size() - 4, 4, "need");
  Search_query query;
  query.text = "need";
  const Search_engine::Snapshot snapshot = run_engine_job(query, text);
  REQUIRE_FALSE(snapshot.running);
  REQUIRE(snapshot.count == 3);
  REQUIRE(snapshot.matches.size() == 3);
  const auto whole = find_all(text, "need", /*case_sensitive=*/false,
                              /*whole_word=*/false);
  REQUIRE(whole.size() == 3);
  for (std::size_t i = 0; i < 3; ++i) {
    CHECK(snapshot.matches[i].start == whole[i].start);
    CHECK(snapshot.matches[i].end == whole[i].end);
  }
}

TEST_CASE("engine: matches stay in document order whatever the feed order") {
  std::string text(4 * Search_engine::kChunk_bytes, '.');
  // one hit per chunk
  for (std::size_t k = 0; k < 4; ++k)
    text.replace(k * Search_engine::kChunk_bytes + 10, 3, "hit");
  Search_query query;
  query.text = "hit";
  Search_engine engine;
  engine.start(query, text.size());
  // Wrapped schedule like the viewport-first one: 2,3,0,1.
  const std::size_t order[4] = {2, 3, 0, 1};
  for (const std::size_t k : order) {
    const std::size_t start = k * Search_engine::kChunk_bytes;
    const std::size_t end = engine.chunk_end(k);
    const std::size_t window_start = start > 3 ? start - 3 : 0;
    const std::size_t window_end = std::min(end + 3, text.size());
    engine.feed(std::string(text.substr(window_start, window_end - window_start)),
                start, end, window_start, k, /*inline_scan=*/true);
  }
  Search_engine::Snapshot snapshot;
  engine.poll(snapshot);
  REQUIRE(snapshot.count == 4);
  REQUIRE(snapshot.matches.size() == 4);
  for (std::size_t i = 1; i < snapshot.matches.size(); ++i)
    CHECK(snapshot.matches[i - 1].start < snapshot.matches[i].start);
}

TEST_CASE("engine: the stored list is capped while the count keeps going") {
  std::string text(Search_engine::kMatch_cap * 2, 'a');
  Search_query query;
  query.text = "a";
  query.case_sensitive = true;
  const Search_engine::Snapshot snapshot = run_engine_job(query, text);
  CHECK(snapshot.count == Search_engine::kMatch_cap * 2);
  CHECK(snapshot.matches.size() == Search_engine::kMatch_cap);
}

TEST_CASE("engine: starting a new query cancels the old one") {
  std::string text(2 * Search_engine::kChunk_bytes, '.');
  text.replace(0, 3, "old");
  text.replace(Search_engine::kChunk_bytes, 3, "new");
  Search_engine engine;
  Search_query first;
  first.text = "old";
  engine.start(first, text.size());
  engine.feed(std::string(text.substr(0, 8)), 0, 8, 0, 0,
              /*inline_scan=*/true);
  Search_query second;
  second.text = "new";
  engine.start(second, text.size());
  const std::size_t start = Search_engine::kChunk_bytes;
  const std::size_t end = std::min(start + 3, text.size());
  engine.feed(std::string(text.substr(start - 3, end)), start, end, start - 3, 1,
              /*inline_scan=*/true);
  Search_engine::Snapshot snapshot;
  engine.poll(snapshot);
  REQUIRE(snapshot.count == 1);
  REQUIRE(snapshot.matches.size() == 1);
  CHECK(snapshot.matches[0].start == start);
}

// Regression (2026-12-01): stop() joined workers parked in a libstdc++
// condition_variable_any + stop_token wait, which could deadlock the app
// suite under load. The pool now latches `stopping_` under the queue mutex
// and start() clears it before spawning again. This drives the REAL pool
// (not inline_scan) through stop/start cycles and checks every restarted
// pool still scans.
TEST_CASE("engine: the worker pool restarts after stop without hanging") {
  std::string text(Search_engine::kChunk_bytes + 64, '.');
  text.replace(10, 5, "beta");  // chunk 0
  text.replace(Search_engine::kChunk_bytes + 10, 5, "gamma"); // chunk 1

  Search_engine engine;
  engine.set_worker_count(2);
  for (int round = 0; round < 20; ++round) {
    // Alternate the needle between the two chunks: a stale pool result
    // would surface the other chunk's term instead.
    const bool first_chunk = round % 2 == 0;
    Search_query query;
    query.text = first_chunk ? "beta" : "gamma";
    engine.stop(); // retire the pool; start() must clear the stop latch
    engine.start(query, text.size());
    const std::size_t chunks = engine.chunk_count();
    const std::size_t overlap = engine.overlap();
    for (std::size_t k = 0; k < chunks; ++k) {
      const std::size_t start = k * Search_engine::kChunk_bytes;
      const std::size_t end = engine.chunk_end(k);
      const std::size_t window_start = start > overlap ? start - overlap : 0;
      const std::size_t window_end = std::min(end + overlap, text.size());
      engine.feed(
          std::string(text.substr(window_start, window_end - window_start)),
          start, end, window_start, k, /*inline_scan=*/false);
    }
    Search_engine::Snapshot snapshot;
    for (int i = 0; i < 4000 && !snapshot.complete; ++i) {
      engine.poll(snapshot);
      if (snapshot.complete)
        break;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(snapshot.complete);
    REQUIRE(snapshot.count == 1);
    REQUIRE(snapshot.matches.size() == 1);
    CHECK(snapshot.matches[0].start ==
          (first_chunk ? std::size_t{10} : Search_engine::kChunk_bytes + 10));
  }
  engine.stop();
}

TEST_CASE("engine: an invalid regex reports the error and never runs") {
  Search_engine engine;
  Search_query query;
  query.text = "(";
  query.regex = true;
  engine.start(query, 100);
  CHECK_FALSE(engine.running());
  Search_engine::Snapshot snapshot;
  engine.poll(snapshot);
  CHECK_FALSE(snapshot.error.empty());
  CHECK(snapshot.count == 0);
}

TEST_CASE("engine: ^ anchors to the document start, not a window start") {
  // An 'x' sits at the second chunk's first byte: a window-local ^ would
  // match it, the document-anchored one must not.
  std::string text(2 * Search_engine::kChunk_bytes, '.');
  text[0] = 'x';
  text[Search_engine::kChunk_bytes] = 'x';
  Search_query query;
  query.text = "^x";
  query.regex = true;
  const Search_engine::Snapshot snapshot = run_engine_job(query, text);
  REQUIRE(snapshot.count == 1);
  REQUIRE(snapshot.matches.size() == 1);
  CHECK(snapshot.matches[0].start == 0);
}

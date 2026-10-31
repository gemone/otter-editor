// Document layer tests: delegation to the Rope through the public
// byte-offset API, plus a randomized differential test against a plain
// std::string shadow. Rope internals are covered in rope_test.cpp.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "document/document.h"
#include "string_shadow.h"

#include <cstddef>
#include <random>
#include <stdexcept>
#include <string>
#include <utility>

using otter::document::Change;
using otter::document::Document;

namespace {

const std::string kAlphabet[] = {"a", "b", "\n", "日", " 本", "x"};

bool compare(Document &doc, const std::string &shadow) {
  CHECK(doc.byte_length() == shadow.size());
  if (doc.byte_length() != shadow.size())
    return false;
  CHECK(doc.char_length() == shadow::chars(shadow));
  if (doc.char_length() != shadow::chars(shadow))
    return false;
  CHECK(doc.line_count() == shadow::lines(shadow));
  for (std::size_t line = 0; line < shadow::lines(shadow); ++line)
    CHECK(doc.line_at(line) == shadow::line_at(shadow, line));
  return true;
}

} // namespace

TEST_CASE("empty document") {
  Document doc;
  CHECK(doc.byte_length() == 0);
  CHECK(doc.char_length() == 0);
  CHECK(doc.line_count() == 1); // an empty document still has one line
  CHECK(doc.line_at(0) == "");
  CHECK(doc.text_in_range(0, 0) == "");
  CHECK(doc.offset_to_line_col(0) == std::pair{std::size_t{0}, std::size_t{0}});
  CHECK(doc.line_col_to_offset(0, 0) == 0);
  CHECK(doc.byte_to_char(0) == 0);
  CHECK(doc.char_to_byte(0) == 0);
}

TEST_CASE("insert and read back") {
  Document doc;
  doc.insert(0, "hello world");
  CHECK(doc.byte_length() == 11);
  CHECK(doc.char_length() == 11);
  CHECK(doc.line_at(0) == "hello world");
  CHECK(doc.text_in_range(0, 5) == "hello");
  CHECK(doc.text_in_range(6, 11) == "world");

  doc.insert(5, ",");
  CHECK(doc.line_at(0) == "hello, world");
  CHECK(doc.char_length() == 12);
}

TEST_CASE("multiline through document") {
  Document doc;
  doc.insert(0, "first\nsecond\nthird");
  CHECK(doc.line_count() == 3);
  CHECK(doc.line_at(0) == "first");
  CHECK(doc.line_at(1) == "second");
  CHECK(doc.line_at(2) == "third");

  CHECK(doc.offset_to_line_col(8) == std::pair{std::size_t{1}, std::size_t{2}});
  CHECK(doc.line_col_to_offset(1, 2) == 8);
  // col == line length is the valid end-of-line position
  CHECK(doc.line_col_to_offset(0, 5) == 5);

  // erase across the newline merges the lines
  doc.erase(3, 3); // remove "st\n" -> "fir" + "second\nthird"
  CHECK(doc.line_count() == 2);
  CHECK(doc.line_at(0) == "firsecond");
  CHECK(doc.line_at(1) == "third");
}

TEST_CASE("utf8 through document") {
  Document doc;
  doc.insert(0, "日本語"); // 9 bytes, 3 chars
  CHECK(doc.byte_length() == 9);
  CHECK(doc.char_length() == 3);
  CHECK(doc.byte_to_char(4) == 1); // floors mid-character
  CHECK(doc.char_to_byte(2) == 6);

  doc.erase(3, 6); // remove 本語
  CHECK(doc.char_length() == 1);
  CHECK(doc.line_at(0) == "日");
  CHECK(doc.byte_length() == 3);
}

TEST_CASE("out of range") {
  Document doc;
  doc.insert(0, "abc");
  CHECK_THROWS_AS(doc.insert(4, "x"), std::out_of_range);
  CHECK_THROWS_AS(doc.erase(4, 1), std::out_of_range);
  CHECK_THROWS_AS(doc.line_at(1), std::out_of_range);
  CHECK_THROWS_AS(doc.text_in_range(2, 4), std::out_of_range);
  CHECK_THROWS_AS(doc.text_in_range(2, 1), std::out_of_range);
  CHECK_THROWS_AS(doc.offset_to_line_col(4), std::out_of_range);
  CHECK_THROWS_AS(doc.line_col_to_offset(0, 4), std::out_of_range);
  CHECK_THROWS_AS(doc.line_col_to_offset(1, 0), std::out_of_range);
  CHECK_THROWS_AS(doc.byte_to_char(4), std::out_of_range);
  CHECK_THROWS_AS(doc.char_to_byte(4), std::out_of_range);
}

TEST_CASE("change events describe edits") {
  Document doc;
  std::vector<Change> events;
  doc.set_change_listener([&](const Change &c) { events.push_back(c); });

  doc.insert(0, "ab\ncd");
  REQUIRE(events.size() == 1);
  CHECK(events[0].kind == Change::Kind::insert);
  CHECK(events[0].byte_offset == 0);
  CHECK(events[0].new_len == 5);
  CHECK(events[0].first_line == 0);
  CHECK(events[0].line_delta == 1);

  doc.erase(2, 2); // removes "\nc" -> "abcd"
  REQUIRE(events.size() == 2);
  CHECK(events[1].kind == Change::Kind::erase);
  CHECK(events[1].old_len == 2);
  CHECK(events[1].first_line == 0); // post-edit: offset 2 is on line 0
  CHECK(events[1].line_delta == -1);

  // erase ending mid-line-2: pre-edit old_end must be reported
  doc.insert(3, "AA\nBB\nCC"); // "abdAA\nBB\nCC" (3 lines)
  doc.erase(3, 4);             // remove "AA\nB" -> old_end was line 1, col 1
  REQUIRE(events.size() == 4); // insert, erase, insert, erase
  CHECK(events[3].kind == Change::Kind::erase);
  CHECK(events[3].old_len == 4);
  CHECK(events[3].old_end_line == 1); // pre-erase: offset 7 was line 1, col 1
  CHECK(events[3].old_end_col == 1);
  CHECK(events[3].line_delta == -1);

  // no listener set: silent no-op
  Document quiet;
  quiet.insert(0, "x"); // must not throw

  // re-entrant edits are rejected
  Document guarded;
  int depth = 0;
  guarded.set_change_listener([&](const Change &) {
    if (depth++ == 0)
      guarded.insert(0, "x");
  });
  CHECK_THROWS_AS(guarded.insert(0, "y"), std::logic_error);
}

TEST_CASE("fuzzy against string") {
  Document doc;
  std::string shadow;
  std::mt19937 rng(20261026);

  auto upick = std::uniform_int_distribution<std::size_t>(0, 5);
  for (int step = 0; step < 2000; ++step) {
    const bool do_insert =
        shadow.empty() || std::uniform_int_distribution<int>(0, 1)(rng) == 0;

    if (do_insert) {
      const std::size_t len = std::uniform_int_distribution<std::size_t>(
          0, std::min<std::size_t>(shadow.size(), 12))(rng);
      const std::size_t from = std::uniform_int_distribution<std::size_t>(
          0, shadow.size() - len)(rng);
      const std::size_t at =
          std::uniform_int_distribution<std::size_t>(0, shadow.size())(rng);
      const std::string piece =
          shadow.substr(from, len) + kAlphabet[upick(rng)];
      doc.insert(at, piece);
      shadow.insert(at, piece);
    } else {
      const std::size_t len = std::uniform_int_distribution<std::size_t>(
          1, std::min<std::size_t>(shadow.size(), 10))(rng);
      const std::size_t at = std::uniform_int_distribution<std::size_t>(
          0, shadow.size() - len)(rng);
      doc.erase(at, len);
      shadow.erase(at, len);
    }

    if (!compare(doc, shadow))
      FAIL("document fuzzy diverged at step ", step);

    // spot-check the position translation roundtrip
    const std::size_t off =
        std::uniform_int_distribution<std::size_t>(0, shadow.size())(rng);
    const auto [line, col] = doc.offset_to_line_col(off);
    CHECK(doc.line_col_to_offset(line, col) == off);
  }

  compare(doc, shadow);
}

TEST_CASE("set_text replaces content, fires events, resets modified") {
  Document doc;
  doc.insert(0, "old content\nsecond");

  std::vector<Change> events;
  doc.set_change_listener([&events](const Change &c) { events.push_back(c); });

  doc.set_text("new\nlines\n");
  CHECK(doc.text_in_range(0, doc.byte_length()) == "new\nlines\n");
  CHECK(doc.line_count() == 3);
  REQUIRE(events.size() == 2); // erase-all then insert-all
  CHECK(events[0].kind == Change::Kind::erase);
  CHECK(events[0].old_len == 18);
  CHECK(events[1].kind == Change::Kind::insert);
  CHECK(events[1].new_len == 10);
  CHECK(doc.modified() == false); // fresh content is clean

  doc.insert(0, "x");
  CHECK(doc.modified());
  doc.mark_clean();
  CHECK_FALSE(doc.modified());
}

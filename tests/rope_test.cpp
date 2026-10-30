// Rope unit tests + randomized differential test against std::string.
// The shadow string is the reference implementation: after every operation
// the two must agree on bytes, chars, lines, line content and slices.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "document/document.h"

#include <algorithm>
#include <cstddef>
#include <random>
#include <stdexcept>
#include <string>

using otter::document::Rope;

namespace {

std::size_t shadow_chars(const std::string &s) {
  std::size_t n = 0;
  for (unsigned char c : s)
    if ((c & 0xc0) != 0x80)
      ++n;
  return n;
}

std::size_t shadow_lines(const std::string &s) {
  return static_cast<std::size_t>(std::count(s.begin(), s.end(), '\n')) + 1;
}

std::string shadow_line_at(const std::string &s, std::size_t line) {
  std::size_t start = 0;
  for (std::size_t i = 0; i < line; ++i) {
    const std::size_t pos = s.find('\n', start);
    start = pos + 1;
  }
  const std::size_t end = s.find('\n', start);
  return s.substr(start, (end == std::string::npos ? s.size() : end) - start);
}

// Small alphabet containing ASCII, a line feed and two multibyte characters,
// so both the byte and char accounting paths get exercised.
const std::string kAlphabet[] = {"a", "b", "\n", "日", " 本", "x"};

// Byte-level divergence aborts the case immediately (CHECKs inside keep the
// per-line detail flowing when only lines diverge).
bool compare(const Rope &rope, const std::string &shadow) {
  CHECK(rope.byte_length() == shadow.size());
  if (rope.byte_length() != shadow.size())
    return false;
  CHECK(rope.char_length() == shadow_chars(shadow));
  if (rope.char_length() != shadow_chars(shadow))
    return false;
  CHECK(rope.line_count() == shadow_lines(shadow));
  for (std::size_t line = 0; line < shadow_lines(shadow); ++line)
    CHECK(rope.line_at(line) == shadow_line_at(shadow, line));
  return true;
}

} // namespace

TEST_CASE("empty rope") {
  Rope r;
  CHECK(r.byte_length() == 0);
  CHECK(r.char_length() == 0);
  CHECK(r.line_count() == 1);
  CHECK(r.line_at(0) == "");
  CHECK(r.byte_offset_of_line(0) == 0);
  CHECK(r.byte_offset_of_line(1) == 0);
  CHECK(r.substring(0, 0) == "");
}

TEST_CASE("insert into single leaf") {
  Rope r;
  r.insert(0, "hello");
  CHECK(r.byte_length() == 5);
  CHECK(r.char_length() == 5);
  CHECK(r.line_count() == 1);
  r.insert(5, " world");
  CHECK(r.line_at(0) == "hello world");
  r.insert(0, ">> ");
  CHECK(r.line_at(0) == ">> hello world");
  CHECK(r.substring(3, 8) == "hello");
}

TEST_CASE("multiline semantics") {
  Rope r;
  r.insert(0, "first\nsecond\nthird");
  CHECK(r.line_count() == 3);
  CHECK(r.line_at(0) == "first");
  CHECK(r.line_at(1) == "second");
  CHECK(r.line_at(2) == "third");
  CHECK(r.byte_offset_of_line(0) == 0);
  CHECK(r.byte_offset_of_line(1) == 6);
  CHECK(r.byte_offset_of_line(2) == 13);
  CHECK(r.byte_offset_of_line(3) == r.byte_length());

  auto [line, col] = r.byte_to_line_col(8);
  CHECK(line == 1);
  CHECK(col == 2);
  CHECK(r.line_col_to_byte(1, 2) == 8);

  CHECK(r.char_to_byte(0) == 0);
  CHECK(r.byte_to_char(0) == 0);
  CHECK(r.byte_to_char(2) == 2);
}

TEST_CASE("erase and merge") {
  Rope r;
  r.insert(0, "hello world");
  r.erase(5, 6);
  CHECK(r.line_at(0) == "hello");
  CHECK(r.byte_length() == 5);

  r.insert(5, "\nab");
  CHECK(r.line_count() == 2);
  CHECK(r.line_at(1) == "ab");

  // erase across the newline: both lines collapse back into one
  r.erase(4, 3);
  CHECK(r.line_count() == 1);
  CHECK(r.line_at(0) == "hellb");
}

TEST_CASE("utf8 accounting") {
  Rope r;
  r.insert(0, "日本語"); // 9 bytes, 3 chars
  CHECK(r.byte_length() == 9);
  CHECK(r.char_length() == 3);
  CHECK(r.byte_to_char(0) == 0);
  CHECK(r.byte_to_char(3) == 1);
  // byte offset inside a multibyte character rounds down to the char start
  CHECK(r.byte_to_char(4) == 1);
  CHECK(r.char_to_byte(1) == 3);
  CHECK(r.char_to_byte(3) == 9);

  r.insert(9, "x");
  CHECK(r.char_length() == 4);
  CHECK(r.byte_to_char(9) == 3);
  CHECK(r.byte_to_char(10) == 4);
}

TEST_CASE("out of range") {
  Rope r;
  r.insert(0, "abc");
  CHECK_THROWS_AS(r.insert(4, "x"), std::out_of_range);
  CHECK_THROWS_AS(r.erase(4, 1), std::out_of_range);
  CHECK_THROWS_AS(r.erase(1, 3), std::out_of_range);
  CHECK_THROWS_AS(r.line_at(1), std::out_of_range);
  CHECK_THROWS_AS(r.line_at(99), std::out_of_range);
  // col == line length is a valid end-of-line position
  CHECK(r.line_col_to_byte(0, 3) == 3);
  CHECK_THROWS_AS(r.line_col_to_byte(0, 4), std::out_of_range);
  CHECK_THROWS_AS(r.byte_to_line_col(4), std::out_of_range);
  CHECK_THROWS_AS(r.char_to_byte(4), std::out_of_range);
  CHECK_THROWS_AS(r.substring(2, 1), std::out_of_range);
  CHECK_THROWS_AS(r.substring(2, 4), std::out_of_range);
}

TEST_CASE("single large insert stays queryable") {
  // One oversized insert used to leave ~N/2-byte leaves in the tree (the
  // split ran only once), degrading every leaf-scan query. Content stays
  // correct either way; this case pins the query behavior after the fix.
  Rope r;
  std::string big;
  for (std::size_t i = 0; i < 100'000; ++i)
    big += (i % 41 == 0) ? '\n' : (char)('a' + i % 26);
  r.insert(0, big);
  compare(r, big);

  for (std::size_t off = 0; off <= big.size(); off += 7) {
    const auto [line, col] = r.byte_to_line_col(off);
    CHECK(r.line_col_to_byte(line, col) == off);
  }

  // a second large insert in the middle, then full content check again
  std::string mid(50'000, 'z');
  r.insert(25'000, mid);
  big.insert(25'000, mid);
  compare(r, big);
  CHECK(r.substring(24'990, 25'010) == big.substr(24'990, 20));

  // CJK variant: forces char-aligned splits across many multibyte leaves
  Rope r2;
  std::string big2;
  const std::string kCjk[] = {"编", "辑", "器", "行", "号"};
  for (std::size_t i = 0; i < 40'000; ++i) {
    big2 += kCjk[i % 5];
    if (i % 17 == 0)
      big2 += '\n';
  }
  r2.insert(0, big2);
  compare(r2, big2);
  for (std::size_t off = 0; off <= big2.size(); off += 11) {
    const auto [line, col] = r2.byte_to_line_col(off);
    CHECK(r2.line_col_to_byte(line, col) == off);
  }
  // char boundaries round-trip through both directions
  for (std::size_t c = 0; c <= r2.char_length(); ++c)
    CHECK(r2.byte_to_char(r2.char_to_byte(c)) == c);
}

TEST_CASE("position roundtrip under churn") {
  // The main fuzzy test only spot-checks one random offset per step. Leaf
  // boundaries sit at arbitrary byte offsets, so this case scans EVERY
  // offset — that is what catches boundary-attribution bugs in the tree
  // walks. Split-forcing insert first, then insert/erase churn (with
  // newlines) over a multi-leaf rope.

  Rope split_rope;
  std::string big;
  for (int i = 0; i < 900; ++i)
    big += (i % 37 == 0) ? '\n' : (char)('a' + i % 26);
  split_rope.insert(0, big);
  for (std::size_t off = 0; off <= split_rope.byte_length(); ++off) {
    const auto [line, col] = split_rope.byte_to_line_col(off);
    CHECK_MESSAGE(split_rope.line_col_to_byte(line, col) == off,
                  "big-insert roundtrip off=", off, " line=", line,
                  " col=", col);
  }

  Rope rope;
  std::string shadow;
  std::mt19937 rng(99);
  for (int step = 0; step < 600; ++step) {
    const std::size_t at =
        std::uniform_int_distribution<std::size_t>(0, shadow.size())(rng);
    std::string piece(1 + step % 9, (char)('a' + step % 26));
    if (step % 7 == 3)
      piece[step % piece.size()] = '\n';
    rope.insert(at, piece);
    shadow.insert(at, piece);
    if (step % 2 == 1 && !shadow.empty()) {
      const std::size_t len = std::uniform_int_distribution<std::size_t>(
          1, std::min<std::size_t>(shadow.size(), 6))(rng);
      const std::size_t eat = std::uniform_int_distribution<std::size_t>(
          0, shadow.size() - len)(rng);
      rope.erase(eat, len);
      shadow.erase(eat, len);
    }
    for (std::size_t off = 0; off <= shadow.size(); ++off) {
      const auto [line, col] = rope.byte_to_line_col(off);
      CHECK_MESSAGE(rope.line_col_to_byte(line, col) == off,
                    "churn step=", step, " off=", off, " line=", line,
                    " col=", col);
    }
    CHECK(rope.line_count() == shadow_lines(shadow));
    for (std::size_t line = 0; line < shadow_lines(shadow); ++line)
      CHECK(rope.line_at(line) == shadow_line_at(shadow, line));
  }
}

TEST_CASE("fuzzy against string") {
  Rope rope;
  std::string shadow;
  std::mt19937 rng(20261025);

  auto upick = std::uniform_int_distribution<std::size_t>(0, 5);
  for (int step = 0; step < 2000; ++step) {
    const bool do_insert =
        shadow.empty() || std::uniform_int_distribution<int>(0, 1)(rng) == 0;

    if (do_insert) {
      // random slice of the shadow (or random alphabet chars) re-inserted
      const std::size_t len = std::uniform_int_distribution<std::size_t>(
          0, std::min<std::size_t>(shadow.size(), 12))(rng);
      const std::size_t from = std::uniform_int_distribution<std::size_t>(
          0, shadow.size() - len)(rng);
      const std::size_t at =
          std::uniform_int_distribution<std::size_t>(0, shadow.size())(rng);
      const std::string piece =
          shadow.substr(from, len) + kAlphabet[upick(rng)];
      rope.insert(at, piece);
      shadow.insert(at, piece);
    } else {
      const std::size_t len = std::uniform_int_distribution<std::size_t>(
          1, std::min<std::size_t>(shadow.size(), 10))(rng);
      const std::size_t at = std::uniform_int_distribution<std::size_t>(
          0, shadow.size() - len)(rng);
      rope.erase(at, len);
      shadow.erase(at, len);
    }

    if (!compare(rope, shadow)) {
      FAIL("fuzzy diverged at step ", step);
    }

    // spot-check position translation on a random byte offset
    const std::size_t off =
        std::uniform_int_distribution<std::size_t>(0, shadow.size())(rng);
    const auto [line, col] = rope.byte_to_line_col(off);
    CHECK(rope.line_col_to_byte(line, col) == off);
    // byte_to_char floors mid-character; the shadow count only matches at
    // character boundaries
    const bool at_char_start =
        off == shadow.size() ||
        (static_cast<unsigned char>(shadow[off]) & 0xC0) != 0x80;
    if (at_char_start)
      CHECK(rope.byte_to_char(off) == shadow_chars(shadow.substr(0, off)));
  }

  compare(rope, shadow);
}

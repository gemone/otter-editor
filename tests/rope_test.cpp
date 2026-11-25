// Rope unit tests + randomized differential test against std::string.
// The shadow string is the reference implementation: after every operation
// the two must agree on bytes, chars, lines, line content and slices.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "document/document.h"
#include "mapped_blob.h"
#include "platform/mmap.h"

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>

using otter::document::Rope;
using otter::test::make_blob;
using otter::test::Mapped_blob;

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
const std::string kAlphabet[] = {"a", "b", "\n", "中", " 國", "x"};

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
  // "hello" once each in Chinese, Japanese and Korean
  r.insert(0, "你好こんにちは안녕하세요"); // 36 bytes, 12 chars
  CHECK(r.byte_length() == 36);
  CHECK(r.char_length() == 12);
  CHECK(r.byte_to_char(0) == 0);
  CHECK(r.byte_to_char(3) == 1);
  // byte offset inside a multibyte character rounds down to the char start
  CHECK(r.byte_to_char(4) == 1);
  CHECK(r.char_to_byte(1) == 3);
  CHECK(r.char_to_byte(12) == 36);

  r.insert(36, "x");
  CHECK(r.char_length() == 13);
  CHECK(r.byte_to_char(36) == 12);
  CHECK(r.byte_to_char(37) == 13);
}

TEST_CASE("four-byte emoji accounting") {
  Rope r;
  r.insert(0, "😀🚀🎉"); // 12 bytes, 3 chars
  CHECK(r.byte_length() == 12);
  CHECK(r.char_length() == 3);
  CHECK(r.byte_to_char(0) == 0);
  CHECK(r.byte_to_char(4) == 1);
  CHECK(r.byte_to_char(5) == 1); // inside the emoji floors to its start
  CHECK(r.byte_to_char(12) == 3);
  CHECK(r.char_to_byte(1) == 4);
  CHECK(r.char_to_byte(3) == 12);

  // ASCII + CJK + emoji in one leaf: boundaries are still code points
  Rope mixed;
  mixed.insert(0, "a你😀"); // 8 bytes, 3 chars
  CHECK(mixed.char_length() == 3);
  CHECK(mixed.byte_to_char(1) == 1);
  CHECK(mixed.byte_to_char(2) == 1);
  CHECK(mixed.byte_to_char(4) == 2);
  CHECK(mixed.byte_to_char(5) == 2);
  CHECK(mixed.char_to_byte(2) == 4);
  CHECK(mixed.char_to_byte(3) == 8);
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

// -- mapped (streaming) leaves ----------------------------------------------

TEST_CASE("mapped rope matches the heap rope at every offset") {
  const std::string parts[] = {"a", "b", "\n", "中", " 國", "😀", "x"};
  std::string text;
  std::mt19937 rng(4242);
  for (int i = 0; i < 1200; ++i)
    text += parts[rng() % 7];
  text += "\n"; // a trailing newline exercises the implied empty last line

  Rope heap;
  heap.insert(0, text);

  for (std::size_t chunk : {std::size_t{7}, std::size_t{16}, std::size_t{64},
                            std::size_t{1024}, std::size_t{1} << 20}) {
    Mapped_blob blob =
        make_blob("otter_rope_mapped_" + std::to_string(chunk) + ".txt", text);
    Rope mapped;
    mapped.reset_mapped(blob.file, chunk);

    REQUIRE(compare(mapped, text));
    CHECK(mapped.byte_length() == heap.byte_length());
    CHECK(mapped.char_length() == heap.char_length());
    CHECK(mapped.line_count() == heap.line_count());

    for (std::size_t line = 0; line < heap.line_count(); ++line)
      CHECK(mapped.line_at(line) == heap.line_at(line));
    for (std::size_t off = 0; off <= text.size(); ++off) {
      const auto a = mapped.byte_to_line_col(off);
      CHECK(a == heap.byte_to_line_col(off));
      CHECK(mapped.line_col_to_byte(a.first, a.second) == off);
      CHECK(mapped.byte_to_char(off) == heap.byte_to_char(off));
      if (off < text.size())
        CHECK(mapped.byte_at(off) == heap.byte_at(off));
    }
    for (std::size_t c = 0; c <= heap.char_length(); ++c)
      CHECK(mapped.char_to_byte(c) == heap.char_to_byte(c));
    for (std::size_t i = 0; i + 37 <= text.size(); i += 97)
      CHECK(mapped.substring(i, i + 37) == heap.substring(i, i + 37));

    // view_at / for_each_span reconstruct the text without materializing it
    std::string rebuilt;
    for (std::size_t off = 0; off < mapped.byte_length();) {
      const std::string_view v = mapped.view_at(off);
      REQUIRE(!v.empty());
      rebuilt.append(v);
      off += v.size();
    }
    CHECK(rebuilt == text);

    std::string walked;
    std::size_t expect_off = 0;
    mapped.for_each_span(0, mapped.byte_length(),
                         [&](std::size_t off, std::string_view v) {
                           CHECK(off == expect_off);
                           expect_off += v.size();
                           walked.append(v);
                           return true;
                         });
    CHECK(walked == text);
    CHECK(expect_off == text.size());
  }
}

TEST_CASE("mapped rope edits stay byte-exact under churn") {
  const std::string parts[] = {"a", "b", "\n", "中", " 國", "😀", "x"};
  std::string text;
  std::mt19937 rng(77);
  for (int i = 0; i < 500; ++i)
    text += parts[rng() % 7];

  Mapped_blob blob = make_blob("otter_rope_mapped_churn.txt", text);
  Rope rope;
  rope.reset_mapped(blob.file, 16);
  std::string shadow = text;

  for (int step = 0; step < 800; ++step) {
    if (shadow.empty() || rng() % 2 != 0) {
      const std::size_t at = rng() % (shadow.size() + 1);
      std::string piece;
      const std::size_t n = 1 + rng() % 6;
      for (std::size_t k = 0; k < n; ++k)
        piece += parts[rng() % 7];
      rope.insert(at, piece);
      shadow.insert(at, piece);
    } else {
      const std::size_t len =
          1 + rng() % std::min<std::size_t>(shadow.size(), 12);
      const std::size_t at = rng() % (shadow.size() - len + 1);
      rope.erase(at, len);
      shadow.erase(at, len);
    }
    if (!compare(rope, shadow))
      FAIL("mapped churn diverged at step ", step);
    if (step % 25 == 0) {
      for (std::size_t off = 0; off <= shadow.size(); ++off) {
        const auto [line, col] = rope.byte_to_line_col(off);
        CHECK(rope.line_col_to_byte(line, col) == off);
      }
    }
  }
  compare(rope, shadow);
}

TEST_CASE("mapped rope erases across chunk boundaries") {
  const std::string parts[] = {"a", "b", "\n", "中", " 國", "x"};
  std::string text;
  for (int i = 0; i < 400; ++i)
    text += parts[i % 6];

  Mapped_blob blob = make_blob("otter_rope_mapped_erase.txt", text);
  Rope rope;
  rope.reset_mapped(blob.file, 23);

  rope.erase(50, 300);
  text.erase(50, 300);
  compare(rope, text);
  CHECK(rope.substring(20, 60) == text.substr(20, 40));

  rope.erase(10, 20);
  text.erase(10, 20);
  compare(rope, text);

  // A full-size view still reads through the surviving mapped pieces.
  std::string rebuilt;
  rope.for_each_span(0, rope.byte_length(),
                     [&](std::size_t, std::string_view v) {
                       rebuilt.append(v);
                       return true;
                     });
  CHECK(rebuilt == text);
}

TEST_CASE("mapped empty file behaves like an empty rope") {
  Mapped_blob blob = make_blob("otter_rope_mapped_empty.txt", "");
  Rope rope;
  rope.reset_mapped(blob.file, 16);
  CHECK(rope.byte_length() == 0);
  CHECK(rope.line_count() == 1);
  CHECK(rope.line_at(0) == "");
  rope.insert(0, "abc");
  CHECK(rope.line_at(0) == "abc");
}

TEST_CASE("mapped rope edits at chunk boundaries") {
  std::string text;
  for (int i = 0; i < 40; ++i)
    text += char('a' + i % 26);
  Mapped_blob blob = make_blob("otter_rope_debug.txt", text);
  Rope rope;
  rope.reset_mapped(blob.file, 16);
  CHECK(rope.byte_length() == 40);

  rope.insert(10, "XYZ");
  CHECK(rope.byte_length() == 43);
  CHECK(rope.substring(0, 43) == text.substr(0, 10) + "XYZ" + text.substr(10));
  compare(rope, text.substr(0, 10) + "XYZ" + text.substr(10));

  Rope r2;
  r2.reset_mapped(blob.file, 16);
  r2.erase(5, 20);
  compare(r2, text.substr(0, 5) + text.substr(25));

  Rope r3;
  r3.reset_mapped(blob.file, 16);
  r3.erase(0, 16);
  compare(r3, text.substr(16));

  Rope r4;
  r4.reset_mapped(blob.file, 16);
  r4.erase(16, 16);
  compare(r4, text.substr(0, 16) + text.substr(32));
}

namespace {
// A bare function name deduces as a function reference in for_each_span;
// it has no object address, so the header thunk must still route it.
bool span_accepts(std::size_t, std::string_view) { return true; }
} // namespace

// Compile-touch: for_each_span must take ANY invocable, not only a capturing
// lambda. A function pointer, a free function (function reference) and a
// stored std::function all share the one void* trampoline.
TEST_CASE(
    "for_each_span accepts function pointers, free functions and functors") {
  using otter::document::Document;
  Document doc;
  doc.insert(0, "hello\nworld");
  const std::size_t end = doc.byte_length();

  doc.for_each_span(
      0, end, +[](std::size_t, std::string_view) {
        return true;
      }); // function pointer (unary + decays the lambda)
  doc.for_each_span(0, end, span_accepts); // bare function -> reference
  std::function<bool(std::size_t, std::string_view)> stored = span_accepts;
  doc.for_each_span(0, end, stored); // stored std::function
  struct Functor {
    bool operator()(std::size_t, std::string_view) const { return true; }
  };
  doc.for_each_span(0, end, Functor{}); // functor

  // The callback path still delivers ordered, contiguous spans.
  std::string rebuilt;
  doc.for_each_span(0, end, [&](std::size_t, std::string_view chunk) {
    rebuilt.append(chunk);
    return true;
  });
  CHECK(rebuilt == "hello\nworld");
}

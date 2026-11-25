// Document layer tests: delegation to the Rope through the public
// byte-offset API, plus a randomized differential test against a plain
// std::string shadow. Rope internals are covered in rope_test.cpp.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "document/document.h"
#include "mapped_blob.h"
#include "platform/mmap.h"
#include "string_shadow.h"

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

using otter::document::Change;
using otter::document::Document;
using otter::document::Document_snapshot;
using otter::test::make_blob;
using otter::test::Mapped_blob;

namespace {

const std::string kAlphabet[] = {"a", "b", "\n", "中", " 國", "x"};

std::string snapshot_text(const Document_snapshot &snap) {
  std::string out;
  out.reserve(snap.byte_length);
  for (const auto &span : snap.spans) {
    if (span.mapping)
      out.append(span.mapping->view(span.file_offset, span.length));
    else
      out += span.text;
  }
  return out;
}

bool compare(Document &doc, const std::string &shadow) {
  CHECK(doc.byte_length() == shadow.size());
  if (doc.byte_length() != shadow.size())
    return false;
  CHECK(doc.char_length() == shadow::chars(shadow));
  if (doc.char_length() != shadow::chars(shadow))
    return false;
  CHECK(doc.line_count() == shadow::lines(shadow));
  for (std::size_t line = 0; line < shadow::lines(shadow); ++line) {
    const std::string got = doc.line_at(line);
    const std::string want = shadow::line_at(shadow, line);
    if (got != want)
      MESSAGE("line " << line << " got=" << got.size() << " want="
                      << want.size());
    CHECK(got == want);
  }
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
  doc.insert(0, "안녕하세요"); // Korean hello: 15 bytes, 5 chars
  CHECK(doc.byte_length() == 15);
  CHECK(doc.char_length() == 5);
  CHECK(doc.byte_to_char(4) == 1); // floors mid-character
  CHECK(doc.char_to_byte(2) == 6);

  doc.erase(3, 12); // remove 녕하세요
  CHECK(doc.char_length() == 1);
  CHECK(doc.line_at(0) == "안");
  CHECK(doc.byte_length() == 3);
}

TEST_CASE("emoji through document") {
  Document doc;
  doc.insert(0, "你好😀世界\n🚀"); // 21 bytes, 7 chars, 2 lines
  CHECK(doc.byte_length() == 21);
  CHECK(doc.char_length() == 7);
  CHECK(doc.line_count() == 2);
  CHECK(doc.line_at(0) == "你好😀世界");
  CHECK(doc.find("😀", 0) == 6);
  CHECK(doc.byte_to_char(17) == 6); // the 🚀 on line 2
  CHECK(doc.char_to_byte(6) == 17);

  doc.erase(6, 4); // remove 😀
  CHECK(doc.line_at(0) == "你好世界");
  CHECK(doc.char_length() == 6);
  CHECK(doc.byte_length() == 17);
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

TEST_CASE("find reports the first hit at or after the start") {
  Document doc;
  doc.insert(0, "abcabc\nabc");
  CHECK(doc.find("abc", 0) == 0);
  CHECK(doc.find("abc", 1) == 3);
  CHECK(doc.find("abc", 4) == 7);
  CHECK(doc.find("abc", 8) == std::string_view::npos);

  CHECK(doc.find("", 2) == 2); // empty needle: the start itself
  CHECK(doc.find("zzz", 0) == std::string_view::npos);
  CHECK(doc.find("abc", doc.byte_length()) == std::string_view::npos);

  // a UTF-8 needle matches on its own bytes, not on character indices
  doc.insert(doc.byte_length(), "\n中國");
  CHECK(doc.find("中國", 0) == 11);
}

// -- streaming (mapped) documents ------------------------------------------

TEST_CASE("streaming document is lazy and matches a heap document") {
  const std::string parts[] = {"a", "b", "\n", "中", " 國", "😀", "x"};
  std::string text;
  std::mt19937 rng(99);
  while (text.size() < 4000)
    text += parts[rng() % 7];

  Mapped_blob blob = make_blob("otter_doc_stream.txt", text);
  Document heap;
  heap.set_text(text);
  Document mapped;
  mapped.open_mapped(blob.file, 16);

  CHECK(mapped.streaming());
  CHECK(mapped.byte_length() == text.size());
  CHECK(mapped.line_index_scanned_bytes() == 0);
  CHECK(mapped.known_line_count() == 1);
  CHECK_FALSE(mapped.line_index_complete());

  CHECK(mapped.line_exists(50));
  CHECK(mapped.line_index_scanned_bytes() > 0);
  CHECK(mapped.line_index_scanned_bytes() < text.size());
  CHECK(mapped.known_line_count() >= 51);
  CHECK_FALSE(mapped.line_index_complete());

  CHECK(mapped.line_count() == heap.line_count());
  CHECK(mapped.line_index_complete());
  CHECK(mapped.line_index_scanned_bytes() == text.size());
  CHECK(mapped.char_length() == heap.char_length());

  for (std::size_t line = 0; line < heap.line_count(); ++line)
    CHECK(mapped.line_at(line) == heap.line_at(line));
  for (std::size_t off = 0; off <= text.size(); off += 3) {
    CHECK(mapped.offset_to_line_col(off) == heap.offset_to_line_col(off));
    CHECK(mapped.byte_to_char(off) == heap.byte_to_char(off));
  }
  for (std::size_t line = 0; line < heap.line_count(); line += 5) {
    const std::size_t off = heap.byte_offset_of_line(line);
    CHECK(mapped.byte_offset_of_line(line) == off);
    CHECK(mapped.line_col_to_offset(line, 0) == off);
  }
  for (std::size_t c = 0; c <= heap.char_length(); c += 7)
    CHECK(mapped.char_to_byte(c) == heap.char_to_byte(c));
  CHECK(mapped.text_in_range(10, 200) == heap.text_in_range(10, 200));
  CHECK(mapped.find("中", 0) == heap.find("中", 0));
}

TEST_CASE("streaming document edits match a heap document") {
  const std::string parts[] = {"a", "b", "\n", "中", " 國", "😀", "x"};
  std::string text;
  std::mt19937 rng(5);
  while (text.size() < 3000)
    text += parts[rng() % 7];

  Mapped_blob blob = make_blob("otter_doc_stream_edits.txt", text);
  Document heap;
  heap.set_text(text);
  Document mapped;
  mapped.open_mapped(blob.file, 16);

  std::vector<Change> heap_changes;
  std::vector<Change> mapped_changes;
  heap.set_change_listener([&](const Change &c) { heap_changes.push_back(c); });
  mapped.set_change_listener(
      [&](const Change &c) { mapped_changes.push_back(c); });

  for (int step = 0; step < 400; ++step) {
    if (text.empty() || rng() % 2 != 0) {
      const std::size_t at = rng() % (text.size() + 1);
      std::string piece;
      const std::size_t n = 1 + rng() % 6;
      for (std::size_t k = 0; k < n; ++k)
        piece += parts[rng() % 7];
      heap.insert(at, piece);
      mapped.insert(at, piece);
      text.insert(at, piece);
    } else {
      const std::size_t len =
          1 + rng() % std::min<std::size_t>(text.size(), 12);
      const std::size_t at = rng() % (text.size() - len + 1);
      heap.erase(at, len);
      mapped.erase(at, len);
      text.erase(at, len);
    }

    REQUIRE(compare(heap, text));
    REQUIRE(compare(mapped, text));
    REQUIRE(heap_changes.size() == mapped_changes.size());
    const Change &a = heap_changes.back();
    const Change &b = mapped_changes.back();
    CHECK(a.kind == b.kind);
    CHECK(a.byte_offset == b.byte_offset);
    CHECK(a.old_len == b.old_len);
    CHECK(a.new_len == b.new_len);
    CHECK(a.first_line == b.first_line);
    CHECK(a.line_delta == b.line_delta);
    CHECK(a.old_end_line == b.old_end_line);
    CHECK(a.old_end_col == b.old_end_col);
  }
}

TEST_CASE("streaming line index survives edits") {
  std::string text;
  for (int i = 0; i < 3000; ++i) {
    text += char('a' + i % 26);
    if (i % 60 == 0)
      text += '\n';
  }
  Mapped_blob blob = make_blob("otter_doc_stream_edit_index.txt", text);
  Document doc;
  doc.open_mapped(blob.file, 32);

  CHECK(doc.line_count() == shadow::lines(text));
  CHECK(doc.line_index_complete());

  // An insert near the head shifts every later checkpoint; the index stays
  // complete, so navigating to the far end costs no rescan from the edit.
  doc.insert(10, "XYZ\n");
  text.insert(10, "XYZ\n");
  CHECK(doc.line_index_complete());
  CHECK(doc.line_index_scanned_bytes() == text.size());
  REQUIRE(doc.line_index_consistent());
  CHECK(compare(doc, text));

  // An erase drops the checkpoints inside its range and shifts survivors.
  doc.erase(40, 200);
  text.erase(40, 200);
  CHECK(doc.line_index_complete());
  CHECK(doc.line_index_scanned_bytes() == text.size());
  REQUIRE(doc.line_index_consistent());
  CHECK(compare(doc, text));

  // Appending at EOF extends the scanned tail instead of invalidating it.
  doc.insert(doc.byte_length(), "tail\ntail\n");
  text += "tail\ntail\n";
  CHECK(doc.line_index_complete());
  REQUIRE(doc.line_index_consistent());
  CHECK(compare(doc, text));
}

TEST_CASE("streaming index keeps the frontier at EOF after a full scan") {
  Mapped_blob blob = make_blob("otter_doc_eof_frontier.txt", "abc\ndef");
  Document doc;
  doc.open_mapped(blob.file);

  // Reaching EOF through a position query completes the index; the frontier
  // must be the EOF, not the last newline counted on the way there.
  CHECK(doc.offset_to_line_col(7) == std::pair{std::size_t{1}, std::size_t{3}});
  CHECK(doc.line_index_complete());
  CHECK(doc.line_index_scanned_bytes() == 7);

  doc.insert(7, "x");  // type at EOF
  doc.insert(8, "\n"); // Enter opens an empty last line at EOF
  CHECK(doc.line_col_to_offset(2, 0) == 9); // EOF, not a mid-line byte
  CHECK(doc.line_at(2) == "");
  doc.insert(doc.line_col_to_offset(2, 0), "Z");
  CHECK(doc.text_in_range(0, doc.byte_length()) == "abc\ndefx\nZ");
}

TEST_CASE("streaming mid-document paste leaves checkpoints per insert") {
  // A paste in the MIDDLE of a fully scanned document used to add no
  // checkpoints at all (only appends at the frontier did), so a multi-GiB
  // paste grew one checkpoint-less gap: every line query inside it walked
  // the whole gap (seconds per frame). Each inserted slice must leave a
  // real line start behind.
  std::string text;
  for (std::size_t i = 0; i < 32768; ++i) {
    text += "0123456789012345678901234567890123456789012345678901234567890123";
    text += '\n';
  }
  Mapped_blob blob = make_blob("otter_doc_midpaste_index.txt", text);
  Document doc;
  doc.open_mapped(blob.file, 64);
  CHECK(doc.line_count() == shadow::lines(text));
  CHECK(doc.line_index_complete());
  const std::size_t cps_before = doc.line_index_checkpoint_count();

  std::string slice;
  for (std::size_t i = 0; i < 16384; ++i) {
    slice += "abcdefghijklmnopqrstuvwxyz0123456789abcdefghijklmnopqrstuvwxyz\n";
  }
  constexpr std::size_t kPiece = 256u << 10;
  std::size_t at = 1000; // mid-line, like a paste at the cursor
  int slices = 0;
  while (!slice.empty()) {
    const std::string_view piece(slice.data(),
                                 std::min(kPiece, slice.size()));
    const auto pos = doc.offset_to_line_col(at);
    doc.insert(at, piece, pos.first, pos.second);
    text.insert(at, piece.data(), piece.size());
    at += piece.size();
    slice.erase(0, piece.size());
    ++slices;
    REQUIRE(doc.line_index_consistent());
  }
  CHECK(slices >= 2);
  // one checkpoint per non-empty inserted slice (all end with newlines)
  CHECK(doc.line_index_checkpoint_count() >=
        cps_before + static_cast<std::size_t>(slices));
  // Sampled line check: shadow::line_at is O(n), so comparing every line
  // would be O(n^2) on a multi-MiB document.
  const std::size_t lines = shadow::lines(text);
  for (std::size_t i = 0; i < 200; ++i) {
    const std::size_t line = (i * 9973) % lines;
    CHECK(doc.line_at(line) == shadow::line_at(text, line));
  }
}

TEST_CASE("streaming line index stays consistent under replay-shaped edits") {
  // Mirrors the undo/paste replay: slices inserted at a moving point with
  // caller-supplied (line, col), sub-erases repeated at the SAME offset,
  // full scans interleaved with queries. Every step re-checks the index
  // invariants (the 2 GiB G freeze was a line_start scanning the whole
  // prefix because a checkpoint disagreed with the frontier).
  std::string text;
  for (std::size_t i = 0; i < 16000; ++i) {
    text += "0123456789012345678901234567890123456789012345678901234567890123";
    text += '\n';
  }
  Mapped_blob blob = make_blob("otter_doc_replay_index.txt", text);
  Document doc;
  doc.open_mapped(blob.file, 64);
  REQUIRE(doc.line_index_consistent());

  std::mt19937 rng(97);
  std::string slice;
  for (std::size_t i = 0; i < 4096; ++i) {
    slice += "abcdefghijklmnopqrstuvwxyz0123456789abcdefghijklmnopqrstuvwxyz\n";
  }
  for (int step = 0; step < 120; ++step) {
    const int op = static_cast<int>(rng() % 5);
    if (op == 0) {
      // fast-path insert with a tracked position (the paste/replay shape)
      const std::size_t at = rng() % (doc.byte_length() + 1);
      const auto pos = doc.offset_to_line_col(at);
      const std::string_view piece(slice.data(), 1 + rng() % slice.size());
      doc.insert(at, piece, pos.first, pos.second);
      text.insert(at, piece.data(), piece.size());
    } else if (op == 1) {
      // sub-erases repeated at the same offset (the replay's erase side)
      if (doc.byte_length() != 0) {
        const std::size_t at = rng() % doc.byte_length();
        std::size_t len = 1 + rng() % 8192;
        len = std::min(len, doc.byte_length() - at);
        doc.erase(at, len);
        text.erase(at, len);
      }
    } else if (op == 2) {
      // a full scan (G / total_lines) mid-sequence
      doc.line_count();
    } else {
      // line queries in the scanned range
      const std::size_t lines = doc.known_line_count();
      if (lines != 0) {
        const std::size_t line = rng() % lines;
        if (doc.line_exists(line)) {
          const std::size_t start = doc.byte_offset_of_line(line);
          CHECK(start <= doc.byte_length());
        }
      }
    }
    INFO("step " << step << " op " << op);
    REQUIRE(doc.line_index_consistent());
  }
}

TEST_CASE("streaming erase to EOF shrinks the line count") {
  Mapped_blob blob = make_blob("otter_doc_erase_eof.txt", "aaa\nbbb");
  Document doc;
  doc.open_mapped(blob.file);

  doc.erase(2, 5); // "aaa\nbbb" -> "aa": the newline goes with the range
  CHECK(doc.byte_length() == 2);
  CHECK(doc.line_count() == 1);
  CHECK(doc.line_at(0) == "aa");
  CHECK(doc.line_index_complete());
}

TEST_CASE(
    "streaming line index falls back when an erase crosses the frontier") {
  std::string text;
  for (int i = 0; i < 3000; ++i) {
    text += char('a' + i % 26);
    if (i % 60 == 0)
      text += '\n';
  }
  Mapped_blob blob = make_blob("otter_doc_stream_frontier.txt", text);
  Document doc;
  doc.open_mapped(blob.file, 32);
  REQUIRE(doc.line_exists(20));
  REQUIRE_FALSE(doc.line_index_complete());
  const std::size_t frontier = doc.line_index_scanned_bytes();

  doc.erase(frontier - 10, 40); // straddles the scanned frontier
  text.erase(frontier - 10, 40);
  CHECK_FALSE(doc.line_index_complete());
  CHECK(compare(doc, text));
}

TEST_CASE("empty document snapshot") {
  Document doc;
  const Document_snapshot snap = doc.snapshot();
  CHECK(snap.byte_length == 0);
  CHECK(snap.spans.empty());
  CHECK(snapshot_text(snap).empty());
}

TEST_CASE("document snapshot stays fixed across later edits") {
  Document doc;
  doc.set_text("alpha\nbeta\n");
  const Document_snapshot snap = doc.snapshot();
  CHECK(snap.byte_length == 11);
  CHECK(snapshot_text(snap) == "alpha\nbeta\n");
  const std::uint64_t revision = snap.revision;

  doc.insert(0, "X");
  doc.erase(1, 2);
  CHECK(doc.revision() != revision);
  CHECK(snapshot_text(snap) == "alpha\nbeta\n");
  CHECK(snapshot_text(doc.snapshot()) == "Xpha\nbeta\n");
}

TEST_CASE("mapped snapshot mixes zero-copy and copied spans") {
  std::string text;
  for (int i = 0; i < 4000; ++i) {
    text += char('a' + i % 26);
    if (i % 50 == 0)
      text += '\n';
  }
  Mapped_blob blob = make_blob("otter_doc_snapshot.txt", text);
  Document doc;
  doc.open_mapped(blob.file, 32);

  const Document_snapshot snap = doc.snapshot();
  CHECK(snapshot_text(snap) == text);
  const std::uint64_t revision = snap.revision;

  doc.insert(text.size() / 2, "CHANGED");
  CHECK(doc.revision() != revision);
  CHECK(snapshot_text(snap) == text);
  CHECK(snapshot_text(doc.snapshot()) != text);

  bool has_mapped = false;
  bool has_heap = false;
  for (const auto &span : doc.snapshot().spans) {
    has_mapped = has_mapped || span.mapping != nullptr;
    has_heap = has_heap || !span.text.empty();
  }
  CHECK(has_mapped);
  CHECK(has_heap);
}

TEST_CASE("streaming local character helpers match the heap") {
  const std::string parts[] = {"a", "\n", "中", "😀", "x"};
  std::string text;
  for (int i = 0; i < 400; ++i)
    text += parts[i % 5];

  Mapped_blob blob = make_blob("otter_doc_stream_chars.txt", text);
  Document heap;
  heap.set_text(text);
  Document mapped;
  mapped.open_mapped(blob.file, 24);

  for (std::size_t line = 0; line < heap.line_count(); ++line) {
    const std::size_t start = heap.byte_offset_of_line(line);
    const bool has_next = line + 1 < heap.line_count();
    const std::size_t next =
        has_next ? heap.byte_offset_of_line(line + 1) : heap.byte_length();
    const std::size_t content_end = has_next && next > start ? next - 1 : next;
    const std::string line_text = heap.line_at(line);
    CHECK(mapped.char_count_in_range(start, content_end) ==
          shadow::chars(line_text));

    std::size_t byte = 0;
    for (std::size_t c = 0; c <= shadow::chars(line_text); ++c) {
      CHECK(mapped.char_to_byte_on_line(start, c) == start + byte);
      while (byte < line_text.size()) {
        ++byte;
        if (byte < line_text.size() &&
            (static_cast<unsigned char>(line_text[byte]) & 0xC0) == 0x80)
          continue;
        break;
      }
    }
  }

  // prev/next character steps are exact UTF-8 inverses
  std::size_t off = 0;
  while (off < text.size()) {
    const std::size_t next = mapped.next_char(off);
    CHECK(next > off);
    CHECK(mapped.prev_char(next) == off);
    off = next;
  }
  CHECK(mapped.next_char(text.size()) == text.size());
}

TEST_CASE("background scan completes the line index") {
  std::string text;
  for (int i = 0; i < 4000; ++i) {
    text += "row ";
    text += std::to_string(i);
    text += " 中文\n";
  }
  Mapped_blob blob = make_blob("otter_doc_scan.txt", text);
  Document doc;
  doc.open_mapped(blob.file, 64);
  CHECK_FALSE(doc.line_index_complete());

  bool completed = false;
  for (int i = 0; i < 5000 && !completed; ++i) {
    doc.poll_background_scan(true);
    completed = doc.line_index_complete();
    if (!completed)
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  REQUIRE(completed);
  CHECK(doc.line_index_scanned_bytes() == text.size());
  CHECK(doc.line_count() == shadow::lines(text));
  CHECK(compare(doc, text));

  // An edit while a scan is running invalidates that result; a later scan
  // still reaches a correct complete index.
  Document doc2;
  doc2.open_mapped(blob.file, 64);
  doc2.poll_background_scan(true); // start a raw-mapping scan
  doc2.insert(0, "XYZ");           // makes the raw mapping stale
  text.insert(0, "XYZ");
  // Give the stale result time to arrive; it must be discarded, and no new
  // raw-mapping scan may start after an edit.
  for (int i = 0; i < 100; ++i) {
    doc2.poll_background_scan(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  CHECK_FALSE(doc2.line_index_complete()); // nothing merged
  // The on-demand index (rope, not the raw file) is still exact.
  CHECK(doc2.line_count() == shadow::lines(text));
  CHECK(doc2.line_index_complete());
  CHECK(compare(doc2, text));
}

TEST_CASE("set_text replaces a streamed buffer with a single insert") {
  Mapped_blob blob =
      make_blob("otter_doc_set_text_stream.txt", "mapped\ncontent\n");
  Document doc;
  doc.open_mapped(blob.file, 8);
  REQUIRE_FALSE(doc.line_index_complete());

  std::vector<Change> events;
  doc.set_change_listener([&events](const Change &c) { events.push_back(c); });

  doc.set_text("new text\nsecond");
  CHECK_FALSE(doc.streaming());
  CHECK_FALSE(doc.modified());
  CHECK(doc.text_in_range(0, doc.byte_length()) == "new text\nsecond");
  CHECK(doc.line_count() == 2);
  CHECK(doc.line_at(0) == "new text");
  CHECK(doc.line_at(1) == "second");
  CHECK(doc.offset_to_line_col(9) == std::pair{std::size_t{1}, std::size_t{0}});
  CHECK(doc.line_col_to_offset(0, 8) == 8);
  CHECK(doc.line_col_to_offset(1, 0) == 9);

  // The replaced streamed buffer fires only the insert, never an erase-all.
  REQUIRE(events.size() == 1);
  CHECK(events[0].kind == Change::Kind::insert);
  CHECK(events[0].new_len == 15);
}

TEST_CASE("a mapped insert splices bytes zero-copy") {
  std::string text;
  for (std::size_t i = 0; i < 16384; ++i) {
    text += "0123456789012345678901234567890123456789012345678901234567890123";
    text += '\n';
  }
  Mapped_blob src = make_blob("otter_inmap_src.txt", text);
  Mapped_blob base = make_blob("otter_inmap_base.txt", "HEAD\nTAIL\n");
  Document doc;
  doc.open_mapped(base.file, 64);
  REQUIRE(doc.streaming());

  const Document::Mapped_scan info =
      Document::scan_mapped(*src.file, 0, text.size());
  CHECK(info.newlines == static_cast<std::size_t>(
                             std::count(text.begin(), text.end(), '\n')));
  CHECK(info.chars == text.size());
  CHECK(info.last_start == text.size()); // the last byte IS a newline
  CHECK(info.chars_after_last == 0);

  doc.insert_mapped(5, src.file, 0, text.size(), 1, 0, info);
  CHECK(doc.byte_length() == 5 + text.size() + 5);
  CHECK(doc.text_in_range(0, 5) == "HEAD\n");
  CHECK(doc.text_in_range(5, 5 + text.size()) == text);
  CHECK(doc.text_in_range(5 + text.size(), doc.byte_length()) == "TAIL\n");
  // Nothing was materialized into the heap: the inserted range is leaves
  // backed by the source mapping.
  const otter::document::Rope::Stats st = doc.rope_stats();
  CHECK(st.heap_bytes == 0);
  CHECK(st.mapped_leaves > 1);
  // Line geometry across the splice.
  CHECK(doc.line_count() == 2 + 16384 + 1);
  CHECK(doc.line_at(0) == "HEAD");
  CHECK(doc.line_at(1) ==
        "0123456789012345678901234567890123456789012345678901234567890123");
  CHECK(doc.line_at(16384) ==
        "0123456789012345678901234567890123456789012345678901234567890123");
  CHECK(doc.line_at(16385) == "TAIL");
  CHECK(doc.byte_offset_of_line(16385) == 5 + text.size());
  CHECK(doc.line_index_consistent());

  // Erasing the spliced range restores the original text and drops the
  // source mapping from the tree.
  doc.erase(5, text.size());
  CHECK(doc.text_in_range(0, doc.byte_length()) == "HEAD\nTAIL\n");
  CHECK(doc.rope_stats().mapped_leaves <= 2);
  CHECK(doc.line_index_consistent());
}

TEST_CASE("mapped and heap inserts produce the same geometry") {
  std::string text;
  for (std::size_t i = 0; i < 3000; ++i) {
    text += "line ";
    text += std::to_string(i);
    text += " 中文 abc\n";
  }
  Mapped_blob src = make_blob("otter_inmap_same.txt", text);
  Mapped_blob base = make_blob("otter_inmap_same_base.txt", "aa\nbb\n");
  Document mappeddoc;
  mappeddoc.open_mapped(base.file, 16);
  Document heapdoc;
  heapdoc.set_text("aa\nbb\n");
  const auto info = Document::scan_mapped(*src.file, 0, text.size());
  // insert mid-line so the splices split a line in both trees
  const std::size_t at = 1;
  mappeddoc.insert_mapped(at, src.file, 0, text.size(), 0, 1, info);
  heapdoc.insert(at, text, 0, 1);
  REQUIRE(mappeddoc.byte_length() == heapdoc.byte_length());
  REQUIRE(mappeddoc.line_count() == heapdoc.line_count());
  CHECK(mappeddoc.char_length() == heapdoc.char_length());
  for (std::size_t line = 0; line < heapdoc.line_count(); ++line)
    CHECK(mappeddoc.line_at(line) == heapdoc.line_at(line));
  for (std::size_t byte = 0; byte <= heapdoc.byte_length(); byte += 97)
    CHECK(mappeddoc.offset_to_line_col(byte) ==
          heapdoc.offset_to_line_col(byte));
  CHECK(mappeddoc.line_index_consistent());
}

TEST_CASE("repeated inserts at a child boundary stay shallow") {
  // Seed a multi-leaf tree: 16 KiB splits into sixteen 1 KiB leaves, so the
  // root has real child boundaries at, e.g., 4096 and the split path is live.
  Document doc;
  const std::string base(16 * 1024, 'a');
  doc.set_text(base);
  REQUIRE(doc.measured_depth(128) > 1); // more than one leaf

  // Insert at a child's end: byte_offset == child_end descends into that
  // child and lands at its end, before the next sibling's content. A thousand
  // such inserts must keep splitting into a bounded-depth tree, not a chain.
  const std::size_t offset = 4096;
  for (int i = 0; i < 1000; ++i)
    doc.insert(offset, "x");

  CHECK(doc.text_in_range(0, doc.byte_length()) ==
        base.substr(0, offset) + std::string(1000, 'x') + base.substr(offset));
  // Leaves are ~1 KiB, so ~17 leaves fit within two levels of 16 children;
  // allow a few split/cascade levels but still catch a linear degeneration.
  CHECK(doc.measured_depth(128) <= 8);
}

TEST_CASE("repeated paste at offset zero prepends") {
  Document doc;
  doc.insert(0, "Z");
  doc.insert(0, "A");
  doc.insert(0, "B");
  CHECK(doc.text_in_range(0, doc.byte_length()) == "BAZ");
}

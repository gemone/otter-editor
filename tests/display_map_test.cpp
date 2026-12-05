// Soft-wrap engine and the display map: pure column-model rules, the
// anchor/scroll behaviour, and the byte<->segment mapping. No window, no
// font, no SDL.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "document/document.h"
#include "editor/display_map.h"
#include "editor/viewport.h"
#include "editor/whitespace.h"
#include "editor/wrap.h"

#include <string>
#include <vector>

using otter::document::Change;
using otter::document::Document;
using otter::editor::byte_at_column;
using otter::editor::column_at_byte;
using otter::editor::column_width;
using otter::editor::Display_map;
using otter::editor::line_columns;
using otter::editor::wrap_line;
using otter::editor::Wrap_rules;

namespace {

Wrap_rules rules(std::uint32_t columns, std::uint8_t tab_width = 4) {
  Wrap_rules r;
  r.columns = columns;
  r.tab_width = tab_width;
  return r;
}

std::vector<std::uint32_t> starts(std::string_view text, const Wrap_rules &r) {
  return wrap_line(text, r);
}

} // namespace

TEST_CASE("column width follows the Unicode column model") {
  CHECK(column_width(U'a') == 1);
  CHECK(column_width(U' ') == 1);
  // Numeric code points, not wide literals: MSVC rejects multibyte character
  // constants without /utf-8, and the test only cares about the width class.
  CHECK(column_width(0x65E5) == 2);  // U+65E5 日, East Asian wide
  CHECK(column_width(0xFF0C) == 2);  // U+FF0C ，fullwidth punctuation
  CHECK(column_width(0x0301) == 0);  // combining acute
  CHECK(column_width(0x200D) == 0);  // zero width joiner
  CHECK(column_width(0xFE0F) == 0);  // variation selector
  CHECK(column_width(U'\x01') == 0); // control, never drawn
  CHECK(column_width(0x1F389) == 2); // emoji (wide)
}

TEST_CASE("line_columns expands tabs from their starting column") {
  CHECK(line_columns("abc", rules(80, 4)) == 3);
  CHECK(line_columns("\tab", rules(80, 4)) == 6);  // 4 + 1 + 1
  CHECK(line_columns("ab\tc", rules(80, 4)) == 5); // 2 -> tabstop 4, + 1
  CHECK(line_columns("ab\tc", rules(80, 8)) == 9); // 2 -> tabstop 8, + 1
}

TEST_CASE("byte_at_column and column_at_byte walk the display-column model") {
  // Plain ASCII: one boundary per column; past-EOL is nullopt.
  CHECK(byte_at_column("abc", 0, 4) == 0);
  CHECK(byte_at_column("abc", 2, 4) == 2);
  CHECK(byte_at_column("abc", 3, 4) == 3); // the EOL boundary
  CHECK_FALSE(byte_at_column("abc", 4, 4).has_value());
  CHECK(column_at_byte("abc", 0, 4) == 0);
  CHECK(column_at_byte("abc", 3, 4) == 3);

  // Tabs expand from their starting column; a column inside a tab's run
  // snaps left to the tab's start byte.
  CHECK(column_at_byte("\tab", 0, 4) == 0);
  CHECK(column_at_byte("\tab", 1, 4) == 4);
  CHECK(byte_at_column("\tab", 2, 4) == 0); // inside the run: the tab byte
  CHECK(byte_at_column("\tab", 4, 4) == 1); // the boundary after the tab
  CHECK(byte_at_column("\tab", 5, 4) == 2); // 'b'
  CHECK(byte_at_column("\tab", 6, 4) == 3); // the EOL boundary
  CHECK_FALSE(byte_at_column("\tab", 7, 4).has_value());

  // Wide (CJK) glyph counts two columns; a column or byte inside a glyph
  // snaps/measures the glyph's start.
  const std::string cjk = "日本";        // 3 bytes + 2 columns each
  CHECK(column_at_byte(cjk, 1, 4) == 0); // inside 日: its start column
  CHECK(column_at_byte(cjk, 3, 4) == 2); // 本's start column
  CHECK(byte_at_column(cjk, 2, 4) == 3); // the boundary between the glyphs
  CHECK(byte_at_column(cjk, 3, 4) == 3); // inside 本: snap left onto it
  CHECK_FALSE(byte_at_column(cjk, 5, 4).has_value());

  // Round trip over every byte: byte_at_column(t, column_at_byte(b)) is
  // the leftmost code-point boundary carrying that column (the snap-left
  // rule). The combining mark sits mid-line so the EOL boundary keeps a
  // unique column: a zero-width code point shares its column with its
  // neighbours, and a line ending on one would collapse onto it.
  const std::string mixed = "a\t日b\u0301x"; // tab, CJK, combining mark
  for (std::size_t b = 0; b <= mixed.size(); ++b) {
    CAPTURE(b);
    const std::uint32_t col = column_at_byte(mixed, b, 4);
    const auto back = byte_at_column(mixed, col, 4);
    REQUIRE(back.has_value());
    // Snap-left: the boundary returned carries the SAME column as `b` —
    // the leftmost boundary of that column. Zero-width code points share
    // their column with the neighbours, so byte identity would over-claim.
    CHECK(column_at_byte(mixed, *back, 4) == col);
  }
}

TEST_CASE("wrap line degenerates to one segment") {
  CHECK(starts("", rules(10)) == std::vector<std::uint32_t>{0});
  CHECK(starts("short", rules(10)) == std::vector<std::uint32_t>{0});
  Wrap_rules off = rules(10);
  off.enabled = false;
  CHECK(starts("a very long line", off) == std::vector<std::uint32_t>{0});
  CHECK(starts("a very long line", rules(0)) == std::vector<std::uint32_t>{0});
}

TEST_CASE("wrap prefers a late whitespace and hard-breaks otherwise") {
  // The space sits past 3/4 of the row: break there, keeping it at the end
  // of the first row.
  CHECK(starts("aaaaaa bbbbb", rules(8)) == std::vector<std::uint32_t>{0, 7});
  // The space is at column 5 of an 8-column row: too early, hard break.
  CHECK(starts("hello world", rules(5)) == std::vector<std::uint32_t>{0, 6});
  // Plain long word: hard breaks every row.
  CHECK(starts("aaaaaaaaaa", rules(4)) == std::vector<std::uint32_t>{0, 4, 8});
}

TEST_CASE("wrap keeps zero-width code points with their base") {
  // "e" + combining acute is two code points but one column.
  const std::string text = "ééée";
  const auto wrapped = starts(text, rules(2));
  // Two visible columns per row; the combining mark never starts a row.
  REQUIRE(wrapped.size() == 2);
  CHECK(wrapped[0] == 0);
  CHECK(wrapped[1] == std::string("éé").size());
}

TEST_CASE("wrap counts CJK characters as two columns") {
  const std::string text = "日本語です"; // 5 chars, 10 columns, 15 bytes
  CHECK(starts(text, rules(4)) == std::vector<std::uint32_t>{0, 6, 12});
}

TEST_CASE("wrap honours the byte and segment budgets") {
  Wrap_rules capped = rules(4);
  capped.max_bytes = 10;
  const auto wrapped = starts(std::string(20, 'a'), capped);
  CHECK(wrapped == std::vector<std::uint32_t>{0, 4, 8});

  Wrap_rules narrow = rules(1);
  narrow.max_segments = 3;
  const auto limited = starts(std::string(10, 'a'), narrow);
  CHECK(limited.size() == 3);
  CHECK(limited == std::vector<std::uint32_t>{0, 1, 2});
}

TEST_CASE("display map fills visual rows across document lines") {
  Document doc;
  doc.set_text("abcdefghij\nklm");
  otter::editor::Viewport viewport(doc);
  Display_map map(viewport);
  map.set_rules(rules(4));

  std::vector<otter::editor::Visual_row> rows;
  map.fill(4, rows);
  REQUIRE(rows.size() == 4);
  CHECK(rows[0].line == 0);
  CHECK(rows[0].segment == 0);
  CHECK(rows[0].byte_begin == 0);
  CHECK(rows[0].byte_end == 4);
  CHECK(rows[2].segment == 2);
  CHECK(rows[2].byte_begin == 8);
  CHECK(rows[3].line == 1);
  CHECK(rows[3].segment == 0);
  CHECK(rows[3].continuation() == false);

  // A short document stops at EOF.
  map.fill(10, rows);
  CHECK(rows.size() == 4);
}

TEST_CASE("display map maps bytes to segments and back") {
  Document doc;
  doc.set_text("abcdefghij\nklm");
  otter::editor::Viewport viewport(doc);
  Display_map map(viewport);
  map.set_rules(rules(4));

  CHECK(map.segment_of(0, 0).value() == 0);
  CHECK(map.segment_of(0, 3).value() == 0);
  CHECK(map.segment_of(0, 4).value() == 1);
  CHECK(map.segment_of(0, 9).value() == 2);
  CHECK_FALSE(map.segment_of(5, 0).has_value());
  REQUIRE(map.wrap_starts(0).size() == 3);
  CHECK(map.wrap_starts(0)[2] == 8);
}

TEST_CASE("T5: wrapped multibyte line maps the caret byte after edits above") {
  // Line 1: ten wide chars (3 bytes, 2 columns each). rules(8) wraps it
  // into 3 segments of 4 chars (byte breaks 0/12/24). After an edit ABOVE
  // shifts line 1's absolute bytes, the relative segment map is identical
  // and the caret's in-line position re-derives from the stored byte.
  Document doc;
  doc.set_text("xx\nあいうえおかきくけこ\nyy");
  otter::editor::Viewport viewport(doc);
  Display_map map(viewport);
  map.set_rules(rules(8));
  REQUIRE(map.wrap_starts(1) == std::vector<std::uint32_t>{0, 12, 24});
  CHECK(map.segment_of(1, 0).value() == 0);
  CHECK(map.segment_of(1, 11).value() == 0);
  CHECK(map.segment_of(1, 12).value() == 1);
  CHECK(map.segment_of(1, 23).value() == 1);
  CHECK(map.segment_of(1, 24).value() == 2);
  CHECK(map.segment_of(1, 29).value() == 2);
  // the caret at the line's end (segment 2) keeps its row on screen: with
  // 2 visible rows the window covers segments 1..2
  map.set_rows(2);
  map.ensure_caret_visible(1, 29);
  CHECK(map.anchor().line == 1);
  CHECK(map.anchor().segment == 1);
  // an edit above (line 0 grows by 2 bytes) shifts line 1's bytes; after
  // the change fan-out the relative map is byte-identical
  otter::document::Change change{};
  doc.set_change_listener([&](const Change &c) { change = c; });
  doc.insert(2, "ZZ");
  viewport.on_change(change);
  map.on_document_change(change);
  CHECK(map.wrap_starts(1) == std::vector<std::uint32_t>{0, 12, 24});
  CHECK(map.segment_of(1, 0).value() == 0);
  CHECK(map.segment_of(1, 24).value() == 2);
  CHECK(map.segment_of(1, 26).value() == 2);
  map.ensure_caret_visible(1, 26); // the caret byte's new in-line position
  CHECK(map.anchor().line == 1);
  CHECK(map.anchor().segment == 1);
}

TEST_CASE("display map scrolls by visual rows, not document lines") {
  Document doc;
  doc.set_text("abcdefghij\nklm");
  otter::editor::Viewport viewport(doc);
  Display_map map(viewport);
  map.set_rules(rules(4));

  map.scroll_rows(3);
  CHECK(map.anchor().line == 1);
  CHECK(map.anchor().segment == 0);
  map.scroll_rows(-1);
  CHECK(map.anchor().line == 0);
  CHECK(map.anchor().segment == 2);
  map.scroll_rows(100); // clamps at the last row
  CHECK(map.anchor().line == 1);
  CHECK(map.anchor().segment == 0);
}

TEST_CASE("display map keeps the anchor byte across a re-wrap") {
  Document doc;
  doc.set_text("aaaaaaaaaaaaaaaaaaaa\nbbb");
  otter::editor::Viewport viewport(doc);
  Display_map map(viewport);
  map.set_rules(rules(10));
  map.set_anchor(0, 1); // byte 10

  map.set_rules(rules(5)); // byte 10 is now segment 2
  CHECK(map.anchor().line == 0);
  CHECK(map.anchor().segment == 2);
  CHECK(map.wrap_starts(0)[map.anchor().segment] == 10);
}

TEST_CASE("display map follows the caret into the window") {
  Document doc;
  doc.set_text("abcdefghijklmnopqrst\nxyz");
  otter::editor::Viewport viewport(doc);
  Display_map map(viewport);
  map.set_rules(rules(4));
  map.set_rows(2);

  map.ensure_caret_visible(0, 12);  // segment 3
  CHECK(map.anchor().segment == 2); // window covers segments 2..3

  map.ensure_caret_visible(0, 0); // back to the top
  CHECK(map.anchor().segment == 0);

  // Moving to the next document line keeps one row of context above: the
  // caret sits on the window's last row, not alone at the top.
  map.ensure_caret_visible(1, 0);
  CHECK(map.anchor().line == 0);
  CHECK(map.anchor().segment == 4);
}

TEST_CASE("nowrap exposes a horizontal offset") {
  Document doc;
  doc.set_text("abcdefghij");
  otter::editor::Viewport viewport(doc);
  Display_map map(viewport);
  Wrap_rules off = rules(4);
  off.enabled = false;
  map.set_rules(off);

  CHECK(map.wrap_starts(0).size() == 1);
  map.scroll_columns(3);
  CHECK(map.left_column() == 3);
  map.scroll_columns(-10);
  CHECK(map.left_column() == 0);
  map.scroll_columns_to(7);
  CHECK(map.left_column() == 7);
  // Wrapping clears the offset and makes column scrolling inert.
  map.set_rules(rules(4));
  CHECK(map.left_column() == 0);
  map.scroll_columns(5);
  CHECK(map.left_column() == 0);
}

TEST_CASE("a documented edit invalidates the wrap cache from its line") {
  Document doc;
  doc.set_text("abcdefghij\nklm");
  otter::editor::Viewport viewport(doc);
  Display_map map(viewport);
  map.set_rules(rules(4));
  REQUIRE(map.wrap_starts(0).size() == 3);

  doc.set_text("ab\nklm");
  otter::document::Change change;
  change.first_line = 0;
  viewport.on_change(change); // the App wires both caches on every edit
  map.on_document_change(change);
  CHECK(map.wrap_starts(0).size() == 1);
  CHECK(map.anchor().line == 0);
}

TEST_CASE(
    "viewport caches next-line starts and recovers after a boundary edit") {
  Document doc;
  doc.set_text("alpha\nbeta\ngamma\n");
  otter::editor::Viewport viewport(doc);
  // Sequential fetches: line 0 records line 1's start, which line 1 then
  // reuses instead of walking the rope again.
  CHECK(viewport.line_offset(0) == 0);
  CHECK(viewport.line_text(0) == "alpha");
  CHECK(viewport.line_offset(1) == 6);
  CHECK(viewport.line_text(1) == "beta");
  CHECK(viewport.line_offset(2) == 11);
  CHECK(viewport.line_text(2) == "gamma");

  Change change{};
  doc.set_change_listener([&](const Change &c) { change = c; });
  doc.insert(6, "XX\n"); // start of line 1: alpha | XX | beta | gamma
  REQUIRE(change.first_line == 1);
  viewport.on_change(change);

  // The edit sits at line 1's start, so line 0's cached next_start (also
  // line 1's start, byte 6) stays valid; the invalidated tail refetches its
  // text and offsets through the recorded next-line starts.
  CHECK(viewport.line_offset(0) == 0);
  CHECK(viewport.line_text(0) == "alpha");
  CHECK(viewport.line_offset(1) == 6);
  CHECK(viewport.line_text(1) == "XX");
  CHECK(viewport.line_offset(2) == 9);
  CHECK(viewport.line_text(2) == "beta");
  CHECK(viewport.line_offset(3) == 14);
  CHECK(viewport.line_text(3) == "gamma");
}

TEST_CASE("expand_whitespace: tabs become blanks up to their stop") {
  using otter::editor::expand_whitespace;
  using otter::editor::Whitespace_markers;
  const Whitespace_markers off;

  const auto row = expand_whitespace("a\tb", true, 0, 4, off);
  CHECK(row.text == "a   b");
  CHECK(row.body == row.text.size()); // no eol marker when off
  REQUIRE(row.lookup.size() == 4);
  CHECK(row.lookup[0] == 0);
  CHECK(row.lookup[1] == 1);
  CHECK(row.lookup[2] == 4); // after the 3-cell tab run
  CHECK(row.lookup[3] == 5);

  // The stop depends on the column the row starts at (horizontal scroll).
  CHECK(expand_whitespace("\tx", true, 2, 4, off).text == "  x");
  // A tab at a stop boundary gets the full width.
  CHECK(expand_whitespace("\tx", true, 0, 4, off).text == "    x");

  // Multi-byte text keeps its columns: e-acute is one column.
  const auto wide = expand_whitespace("\xC3\xA9\t", true, 0, 4, off);
  CHECK(wide.text == "\xC3\xA9   ");
  CHECK(wide.lookup[2] == 2);
  CHECK(wide.lookup[3] == 5);
}

TEST_CASE("expand_whitespace: listchars markers") {
  using otter::editor::expand_whitespace;
  using otter::editor::Whitespace_markers;
  Whitespace_markers markers;
  markers.tab = "\xE2\x86\x92"; // →
  markers.trail = "\xC2\xB7";   // ·
  markers.eol = "$";
  markers.space = ".";

  // "a" + space(.) + tab(→ + 1 blank to col 4) + "b" + two trailing ·
  const auto row = expand_whitespace("a \tb  ", true, 0, 4, markers);
  CHECK(row.text == "a.\xE2\x86\x92 b\xC2\xB7\xC2\xB7$");
  // The eol marker is outside the lookup map (the caret stays on the text).
  CHECK(row.lookup[6] == row.body);
  CHECK(row.body + 1 == row.text.size());

  // A wrapped row without the line end has no trail/eol marker.
  const auto mid = expand_whitespace("a  ", false, 0, 4, markers);
  CHECK(mid.text == "a..");
  CHECK(mid.body == mid.text.size());

  // trail alone still applies to the final spaces of the line.
  Whitespace_markers trail_only;
  trail_only.trail = "\xC2\xB7";
  CHECK(expand_whitespace("a  ", true, 0, 4, trail_only).text ==
        "a\xC2\xB7\xC2\xB7");
}

TEST_CASE("two viewports over one document scroll independently") {
  Document doc;
  doc.set_text("a\nb\nc\nd\ne\nf\ng\nh\n");
  otter::editor::Viewport first(doc);
  otter::editor::Viewport second(doc);
  first.set_geometry(3);
  second.set_geometry(2);
  CHECK(first.first_line() == 0);
  CHECK(second.first_line() == 0);

  first.set_first_line(4);
  CHECK(first.first_line() == 4);
  CHECK(second.first_line() == 0); // the other window never moved

  second.ensure_cursor_visible(7);
  CHECK(second.first_line() == 6); // 7 - (2 - 1)
  CHECK(first.first_line() == 4);
  CHECK(first.line_text(1) == "b");
  CHECK(second.line_text(1) == "b");
}

TEST_CASE("viewport rebind drops the old document's cache") {
  Document old_doc;
  old_doc.set_text("old-a\nold-b\n");
  Document new_doc;
  new_doc.set_text("new-a\nnew-b\nnew-c\n");

  otter::editor::Viewport view(old_doc);
  CHECK(view.line_text(0) == "old-a");
  view.set_first_line(1);

  view.rebind(new_doc);
  CHECK(view.first_line() == 0);
  CHECK(view.line_text(0) == "new-a");
  CHECK(view.line_text(2) == "new-c");
}

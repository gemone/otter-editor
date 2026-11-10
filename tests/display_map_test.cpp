// Soft-wrap engine and the display map: pure column-model rules, the
// anchor/scroll behaviour, and the byte<->segment mapping. No window, no
// font, no SDL.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "document/document.h"
#include "editor/display_map.h"
#include "editor/viewport.h"
#include "editor/wrap.h"

#include <string>
#include <vector>

using otter::document::Document;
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

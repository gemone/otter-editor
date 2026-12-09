// Editor layer tests: Cursor movement semantics, editing actions, and a
// randomized differential test. The shadow is a std::string plus a byte
// cursor — every action is applied to both and the full content plus the
// cursor position (line, char col, byte offset) must agree.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "document/document.h"
#include "editor/editor.h"
#include "editor/viewport.h"
#include "env_helper.h"
#include "history/sha256.h"
#include "mapped_blob.h"
#include "string_shadow.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using otter::document::Document;
using otter::editor::Cursor;
using otter::editor::Editor;
using otter::editor::Key_action;

namespace {

// Full-state comparison against the shadow. Snapshot the content before
// handing it to doctest so failures report actual runtime state.
void compare(Editor &editor, const std::string &s, std::size_t cb) {
  Document &doc = editor.document();
  const std::string got = doc.text_in_range(0, doc.byte_length());
  CHECK_MESSAGE(got == s, "content got=[", got, "] want=[", s, "]");
  if (got != s)
    return;
  const Cursor &cur = editor.cursor();
  CHECK(cur.line(doc) == shadow::line_of(s, cb));
  CHECK(cur.char_col(doc) == shadow::col_of(s, cb));
  CHECK(cur.byte() == cb);
}

} // namespace

namespace {
// Progressive undo/redo drains like the App: one idle tick at a time.
void drain_history(Editor &editor) {
  while (editor.history_replay_active())
    editor.advance_history_replay();
}
} // namespace

TEST_CASE("editor starts empty") {
  Document doc;
  Editor editor(doc);
  CHECK(editor.cursor().line(doc) == 0);
  CHECK(editor.cursor().char_col(doc) == 0);
  CHECK(doc.line_count() == 1);
  CHECK(doc.byte_length() == 0);
}

TEST_CASE("text input advances the cursor by characters") {
  Document doc;
  Editor editor(doc);
  CHECK(editor.on_text_input("hello"));
  compare(editor, "hello", 5);

  CHECK(editor.on_text_input("中")); // 3 bytes, 1 char
  compare(editor, "hello中", 8);
  CHECK(editor.document().line_at(0) == "hello中");
  CHECK(editor.cursor().char_col(doc) == 6);
  CHECK(editor.cursor().byte() == 8);

  CHECK_FALSE(editor.on_text_input("")); // empty input is a no-op
}

TEST_CASE("mid line insert") {
  Document doc;
  Editor editor(doc);
  editor.on_text_input("hello world");
  editor.on_key_action(Key_action::home);
  for (int i = 0; i < 5; ++i)
    editor.on_key_action(Key_action::right);
  compare(editor, "hello world", 5);

  editor.on_text_input("XX");
  compare(editor, "helloXX world", 7);
}

TEST_CASE("byte offsets with multibyte line") {
  Document doc;
  Editor editor(doc);
  editor.on_text_input("你好吗");
  compare(editor, "你好吗", 9);

  editor.on_key_action(Key_action::left); // (0,2) -> byte 6
  editor.on_key_action(Key_action::left); // (0,1) -> byte 3
  compare(editor, "你好吗", 3);
  CHECK(editor.cursor().byte() == 3);

  editor.on_key_action(Key_action::backspace); // remove 你
  compare(editor, "好吗", 0);
}

TEST_CASE("emoji move and delete as single characters") {
  Document doc;
  Editor editor(doc);
  editor.on_text_input("a😀b🚀"); // 10 bytes, 4 chars
  CHECK(doc.byte_length() == 10);
  CHECK(doc.char_length() == 4);
  CHECK(editor.cursor().char_col(doc) == 4);
  CHECK(editor.cursor().byte() == 10);

  CHECK(editor.on_key_action(Key_action::left)); // before 🚀 (byte 6)
  CHECK(editor.cursor().byte() == 6);
  CHECK(editor.on_key_action(Key_action::left)); // before b (byte 5)
  CHECK(editor.cursor().byte() == 5);
  CHECK(editor.on_key_action(Key_action::right)); // after b (byte 6)

  CHECK(editor.on_key_action(Key_action::backspace)); // deletes b
  CHECK(doc.text_in_range(0, doc.byte_length()) == "a😀🚀");
  CHECK(editor.cursor().byte() == 5);

  // backspace at the 🚀 start removes the whole 4-byte character
  CHECK(editor.on_key_action(Key_action::backspace));
  CHECK(doc.text_in_range(0, doc.byte_length()) == "a🚀");
  CHECK(editor.cursor().byte() == 1);
  CHECK(editor.cursor().char_col(doc) == 1);
  CHECK(editor.undo());
  drain_history(editor);
  CHECK(doc.text_in_range(0, doc.byte_length()) == "a😀🚀");
}

TEST_CASE("enter splits, backspace joins") {
  Document doc;
  Editor editor(doc);
  editor.on_text_input("ab");
  editor.on_key_action(Key_action::enter);
  compare(editor, "ab\n", 3);
  CHECK(editor.document().line_count() == 2);
  CHECK(editor.cursor().line(doc) == 1);
  CHECK(editor.cursor().char_col(doc) == 0);

  editor.on_text_input("cd");
  compare(editor, "ab\ncd", 5);

  // backspace at line start joins with the previous line, cursor at junction
  editor.on_key_action(Key_action::home);
  editor.on_key_action(Key_action::backspace);
  compare(editor, "abcd", 2);
  CHECK(editor.document().line_count() == 1);

  // backspace mid line removes the character before the cursor ('b')
  editor.on_key_action(Key_action::backspace);
  compare(editor, "acd", 1);

  // backspace at document start is a no-op
  editor.on_key_action(Key_action::home);
  editor.on_key_action(Key_action::backspace);
  compare(editor, "acd", 0);
}

TEST_CASE("del removes under cursor or joins next line") {
  Document doc;
  Editor editor(doc);
  editor.on_text_input("abcd");
  editor.on_key_action(Key_action::home);
  editor.on_key_action(Key_action::del);
  compare(editor, "bcd", 0);

  // append at the end
  editor.on_key_action(Key_action::end);
  editor.on_text_input("efg"); // "bcdefg", cursor at (0,6)
  compare(editor, "bcdefg", 6);

  // del at end of line joins the next line, cursor stays at the junction
  editor.on_key_action(Key_action::enter); // "bcdefg\n", cursor (1,0)
  editor.on_text_input("h");
  editor.on_key_action(Key_action::home); // (1,0)
  editor.on_key_action(Key_action::up);   // (0,0)
  editor.on_key_action(Key_action::end);  // (0,6) end of first line
  compare(editor, "bcdefg\nh", 6);
  editor.on_key_action(Key_action::del);
  compare(editor, "bcdefgh", 6);
  CHECK(editor.document().line_count() == 1);

  // cursor sits before 'h': del removes it
  editor.on_key_action(Key_action::del);
  compare(editor, "bcdefg", 6);

  // del at document end is a no-op
  editor.on_key_action(Key_action::end);
  editor.on_key_action(Key_action::del);
  compare(editor, "bcdefg", 6);
}

TEST_CASE("movement wraps and clamps") {
  Document doc;
  Editor editor(doc);
  editor.on_text_input("0123456789"); // long first line
  editor.on_key_action(Key_action::enter);
  editor.on_text_input("ab"); // short second line, cursor at (1,2)
  compare(editor, "0123456789\nab", 13);

  // right at document end is a no-op
  editor.on_key_action(Key_action::right);
  compare(editor, "0123456789\nab", 13);

  // left walks back, then wraps to the end of the previous line
  editor.on_key_action(Key_action::left); // (1,1)
  editor.on_key_action(Key_action::left); // (1,0)
  compare(editor, "0123456789\nab", 11);
  editor.on_key_action(Key_action::left); // wrap -> (0,10)
  compare(editor, "0123456789\nab", 10);

  // up at first line is a no-op
  editor.on_key_action(Key_action::up);
  compare(editor, "0123456789\nab", 10);

  // down caps the column at the shorter line's end: (0,10) -> (1,2)
  editor.on_key_action(Key_action::down);
  compare(editor, "0123456789\nab", 13);

  // up restores the remembered column: (1,2) -> (0,10)
  editor.on_key_action(Key_action::up);
  compare(editor, "0123456789\nab", 10);

  // the short line still clamps: (0,10) -> (1,2)
  editor.on_key_action(Key_action::down);
  compare(editor, "0123456789\nab", 13);

  // home/end
  editor.on_key_action(Key_action::home);
  compare(editor, "0123456789\nab", 11);
  editor.on_key_action(Key_action::end);
  compare(editor, "0123456789\nab", 13);
}

TEST_CASE("vertical moves remember the wanted column") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "abcdef\nx\nabcdef"); // line 1 is one char wide
  editor.on_click(3);                 // (0,3)

  editor.on_key_action(Key_action::down); // clamps to (1,1), remembers 3
  compare(editor, "abcdef\nx\nabcdef", 8);
  editor.on_key_action(Key_action::down); // (2,3) — the memory survives
  compare(editor, "abcdef\nx\nabcdef", 12);
  editor.on_key_action(Key_action::up); // (1,1)
  compare(editor, "abcdef\nx\nabcdef", 8);
  editor.on_key_action(Key_action::up); // (0,3) restored
  compare(editor, "abcdef\nx\nabcdef", 3);

  // a horizontal move forgets the wanted column
  editor.on_key_action(Key_action::right); // (0,4)
  compare(editor, "abcdef\nx\nabcdef", 4);
  editor.on_key_action(Key_action::down);
  editor.on_key_action(Key_action::down); // (2,4)
  compare(editor, "abcdef\nx\nabcdef", 13);
  editor.on_key_action(Key_action::up);
  editor.on_key_action(Key_action::up); // (0,4), not 3
  compare(editor, "abcdef\nx\nabcdef", 4);
}

TEST_CASE("enter copies the previous line's indentation by default") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "    alpha\nbeta\n");
  editor.on_click(14); // end of "beta" (line 1); line 0 carries 4 blanks
  editor.on_key_action(Key_action::enter);
  compare(editor, "    alpha\nbeta\n    \n", 19); // "\n" + 4 copied blanks
  editor.on_text_input("gamma");
  compare(editor, "    alpha\nbeta\n    gamma\n", 24);
}

TEST_CASE("enter on line 0 and after a blank line indents by zero") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "    alpha\n\nbeta\n");
  editor.on_click(0); // line 0: no previous line
  editor.on_key_action(Key_action::enter);
  compare(editor, "\n    alpha\n\nbeta\n", 1); // nothing to copy: 0 columns

  editor.on_click(16); // end of "beta": the line above is empty
  editor.on_key_action(Key_action::enter);
  compare(editor, "\n    alpha\n\nbeta\n\n", 17);
}

TEST_CASE("the indent provider answers enter and tab") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "  two\n        eight");
  editor.set_indent_provider([](std::size_t, std::size_t) { return 3; });
  editor.on_click(8); // inside line 1's blanks
  editor.on_key_action(Key_action::tab);
  // the provider's 3 columns replace the 8-blank run
  compare(editor, "  two\n   eight", 9);

  editor.on_click(5); // end of "  two"
  editor.on_key_action(Key_action::enter);
  // "\n" + the provider's 3 blanks, one text input, caret after them
  compare(editor, "  two\n   \n   eight", 9);

  // a negative answer = no opinion: the built-in default applies (line 0
  // has no previous line, so the trim goes to 0)
  editor.set_indent_provider([](std::size_t, std::size_t) { return -1; });
  editor.on_click(2); // inside line 0's two blanks
  editor.on_key_action(Key_action::tab);
  compare(editor, "two\n   \n   eight", 0);
}

TEST_CASE("set_line_indent pads and trims as one undo step") {
  Document doc;
  Editor editor(doc);
  editor.on_text_input("x\n        deep\n  ok\n"); // the seeding burst
  editor.end_typing_run();

  // pad an empty leading run (the caret at the line start follows it)
  editor.on_click(2); // line 1 start, caret byte 2 inside the 8 blanks
  CHECK(editor.set_line_indent(1, 12));
  compare(editor, "x\n            deep\n  ok\n", 14);

  // trim: 12 blanks -> 2; the caret stays past the run, shifted by -10
  CHECK(editor.set_line_indent(1, 2));
  compare(editor, "x\n  deep\n  ok\n", 4);

  // a caret inside the trimmed run lands after the new blanks
  editor.on_click(3); // inside "  deep"'s blanks (bytes 2..4)
  CHECK(editor.set_line_indent(1, 5));
  compare(editor, "x\n     deep\n  ok\n", 7);

  // already at the target: a no-op (no edit, no undo step)
  CHECK_FALSE(editor.set_line_indent(1, 5));
  compare(editor, "x\n     deep\n  ok\n", 7);

  // unknown line / negative columns: no-op
  CHECK_FALSE(editor.set_line_indent(9, 2));
  CHECK_FALSE(editor.set_line_indent(1, -1));
  compare(editor, "x\n     deep\n  ok\n", 7);

  // undo walks the changes back one step at a time, caret following
  REQUIRE(editor.undo());
  compare(editor, "x\n  deep\n  ok\n", 3);
  REQUIRE(editor.undo());
  compare(editor, "x\n            deep\n  ok\n", 14);
  REQUIRE(editor.undo());
  compare(editor, "x\n        deep\n  ok\n", 2);
  REQUIRE(editor.undo()); // the seeding burst is the last step
  compare(editor, "", 0);
  CHECK_FALSE(editor.undo());
}

TEST_CASE("apply_replacements batches rows in one undo group") {
  Document doc;
  Editor editor(doc);
  editor.on_text_input("alpha beta gamma delta"); // the seeding burst
  editor.end_typing_run();
  editor.on_click(17); // caret inside "delta"

  std::vector<otter::editor::Text_replacement> rows;
  rows.push_back({0, 5, "ALPHA"});
  rows.push_back({11, 16, "GAMMA"});
  REQUIRE(editor.apply_replacements(std::move(rows), "format-before-save"));
  compare(editor, "ALPHA beta GAMMA delta", 17); // caret landed at GAMMA's end

  // one undo step restores the original bytes and the caret
  REQUIRE(editor.undo());
  compare(editor, "alpha beta gamma delta", 17);
  REQUIRE(editor.redo());
  compare(editor, "ALPHA beta GAMMA delta", 17);

  // an out-of-bounds row drops the whole batch
  rows.clear();
  rows.push_back({0, 5, "x"});
  rows.push_back({100, 200, "y"});
  CHECK_FALSE(editor.apply_replacements(std::move(rows), "format-before-save"));
  compare(editor, "ALPHA beta GAMMA delta", 17);
  // an overlapping batch drops too
  rows.clear();
  rows.push_back({0, 8, "x"});
  rows.push_back({5, 10, "y"});
  CHECK_FALSE(editor.apply_replacements(std::move(rows), "format-before-save"));
  compare(editor, "ALPHA beta GAMMA delta", 17);
}

TEST_CASE("click places the caret at a byte offset") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "alpha\n第二行\nxyz");

  editor.on_click(0); // start of line 0
  compare(editor, "alpha\n第二行\nxyz", 0);
  editor.on_click(2); // mid "alpha"
  compare(editor, "alpha\n第二行\nxyz", 2);
  editor.on_click(6); // start of 第二行
  compare(editor, "alpha\n第二行\nxyz", 6);
  editor.on_click(9); // start of 二 (CJK lead byte)
  compare(editor, "alpha\n第二行\nxyz", 9);
  editor.on_click(15); // at the '\n': end of 第二行
  compare(editor, "alpha\n第二行\nxyz", 15);
  editor.on_click(doc.byte_length()); // document end
  compare(editor, "alpha\n第二行\nxyz", 19);
}

TEST_CASE("selection: shift arrows and clicks extend, plain collapse") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "alpha\nbeta\ngamma");

  editor.on_click(8); // (1,2)
  CHECK_FALSE(editor.has_selection());
  editor.on_key_action(Key_action::down, /*extend=*/true); // caret -> (2,2)
  CHECK(editor.has_selection());
  CHECK(editor.selection_range().first == 8);   // (1,2)
  CHECK(editor.selection_range().second == 13); // (2,2)

  editor.on_key_action(Key_action::down); // plain move collapses
  CHECK_FALSE(editor.has_selection());

  // shift+click extends from the anchor set by the plain click
  editor.on_click(0);
  editor.on_click(13, /*extend=*/true);
  CHECK(editor.selection_range().first == 0);
  CHECK(editor.selection_range().second == 13);
  // extending back INSIDE the selection only moves the caret
  editor.on_click(8, /*extend=*/true);
  CHECK(editor.selection_range().first == 0);
  CHECK(editor.selection_range().second == 8);
}

TEST_CASE("selection: edits replace or delete the range") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "alpha\n第二行\nxyz");

  // typing replaces the selection (byte 9 = start of 二; a mid-character
  // byte would snap to the character start by design)
  editor.on_click(0);
  editor.on_click(9, /*extend=*/true); // [0,9) = "alpha\n第"
  editor.on_text_input("X");
  compare(editor, "X二行\nxyz", 1);
  CHECK_FALSE(editor.has_selection());

  // backspace deletes the whole range in one stroke
  editor.on_click(0);
  editor.on_click(doc.byte_length(), /*extend=*/true);
  editor.on_key_action(Key_action::backspace);
  CHECK(doc.byte_length() == 0);
  compare(editor, "", 0);

  // del and enter behave the same on a selection
  doc.insert(0, "abc");
  editor.on_click(0);
  editor.on_click(2, /*extend=*/true); // [0,2)
  editor.on_key_action(Key_action::del);
  compare(editor, "c", 0);
  editor.on_click(0);
  editor.on_click(1, /*extend=*/true); // the whole one-char doc
  editor.on_key_action(Key_action::enter);
  compare(editor, "\n", 1); // selection replaced by the newline
}

TEST_CASE("selection: double click picks word runs") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "foo bar_baz  第二行!!!");

  editor.on_double_click(1); // inside "foo"
  CHECK(editor.selection_range().first == 0);
  CHECK(editor.selection_range().second == 3);
  editor.on_double_click(3); // the single space
  CHECK(editor.selection_range().first == 3);
  CHECK(editor.selection_range().second == 4);
  editor.on_double_click(5); // inside "bar_baz" (underscore is a word char)
  CHECK(editor.selection_range().first == 4);
  CHECK(editor.selection_range().second == 11);
  editor.on_double_click(12); // inside the double space
  CHECK(editor.selection_range().first == 11);
  CHECK(editor.selection_range().second == 13);
  editor.on_double_click(15); // inside 第二行 (one wide run)
  CHECK(editor.selection_range().first == 13);
  CHECK(editor.selection_range().second == 22);
  editor.on_double_click(23); // inside "!!!"
  CHECK(editor.selection_range().first == 22);
  CHECK(editor.selection_range().second == 25);
}

TEST_CASE("selection: double click and word expand at EOF after a newline") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "abc\n");

  // The empty last line is not a word: a plain caret, not the previous
  // line's "abc" (the old byte clamp landed on the '\n').
  CHECK(editor.on_double_click(doc.byte_length()));
  CHECK(editor.selection_range() == std::pair<std::size_t, std::size_t>(4, 4));
  CHECK_FALSE(editor.has_selection());

  // Expanding to the word under the caret must not jump back either.
  CHECK_FALSE(editor.select_word_next());
  CHECK(editor.selection_range() == std::pair<std::size_t, std::size_t>(4, 4));
}

TEST_CASE("selection: triple click grabs the whole line") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "alpha\nbeta\nomega");

  editor.on_triple_click(7); // 'e' on line 1
  CHECK(editor.selection_range().first == 6);
  CHECK(editor.selection_range().second == 11); // includes the '\n'
  editor.on_key_action(Key_action::backspace);
  compare(editor, "alpha\nomega", 6);

  // the last line has no trailing '\n': its selection ends at doc end
  editor.on_triple_click(doc.byte_length());
  CHECK(editor.selection_range().first == 6); // "omega" starts here
  CHECK(editor.selection_range().second == 11);
}

TEST_CASE("selection: a plain move after V drops the line rounding") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "one two\nthree\n");
  editor.select_line();
  CHECK(editor.selection_range() ==
        std::pair<std::size_t, std::size_t>(0, 8)); // whole line 0
  editor.on_key_action(Key_action::right);          // plain move collapses
  editor.on_key_action(Key_action::right, /*extend=*/true);
  CHECK(editor.selection_range() ==
        std::pair<std::size_t, std::size_t>(1, 2)); // charwise, not lines
}

TEST_CASE("selection: double click after V picks the word, not the line") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "alpha beta\n");
  editor.select_line();
  editor.on_double_click(7); // inside "beta"
  CHECK(editor.selection_range() == std::pair<std::size_t, std::size_t>(6, 10));
}

TEST_CASE("selection: reset drops everything") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "alpha\nbeta");
  editor.on_click(0);
  editor.on_click(6, /*extend=*/true);
  REQUIRE(editor.has_selection());
  editor.reset();
  CHECK_FALSE(editor.has_selection());
  compare(editor, "alpha\nbeta", 0);
}

TEST_CASE("state() snapshots cursor and document shape") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "alpha\n第二行\nxyz");
  editor.on_click(9); // (1,1)
  const otter::editor::Editor_state st = editor.state();
  CHECK(st.cursor_line == 1);
  CHECK(st.cursor_char_col == 1);
  CHECK(st.line_count == 3);
}

TEST_CASE("viewport caches lines and invalidates on edits") {
  using otter::editor::Viewport;
  otter::document::Document doc;
  doc.insert(0, "alpha\nbeta\ngamma");

  Viewport vp(doc);
  doc.set_change_listener(
      [&vp](const otter::document::Change &c) { vp.on_change(c); });

  CHECK(vp.line_text(1) == "beta");
  CHECK(vp.line_text(1) == "beta"); // cached
  CHECK(vp.line_offset(1) == 6);
  CHECK(vp.line_offset(1) == 6); // cached

  // edit line 1: lines >= 1 invalidate, line 0 stays cached
  doc.erase(6, 1); // "beta" -> "eta"
  CHECK(vp.line_text(0) == "alpha");
  CHECK(vp.line_offset(0) == 0);
  CHECK(vp.line_text(1) == "eta"); // refetched
  CHECK(vp.line_offset(1) == 6);

  // window re-center on far access
  CHECK(vp.line_text(0) == "alpha"); // still inside window
  vp.drop_all();
  CHECK(vp.line_text(2) == "gamma");
}

TEST_CASE("viewport edits never move the scroll position") {
  using otter::editor::Viewport;
  otter::document::Document doc;
  std::string text;
  for (int i = 0; i < 200; ++i)
    text += "line " + std::to_string(i) + "\n";
  doc.insert(0, text);

  Viewport vp(doc);
  vp.set_geometry(10);
  doc.set_change_listener(
      [&vp](const otter::document::Change &c) { vp.on_change(c); });

  // fetch deep lines so the cache window sits around line 150
  CHECK(vp.line_text(150) == "line 150");
  vp.scroll_by(140);
  REQUIRE(vp.first_line() == 140);

  // an edit far ABOVE the window invalidates the whole cache but must not
  // scroll anywhere
  doc.insert(5, "x");
  CHECK(vp.first_line() == 140);
  CHECK(vp.line_text(140) == "line 140"); // refetched, still correct

  // a big shrink below the view clamps the scroll position
  const std::size_t tail_start = doc.byte_offset_of_line(60);
  doc.erase(tail_start, doc.byte_length() - tail_start);
  CHECK(vp.first_line() == 51); // 61 lines left - 10 rows
}

TEST_CASE("viewport scroll clamps and follows the cursor") {
  using otter::editor::Viewport;
  otter::document::Document doc;
  std::string text;
  for (int i = 0; i < 100; ++i)
    text += "line " + std::to_string(i) + "\n";
  doc.insert(0, text);

  Viewport vp(doc);
  vp.set_geometry(43);

  // 101 lines (trailing newline implies one more), 43 visible: max = 58
  vp.scroll_by(10);
  CHECK(vp.first_line() == 10);
  vp.scroll_by(100); // past the end clamps
  CHECK(vp.first_line() == 58);
  vp.scroll_by(-100); // before the start clamps
  CHECK(vp.first_line() == 0);

  // ensure_cursor_visible pulls the view only when the line is outside
  vp.scroll_by(20);
  vp.ensure_cursor_visible(0); // above: scroll up to it
  CHECK(vp.first_line() == 0);
  vp.scroll_by(10);
  vp.ensure_cursor_visible(30); // already inside [10, 52]: no move
  CHECK(vp.first_line() == 10);
  vp.ensure_cursor_visible(90); // below: first = 90+1-43
  CHECK(vp.first_line() == 48);

  // scrolling past the end still clamps
  vp.scroll_by(100);
  CHECK(vp.first_line() == 58);
}

TEST_CASE("a mapped giant line is capped for the viewport and word spans") {
  using otter::editor::Viewport;
  const std::string long_line(256 * 1024, 'a');
  otter::test::Mapped_blob blob =
      otter::test::make_blob("otter_giant_line.txt", long_line);
  Document doc;
  doc.open_mapped(blob.file, 16);
  REQUIRE(doc.streaming());

  Viewport vp(doc);
  CHECK(vp.line_offset(0) == 0);
  const std::string_view cached = vp.line_text(0);
  CHECK(cached.size() == Viewport::kLineTextCap);
  CHECK(cached == long_line.substr(0, Viewport::kLineTextCap));

  Editor editor(doc);
  // a click near the start lands on the exact byte
  CHECK(editor.on_click(123));
  CHECK(editor.cursor().byte() == 123);

  // a click at the far end of what the viewport exposes (the furthest a
  // real click inside a giant line can reach) stays within the cap
  CHECK(editor.on_click(vp.line_offset(0) + cached.size()));
  CHECK(editor.cursor().byte() <= Viewport::kLineTextCap);

  // a word span far past the cap materializes a bounded window only: both
  // endpoints stay within the cap distance of the clicked byte
  const std::size_t probe = 200 * 1024;
  CHECK(editor.on_double_click(probe));
  const auto [first, second] = editor.selection_range();
  CHECK(first <= probe);
  CHECK(second > probe);
  CHECK(probe - first <= Viewport::kLineTextCap);
  CHECK(second - probe <= Viewport::kLineTextCap);
}

TEST_CASE("undo: typing bursts merge, enter breaks groups") {
  Document doc;
  Editor editor(doc);
  editor.on_text_input("a");
  editor.on_text_input("b");
  editor.on_text_input("中");
  compare(editor, "ab中", 5);
  CHECK(editor.undo());
  drain_history(editor); // the whole burst is one step
  compare(editor, "", 0);
  CHECK_FALSE(editor.undo()); // nothing left
  CHECK(editor.redo());
  drain_history(editor);
  compare(editor, "ab中", 5);

  // enter is its own step: undo removes only the post-enter burst
  editor.on_key_action(Key_action::enter);
  editor.on_text_input("c");
  editor.on_text_input("d");
  compare(editor, "ab中\ncd", 8);
  CHECK(editor.undo());
  drain_history(editor);
  compare(editor, "ab中\n", 6);
  CHECK(editor.undo());
  drain_history(editor);
  compare(editor, "ab中", 5);
}

TEST_CASE("undo: an aged typing burst is still one undo step") {
  {
    Document doc;
    Editor editor(doc);
    editor.on_text_input("ab");
    editor.flush_idle_history(otter::history::now_ms() + 1000); // aged: seal
    editor.set_merge_window_ms(1'000'000); // keep record() from splitting
    editor.on_text_input("c");
    editor.on_text_input("d");
    compare(editor, "abcd", 4);
    CHECK(editor.undo());
    drain_history(editor); // the seal is durability, not an undo boundary
    compare(editor, "", 0);
    CHECK(editor.redo());
    drain_history(editor); // the same run comes back in one step
    compare(editor, "abcd", 4);
    CHECK_FALSE(editor.redo());
  }
  {
    Document doc;
    Editor editor(doc);
    editor.set_merge_window_ms(1'000'000);
    editor.on_text_input("x");
    editor.on_text_input("y");
    editor.flush_idle_history(); // not aged: the burst stays open
    editor.on_text_input("z");
    compare(editor, "xyz", 3);
    CHECK(editor.undo());
    drain_history(editor); // one step: the flush did not split it
    compare(editor, "", 0);
  }
  {
    Document doc;
    Editor editor(doc);
    editor.set_merge_window_ms(0); // whole-burst mode opts out
    editor.on_text_input("p");
    editor.on_text_input("q");
    editor.flush_idle_history(otter::history::now_ms() + 1'000'000);
    editor.on_text_input("r");
    compare(editor, "pqr", 3);
    CHECK(editor.undo());
    drain_history(editor);
    compare(editor, "", 0);
  }
}

TEST_CASE("discard_unsaved_history drops the burst and clears redo") {
  { // an open burst was never recorded
    Document doc;
    Editor editor(doc);
    editor.on_text_input("ghost");
    CHECK(editor.discard_unsaved_history());
    CHECK_FALSE(editor.undo());
  }
  { // a recorded group is discarded with it
    Document doc;
    Editor editor(doc);
    editor.on_text_input("kept");
    editor.on_key_action(Key_action::end); // closes the typing group
    CHECK(editor.discard_unsaved_history());
    CHECK_FALSE(editor.undo());
  }
  { // head == base, but a redo path is still live
    Document doc;
    Editor editor(doc);
    editor.on_text_input("a");
    editor.on_key_action(Key_action::end);
    REQUIRE(editor.undo());
    CHECK(editor.discard_unsaved_history());
    CHECK_FALSE(editor.redo());
  }
}

TEST_CASE("undo: line join and selection replace roll back in one step") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "alpha\nbeta");
  editor.on_click(6);                          // (1,0)
  editor.on_key_action(Key_action::backspace); // join the lines
  compare(editor, "alphabeta", 5);
  CHECK(editor.undo());
  drain_history(editor);
  compare(editor, "alpha\nbeta", 6); // caret back at the junction
  CHECK(editor.redo());
  drain_history(editor);
  compare(editor, "alphabeta", 5);

  // selection replace = erase + insert, undone together
  editor.on_click(0);
  editor.on_click(9, /*extend=*/true); // everything
  editor.on_text_input("X");
  compare(editor, "X", 1);
  CHECK(editor.undo());
  drain_history(editor);
  compare(editor, "alphabeta", 9); // pre-selection caret
  CHECK(editor.redo());
  drain_history(editor);
  compare(editor, "X", 1);
}

TEST_CASE("undo: a new edit clears the redo stack; reset clears history") {
  Document doc;
  Editor editor(doc);
  editor.on_text_input("a");
  CHECK(editor.undo());
  drain_history(editor);
  compare(editor, "", 0);
  editor.on_text_input("b"); // invalidates the redo of "a"
  CHECK_FALSE(editor.redo());
  CHECK(editor.undo());
  drain_history(editor);
  compare(editor, "", 0);

  editor.on_text_input("z");
  editor.reset();
  CHECK_FALSE(editor.undo());
  CHECK_FALSE(editor.redo());
}

TEST_CASE("word motions: w/b hop word, symbol and separator runs") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "foo bar_baz; 第二行");
  editor.on_click(0);
  editor.move_word_forward();
  compare(editor, "foo bar_baz; 第二行", 4); // -> bar_baz
  editor.move_word_forward();
  compare(editor, "foo bar_baz; 第二行", 11); // -> ';'
  editor.move_word_forward();
  compare(editor, "foo bar_baz; 第二行", 13); // -> 第二行 (wide run)
  editor.move_word_forward();
  compare(editor, "foo bar_baz; 第二行", 22); // doc end

  editor.move_word_backward();
  compare(editor, "foo bar_baz; 第二行", 13); // back to 第二行
  editor.move_word_backward();
  compare(editor, "foo bar_baz; 第二行", 11); // back to ';'
  editor.move_word_backward();
  compare(editor, "foo bar_baz; 第二行", 4);
  editor.move_word_backward();
  compare(editor, "foo bar_baz; 第二行", 0);
  editor.move_word_backward(); // clamped at doc start
  compare(editor, "foo bar_baz; 第二行", 0);
}

TEST_CASE("word motions treat newlines as separators") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "one\ntwo");
  editor.on_click(0);
  editor.move_word_forward();
  compare(editor, "one\ntwo", 4); // start of "two", not stuck on '\n'
  editor.move_word_backward();
  compare(editor, "one\ntwo", 0);

  // blank lines between words are skipped entirely
  doc.erase(3, 1);
  doc.insert(3, "\n\n\n");
  editor.on_click(0);
  editor.move_word_forward();
  compare(editor, "one\n\n\ntwo", 6);
}

TEST_CASE("word motions extend the selection when asked") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "alpha beta");
  editor.on_click(0);
  editor.move_word_forward(/*extend=*/true);
  CHECK(editor.has_selection());
  CHECK(editor.selection_range() == std::pair<std::size_t, std::size_t>(0, 6));
  editor.move_word_forward(); // plain move collapses
  CHECK_FALSE(editor.has_selection());
}

TEST_CASE("inclusive word end selects through the last character") {
  {
    Document doc;
    Editor editor(doc);
    doc.insert(0, "alpha beta");
    editor.on_click(0);
    editor.move_word_end(/*extend=*/true);
    CHECK(editor.selection_range() ==
          std::pair<std::size_t, std::size_t>(0, 4)); // "alph"
    editor.clear_selection();
    editor.on_click(0);
    editor.move_word_end(/*extend=*/true, /*inclusive=*/true);
    CHECK(editor.selection_range() ==
          std::pair<std::size_t, std::size_t>(0, 5)); // "alpha"
  }
  { // a newline is never swallowed: "one" ends before it
    Document doc;
    Editor editor(doc);
    doc.insert(0, "one\ntwo");
    editor.on_click(0);
    editor.move_word_end(/*extend=*/true, /*inclusive=*/true);
    CHECK(editor.selection_range() ==
          std::pair<std::size_t, std::size_t>(0, 3));
  }
  { // multi-byte characters advance by the whole character
    Document doc;
    Editor editor(doc);
    doc.insert(0, "第二 x");
    editor.on_click(0);
    editor.move_word_end(/*extend=*/true, /*inclusive=*/true);
    CHECK(editor.selection_range() ==
          std::pair<std::size_t, std::size_t>(0, 6));
  }
}

TEST_CASE("doc motions: gg/G, with extend anchoring") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "a\nb\nc");
  editor.on_click(4); // (2,0) "c"
  editor.move_doc_start();
  compare(editor, "a\nb\nc", 0);
  editor.move_doc_end();
  compare(editor, "a\nb\nc", 5);
  editor.move_doc_start(/*extend=*/true);
  CHECK(editor.selection_range() == std::pair<std::size_t, std::size_t>(0, 5));
}

TEST_CASE("delete_to_line_end: kills the tail, joins at end of line") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "alpha\nbeta");
  editor.on_click(2); // after "al"
  CHECK(editor.delete_to_line_end());
  compare(editor, "al\nbeta", 2);

  CHECK(editor.delete_to_line_end()); // at EOL: join the next line
  compare(editor, "albeta", 2);

  CHECK(editor.undo());
  drain_history(editor); // join rolled back
  compare(editor, "al\nbeta", 2);
  CHECK(editor.undo());
  drain_history(editor); // tail kill rolled back
  compare(editor, "alpha\nbeta", 2);

  // a selection is consumed wholesale
  editor.on_click(0);
  editor.on_click(5, /*extend=*/true);
  CHECK(editor.delete_to_line_end());
  compare(editor, "\nbeta", 0);
}

TEST_CASE("delete_line removes the line with its newline, from anywhere") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "one\ntwo\nthree");
  editor.on_click(5); // middle of "two"
  CHECK(editor.delete_line());
  compare(editor, "one\nthree", 4); // caret at the merged line's start

  CHECK(editor.delete_line()); // now the LAST line: no trailing newline
  compare(editor, "one", 0);

  CHECK(editor.undo());
  drain_history(editor);
  compare(editor, "one\nthree", 4);
  CHECK(editor.undo());
  drain_history(editor);
  // back to the original, caret restored to where dd started (the click)
  compare(editor, "one\ntwo\nthree", 5);

  // peel all three lines away, ending with the only line in the doc
  CHECK(editor.delete_line()); // "two"
  compare(editor, "one\nthree", 4);
  CHECK(editor.delete_line()); // "three" (last line, no trailing newline)
  compare(editor, "one", 0);
  CHECK(editor.delete_line()); // the only line
  compare(editor, "", 0);
  CHECK(doc.line_count() == 1);
}

TEST_CASE("delete_word_forward stays on the line, joins at end of line") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "foo bar\nbaz");
  editor.on_click(4); // start of "bar"
  CHECK(editor.delete_word_forward());
  compare(editor, "foo \nbaz", 4); // Vim dw: trailing space stays

  CHECK(editor.delete_word_forward()); // nothing left: join next line
  compare(editor, "foo baz", 4);
  CHECK(editor.undo());
  drain_history(editor);
  compare(editor, "foo \nbaz", 4);
}

TEST_CASE("yank_line copies with the newline, paste_after is line-wise") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "one\ntwo");
  editor.on_click(0);
  const std::string line = editor.yank_line();
  CHECK(line == "one\n");

  // line-wise paste opens a line BELOW the current one (line 0)
  CHECK(editor.paste_after(line));
  compare(editor, "one\none\ntwo", 4); // caret at the pasted line's start
  CHECK(doc.line_count() == 3);

  // the last line has no trailing newline, so its yank is bare
  editor.on_click(8); // line 2, "two"
  CHECK(editor.yank_line() == "two");
}

TEST_CASE("line-wise paste after a final line without newline opens it") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "a\nb");
  editor.on_click(0);
  const std::string line = editor.yank_line();
  REQUIRE(line == "a\n");
  editor.on_click(2); // line 1, the final line without its newline
  CHECK(editor.paste_after(line));
  compare(editor, "a\nb\na\n", 4); // caret at the pasted line's start
}

TEST_CASE("paste is its own undo step") {
  Document doc;
  Editor editor(doc);
  editor.on_text_input("abc");
  CHECK(editor.paste("XYZ"));
  compare(editor, "abcXYZ", 6);

  editor.on_text_input("def"); // typing after a paste starts fresh
  CHECK(editor.undo());
  drain_history(editor); // only "def" went
  compare(editor, "abcXYZ", 6);
  CHECK(editor.undo());
  drain_history(editor); // then the paste, not the preceding burst
  compare(editor, "abc", 3);
}

TEST_CASE("an empty paste does not split the typing burst") {
  Document doc;
  Editor editor(doc);
  editor.on_text_input("ab");
  CHECK_FALSE(editor.paste(""));
  editor.on_text_input("cd");
  CHECK(editor.undo());
  drain_history(editor); // one burst: "ab" and "cd" go together
  compare(editor, "", 0);
}

TEST_CASE("char-wise paste replaces the selection at the caret") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "hello world");
  editor.on_click(6);
  editor.on_click(11, /*extend=*/true); // "world"
  CHECK(editor.paste_after("there"));
  compare(editor, "hello there", 11);
  CHECK(editor.undo());
  drain_history(editor);
  // undo restores the caret where it stood when the edit began (the
  // selection's live end), matching the established group convention
  compare(editor, "hello world", 11);
}

TEST_CASE("delete_selection removes an active selection only") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "keep this");
  editor.on_click(5);
  editor.on_click(9, /*extend=*/true);
  CHECK(editor.delete_selection());
  compare(editor, "keep ", 5);
  CHECK_FALSE(editor.delete_selection()); // nothing left to delete
  CHECK(editor.undo());
  drain_history(editor);
  compare(editor, "keep this", 9);
}

TEST_CASE("clear_selection drops the selection, keeps the caret") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "hello world");
  editor.on_click(6);
  editor.on_click(11, /*extend=*/true);
  REQUIRE(editor.has_selection());

  CHECK(editor.clear_selection());
  CHECK_FALSE(editor.has_selection());
  compare(editor, "hello world", 11);    // caret stayed at the live end
  CHECK_FALSE(editor.clear_selection()); // nothing left to clear
}

TEST_CASE("save point: undo/redo walks back to and past the mark") {
  Document doc;
  Editor editor(doc);
  editor.on_text_input("a");
  editor.mark_saved(); // disk has "a"
  CHECK(editor.at_saved_position());

  editor.on_text_input("b");
  CHECK_FALSE(editor.at_saved_position()); // open burst past the mark
  editor.undo();                           // drop "b"
  CHECK(editor.at_saved_position());
  editor.undo(); // also drop "a": older than disk
  CHECK_FALSE(editor.at_saved_position());
  editor.redo(); // forward to exactly the mark again
  CHECK(editor.at_saved_position());
  editor.redo(); // past it the other way
  CHECK_FALSE(editor.at_saved_position());

  // undo below the mark, then retype something else: same depth, open
  // group, different content — must NOT read as saved
  editor.undo();
  editor.undo();
  CHECK_FALSE(editor.at_saved_position());
  editor.on_text_input("z");
  CHECK_FALSE(editor.at_saved_position());
}

TEST_CASE("word end, smart start, P paste, J join, X mark") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "  alpha beta  \n  gamma\n");
  editor.on_click(2); // inside "alpha"

  editor.move_word_end();
  compare(editor, "  alpha beta  \n  gamma\n", 6); // end of "alpha"
  editor.move_word_end();
  compare(editor, "  alpha beta  \n  gamma\n", 11); // end of "beta"

  editor.move_line_smart_start();
  compare(editor, "  alpha beta  \n  gamma\n", 2); // ^ of line 0

  doc.erase(0, doc.byte_length());
  doc.insert(0, "one\n  two\nthree");
  editor.on_click(3); // end of "one"
  editor.join_lines();
  compare(editor, "one two\nthree", 4); // caret at the seam

  editor.paste_before("pre"); // char-wise: before the caret
  compare(editor, "one pretwo\nthree", 7);

  editor.on_click(12);        // start of "three"
  editor.paste_before("L\n"); // line-wise: opens ABOVE, caret at start
  compare(editor, "one pretwo\nL\nthree", 11);

  editor.on_click(18); // after the final 'e'
  editor.select_char_backward();
  CHECK(editor.selection_range() ==
        std::pair<std::size_t, std::size_t>(17, 18)); // that 'e'
  const auto cut = editor.cut_selection();
  REQUIRE(cut);
  CHECK(*cut == "e");
}

TEST_CASE("persistent history: save, reopen, undo across sessions") {
  const std::string dir = otter::test::fresh_temp_dir("otter_editor_history");

  Document doc;
  doc.insert(0, "hello");
  {
    Editor editor(doc);
    CHECK(editor.open_history(dir, otter::history::sha256_hex("hello")));
    CHECK(editor.at_saved_position());
    editor.on_click(doc.byte_length(), false);
    editor.on_text_input("!");
    REQUIRE(doc.text_in_range(0, doc.byte_length()) == "hello!");
    // an explicit anchor keeps this test's oracle independent of the
    // production hash algorithm
    editor.mark_saved(otter::history::sha256_hex("hello!"));
    CHECK(editor.at_saved_position());
  }

  {
    Document reopened;
    reopened.insert(0, "hello!");
    Editor editor(reopened);
    CHECK(editor.open_history(dir, otter::history::sha256_hex("hello!")));
    CHECK(editor.at_saved_position());
    CHECK(editor.undo());
    drain_history(editor);
    CHECK(reopened.text_in_range(0, reopened.byte_length()) == "hello");
    CHECK_FALSE(editor.at_saved_position());
    CHECK(editor.redo());
    drain_history(editor);
    CHECK(reopened.text_in_range(0, reopened.byte_length()) == "hello!");
    CHECK(editor.at_saved_position());
  }
  std::filesystem::remove_all(dir); // the journal's handles are closed now
}

TEST_CASE("save-as migrates the history to the new path") {
  const std::string dir_a =
      otter::test::fresh_temp_dir("otter_editor_history_a");
  const std::string dir_b =
      otter::test::fresh_temp_dir("otter_editor_history_b");

  Document doc;
  doc.insert(0, "hello");
  {
    Editor editor(doc); // memory journal for the untitled buffer
    editor.on_click(doc.byte_length(), false);
    editor.on_text_input("!");
    REQUIRE(doc.text_in_range(0, doc.byte_length()) == "hello!");
    // saving an untitled buffer: the RAM history moves to disk
    CHECK(editor.relocate_history(dir_b, otter::history::sha256_hex("hello!")));
    CHECK(editor.at_saved_position());

    // a second save-as with a disk journal moves the directory
    editor.on_click(0, false);
    editor.on_text_input(">");
    REQUIRE(doc.text_in_range(0, doc.byte_length()) == ">hello!");
    editor.mark_saved(otter::history::sha256_hex(">hello!"));
    CHECK(
        editor.relocate_history(dir_a, otter::history::sha256_hex(">hello!")));
    CHECK_FALSE(std::filesystem::exists(dir_b));
    CHECK(std::filesystem::exists(dir_a));
  }

  {
    Document reopened;
    reopened.insert(0, ">hello!");
    Editor editor(reopened);
    CHECK(editor.open_history(dir_a, otter::history::sha256_hex(">hello!")));
    CHECK(editor.undo());
    drain_history(editor); // the whole history survived the move
    CHECK(reopened.text_in_range(0, reopened.byte_length()) == "hello!");
  }
  std::filesystem::remove_all(dir_a);
}

TEST_CASE("fuzzy against string shadow") {
  Document doc;
  Editor editor(doc);
  std::string shadow;
  std::size_t cursor = 0; // byte position in the shadow
  // vertical-motion column memory (Editor's Selection::desired_col)
  std::size_t want = std::string::npos;
  std::mt19937 rng(20261027);

  // selection mirror: anchor byte + flag, updated in lockstep with Editor
  std::size_t anchor = 0;
  bool selecting = false;
  // undo mirror: same group rules as Editor (record/close/undo/redo)
  struct FEdit {
    bool inserted;
    std::size_t byte;
    std::string text;
  };
  struct FGroup {
    std::vector<FEdit> edits;
    std::size_t cbefore = 0;
    std::size_t cafter = 0;
    bool open = false;
  };
  std::vector<FGroup> ustack, rstack;
  const auto srec = [&](bool inserted, std::size_t byte, std::string text) {
    rstack.clear();
    if (ustack.empty() || !ustack.back().open) {
      FGroup g;
      g.cbefore = cursor;
      g.open = true;
      ustack.push_back(std::move(g));
    }
    ustack.back().edits.push_back({inserted, byte, std::move(text)});
  };
  const auto sclose = [&] {
    if (!ustack.empty() && ustack.back().open) {
      ustack.back().open = false;
      ustack.back().cafter = cursor;
    }
  };
  const auto shadow_undo = [&]() -> bool {
    sclose();
    if (ustack.empty())
      return false;
    FGroup g = std::move(ustack.back());
    ustack.pop_back();
    for (auto it = g.edits.rbegin(); it != g.edits.rend(); ++it) {
      if (it->inserted)
        shadow.erase(it->byte, it->text.size());
      else
        shadow.insert(it->byte, it->text);
    }
    cursor = g.cbefore;
    selecting = false;
    g.open = false;
    rstack.push_back(std::move(g));
    return true;
  };
  const auto shadow_redo = [&]() -> bool {
    sclose();
    if (rstack.empty())
      return false;
    FGroup g = std::move(rstack.back());
    rstack.pop_back();
    for (const auto &e : g.edits) {
      if (e.inserted)
        shadow.insert(e.byte, e.text);
      else
        shadow.erase(e.byte, e.text.size());
    }
    cursor = g.cafter;
    selecting = false;
    ustack.push_back(std::move(g));
    return true;
  };
  const auto sel_erase = [&] {
    if (!selecting || anchor == cursor)
      return false;
    const std::size_t first = std::min(anchor, cursor);
    srec(false, first, shadow.substr(first, std::max(anchor, cursor) - first));
    shadow.erase(first, std::max(anchor, cursor) - first);
    cursor = first;
    selecting = false;
    return true;
  };

  const std::string kInput[] = {"a", "b", "x", " ", "中", "國"};
  const Key_action kKeys[] = {Key_action::left,      Key_action::right,
                              Key_action::up,        Key_action::down,
                              Key_action::home,      Key_action::end,
                              Key_action::backspace, Key_action::del,
                              Key_action::enter,     Key_action::tab};

  for (int step = 0; step < 1500; ++step) {
    const int what = std::uniform_int_distribution<int>(0, 9)(rng);
    if (what < 4) {
      // text input
      const std::string_view text =
          kInput[std::uniform_int_distribution<std::size_t>(0, 5)(rng)];
      const bool breaks = text.find('\n') != std::string_view::npos;
      if (breaks)
        sclose();
      sel_erase();
      selecting = false; // mirror: edits collapse even an empty selection
      want = std::string::npos;
      editor.on_text_input(text);
      srec(true, cursor, std::string(text));
      shadow.insert(cursor, text);
      cursor += text.size();
      if (breaks)
        sclose();
    } else if (what < 7) {
      // key action (shift-held variants exercise selection extending)
      const Key_action key =
          kKeys[std::uniform_int_distribution<std::size_t>(0, 9)(rng)];
      const bool extend = std::uniform_int_distribution<int>(0, 9)(rng) < 3;
      editor.on_key_action(key, extend);
      const bool is_move = key == Key_action::left ||
                           key == Key_action::right || key == Key_action::up ||
                           key == Key_action::down || key == Key_action::home ||
                           key == Key_action::end;
      if (is_move) {
        sclose(); // movements end the typing burst
        if (extend) {
          if (!selecting) {
            selecting = true;
            anchor = cursor;
          }
        } else {
          selecting = false;
        }
      }
      switch (key) {
      case Key_action::left:
        want = std::string::npos;
        if (cursor > 0)
          cursor = shadow::retreat(shadow, cursor);
        break;
      case Key_action::right: {
        want = std::string::npos;
        const std::size_t line = shadow::line_of(shadow, cursor);
        if (shadow::col_of(shadow, cursor) < shadow::line_len(shadow, line))
          cursor = shadow::advance(shadow, cursor);
        else if (line + 1 < shadow::lines(shadow))
          ++cursor; // cross the '\n'
        break;
      }
      case Key_action::up:
      case Key_action::down: {
        const std::size_t line = shadow::line_of(shadow, cursor);
        if (key == Key_action::up && line == 0)
          break;
        if (key == Key_action::down && line + 1 >= shadow::lines(shadow))
          break;
        const std::size_t target =
            (key == Key_action::up) ? line - 1 : line + 1;
        if (want == std::string::npos)
          want = shadow::col_of(shadow, cursor);
        const std::size_t col =
            std::min(want, shadow::line_len(shadow, target));
        cursor = shadow::line_start(shadow, target) +
                 shadow::bytes_of_cols(shadow, target, col);
        break;
      }
      case Key_action::home:
        want = std::string::npos;
        cursor = shadow::line_start(shadow, shadow::line_of(shadow, cursor));
        break;
      case Key_action::end: {
        want = std::string::npos;
        const std::size_t line = shadow::line_of(shadow, cursor);
        cursor =
            shadow::line_start(shadow, line) +
            shadow::bytes_of_cols(shadow, line, shadow::line_len(shadow, line));
        break;
      }
      case Key_action::backspace:
        sclose();
        want = std::string::npos;
        if (!sel_erase() && cursor > 0) {
          const std::size_t prev = shadow::retreat(shadow, cursor);
          srec(false, prev, shadow.substr(prev, cursor - prev));
          shadow.erase(prev, cursor - prev);
          cursor = prev;
        }
        selecting = false;
        sclose();
        break;
      case Key_action::del: {
        sclose();
        want = std::string::npos;
        if (sel_erase()) {
          selecting = false;
          sclose();
          break;
        }
        const std::size_t line = shadow::line_of(shadow, cursor);
        const bool at_eol =
            shadow::col_of(shadow, cursor) == shadow::line_len(shadow, line);
        if (at_eol && line + 1 < shadow::lines(shadow)) {
          srec(false, cursor, "\n");
          shadow.erase(cursor, 1); // the '\n'
        } else if (!at_eol) {
          srec(false, cursor,
               shadow.substr(cursor, shadow::advance(shadow, cursor) - cursor));
          shadow.erase(cursor, shadow::advance(shadow, cursor) - cursor);
        }
        selecting = false;
        sclose();
        break;
      }
      case Key_action::enter: {
        sclose();
        // (B3) auto-indent: "\n" + the previous line's leading blanks (the
        // built-in default; no provider injected in this soak). The indent
        // is computed from the CARET's line before the selection erases.
        const std::size_t caret_line = shadow::line_of(shadow, cursor);
        std::size_t blanks = 0;
        if (caret_line > 0) {
          const std::size_t prev = shadow::line_start(shadow, caret_line - 1);
          const std::string prev_text =
              shadow.substr(prev, shadow::line_len(shadow, caret_line - 1));
          std::size_t n = 0;
          while (n < prev_text.size() &&
                 (prev_text[n] == ' ' || prev_text[n] == '\t'))
            ++n;
          blanks = n;
        }
        const std::string text = "\n" + std::string(blanks, ' ');
        sel_erase();
        selecting = false;
        want = std::string::npos;
        srec(true, cursor, text);
        shadow.insert(cursor, text);
        cursor += 1 + blanks;
        sclose();
        break;
      }
      case Key_action::tab: {
        // (B3, ruling 7): tab SETS the caret line's indent to the default
        // answer (the previous line's blank run). A no-op (the line is
        // already there) changes nothing at all — no close, no collapse.
        const std::size_t caret_line = shadow::line_of(shadow, cursor);
        const auto blanks_of = [&](std::size_t line) {
          const std::size_t at = shadow::line_start(shadow, line);
          const std::string text =
              shadow.substr(at, shadow::line_len(shadow, line));
          std::size_t n = 0;
          while (n < text.size() && (text[n] == ' ' || text[n] == '\t'))
            ++n;
          return n;
        };
        const std::size_t target =
            caret_line == 0 ? 0 : blanks_of(caret_line - 1);
        const std::size_t start = shadow::line_start(shadow, caret_line);
        const std::size_t old = blanks_of(caret_line);
        if (old != target) {
          sclose();
          srec(false, start, shadow.substr(start, old));
          shadow.erase(start, old);
          srec(true, start, std::string(target, ' '));
          shadow.insert(start, std::string(target, ' '));
          cursor =
              cursor <= start + old ? start + target : cursor + target - old;
          sclose();
          selecting = false; // apply_edits collapses the selection
          anchor = cursor;
          want = std::string::npos;
        }
        break;
      }
      }
    } else if (what < 9) {
      // undo (return values must agree: stack depths stay in lockstep)
      const bool e = editor.undo();
      const bool s = shadow_undo();
      CHECK(e == s);
      want = std::string::npos;
    } else {
      const bool e = editor.redo();
      const bool s = shadow_redo();
      CHECK(e == s);
      want = std::string::npos;
    }

    compare(editor, shadow, cursor);
    const auto range = editor.selection_range();
    CHECK(range.first == (selecting ? std::min(anchor, cursor) : cursor));
    CHECK(range.second == (selecting ? std::max(anchor, cursor) : cursor));
  }

  compare(editor, shadow, cursor);
}

// -- multiple selections -----------------------------------------------------

TEST_CASE("multiple cursors type everywhere and undo once") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "abc\ndef");
  CHECK(editor.on_click(1));        // after 'a'
  CHECK(editor.add_cursor_below()); // same column on the next line
  CHECK(editor.cursor_count() == 2);

  CHECK(editor.on_text_input("X"));
  CHECK(doc.text_in_range(0, doc.byte_length()) == "aXbc\ndXef");
  CHECK(editor.cursor_count() == 2);
  const auto all = editor.selections();
  CHECK(all[0].caret.byte() == 2);
  CHECK(all[1].caret.byte() == 7);

  CHECK(editor.undo());
  drain_history(editor); // one undo step for every cursor
  CHECK(doc.text_in_range(0, doc.byte_length()) == "abc\ndef");
  CHECK(editor.cursor_count() == 1); // undo drops extra cursors
}

TEST_CASE("multiple cursors backspace and map a no-op caret") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "abcd");
  editor.on_click(1);      // before 'b'
  editor.add_cursor_at(3); // before 'd'
  CHECK(editor.on_key_action(Key_action::backspace));
  CHECK(doc.text_in_range(0, doc.byte_length()) == "bd");
  CHECK(editor.cursor_count() == 2);
  CHECK(editor.selections()[0].caret.byte() == 0);
  CHECK(editor.selections()[1].caret.byte() == 1);

  // the caret at the document start is a no-op, but still rides the other
  // cursor's edit: deleting 'd' leaves it at the new end of the buffer
  editor.undo();
  editor.on_click(0);
  editor.add_cursor_at(4);
  CHECK(editor.on_key_action(Key_action::backspace));
  CHECK(doc.text_in_range(0, doc.byte_length()) == "abc");
  CHECK(editor.selections()[0].caret.byte() == 0);
  CHECK(editor.selections()[1].caret.byte() == 3);
}

TEST_CASE("select_word_next walks occurrences") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "foo bar foo baz foo");
  editor.on_click(1); // inside the first word

  CHECK(editor.select_word_next()); // select "foo"
  const auto first = editor.copy_selection();
  REQUIRE(first);
  CHECK(*first == "foo");

  CHECK(editor.select_word_next()); // add the second occurrence
  CHECK(editor.cursor_count() == 2);
  const auto both = editor.copy_selection();
  REQUIRE(both);
  CHECK(*both == "foo\nfoo");

  CHECK(editor.select_word_next()); // add the third
  CHECK(editor.cursor_count() == 3);
  CHECK_FALSE(editor.select_word_next()); // no fourth: wrap finds only self

  CHECK(editor.on_text_input("X"));
  CHECK(doc.text_in_range(0, doc.byte_length()) == "X bar X baz X");
  CHECK(editor.undo());
  drain_history(editor);
  CHECK(doc.text_in_range(0, doc.byte_length()) == "foo bar foo baz foo");
  CHECK(editor.cursor_count() == 1);
}

TEST_CASE("cut removes every selection") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "abcdef");
  editor.on_click(1);
  editor.add_cursor_at(4);
  CHECK(editor.select_char_forward()); // mark 'b' and 'e' on both cursors

  const auto copied = editor.copy_selection();
  REQUIRE(copied);
  CHECK(*copied == "b\ne");
  const auto cut = editor.cut_selection();
  REQUIRE(cut);
  CHECK(*cut == "b\ne");
  CHECK(doc.text_in_range(0, doc.byte_length()) == "acdf");
  CHECK(editor.cursor_count() == 2);
  CHECK(editor.selections()[0].caret.byte() == 1);
  CHECK(editor.selections()[1].caret.byte() == 3);
}

TEST_CASE("linewise selections delete across cursors") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "aa\nbb\ncc");
  editor.on_click(0);
  CHECK(editor.add_cursor_below()); // second line's start
  CHECK(editor.select_line());      // both lines marked whole
  CHECK(editor.delete_selection());
  CHECK(doc.text_in_range(0, doc.byte_length()) == "cc");
  CHECK(editor.cursor_count() == 1); // converged carets collapse to one
}

TEST_CASE("extra cursors are one per character and can be cleared") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "abc");
  editor.on_click(1);
  CHECK_FALSE(editor.add_cursor_at(1)); // already a caret there
  CHECK(editor.add_cursor_at(2));
  CHECK(editor.cursor_count() == 2);
  CHECK(editor.clear_extra_cursors());
  CHECK(editor.cursor_count() == 1);
  CHECK_FALSE(editor.clear_extra_cursors());

  // a plain click also drops extra cursors
  editor.add_cursor_at(2);
  CHECK(editor.cursor_count() == 2);
  editor.on_click(0);
  CHECK(editor.cursor_count() == 1);
  CHECK(editor.cursor().byte() == 0);
}

TEST_CASE("shift+click keeps extra cursors and extends the primary") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "abcdefghij");
  editor.on_click(1);
  CHECK(editor.add_cursor_at(5));
  CHECK(editor.add_cursor_at(8));
  REQUIRE(editor.cursor_count() == 3);

  // extend moves only the primary: the anchor arms at the old caret
  // (nothing was selected) and the extras keep their carets.
  CHECK(editor.on_click(3, /*extend=*/true));
  CHECK(editor.cursor_count() == 3);
  CHECK(editor.selections()[0].caret.byte() == 3);
  CHECK(editor.selections()[0].anchor.byte() == 1);
  CHECK(editor.selections()[1].caret.byte() == 5);
  CHECK(editor.selections()[2].caret.byte() == 8);

  // a second shift+click extends from that same anchor
  CHECK(editor.on_click(6, /*extend=*/true));
  CHECK(editor.selection_range().first == 1);
  CHECK(editor.selection_range().second == 6);

  // a plain click still resets to one caret
  editor.on_click(0);
  CHECK(editor.cursor_count() == 1);
  CHECK(editor.cursor().byte() == 0);
}

TEST_CASE("add cursor above and below clone the column") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "long line\nx\nlong line");
  editor.on_click(3);               // (0,3)
  CHECK(editor.add_cursor_below()); // (1,1) clamped, primary unchanged
  CHECK(editor.cursor_count() == 2);
  CHECK(editor.selections()[0].caret.byte() == 3);
  CHECK(editor.selections()[1].caret.byte() == 11); // 9 + 1 + 1

  editor.on_click(3); // back to one caret on the first line
  CHECK(editor.add_cursor_above() == false); // already on the first line
  editor.on_click(editor.document().byte_offset_of_line(2) + 3);
  CHECK(editor.add_cursor_above());
  CHECK(editor.selections()[1].caret.line(doc) == 1);
}

TEST_CASE("dd over adjacent lines including the last clears the buffer") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "aa\nbb");
  editor.on_click(0);
  CHECK(editor.add_cursor_below()); // second (final) line
  CHECK(editor.delete_line());
  CHECK(doc.byte_length() == 0);
  CHECK(editor.cursor_count() == 1); // merged ranges, converged carets
}

TEST_CASE("select_word_next fills a word at every bare cursor") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "foo bar\nfoo baz");
  editor.on_click(0);
  CHECK(editor.add_cursor_below()); // a bare cursor on the second line

  CHECK(editor.select_word_next()); // both cursors select their own word
  const auto words = editor.copy_selection();
  REQUIRE(words);
  CHECK(*words == "foo\nfoo");

  CHECK(editor.on_text_input("X"));
  CHECK(doc.text_in_range(0, doc.byte_length()) == "X bar\nX baz");
}

TEST_CASE("select_all marks the whole document") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "abc\ndef");
  editor.on_click(4);
  CHECK(editor.select_all());
  const auto text = editor.copy_selection();
  REQUIRE(text);
  CHECK(*text == "abc\ndef");
  CHECK(editor.on_text_input("X")); // typing replaces everything
  CHECK(doc.text_in_range(0, doc.byte_length()) == "X");

  Document empty_doc;
  Editor empty_editor(empty_doc);
  CHECK_FALSE(empty_editor.select_all()); // nothing to mark
}

TEST_CASE("repeated add_cursor_below keeps growing the set") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "aaa\nbbb\nccc\nddd");
  editor.on_click(1);               // (0,1)
  CHECK(editor.add_cursor_below()); // (1,1)
  CHECK(editor.add_cursor_below()); // (2,1): the bottommost cursor moves
  CHECK(editor.add_cursor_below()); // (3,1)
  CHECK(editor.cursor_count() == 4);
  for (std::size_t i = 0; i < 4; ++i)
    CHECK(editor.selections()[i].caret.line(doc) == i);
  CHECK_FALSE(editor.add_cursor_below()); // already on the last line

  CHECK(editor.on_text_input("X"));
  CHECK(doc.text_in_range(0, doc.byte_length()) == "aXaa\nbXbb\ncXcc\ndXdd");
}

TEST_CASE("repeated add_cursor_above keeps growing the set") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "aaa\nbbb\nccc\nddd");
  editor.on_click(doc.byte_offset_of_line(3) + 1); // (3,1), bottom line
  CHECK(editor.add_cursor_above());                // (2,1)
  CHECK(editor.add_cursor_above()); // (1,1): the topmost cursor moves
  CHECK(editor.add_cursor_above()); // (0,1)
  CHECK(editor.cursor_count() == 4);
  CHECK(editor.selections()[0].caret.line(doc) == 3); // primary stays put
  CHECK(editor.selections()[1].caret.line(doc) == 2);
  CHECK(editor.selections()[2].caret.line(doc) == 1);
  CHECK(editor.selections()[3].caret.line(doc) == 0);
  CHECK_FALSE(editor.add_cursor_above());
}

TEST_CASE("a multi-cursor typing burst is one undo step") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "aa\nbb");
  editor.on_click(0);
  CHECK(editor.add_cursor_below());
  CHECK(editor.on_text_input("X"));
  CHECK(editor.on_text_input("Y"));
  CHECK(editor.on_text_input("Z"));
  CHECK(doc.text_in_range(0, doc.byte_length()) == "XYZaa\nXYZbb");
  CHECK(editor.undo());
  drain_history(editor);
  CHECK(doc.text_in_range(0, doc.byte_length()) == "aa\nbb");
  CHECK(editor.cursor_count() == 1);
}

TEST_CASE("a motion ends the typing undo run") {
  Document doc;
  Editor editor(doc);
  editor.on_text_input("a");
  editor.flush_idle_history(otter::history::now_ms() + 1000);
  editor.on_key_action(Key_action::left); // explicit boundary
  editor.on_text_input("b");
  compare(editor, "ba", 1);
  CHECK(editor.undo());
  drain_history(editor); // only the "b" run
  compare(editor, "a", 0);
  CHECK(editor.undo());
  drain_history(editor); // the sealed "a" run is its own step
  compare(editor, "", 0);
}

TEST_CASE("multi-cursor typing across an idle seal undoes as one step") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "aa\nbb");
  editor.on_click(0);
  CHECK(editor.add_cursor_below());
  CHECK(editor.on_text_input("X"));
  editor.flush_idle_history(otter::history::now_ms() + 1000);
  CHECK(editor.on_text_input("Y"));
  CHECK(editor.on_text_input("Z"));
  CHECK(doc.text_in_range(0, doc.byte_length()) == "XYZaa\nXYZbb");
  CHECK(editor.undo());
  drain_history(editor);
  CHECK(doc.text_in_range(0, doc.byte_length()) == "aa\nbb");
  CHECK(editor.redo());
  drain_history(editor);
  CHECK(doc.text_in_range(0, doc.byte_length()) == "XYZaa\nXYZbb");
}

TEST_CASE("motions move every cursor") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "aaa\nbbb\nccc");
  editor.on_click(1);
  CHECK(editor.add_cursor_below()); // lines 0 and 1, col 1
  CHECK(editor.on_key_action(Key_action::down));
  CHECK(editor.selections()[0].caret.line(doc) == 1);
  CHECK(editor.selections()[1].caret.line(doc) == 2);
  CHECK(editor.on_key_action(Key_action::left));
  CHECK(editor.selections()[0].caret.char_col(doc) == 0);
  CHECK(editor.selections()[1].caret.char_col(doc) == 0);
  CHECK(editor.on_key_action(Key_action::end));
  CHECK(editor.selections()[0].caret.char_col(doc) == 3);
  CHECK(editor.selections()[1].caret.char_col(doc) == 3);
  CHECK(editor.on_key_action(Key_action::up));
  CHECK(editor.selections()[0].caret.line(doc) == 0);
  CHECK(editor.selections()[1].caret.line(doc) == 1);
}

TEST_CASE("ctrl-alt-up retracts the last added cursor") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "aa\nbb\ncc\ndd");
  editor.on_click(1);
  CHECK(editor.add_cursor_below());
  CHECK(editor.add_cursor_below());
  CHECK(editor.add_cursor_below());
  CHECK(editor.cursor_count() == 4);

  CHECK(editor.remove_last_cursor()); // pops line 3
  CHECK(editor.cursor_count() == 3);
  CHECK(editor.selections()[2].caret.line(doc) == 2);
  CHECK(editor.remove_last_cursor());
  CHECK(editor.remove_last_cursor());
  CHECK(editor.cursor_count() == 1);
  CHECK_FALSE(editor.remove_last_cursor()); // the primary never pops
  CHECK(editor.cursor().line(doc) == 0);
  CHECK(editor.cursor().char_col(doc) == 1);
}

TEST_CASE("redo replays a coalesced typing run after a save") {
  Document doc;
  Editor editor(doc);
  editor.on_text_input("abc");
  editor.flush_idle_history(otter::history::now_ms() + 1000); // seal
  editor.on_text_input("de"); // continuation record (typing+)
  editor.mark_saved();

  CHECK(editor.undo());
  drain_history(editor); // the whole run, one step
  CHECK(doc.byte_length() == 0);
  editor.mark_saved(); // C-x C-s on the undone state (the user's flow)

  CHECK(editor.redo());
  drain_history(editor); // must restore BOTH records, not just one
  CHECK(doc.text_in_range(0, doc.byte_length()) == "abcde");
}

TEST_CASE("twenty occurrence selections replace in one edit") {
  Document doc;
  Editor editor(doc);
  std::string text;
  for (int i = 0; i < 20; ++i)
    text += "foo " + std::to_string(i) + "\n";
  doc.insert(0, text);
  editor.on_click(0);
  for (int i = 0; i < 20; ++i)
    CHECK(editor.select_word_next());
  CHECK(editor.cursor_count() == 20);
  CHECK(editor.on_text_input("BAR"));
  std::string want;
  for (int i = 0; i < 20; ++i)
    want += "BAR " + std::to_string(i) + "\n";
  CHECK(doc.text_in_range(0, doc.byte_length()) == want);
}

// -- edits away from the file head -------------------------------------------

namespace {

// 2000 lines with varied lengths: long enough that a rope has many leaves,
// so head/middle/end offsets exercise different branches.
std::string middle_end_text() {
  std::string text;
  for (std::size_t i = 0; i < 2000; ++i) {
    text += "line " + std::to_string(i) + ": ";
    text.append(i % 97, static_cast<char>('a' + i % 26));
    text += '\n';
  }
  return text;
}

std::size_t line_eol(const std::string &s, std::size_t line) {
  return shadow::line_start(s, line) +
         shadow::bytes_of_cols(s, line, shadow::line_len(s, line));
}

void place_cursors(Editor &editor, const std::vector<std::size_t> &targets) {
  REQUIRE_FALSE(targets.empty());
  editor.on_click(targets.front());
  for (std::size_t i = 1; i < targets.size(); ++i)
    CHECK(editor.add_cursor_at(targets[i]));
  CHECK(editor.cursor_count() == targets.size());
}

} // namespace

TEST_CASE("typing at the head, middle and end lands at every offset") {
  const std::string text = middle_end_text();
  const std::size_t mid_line = 1000;
  const std::size_t last_line = 1999;
  const std::vector<std::size_t> targets = {
      0,
      shadow::line_start(text, mid_line),
      shadow::line_start(text, mid_line) +
          shadow::bytes_of_cols(text, mid_line,
                                shadow::line_len(text, mid_line) / 2),
      line_eol(text, mid_line),
      shadow::line_start(text, last_line),
      line_eol(text, last_line),
      text.size(), // after the final newline, on the empty last line
  };

  Document doc;
  doc.insert(0, text);
  Editor editor(doc);
  place_cursors(editor, targets);

  CHECK(editor.on_text_input("XY"));
  std::string want = text;
  std::size_t delta = 0;
  for (std::size_t pos : targets) {
    want.insert(pos + delta, "XY");
    delta += 2;
  }
  CHECK(doc.text_in_range(0, doc.byte_length()) == want);
  CHECK(doc.line_count() == shadow::lines(want));

  CHECK(editor.undo());
  drain_history(editor);
  CHECK(doc.text_in_range(0, doc.byte_length()) == text);
  CHECK(editor.cursor_count() == 1);
  CHECK(editor.redo());
  drain_history(editor);
  CHECK(doc.text_in_range(0, doc.byte_length()) == want);
}

TEST_CASE("backspace at the middle and end deletes the right bytes") {
  const std::string text = middle_end_text();
  const std::size_t mid_line = 1000;
  const std::size_t join_line = 1200;
  const std::size_t last_line = 1999;
  const std::vector<std::size_t> targets = {
      shadow::line_start(text, mid_line) +
          shadow::bytes_of_cols(text, mid_line,
                                shadow::line_len(text, mid_line) / 2),
      shadow::line_start(text, join_line), // col 0: joins the previous line
      line_eol(text, last_line),           // last character of the last line
      text.size(),                         // deletes the final newline
  };

  Document doc;
  doc.insert(0, text);
  Editor editor(doc);
  place_cursors(editor, targets);

  CHECK(editor.on_key_action(Key_action::backspace));
  std::string want = text;
  std::ptrdiff_t delta = 0;
  for (std::size_t target : targets) {
    const std::size_t from = shadow::retreat(text, target);
    want.erase(from + delta, target - from);
    delta -= static_cast<std::ptrdiff_t>(target - from);
  }
  CHECK(doc.text_in_range(0, doc.byte_length()) == want);
  CHECK(doc.line_count() == shadow::lines(want));

  CHECK(editor.undo());
  drain_history(editor);
  CHECK(doc.text_in_range(0, doc.byte_length()) == text);
}

TEST_CASE("newline at the middle and document end splits the right lines") {
  const std::string text = middle_end_text();
  const std::size_t mid_line = 1000;
  const std::size_t join_line = 1200;
  const std::size_t last_line = 1999;
  const std::vector<std::size_t> targets = {
      shadow::line_start(text, mid_line) +
          shadow::bytes_of_cols(text, mid_line,
                                shadow::line_len(text, mid_line) / 2),
      shadow::line_start(text, join_line),
      line_eol(text, last_line),
      text.size(),
  };

  Document doc;
  doc.insert(0, text);
  Editor editor(doc);
  place_cursors(editor, targets);

  CHECK(editor.on_text_input("\n"));
  std::string want = text;
  std::size_t delta = 0;
  for (std::size_t pos : targets) {
    want.insert(pos + delta, "\n");
    ++delta;
  }
  CHECK(doc.text_in_range(0, doc.byte_length()) == want);
  CHECK(doc.line_count() == shadow::lines(want));

  CHECK(editor.undo());
  drain_history(editor);
  CHECK(doc.text_in_range(0, doc.byte_length()) == text);
  CHECK(doc.line_count() == shadow::lines(text));
}

TEST_CASE("UTF-8 backspace at the document end stays on char boundaries") {
  const std::string text = "head\n编辑器末尾\n";
  Document doc;
  doc.insert(0, text);
  Editor editor(doc);
  place_cursors(editor, {text.size() - 1, text.size()});

  CHECK(editor.on_key_action(Key_action::backspace));
  CHECK(doc.text_in_range(0, doc.byte_length()) == "head\n编辑器末");
  CHECK(doc.line_count() == 2);
  CHECK(editor.undo());
  drain_history(editor);
  CHECK(doc.text_in_range(0, doc.byte_length()) == text);
}

TEST_CASE("large file: middle and end edits undo and redo exactly") {
  const char *path = std::getenv("OTTER_BIGFILE");
  if (path == nullptr)
    return; // opt-in: set OTTER_BIGFILE to a multi-MB file
  std::ifstream in(path, std::ios::binary);
  REQUIRE(in.good());
  const std::string text((std::istreambuf_iterator<char>(in)),
                         std::istreambuf_iterator<char>());
  REQUIRE(text.size() > 1'000'000);

  const std::size_t lines = shadow::lines(text);
  std::vector<std::size_t> targets = {
      shadow::line_start(text, lines / 2),
      line_eol(text, lines / 2),
      line_eol(text, lines - 2), // last content line before the final empty one
      text.size(),
  };
  std::sort(targets.begin(), targets.end());
  targets.erase(std::unique(targets.begin(), targets.end()), targets.end());
  REQUIRE(targets.size() == 4);

  Document doc;
  doc.insert(0, text);
  Editor editor(doc);
  place_cursors(editor, targets);
  CHECK(editor.on_text_input("XYZ"));

  std::string want = text;
  std::size_t delta = 0;
  for (std::size_t pos : targets) {
    want.insert(pos + delta, "XYZ");
    delta += 3;
  }
  CHECK(doc.byte_length() == want.size());
  CHECK(doc.text_in_range(0, doc.byte_length()) == want);

  CHECK(editor.undo());
  drain_history(editor);
  CHECK(doc.text_in_range(0, doc.byte_length()) == text);
  CHECK(editor.redo());
  drain_history(editor);
  CHECK(doc.text_in_range(0, doc.byte_length()) == want);
}

#if defined(__linux__)
// Opt-in soak: OTTER_BIGFILE=... OTTER_EDIT_SOAK=<cycles> test_editor
TEST_CASE("soak: many multi-byte edits keep memory stable and undo restores") {
  const char *path = std::getenv("OTTER_BIGFILE");
  const char *count = std::getenv("OTTER_EDIT_SOAK");
  if (path == nullptr || count == nullptr)
    return;
  const std::size_t cycles = std::stoul(count);
  REQUIRE(cycles > 0);

  std::ifstream in(path, std::ios::binary);
  REQUIRE(in.good());
  const std::string text((std::istreambuf_iterator<char>(in)),
                         std::istreambuf_iterator<char>());
  Document doc;
  doc.insert(0, text);
  Editor editor(doc);
  const std::size_t mid = text.size() / 2;
  editor.on_click(mid);

  const std::size_t before = otter::test::rss_kb();
  std::printf("soak: cycles=%zu start_rss=%zu kB\n", cycles, before);
  for (std::size_t i = 0; i < cycles; ++i) {
    CHECK(editor.on_text_input("你😀")); // 2 code points, 7 bytes
    CHECK(editor.on_key_action(Key_action::backspace)); // 😀
    CHECK(editor.on_key_action(Key_action::backspace)); // 你
    if ((i + 1) % (cycles / 10 == 0 ? 1 : cycles / 10) == 0)
      std::printf("soak: %zu cycles rss=%zu kB\n", i + 1,
                  otter::test::rss_kb());
  }
  const std::size_t edited = otter::test::rss_kb();
  CHECK(doc.text_in_range(0, doc.byte_length()) == text); // net zero

  std::size_t undone = 0;
  while (undone < cycles * 3 && editor.undo())
    ++undone;
  CHECK(undone == cycles * 3);
  CHECK(doc.text_in_range(0, doc.byte_length()) == text);
  const std::size_t after = otter::test::rss_kb();
  std::printf("soak: edited_rss=%zu kB undo_rss=%zu kB "
              "delta_edit=%+zd kB delta_undo=%+zd kB\n",
              edited, after, static_cast<std::ptrdiff_t>(edited - before),
              static_cast<std::ptrdiff_t>(after - before));
  CHECK(after < before + 256 * 1024); // no runaway growth (256 MB)
}
#endif

TEST_CASE("overlapping linewise selections type one union replacement") {
  Document doc;
  doc.insert(0, "aaa\nbbb\nccc\nddd\n");
  Editor editor(doc);
  editor.on_click(8);              // line 2, start
  CHECK(editor.add_cursor_at(10)); // same line, another caret
  CHECK(editor.cursor_count() == 2);
  CHECK(editor.select_line()); // both mark the whole line: [8,12) twice

  CHECK(editor.on_text_input("X"));
  CHECK(doc.text_in_range(0, doc.byte_length()) == "aaa\nbbb\nXddd\n");
  CHECK(editor.cursor_count() == 1);
  CHECK(editor.undo());
  drain_history(editor);
  CHECK(doc.text_in_range(0, doc.byte_length()) == "aaa\nbbb\nccc\nddd\n");
}

TEST_CASE("select_range selects a byte range and paste replaces it") {
  Document doc;
  doc.insert(0, "hello world");
  Editor editor(doc);

  CHECK(editor.select_range(0, 5));
  CHECK(editor.has_selection());
  CHECK(editor.selection_range() == std::pair<std::size_t, std::size_t>{0, 5});
  CHECK(editor.paste("goodbye"));
  CHECK(doc.text_in_range(0, doc.byte_length()) == "goodbye world");
  CHECK(editor.cursor().byte() == 7);

  // An empty range is a plain caret move with no selection.
  CHECK(editor.select_range(3, 3));
  CHECK_FALSE(editor.has_selection());
  CHECK(editor.cursor().byte() == 3);

  // Out-of-range endpoints clamp to the document.
  CHECK(editor.select_range(2, 999));
  CHECK(editor.selection_range() ==
        std::pair<std::size_t, std::size_t>{2, doc.byte_length()});
}

TEST_CASE("a mode switch ends the typing run across an idle seal") {
  Document doc;
  Editor editor(doc);
  editor.on_text_input("ab");
  editor.flush_idle_history(otter::history::now_ms() + 1000); // idle seal
  editor.end_typing_run();                                    // mode switch
  editor.on_text_input("cd");

  CHECK(editor.undo());
  drain_history(editor); // only the second burst
  CHECK(doc.text_in_range(0, doc.byte_length()) == "ab");
  CHECK(editor.undo());
  drain_history(editor);
  CHECK(doc.text_in_range(0, doc.byte_length()).empty());
}

TEST_CASE("select_ranges installs one selection per range and sorts them") {
  otter::document::Document doc;
  doc.set_text("alpha beta gamma");
  otter::editor::Editor editor(doc);
  REQUIRE(editor.select_ranges({{11, 16}, {0, 5}}));
  REQUIRE(editor.cursor_count() == 2);
  const auto first = editor.selections()[0].range(doc);
  const auto second = editor.selections()[1].range(doc);
  CHECK(first.first == 0);
  CHECK(first.second == 5);
  CHECK(second.first == 11);
  CHECK(second.second == 16);

  // Overlapping and empty rows are skipped, not merged.
  REQUIRE(editor.select_ranges({{0, 5}, {4, 9}, {6, 6}, {11, 16}}));
  CHECK(editor.cursor_count() == 2);
  CHECK(editor.selections()[0].range(doc).first == 0);
  CHECK(editor.selections()[1].range(doc).first == 11);
  CHECK_FALSE(editor.select_ranges({}));
}

TEST_CASE("select_ranges materializes a block: per-line, primary leftmost") {
  Document doc;
  doc.insert(0, "first\nsecond line\nthird\nfourth\n");
  Editor editor(doc);
  // Block rows 1..3 (0-based), column window [4, 9): "second line" takes
  // [6,11) in columns, "third" (5 cols) and "fourth" (6 cols) clamp to
  // their line ends — the shape a block drag hands select_ranges.
  REQUIRE(editor.select_ranges(
      {{10, 15}, {22, 23}, {28, 30}, {8, 8}})); // {8,8} empty: skipped
  REQUIRE(editor.cursor_count() == 3);
  CHECK(editor.selections()[0].range(doc) ==
        std::pair{std::size_t{10}, std::size_t{15}});
  CHECK(editor.selections()[1].range(doc) ==
        std::pair{std::size_t{22}, std::size_t{23}});
  CHECK(editor.selections()[2].range(doc) ==
        std::pair{std::size_t{28}, std::size_t{30}});
  // Block completion is not an edit: nothing recorded to undo.
  CHECK_FALSE(editor.undo());
}

TEST_CASE("registers: yank fills unnamed and the yank register") {
  Document doc;
  doc.insert(0, "alpha beta\ngamma\n");
  Editor editor(doc);
  editor.select_all();
  REQUIRE(editor.yank_selection());
  CHECK(editor.register_text(0) == "alpha beta\ngamma\n");
  CHECK(editor.register_text(1) == "alpha beta\ngamma\n");
  CHECK_FALSE(editor.unnamed_register().linewise); // charwise selection
}

TEST_CASE("registers: line deletes shift the numbered stack") {
  Document doc;
  doc.insert(0, "one\ntwo\nthree\n");
  Editor editor(doc);
  editor.select_line();
  editor.delete_selection(); // dd: "1 = "one\n"
  editor.on_key_action(otter::editor::Key_action::right, false);
  editor.select_line();
  editor.delete_selection();                 // "1 = "two\n", "2 = "one\n"
  CHECK(editor.register_text(2) == "two\n"); // "1
  CHECK(editor.register_text(3) == "one\n"); // "2
  CHECK(editor.register_text(0) == "two\n"); // unnamed mirrors "1
  CHECK(editor.register_text(11).empty());   // "- untouched by dd
}

TEST_CASE("registers: within-one-line deletes land in the small register") {
  Document doc;
  doc.insert(0, "one\ntwo\n");
  Editor editor(doc);
  editor.select_char_forward(); // mark 'o'
  editor.delete_selection();    // x: "- = "o", "1-9 untouched
  CHECK(editor.register_text(11) == "o");
  CHECK(editor.register_text(2).empty());
  CHECK(editor.register_text(0) == "o");
}

TEST_CASE("registers: undo and redo leave them alone") {
  Document doc;
  doc.insert(0, "keep\n");
  Editor editor(doc);
  editor.select_char_forward();
  editor.delete_selection(); // "- = "k"
  CHECK(editor.register_text(0) == "k");
  editor.undo();
  editor.redo();
  CHECK(editor.register_text(0) == "k"); // session state, untouched
}

TEST_CASE("registers: large texts spill into payloads.bin") {
  const std::string dir = otter::test::fresh_temp_dir("otter_reg_spill");
  Document doc;
  doc.insert(0, "keep\n");
  Editor editor(doc);
  REQUIRE(editor.open_history(dir, otter::history::sha256_hex("keep\n")));
  const std::string big(64 * 1024, 'y');
  doc.insert(5, big);
  editor.on_click(5, false);
  CHECK(editor.select_range(5, 5 + big.size()));
  CHECK(editor.delete_selection()); // "delete" tag: the register fills

  // a streamed delete is treated as line-wise (conservative): the "1
  // register holds ONE payload reference, not 64 KiB of bytes
  editor.wait_pending_edits(); // the background stream completes
  CHECK(editor.registers()[2].parts.size() == 1);
  CHECK(editor.registers()[2].parts.front().index() == 1); // Payload_ref
  CHECK(editor.register_text(2) == big);
  CHECK(editor.register_text(0) == big); // unnamed mirrors it
  CHECK(editor.paste_unnamed());
  CHECK(editor.undo());
  drain_history(editor); // the pasted insert unwinds
}

TEST_CASE("journal payload cache: the setter re-bounds the running journal") {
  const std::string dir = otter::test::fresh_temp_dir("otter_editor_cache");
  Document doc;
  doc.insert(0, "keep\n");
  Editor editor(doc);
  REQUIRE(editor.open_history(dir, otter::history::sha256_hex("keep\n")));
  // The running journal opened with the 32 MiB default, so both 64 KiB
  // payloads sit in its LRU.
  auto &journal = *editor.journal_;
  const std::string a(64 * 1024, 'a');
  const std::string b(64 * 1024, 'b');
  auto ref1 = journal.append_payload(a);
  REQUIRE(ref1.has_value());
  auto ref2 = journal.append_payload(b);
  REQUIRE(ref2.has_value());
  auto read1 =
      journal.read_payload(*ref1, [](std::string_view) { return true; });
  REQUIRE(read1.has_value());
  auto read2 =
      journal.read_payload(*ref2, [](std::string_view) { return true; });
  REQUIRE(read2.has_value());
  CHECK(journal.payload_cache_used() == 2 * 64 * 1024);

  // The editor setter reaches the RUNNING journal (not only journals
  // opened later): the shrink evicts down to the new bound.
  editor.set_journal_payload_cache_bytes(64 * 1024);
  CHECK(journal.payload_cache_used() == 64 * 1024);

  // Growing lifts the cap; the evicted ref returns without eviction.
  editor.set_journal_payload_cache_bytes(3 * 64 * 1024);
  auto back1 =
      journal.read_payload(*ref1, [](std::string_view) { return true; });
  REQUIRE(back1.has_value());
  auto back2 =
      journal.read_payload(*ref2, [](std::string_view) { return true; });
  REQUIRE(back2.has_value());
  CHECK(journal.payload_cache_used() == 2 * 64 * 1024);
}

TEST_CASE("progressive paste: a huge register inserts across frames") {
  const std::string dir =
      otter::test::fresh_temp_dir("otter_progressive_paste");
  Document doc;
  doc.insert(0, "head\n");
  Editor editor(doc);
  REQUIRE(editor.open_history(dir, otter::history::sha256_hex("head\n")));
  const std::string big(16u << 20, 'p'); // 16 MiB: two frames at least
  doc.insert(5, big);
  editor.on_click(5, false);
  CHECK(editor.select_range(5, 5 + big.size()));
  CHECK(editor.delete_selection()); // streamed cut: the register holds a ref
  editor.wait_pending_edits();
  CHECK(editor.paste_unnamed()); // > 1 MiB: the progressive path
  CHECK(editor.paste_active());
  while (editor.paste_active())
    editor.advance_paste(); // the frame loop's per-slice advance
  CHECK(doc.text_in_range(0, doc.byte_length()) == "head\n" + big);
  CHECK(editor.undo());
  drain_history(editor); // one undo step for the whole paste
  CHECK(editor.redo());
  drain_history(editor);
  CHECK(doc.text_in_range(0, doc.byte_length()) == "head\n" + big);
}

TEST_CASE("bulk producers are mutually exclusive") {
  // A replay owns the shared pipeline: a paste must refuse, never interleave.
  {
    const std::string dir = otter::test::fresh_temp_dir("otter_bulk_replay");
    Document doc;
    doc.insert(0, "head\n");
    Editor editor(doc);
    REQUIRE(editor.open_history(dir, otter::history::sha256_hex("head\n")));
    const std::string big(2u << 20, 'r');
    doc.insert(5, big);
    editor.on_click(5, false);
    REQUIRE(editor.select_range(5, doc.byte_length()));
    REQUIRE(editor.delete_selection()); // streamed cut: a >1 MiB undo record
    editor.wait_pending_edits();
    REQUIRE_FALSE(editor.unnamed_register().parts.empty());
    REQUIRE(editor.undo());
    REQUIRE(editor.history_replay_active());
    CHECK_FALSE(editor.paste_unnamed()); // the replay owns the pipeline
    drain_history(editor);
    CHECK(doc.text_in_range(0, doc.byte_length()) == "head\n" + big);
  }
  // A paste owns it: undo queues instead of running mid-insert.
  {
    Document doc;
    doc.insert(0, "head\n");
    Editor editor(doc); // memory journal + temp payload store
    std::vector<otter::history::Text_slot> parts;
    parts.push_back(otter::history::Text_slot{std::string(2u << 20, 'p')});
    editor.write_yank_register_parts(std::move(parts), /*linewise=*/false);
    REQUIRE(editor.paste_unnamed()); // > 1 MiB: the progressive path
    REQUIRE(editor.paste_active());
    CHECK_FALSE(editor.undo()); // queued, not executed mid-paste
    while (editor.paste_active())
      editor.advance_paste();
    editor.service_pending_edits(); // the queued undo starts now...
    drain_history(editor);          // ...and its >1 MiB replay drains
    CHECK(doc.text_in_range(0, doc.byte_length()) == "head\n");
  }
}

TEST_CASE("replay chain commits steps in order") {
  const std::string dir = otter::test::fresh_temp_dir("otter_replay_chain");
  Document doc;
  Editor editor(doc);
  REQUIRE(editor.open_history(dir, otter::history::sha256_hex("")));
  const std::string a(1100u << 10, 'a'); // > 1 MiB each: neither fits a tick
  const std::string b(1100u << 10, 'b');
  CHECK(editor.on_text_input(a));                             // "typing"
  editor.flush_idle_history(otter::history::now_ms() + 1000); // seal
  CHECK(editor.on_text_input(b));                             // "typing+"
  editor.end_typing_run(); // one undo step spanning both records
  REQUIRE(editor.save_point().has_value());
  CHECK(*editor.save_point() == 2);
  REQUIRE(editor.undo()); // walks the coalesced run (two replay steps)
  REQUIRE(editor.history_replay_active());
  // The first 1 MiB tick cannot finish a 1.1 MiB step: no commit yet.
  REQUIRE(editor.save_point().has_value());
  CHECK(*editor.save_point() == 2);
  // As the chain drains, the head tracks the step boundary exactly: it can
  // only reach 1 once the extra record is gone, and 0 only at the end.
  while (editor.history_replay_active()) {
    editor.advance_history_replay();
    const std::uint64_t head = *editor.save_point();
    const std::size_t len = doc.byte_length();
    if (head == 2)
      CHECK(len > a.size()); // step 1 still in flight
    else if (head == 1) {
      CHECK(len <= a.size()); // step 1 fully applied...
      CHECK(len > 0);         // ...step 2 not finished
    } else
      CHECK(len == 0);
  }
  CHECK(*editor.save_point() == 0);
  CHECK(doc.byte_length() == 0);
}

TEST_CASE("mid-replay head stays uncommitted") {
  const std::string dir = otter::test::fresh_temp_dir("otter_replay_head");
  Document doc;
  doc.insert(0, "head\n");
  Editor editor(doc);
  REQUIRE(editor.open_history(dir, otter::history::sha256_hex("head\n")));
  const std::string big(2u << 20, 'h');
  doc.insert(5, big);
  editor.on_click(5, false);
  REQUIRE(editor.select_range(5, doc.byte_length()));
  REQUIRE(editor.delete_selection()); // the >1 MiB undo record
  editor.wait_pending_edits();
  const auto saved = editor.save_point();
  REQUIRE(saved.has_value());
  CHECK(*saved == 1);
  REQUIRE(editor.undo());
  REQUIRE(editor.history_replay_active());
  // A partial replay must leave the journal head where the cut left it: no
  // HEAD_MOVE until the step's finish().
  CHECK(editor.save_point() == saved);
  drain_history(editor);
  REQUIRE(editor.save_point().has_value());
  CHECK(*editor.save_point() == 0);
  CHECK(doc.text_in_range(0, doc.byte_length()) == "head\n" + big);
}

TEST_CASE("chunk queue reset reseeds the frame budget") {
  otter::editor::Chunk_queue queue;
  CHECK(queue.frame_budget() == (1u << 20));
  queue.enqueue(otter::history::Text_slot{std::string(2u << 20, 'x')});
  // Overshooting the wall-clock cap halves the adaptive meter, so the next
  // job must reseed it rather than inherit the shrunk budget.
  (void)queue.drain([](const otter::editor::Chunk_queue::Slice &) {
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
  });
  CHECK(queue.frame_budget() == (512u << 10));
  queue.reset();
  CHECK(queue.frame_budget() == (1u << 20));
  CHECK(queue.empty());
  CHECK(queue.total() == 0);
  CHECK(queue.inserted() == 0);
}

TEST_CASE("streamed cut on a memory journal (deferred session)") {
  // The 2 GiB desktop case: a streamed file opens with a RAM journal
  // (no manifest yet); a big cut must stream into the temp store, not
  // fall back to materializing the whole run.
  Document doc;
  doc.insert(0, "head\n");
  Editor editor(doc); // no open_history: memory journal + temp store
  const std::string big(2u << 20, 'q'); // 2 MiB
  doc.insert(5, big);
  editor.on_click(5, false);
  CHECK(editor.select_range(5, 5 + big.size()));
  CHECK(editor.delete_selection());
  editor.wait_pending_edits();
  CHECK(editor.undo());
  drain_history(editor);
  CHECK(doc.text_in_range(0, doc.byte_length()) == "head\n" + big);
  CHECK(editor.redo());
  drain_history(editor);
  CHECK(doc.text_in_range(0, doc.byte_length()) == "head\n");
}

TEST_CASE("streamed cut on a mapped document streams to the store") {
  // The desktop 2 GiB case in miniature: a mapped document with a memory
  // journal; the big cut must stream (not fall back to materializing).
  std::string content = "head\n";
  content += std::string(2u << 20, 'm');
  otter::test::Mapped_blob blob =
      otter::test::make_blob("otter_mapped_cut.txt", content);
  Document doc;
  doc.open_mapped(blob.file, 64 * 1024);
  REQUIRE(doc.streaming());
  Editor editor(doc); // memory journal + temp payload store
  editor.on_click(5, false);
  CHECK(editor.select_range(5, doc.byte_length()));
  CHECK(editor.delete_selection());
  editor.wait_pending_edits();
  CHECK(doc.text_in_range(0, doc.byte_length()) == "head\n");
  CHECK(editor.undo());
  drain_history(editor);
  CHECK(doc.text_in_range(0, doc.byte_length()) == content);
}

TEST_CASE("streamed cut past one segment (GiB scale)") {
  if (std::getenv("OTTER_BIG_TEST") == nullptr)
    return; // opt-in: allocates >1 GiB
  Document doc;
  doc.insert(0, "head\n");
  Editor editor(doc);                      // memory journal + temp store
  const std::string big(1300u << 20, 'z'); // 1.3 GiB: two segments
  doc.insert(5, big);
  editor.on_click(5, false);
  CHECK(editor.select_range(5, doc.byte_length()));
  CHECK(editor.delete_selection());
  editor.wait_pending_edits();
  CHECK(editor.undo());
  drain_history(editor);
  CHECK(doc.text_in_range(0, doc.byte_length()) == "head\n" + big);
}

TEST_CASE("progressive paste past one segment (GiB scale)") {
  if (std::getenv("OTTER_BIG_TEST") == nullptr)
    return; // opt-in: allocates >1 GiB
  std::string content = "head\n";
  // 64-byte lines, like the user's real 2 GiB document
  for (std::size_t i = 0; i < (1300u << 20) / 64; ++i)
    content +=
        "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcd\n";
  otter::test::Mapped_blob blob =
      otter::test::make_blob("otter_mapped_paste.txt", content);
  Document doc;
  doc.open_mapped(blob.file, 64 * 1024);
  REQUIRE(doc.streaming());
  Editor editor(doc); // memory journal + temp payload store
  editor.on_click(5, false);
  CHECK(editor.select_range(5, doc.byte_length()));
  CHECK(editor.delete_selection());
  editor.wait_pending_edits();
  const auto t0 = std::chrono::steady_clock::now();
  CHECK(editor.paste_unnamed());
  while (editor.paste_active())
    editor.advance_paste();
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - t0)
                      .count();
  std::fprintf(stderr, "[bigpaste] %lld ms for %zu MiB\n",
               static_cast<long long>(ms),
               static_cast<std::size_t>(doc.byte_length() >> 20));
  CHECK(doc.byte_length() == content.size());
}

TEST_CASE("paste slice micro probe (profiling)") {
  if (std::getenv("OTTER_BIG_TEST") == nullptr)
    return; // opt-in
  std::string content = "head\n";
  content += std::string(1100u << 20, 'm'); // just past one segment
  otter::test::Mapped_blob blob =
      otter::test::make_blob("otter_probe_paste.txt", content);
  Document doc;
  doc.open_mapped(blob.file, 64 * 1024);
  REQUIRE(doc.streaming());
  Editor editor(doc);
  editor.on_click(5, false);
  CHECK(editor.select_range(5, doc.byte_length()));
  CHECK(editor.delete_selection());
  editor.wait_pending_edits();
  CHECK(editor.paste_unnamed());
  for (int i = 0; i < 3 && editor.paste_active(); ++i)
    editor.advance_paste();
  fprintf(stderr, "[probe] slices done, active=%d\n",
          (int)editor.paste_active());
}

TEST_CASE("G jump on a streamed GiB document is fast") {
  if (std::getenv("OTTER_BIG_TEST") == nullptr)
    return; // opt-in
  std::string content;
  for (std::size_t i = 0; i < (1100u << 20) / 64; ++i)
    content +=
        "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcd\n";
  otter::test::Mapped_blob blob =
      otter::test::make_blob("otter_mapped_g.txt", content);
  Document doc;
  doc.open_mapped(blob.file, 64 * 1024);
  REQUIRE(doc.streaming());
  Editor editor(doc);
  // Incomplete index (no App loop pumps the background scan here): G lands
  // on the last CONFIRMED line — the user's rule — and never scans.
  const std::size_t known = doc.known_line_count();
  const auto t0 = std::chrono::steady_clock::now();
  CHECK(editor.move_doc_end());
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - t0)
                      .count();
  fprintf(stderr, "[G] incomplete move_doc_end %lld ms\n",
          static_cast<long long>(ms));
  CHECK(editor.cursor().line(doc) + 1 == known);
  CHECK(ms < 100);
  // A completed index jumps to the true end, still without a scan.
  REQUIRE(doc.line_count() > 1000);
  const auto t1 = std::chrono::steady_clock::now();
  CHECK(editor.move_doc_end());
  const auto ms2 = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - t1)
                       .count();
  fprintf(stderr, "[G] complete move_doc_end %lld ms\n",
          static_cast<long long>(ms2));
  CHECK(editor.cursor().line(doc) > 0);
  CHECK(ms2 < 100);
}

TEST_CASE("the line index keeps up with a giant paste") {
  if (std::getenv("OTTER_BIG_TEST") == nullptr)
    return; // opt-in
  std::string content = "head\n";
  for (std::size_t i = 0; i < (1100u << 20) / 64; ++i)
    content +=
        "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcd\n";
  otter::test::Mapped_blob blob =
      otter::test::make_blob("otter_frontier.txt", content);
  Document doc;
  doc.open_mapped(blob.file, 64 * 1024);
  REQUIRE(doc.streaming());
  Editor editor(doc);
  editor.on_click(5, false);
  CHECK(editor.select_range(5, doc.byte_length()));
  CHECK(editor.delete_selection());
  editor.wait_pending_edits();
  CHECK(editor.paste_unnamed());
  while (editor.paste_active())
    editor.advance_paste();
  // the paste extended the scanned frontier: queries near the tail are
  // cheap, and a one-line motion from the top lands on line 1
  const auto t0 = std::chrono::steady_clock::now();
  const auto [tail_line, tail_col] = doc.offset_to_line_col(doc.byte_length());
  const auto tail_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - t0)
                           .count();
  fprintf(stderr, "[frontier] tail line=%zu col=%zu in %lld ms\n", tail_line,
          tail_col, (static_cast<long long>(tail_ms)));
  CHECK(tail_ms < 2500); // -O0 cold walk acceptance
  CHECK(editor.move_doc_start());
  CHECK(editor.on_key_action(otter::editor::Key_action::down));
  CHECK(editor.cursor().line(doc) == 1);
}

TEST_CASE("caret survives the giant cut/paste/undo flow") {
  if (std::getenv("OTTER_BIG_TEST") == nullptr)
    return; // opt-in
  std::string content = "head\n";
  for (std::size_t i = 0; i < (1100u << 20) / 64; ++i)
    content +=
        "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcd\n";
  otter::test::Mapped_blob blob =
      otter::test::make_blob("otter_caret_flow.txt", content);
  Document doc;
  doc.open_mapped(blob.file, 64 * 1024);
  REQUIRE(doc.streaming());
  Editor editor(doc);
  const auto check_caret = [&](const char *step) {
    const std::size_t byte = editor.cursor().byte();
    fprintf(stderr, "[caret] %s: line=%zu col=%zu byte=%zu len=%zu\n", step,
            editor.cursor().line(doc), editor.cursor().char_col(doc), byte,
            doc.byte_length());
    CHECK(byte <= doc.byte_length());
  };
  editor.on_click(5, false);
  CHECK(editor.select_range(5, doc.byte_length()));
  CHECK(editor.delete_selection());
  editor.wait_pending_edits();
  check_caret("after cut");
  CHECK(editor.paste_unnamed());
  while (editor.paste_active())
    editor.advance_paste();
  check_caret("after paste");
  CHECK(editor.undo());
  drain_history(editor);
  check_caret("after undo");
  CHECK(editor.redo());
  drain_history(editor);
  check_caret("after redo");
  CHECK(editor.move_doc_start());
  check_caret("after gg");
  CHECK(editor.on_key_action(otter::editor::Key_action::down));
  check_caret("after j");
  // idle shape maintenance: the edit storm degenerated the tree; the
  // rebuild must leave a healthy shape and an intact document
  fprintf(stderr, "[shape] depth before maintenance=%zu\n",
          doc.measured_depth());
  const auto tail_before = doc.offset_to_line_col(doc.byte_length());
  doc.maintain_shape();
  fprintf(stderr, "[shape] depth after maintenance=%zu\n",
          doc.measured_depth());
  CHECK(doc.byte_length() == content.size());
  // the rebuild preserves content: the tail resolves identically
  CHECK(doc.offset_to_line_col(doc.byte_length()) == tail_before);
}

TEST_CASE("mid-paste motion keeps the user's caret") {
  if (std::getenv("OTTER_BIG_TEST") == nullptr)
    return; // opt-in
  std::string content = "head\n";
  for (std::size_t i = 0; i < (1100u << 20) / 64; ++i)
    content +=
        "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcd\n";
  otter::test::Mapped_blob blob =
      otter::test::make_blob("otter_midmove.txt", content);
  Document doc;
  doc.open_mapped(blob.file, 64 * 1024);
  REQUIRE(doc.streaming());
  Editor editor(doc);
  editor.on_click(5, false);
  CHECK(editor.select_range(5, doc.byte_length()));
  CHECK(editor.delete_selection());
  editor.wait_pending_edits();
  CHECK(editor.paste_unnamed());
  CHECK(editor.paste_active());
  editor.advance_paste(); // a slice lands while the caret sits at the end
  CHECK(editor.move_doc_start());
  CHECK(editor.on_key_action(otter::editor::Key_action::down));
  CHECK(editor.cursor().line(doc) == 1);
  while (editor.paste_active())
    editor.advance_paste(); // the remaining slices must not yank it back
  fprintf(stderr, "[midmove] final line=%zu col=%zu\n",
          editor.cursor().line(doc), editor.cursor().char_col(doc));
  CHECK(editor.cursor().line(doc) == 1);
}

TEST_CASE("G without a completed index never scans") {
  if (std::getenv("OTTER_BIG_TEST") == nullptr)
    return; // opt-in
  std::string content;
  for (std::size_t i = 0; i < (1100u << 20) / 65; ++i)
    content +=
        "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcd\n";
  otter::test::Mapped_blob blob =
      otter::test::make_blob("otter_g_bounded.txt", content);
  Document doc;
  doc.open_mapped(blob.file, 64 * 1024);
  REQUIRE(doc.streaming());
  Editor editor(doc);
  // no poll calls: the background scan never ran, the index is incomplete
  REQUIRE_FALSE(doc.line_index_complete());
  const auto t0 = std::chrono::steady_clock::now();
  CHECK(editor.move_doc_end());
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - t0)
                      .count();
  fprintf(stderr, "[G-bounded] %lld ms, line=%zu\n",
          (static_cast<long long>(ms)), editor.cursor().line(doc));
  CHECK(ms < 200);
  CHECK(editor.cursor().line(doc) + 1 == doc.known_line_count());
}

TEST_CASE("a cursor byte beyond the document clamps at placement") {
  // The (line, col) era clamped a stale display position against the known
  // line count (and once threw out_of_range — an uncaught throw aborted the
  // editor on a live 2 GiB session). The byte cursor cannot go stale: the
  // stored byte is the authority, and every placement path (click, range)
  // clamps it against the document length instead.
  {
    Document doc;
    doc.set_text("aaa\nbbb\nccc\n");
    Editor editor(doc);
    CHECK_NOTHROW(editor.on_click(9999));
    CHECK(editor.cursor().byte() == doc.byte_length());
    CHECK_NOTHROW(editor.select_range(1, 9999));
    CHECK(editor.cursor().byte() == doc.byte_length());
    // a raw Cursor stores what it is given (storage is not clamped); the
    // derived views of a legal byte still convert exactly
    Cursor c{4};
    CHECK(c.byte() == 4);
    CHECK(c.line(doc) == 1);
    CHECK(c.char_col(doc) == 0);
  }
  {
    std::string text;
    for (std::size_t i = 0; i < 64; ++i)
      text +=
          "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcd\n";
    otter::test::Mapped_blob blob =
        otter::test::make_blob("otter_stale_cursor.txt", text);
    Document doc;
    doc.open_mapped(blob.file, 64);
    REQUIRE(doc.streaming());
    Editor editor(doc);
    // a placement far past the scanned frontier never scans: snap_boundary
    // walks single bytes and place_cursor compares lengths only
    const std::size_t known_before = doc.known_line_count();
    CHECK_NOTHROW(editor.on_click(999999));
    CHECK(editor.cursor().byte() == doc.byte_length());
    CHECK(doc.known_line_count() == known_before); // zero new lines scanned
    // ... and motion near the frontier stays local (T8's contract)
    CHECK(editor.move_doc_start());
    CHECK(editor.cursor().byte() == 0);
    CHECK(doc.known_line_count() == known_before);
    CHECK(editor.on_key_action(Key_action::down));
    CHECK(editor.cursor().byte() == 63); // line 1 starts at byte 63
    // Bounded discovery (T8): exists() scans only to the target line and
    // the line-length probe scans one line past it — never the unscanned
    // remainder (gigabytes on a real file).
    CHECK(doc.known_line_count() <= known_before + 2);
  }
}

TEST_CASE("T1: edits above keep the parked caret byte exact") {
  // Byte authority: the caret is stored as a byte and only the remap
  // arithmetic moves it — never a re-derivation from a stale display
  // position. The primary parks on the empty tail line (its own del is a
  // zero-width no-op there), so the extra caret's edit above is the only
  // mutation and the parked byte must ride the -2 shift exactly.
  Document doc;
  doc.set_text("αα\nβββ\nγγγ\n");
  Editor editor(doc);
  const std::size_t parked = doc.byte_length(); // 19: the empty tail line
  REQUIRE(editor.select_range(parked, parked));
  REQUIRE(editor.add_cursor_at(0));
  REQUIRE(editor.on_key_action(Key_action::del));
  CHECK(doc.text_in_range(0, doc.byte_length()) == "α\nβββ\nγγγ\n");
  CHECK(editor.cursor().byte() == parked - 2);
  CHECK(editor.cursor().line(doc) == 3);
  CHECK(editor.cursor().char_col(doc) == 0);
  // undo restores the text AND the parked byte
  REQUIRE(editor.undo());
  CHECK(editor.cursor().byte() == parked);
}

TEST_CASE("T2: a large delete above keeps the parked caret byte exact") {
  // 300 numbered lines; the primary parked on the empty tail line (its own
  // linewise del is a zero-width no-op there); a 100-line linewise delete
  // above, applied as ONE multi-run apply_edits (the byte remap only - no
  // (line, col) re-derivation to go stale).
  std::string text;
  for (std::size_t i = 0; i < 300; ++i)
    text += "line " + std::to_string(i) + "\n";
  Document doc;
  doc.set_text(text);
  Editor editor(doc);
  const std::size_t parked = doc.byte_length(); // the empty tail line
  REQUIRE(editor.select_range(parked, parked));
  for (int i = 99; i >= 0; --i)
    REQUIRE(editor.add_cursor_at(shadow::line_start(text, i)));
  REQUIRE(editor.select_line());
  REQUIRE(editor.delete_selection());
  const std::size_t removed = shadow::line_start(text, 100);
  CHECK(doc.text_in_range(0, doc.byte_length()) == text.substr(removed));
  // the primary rode the remap exactly: minus the removed bytes, now on
  // the new tail (line 200 = "line 299"); the derived views agree
  CHECK(editor.cursor().byte() == parked - removed);
  CHECK(editor.cursor().line(doc) == 200);
  CHECK(doc.text_in_range(editor.cursor().byte() - 9, editor.cursor().byte()) ==
        "line 299\n");
  // one undo step restores the text AND the parked byte
  REQUIRE(editor.undo());
  CHECK(editor.cursor().byte() == parked);
  CHECK(doc.text_in_range(0, doc.byte_length()) == text);
}

TEST_CASE("T3: desired_col survives up/down and clamps to the target line "
          "(char columns)") {
  // "ααα\nxy\nββββ\n": line 0 = 7 bytes (3 chars), line 1 = 3 bytes
  // (2 chars), line 2 = 9 bytes (4 chars); bytes: line1 at 7, line2 at 10,
  // EOF 19.
  Document doc;
  doc.set_text("ααα\nxy\nββββ\n");
  Editor editor(doc);
  // parked at the EOL position of line 0 (byte 6, char col 3)
  REQUIRE(editor.select_range(6, 6));
  REQUIRE(editor.cursor().char_col(doc) == 3);
  // down: col 3 clamps to line 1's 2 chars → the '\n' byte (9)
  REQUIRE(editor.on_key_action(Key_action::down));
  CHECK(editor.cursor().byte() == 9);
  CHECK(editor.cursor().line(doc) == 1);
  CHECK(editor.cursor().char_col(doc) == 2);
  // down again: the remembered 3 lands col 3 of the 4-char β line (byte 16)
  REQUIRE(editor.on_key_action(Key_action::down));
  CHECK(editor.cursor().byte() == 16);
  CHECK(editor.cursor().char_col(doc) == 3);
  // up: the memory survives the short line both ways
  REQUIRE(editor.on_key_action(Key_action::up));
  CHECK(editor.cursor().byte() == 9);
  REQUIRE(editor.on_key_action(Key_action::up));
  CHECK(editor.cursor().byte() == 6);
  CHECK(editor.cursor().char_col(doc) == 3);
  // a horizontal move clears the memory: down now follows the CURRENT col
  REQUIRE(editor.on_key_action(Key_action::left));
  CHECK(editor.cursor().byte() == 4); // prev char (α spans bytes 4-5)
  REQUIRE(editor.on_key_action(Key_action::down));
  CHECK(editor.cursor().byte() == 9);
  REQUIRE(editor.on_key_action(Key_action::down));
  CHECK(editor.cursor().byte() == 14);
  // home clears the memory too...
  REQUIRE(editor.on_key_action(Key_action::home));
  CHECK(editor.cursor().byte() == 10);
  // ... a trip through the empty last line keeps nothing: down clamps to
  // col 0 at EOF and up comes back to col 0 (want was re-taken from col 0)
  REQUIRE(editor.on_key_action(Key_action::down));
  CHECK(editor.cursor().byte() == 19);
  REQUIRE(editor.on_key_action(Key_action::up));
  CHECK(editor.cursor().byte() == 10);
  // an edit clears the memory: typing lands after the text, then down uses
  // the typed col (1), not the remembered one
  REQUIRE(editor.on_text_input("Z"));
  CHECK(editor.cursor().byte() == 11);
  REQUIRE(editor.on_key_action(Key_action::down));
  CHECK(editor.cursor().byte() == 20); // line 3 (empty): col 1 clamps to 0
}

TEST_CASE("T4: add_cursor_above/below keep multibyte columns") {
  Document doc;
  doc.set_text("ααα\nβββ\nγγγ\n"); // 7-byte lines; char N at byte 2N
  Editor editor(doc);
  // primary at line 1 char 1 (byte 9)
  REQUIRE(editor.select_range(9, 9));
  REQUIRE(editor.add_cursor_above());
  REQUIRE(editor.selections().size() == 2);
  CHECK(editor.selections()[1].caret.byte() == 2); // line 0 char 1
  CHECK(editor.selections()[1].caret.line(doc) == 0);
  CHECK(editor.selections()[1].caret.char_col(doc) == 1);
  REQUIRE(editor.clear_extra_cursors());
  REQUIRE(editor.add_cursor_below());
  REQUIRE(editor.selections().size() == 2);
  CHECK(editor.selections()[1].caret.byte() == 16); // line 2 char 1
  CHECK(editor.selections()[1].caret.line(doc) == 2);
  CHECK(editor.selections()[1].caret.char_col(doc) == 1);
  // a SELECTION clones both ends: anchor (line 1 col 0) and caret (col 1)
  REQUIRE(editor.select_range(7, 9));
  REQUIRE(editor.add_cursor_below());
  REQUIRE(editor.selections().size() == 2);
  CHECK(editor.selections()[1].anchor.byte() == 14); // line 2 col 0
  CHECK(editor.selections()[1].caret.byte() == 16);  // line 2 col 1
}

TEST_CASE("T7: undo/redo restore the caret byte across multibyte lines") {
  Document doc;
  doc.set_text("αα\nβββ\nγγγ\n");
  Editor editor(doc);
  // parked at line 1 col 0 (byte 5)
  REQUIRE(editor.select_range(5, 5));
  REQUIRE(editor.on_text_input("XY"));
  CHECK(editor.cursor().byte() == 7);
  CHECK(editor.cursor().line(doc) == 1);
  CHECK(editor.cursor().char_col(doc) == 2);
  REQUIRE(editor.undo());
  CHECK(editor.cursor().byte() == 5); // the journal's cursor_before byte
  CHECK(editor.cursor().line(doc) == 1);
  CHECK(editor.cursor().char_col(doc) == 0);
  REQUIRE(editor.redo());
  CHECK(editor.cursor().byte() == 7); // the journal's cursor_after byte
  CHECK(editor.cursor().char_col(doc) == 2);
}

TEST_CASE("T9: multi-cursor edits write back byte carets equal to the shadow") {
  Document doc;
  std::string s = "αα\nβββ\nγγγ\nγγγ\n";
  doc.set_text(s);
  Editor editor(doc);
  // shadow model: one std::string plus a byte per selection (ascending)
  std::vector<std::size_t> cur{2, 7, 11, 19};
  REQUIRE(editor.select_range(cur[0], cur[0]));
  for (std::size_t i = 1; i < 4; ++i)
    REQUIRE(editor.add_cursor_at(cur[i]));
  const auto expect = [&] {
    for (std::size_t i = 0; i < cur.size(); ++i) {
      CHECK_MESSAGE(editor.selections()[i].caret.byte() == cur[i], "sel ", i,
                    ": got ", editor.selections()[i].caret.byte(), " want ",
                    cur[i]);
      CHECK(editor.selections()[i].caret.line(doc) ==
            shadow::line_of(s, cur[i]));
      CHECK(editor.selections()[i].caret.char_col(doc) ==
            shadow::col_of(s, cur[i]));
    }
  };
  expect(); // the starting set agrees with the shadow
  // step A — type one multibyte char at every cursor (the insert shift)
  REQUIRE(editor.on_text_input("中"));
  for (std::size_t i = cur.size(); i-- > 0;) {
    s.insert(cur[i], "中");
    cur[i] += 3;
    for (std::size_t j = i + 1; j < cur.size(); ++j)
      cur[j] += 3; // bytes inserted BELOW shift the higher cursors
  }
  expect();
  // step B — del at every cursor: independent runs; the EOL del joins the
  // next line by eating the '\n' (mirrors Editor's del exactly)
  REQUIRE(editor.on_key_action(Key_action::del));
  const std::vector<std::size_t> before = cur;
  for (std::size_t i = cur.size(); i-- > 0;) {
    const std::size_t c = before[i];
    const std::size_t line = shadow::line_of(s, c);
    const std::size_t le =
        shadow::line_start(s, line) + shadow::line_at(s, line).size(); // BYTES
    std::size_t n = 0;
    if (c < le) {
      n = shadow::advance(s, c) - c;
      s.erase(c, n);
    } else if (line + 1 < shadow::lines(s)) {
      n = 1;
      s.erase(c, 1); // the join eats the '\n'
    }
    for (std::size_t j = i + 1; j < cur.size(); ++j)
      cur[j] -= n; // bytes removed BELOW shift the higher cursors
  }
  expect();
  CHECK_MESSAGE(doc.text_in_range(0, doc.byte_length()) == s, "content got=[",
                doc.text_in_range(0, doc.byte_length()), "] want=[", s, "]");
  // one undo reverts step B; the primary keeps its pre-step byte
  REQUIRE(editor.undo());
  CHECK(editor.cursor().byte() == 5);
}

TEST_CASE("T10: state() derives the status line/col from the stored byte, "
          "frame-stably") {
  Document doc;
  doc.set_text("αα\nβββ\nγγγ\n");
  Editor editor(doc);
  REQUIRE(editor.select_range(9, 9)); // line 1, char col 2 (byte 9)
  const auto st1 = editor.state();
  CHECK(st1.cursor_line == 1);
  CHECK(st1.cursor_char_col == 2);
  const auto st2 = editor.state(); // repeated calls: no drift, no mutation
  CHECK(st2.cursor_line == st1.cursor_line);
  CHECK(st2.cursor_char_col == st1.cursor_char_col);
  REQUIRE(editor.on_text_input("中")); // inserted at byte 9; caret rides
  const auto st3 = editor.state();
  CHECK(st3.cursor_line == 1);
  CHECK(st3.cursor_char_col == 3);
  CHECK(st3.line_count == 4);
  CHECK(st3.line_count_complete);
  CHECK(st3.cursor_count == 1);
}

TEST_CASE("bulk shrink below the caret leaves derivation safe and storage "
          "byte-authoritative") {
  // The bulk-shrink window: a rewrite that bypasses apply_edits (undo
  // replay's per-tick erase, set_text) drops byte_length BELOW a stored
  // caret byte without remapping. The deleted (line, col)-era
  // known_line_count clamp guarded this lazily at derive time; the guard is
  // on the derive side now. Derivation must clamp instead of throwing; the
  // stored byte stays byte-authoritative (unclamped on purpose) until a
  // convergence point (the replay drain completion's place_cursor) re-clamps.
  Document doc;
  doc.set_text("hello world\nsecond line\n");
  Editor editor(doc);
  REQUIRE(editor.move_doc_end());
  REQUIRE(editor.cursor().byte() == doc.byte_length());
  // Direct rewrite, NOT apply_edits: erase past the caret's stored byte
  // straight on the document, exactly what a replay tick does.
  doc.erase(5, doc.byte_length() - 5);
  REQUIRE(doc.text_in_range(0, doc.byte_length()) == "hello");
  // Derivation clamps to the shrunken EOF: no throw, (line, char col) of
  // the clamped byte.
  std::size_t line = 0;
  CHECK_NOTHROW(line = editor.cursor().line(doc));
  CHECK(line == 0);
  CHECK_NOTHROW(line = editor.cursor().char_col(doc));
  CHECK(line == 5);
  const auto st = editor.state();
  CHECK(st.cursor_line == 0);
  CHECK(st.cursor_char_col == 5);
  // Storage stays byte-authoritative; the next convergence point re-clamps
  // (clamp + boundary snap), which is the exact drain-completion behavior.
  CHECK(editor.cursor().byte() == 24);
  CHECK(editor.cursor().byte() > doc.byte_length());
}

TEST_CASE("deleting most of a streamed document keeps the cursor usable") {
  std::string text;
  for (std::size_t i = 0; i < 200; ++i)
    text += "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcd\n";
  otter::test::Mapped_blob blob =
      otter::test::make_blob("otter_delete_most.txt", text);
  Document doc;
  doc.open_mapped(blob.file, 64);
  REQUIRE(doc.streaming());
  Editor editor(doc);
  REQUIRE(editor.move_doc_end()); // cursor on the last line
  const std::size_t keep = 64;
  REQUIRE(editor.select_range(0, doc.byte_length() - keep));
  REQUIRE(editor.delete_selection());
  // the byte cursor cannot go stale: whatever the delete shifted, the
  // stored byte stays valid and the derived views never throw
  std::size_t byte = 0;
  CHECK_NOTHROW(byte = editor.cursor().byte());
  CHECK(byte <= doc.byte_length());
  CHECK_NOTHROW(byte = editor.cursor().line(doc));
  CHECK_NOTHROW((void)editor.cursor().char_col(doc));
}

TEST_CASE("a 2 GiB paste and its undo stay mapped (zero copy)") {
  if (std::getenv("OTTER_BIG_TEST") == nullptr)
    return;
  const char *file = std::getenv("OTTER_BIG_FILE");
  if (file == nullptr)
    return;
  auto opened = otter::platform::Mapped_file::open(file);
  REQUIRE(opened);
  auto shared =
      std::make_shared<const otter::platform::Mapped_file>(std::move(*opened));
  Document doc;
  doc.open_mapped(shared);
  Editor editor(doc);
  const auto dump = [&](const char *when) {
    const auto st = doc.rope_stats();
    fprintf(stderr,
            "[trace] %s len=%.0fMiB leaves(mapped=%zu heap=%zu) nodes=%zu "
            "depth=%zu max_leaf=%.1fKiB heap=%.1fMiB\n",
            when, doc.byte_length() / 1048576.0, st.mapped_leaves,
            st.heap_leaves, st.nodes, st.max_depth, st.max_leaf_bytes / 1024.0,
            st.heap_bytes / 1048576.0);
  };
  dump("load");
  REQUIRE(editor.select_range(0, doc.byte_length()));
  REQUIRE(editor.delete_selection());
  editor.wait_pending_edits();
  dump("cut");
  const auto compare_to_file = [&](const char *when) {
    std::ifstream check(file, std::ios::binary);
    REQUIRE(check.good());
    const std::size_t len = doc.byte_length();
    const std::size_t file_len = std::filesystem::file_size(file);
    if (len != file_len) {
      fprintf(stderr, "[trace] %s: LENGTH %zu vs file %zu\n", when, len,
              file_len);
      return false;
    }
    for (std::size_t off = 0; off < len;) {
      const std::size_t take = std::min<std::size_t>(1u << 20, len - off);
      std::string want(take, '\0');
      check.seekg(static_cast<std::streamoff>(off));
      check.read(want.data(), static_cast<std::streamsize>(take));
      const std::string got = doc.text_in_range(off, off + take);
      if (got != want) {
        std::size_t k = 0;
        while (k < got.size() && got[k] == want[k])
          ++k;
        fprintf(stderr, "[trace] %s: MISMATCH at %zu\n", when, off + k);
        return false;
      }
      off += take;
    }
    return true;
  };
  REQUIRE(editor.paste_unnamed());
  int guard = 0;
  while (editor.paste_active() && guard++ < 100000)
    editor.advance_paste();
  dump("paste");
  CHECK(compare_to_file("paste"));
  REQUIRE(editor.undo());
  guard = 0;
  while (editor.history_replay_active() && guard++ < 100000)
    editor.advance_history_replay();
  dump("undo-paste");
  REQUIRE(editor.undo());
  guard = 0;
  while (editor.history_replay_active() && guard++ < 100000)
    editor.advance_history_replay();
  dump("undo-cut");
  CHECK(compare_to_file("undo-cut"));
  // The SAVE path reads the snapshot spans directly (span.mapping->view),
  // not text_in_range: verify that view of the first windows too.
  {
    const otter::document::Document_snapshot snap = doc.snapshot();
    REQUIRE(snap.byte_length == std::filesystem::file_size(file));
    std::ifstream check(file, std::ios::binary);
    bool ok = true;
    std::uint64_t walked = 0;
    for (const auto &span : snap.spans) {
      const std::uint64_t span_len =
          span.mapping ? span.length : span.text.size();
      std::string bytes;
      if (span.mapping)
        bytes = std::string(span.mapping->view(span.file_offset, span.length));
      else
        bytes = span.text;
      if (walked < (8u << 20)) {
        std::string want(bytes.size(), '\0');
        check.seekg(static_cast<std::streamoff>(walked));
        check.read(want.data(), static_cast<std::streamsize>(want.size()));
        if (bytes != want) {
          fprintf(stderr, "[trace] save-span mismatch at %llu\n",
                  static_cast<unsigned long long>(walked));
          ok = false;
          break;
        }
      }
      walked += span_len;
      if (walked >= (8u << 20))
        break;
    }
    CHECK(ok);
  }
  // The restored document must be mapped leaves only, and its bytes must
  // match the file (the save path streams these spans verbatim).
  const auto final_stats = doc.rope_stats();
  CHECK(final_stats.heap_bytes == 0);
  CHECK(final_stats.mapped_leaves > 1000);
  CHECK(doc.line_index_consistent());
  {
    std::ifstream check(file, std::ios::binary);
    REQUIRE(check.good());
    const std::size_t len = doc.byte_length();
    bool identical = len == std::filesystem::file_size(file);
    for (std::size_t off = 0; off < len && identical;) {
      const std::size_t take = std::min<std::size_t>(1u << 20, len - off);
      std::string want(take, '\0');
      check.seekg(static_cast<std::streamoff>(off));
      check.read(want.data(), static_cast<std::streamsize>(take));
      identical = doc.text_in_range(off, off + take) == want;
      if (!identical) {
        const std::string got = doc.text_in_range(off, off + take);
        std::size_t k = 0;
        while (k < got.size() && k < want.size() && got[k] == want[k])
          ++k;
        fprintf(stderr, "[trace] MISMATCH at %zu (window %zu)\n", off + k, off);
        for (std::size_t j = 0;
             j < 24 && k + j < got.size() && k + j < want.size(); ++j)
          fprintf(stderr, "  [%zu] got=%02x want=%02x (%c%c)\n", k + j,
                  static_cast<unsigned char>(got[k + j]),
                  static_cast<unsigned char>(want[k + j]), got[k + j],
                  want[k + j]);
      }
      off += take;
    }
    CHECK(identical);
  }
}

TEST_CASE("pasting over a 2 GiB selection captures it without materializing") {
  if (std::getenv("OTTER_BIG_TEST") == nullptr)
    return;
  const char *file = std::getenv("OTTER_BIG_FILE");
  if (file == nullptr)
    return;
  auto opened = otter::platform::Mapped_file::open(file);
  REQUIRE(opened);
  auto shared =
      std::make_shared<const otter::platform::Mapped_file>(std::move(*opened));
  Document doc;
  doc.open_mapped(shared);
  Editor editor(doc);
  const auto compare_to_file = [&](const char *when) {
    std::ifstream check(file, std::ios::binary);
    REQUIRE(check.good());
    const std::size_t len = doc.byte_length();
    if (len != std::filesystem::file_size(file)) {
      fprintf(stderr, "[capture] %s: LENGTH %zu\n", when, len);
      return false;
    }
    for (std::size_t off = 0; off < len;) {
      const std::size_t take = std::min<std::size_t>(1u << 20, len - off);
      std::string want(take, '\0');
      check.seekg(static_cast<std::streamoff>(off));
      check.read(want.data(), static_cast<std::streamsize>(take));
      if (doc.text_in_range(off, off + take) != want) {
        fprintf(stderr, "[capture] %s: MISMATCH at %zu\n", when, off);
        return false;
      }
      off += take;
    }
    return true;
  };
  // Fill the unnamed register with the whole file (streamed: payload refs).
  REQUIRE(editor.select_range(0, doc.byte_length()));
  const auto yank = editor.yank_selection();
  editor.wait_pending_edits();
  // The streamed yank must install its resolved parts in the register.
  CHECK_FALSE(yank.has_value());
  CHECK_FALSE(editor.unnamed_register().parts.empty());
  REQUIRE(doc.rope_stats().heap_bytes == 0);
  // Paste it back over the whole-selection: the replaced range must be
  // CAPTURED into the store, not materialized in paste_->sel_text.
  REQUIRE(editor.select_range(0, doc.byte_length()));
  const bool started = editor.paste_unnamed();
  CHECK_FALSE(started); // the capture job starts
  CHECK(editor.has_pending_edit_job());
  editor.wait_pending_edits();    // the capture runs as a pending job
  REQUIRE(editor.paste_active()); // completion retried the paste
  int guard = 0;
  while (editor.paste_active() && guard++ < 200000)
    editor.advance_paste();
  CHECK(compare_to_file("paste"));
  const auto pasted = doc.rope_stats();
  fprintf(stderr,
          "[capture] paste: heap=%.1fMiB nodes=%zu leaves(mapped=%zu)\n",
          pasted.heap_bytes / 1048576.0, pasted.nodes, pasted.mapped_leaves);
  CHECK(pasted.heap_bytes <= (4u << 20));
  // Undo: the captured del side restores the replaced bytes from the store.
  REQUIRE(editor.undo());
  while (editor.history_replay_active() && guard++ < 200000)
    editor.advance_history_replay();
  CHECK(compare_to_file("undo"));
  CHECK(doc.rope_stats().heap_bytes <= (4u << 20));
  CHECK(doc.line_index_consistent());
}

namespace {
std::string multi_lane_doc() {
  std::string text;
  for (std::size_t i = 0; i < 32768; ++i) {
    text += "0123456789012345678901234567890123456789012345678901234567890123";
    text += '\n';
  }
  return text;
}
} // namespace

TEST_CASE("multi-cursor progressive paste inserts at every lane") {
  const std::string text = multi_lane_doc();
  otter::test::Mapped_blob blob =
      otter::test::make_blob("otter_multilane_lw.txt", text);
  Document doc;
  doc.open_mapped(blob.file, 64);
  Editor editor(doc);
  // register = the whole file (streamed: payload references)
  REQUIRE(editor.select_range(0, doc.byte_length()));
  (void)editor.yank_selection();
  editor.wait_pending_edits();
  REQUIRE_FALSE(editor.unnamed_register().parts.empty());
  const std::size_t p0 = doc.byte_offset_of_line(1);
  const std::size_t p100 = doc.byte_offset_of_line(101);
  REQUIRE(editor.select_ranges(
      {{doc.byte_offset_of_line(0), doc.byte_offset_of_line(0) + 1},
       {doc.byte_offset_of_line(100), doc.byte_offset_of_line(100) + 1}}));
  std::string expect = text;
  expect.insert(p100, text); // descending: the lower lane's index stays valid
  expect.insert(p0, text);
  REQUIRE(editor.paste_unnamed_after()); // linewise, progressive
  int guard = 0;
  while (editor.paste_active() && guard++ < 200000)
    editor.advance_paste();
  REQUIRE(doc.byte_length() == expect.size());
  for (std::size_t off = 0; off < expect.size(); off += (1u << 20)) {
    const std::size_t take =
        std::min<std::size_t>(1u << 20, expect.size() - off);
    CHECK(doc.text_in_range(off, off + take) == expect.substr(off, take));
  }
  CHECK(doc.rope_stats().heap_bytes <= (1u << 20));
  // one undo step restores the original text
  REQUIRE(editor.undo());
  while (editor.history_replay_active() && guard++ < 200000)
    editor.advance_history_replay();
  REQUIRE(doc.byte_length() == text.size());
  {
    const std::string got = doc.text_in_range(0, text.size());
    std::size_t k = 0;
    while (k < got.size() && got[k] == text[k])
      ++k;
    if (k != got.size())
      fprintf(stderr,
              "[multilane] undo: first mismatch at %zu (got '%c' "
              "want '%c')\n",
              k, got[k], text[k]);
    CHECK(got == text);
  }
}

TEST_CASE("multi-cursor progressive paste replaces every selection") {
  const std::string text = multi_lane_doc();
  otter::test::Mapped_blob blob =
      otter::test::make_blob("otter_multilane_replace.txt", text);
  Document doc;
  doc.open_mapped(blob.file, 64);
  Editor editor(doc);
  REQUIRE(editor.select_range(0, doc.byte_length()));
  (void)editor.yank_selection();
  editor.wait_pending_edits();
  REQUIRE_FALSE(editor.unnamed_register().parts.empty());
  constexpr std::size_t a = 1000;
  constexpr std::size_t b = 1000000;
  constexpr std::size_t k = 100;
  REQUIRE(editor.select_ranges({{a, a + k}, {b, b + k}}));
  std::string expect = text;
  expect.replace(b, k, text); // descending
  expect.replace(a, k, text);
  REQUIRE(editor.paste_unnamed()); // charwise: each selection is replaced
  int guard = 0;
  while (editor.paste_active() && guard++ < 200000)
    editor.advance_paste();
  fprintf(stderr, "[multilane] len=%zu expect=%zu\n", doc.byte_length(),
          expect.size());
  REQUIRE(doc.byte_length() == expect.size());
  {
    const std::string got = doc.text_in_range(0, expect.size());
    std::size_t k = 0;
    while (k < got.size() && got[k] == expect[k])
      ++k;
    if (k != got.size())
      fprintf(stderr, "[multilane] paste: first mismatch at %zu\n", k);
    CHECK(got == expect);
  }
  CHECK(doc.rope_stats().heap_bytes <= (1u << 20));
  REQUIRE(editor.undo());
  while (editor.history_replay_active() && guard++ < 200000)
    editor.advance_history_replay();
  REQUIRE(doc.byte_length() == text.size());
  {
    const std::string got = doc.text_in_range(0, text.size());
    std::size_t m = 0;
    while (m < got.size() && got[m] == text[m])
      ++m;
    if (m != got.size())
      fprintf(stderr, "[multilane] undo: first mismatch at %zu\n", m);
    CHECK(got == text);
  }
}

TEST_CASE("per-view caret slots are independent") {
  Document doc;
  Editor editor(doc);
  editor.on_text_input("hello world");
  CHECK(editor.view_count() == 1);
  CHECK(editor.active_view() == 0);

  // A new view inherits the current selections (a split starts at the caret)
  // and becomes the active one.
  const Editor::View_id second = editor.create_view();
  CHECK(second == 1);
  CHECK(editor.active_view() == 1);
  CHECK(editor.cursor(1).byte() == editor.cursor(0).byte());

  CHECK(editor.select_range(0, 5));
  CHECK(editor.cursor(1).byte() == 5);
  CHECK(editor.cursor(0).byte() == 11); // the home view never moved

  // Commands act on the active view only; switching back preserves both.
  editor.set_active_view(0);
  CHECK(editor.cursor().byte() == 11);
  CHECK(editor.select_range(0, 1));
  CHECK(editor.cursor(0).byte() == 1);
  CHECK(editor.cursor(1).byte() == 5);

  // Out-of-range ids are ignored, and an unknown slot reads safely (its
  // caret is the byte-0 default, never the active caret).
  editor.set_active_view(99);
  CHECK(editor.active_view() == 0);
  CHECK(editor.selections(99).empty());
  CHECK(editor.cursor(99).byte() == 0);

  // Slot 0 is the permanent home view; destroying the active later slot
  // falls back to it. The slot id stays stable (a tombstone — its entry
  // remains, emptied — so later ids never shift onto other live panes).
  CHECK_FALSE(editor.destroy_view(0));
  editor.set_active_view(1);
  CHECK(editor.destroy_view(1));
  CHECK(editor.active_view() == 0);
  CHECK(editor.view_count() == 2);
  CHECK(editor.selections(1).empty());
  CHECK(editor.cursor(1).byte() == 0);
  // A pane reusing the id starts at the home caret, never the dead view's
  // state.
  editor.ensure_view(1);
  CHECK(editor.cursor(1).byte() == editor.cursor(0).byte());
}

TEST_CASE("reset drops every view slot's caret") {
  Document doc;
  Editor editor(doc);
  editor.on_text_input("abcdef");
  editor.create_view();
  editor.select_range(2, 4);
  editor.set_active_view(0);
  editor.select_range(0, 1);

  editor.reset(); // the document is being replaced wholesale
  CHECK(editor.view_count() == 2);
  CHECK(editor.active_view() == 0);
  CHECK(editor.cursor(0).byte() == 0);
  CHECK(editor.cursor(1).byte() == 0);
}

// -- per-buffer read-only latch (phase 18, V3a) ----------------------------

TEST_CASE("read-only rejects every mutating entry point") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "alpha\nbeta\ngamma\n");
  doc.mark_clean();
  // Fill the unnamed register while editing is still allowed.
  REQUIRE(editor.select_range(0, 5));
  REQUIRE(editor.yank_selection().has_value());
  REQUIRE(editor.select_range(2, 2));

  CHECK_FALSE(editor.read_only());
  editor.set_read_only(true);
  REQUIRE(editor.read_only());

  const std::string before = doc.text_in_range(0, doc.byte_length());

  // typing and the key-action mutators
  CHECK_FALSE(editor.on_text_input("X"));
  CHECK_FALSE(editor.on_key_action(Key_action::backspace));
  CHECK_FALSE(editor.on_key_action(Key_action::del));
  CHECK_FALSE(editor.on_key_action(Key_action::enter));
  CHECK_FALSE(editor.on_key_action(Key_action::tab));

  // command-surface mutators
  CHECK_FALSE(editor.delete_to_line_end());
  CHECK_FALSE(editor.delete_line());
  CHECK_FALSE(editor.delete_word_forward());
  CHECK_FALSE(editor.paste_after("Z"));
  CHECK_FALSE(editor.paste_before("Z"));
  CHECK_FALSE(editor.paste("Z"));
  CHECK_FALSE(editor.join_lines());
  CHECK_FALSE(editor.set_line_indent(0, 4));
  CHECK_FALSE(editor.apply_replacements(
      {otter::editor::Text_replacement{0, 1, "Q"}}, "format"));

  // a live selection survives, but deleting/replacing it is refused
  REQUIRE(editor.select_range(0, 5));
  CHECK_FALSE(editor.delete_selection());
  CHECK_FALSE(editor.cut_selection().has_value());
  CHECK_FALSE(editor.replace_ranges({{0, 5}}, "Q", "rename"));

  // the register paste commands are refused even with a filled register
  CHECK_FALSE(editor.paste_unnamed());
  CHECK_FALSE(editor.paste_unnamed_after());
  CHECK_FALSE(editor.begin_paste(/*linewise=*/false));
  CHECK_FALSE(editor.paste_parts(/*linewise=*/false));

  CHECK(doc.text_in_range(0, doc.byte_length()) == before);
  CHECK_FALSE(doc.modified());
  // No rejected edit recorded anything: undo/redo are no-ops and the bytes
  // stay.
  CHECK_FALSE(editor.undo());
  CHECK_FALSE(editor.redo());
  CHECK(doc.text_in_range(0, doc.byte_length()) == before);
  CHECK_FALSE(doc.modified());
}

TEST_CASE("read-only keeps yank and motion; toggling off restores editing") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "one two\nthree\n");
  doc.mark_clean();
  editor.set_read_only(true);

  // copy/yank stay available (only cuts are edits)
  REQUIRE(editor.select_range(0, 3));
  CHECK(editor.yank_selection().has_value());
  CHECK(editor.copy_selection() == std::string("one"));
  editor.on_click(0);
  CHECK(editor.yank_line() == "one two\n");

  // motions and selections still move
  editor.on_click(0);
  CHECK(editor.move_word_forward());
  CHECK(editor.move_doc_end());
  CHECK(editor.select_line());
  CHECK(editor.has_selection());
  CHECK(editor.clear_selection());

  // the latch is not a one-way door
  editor.set_read_only(false);
  CHECK_FALSE(editor.read_only());
  editor.on_click(0);
  CHECK(editor.on_text_input("Q"));
  CHECK(doc.text_in_range(0, 1) == "Q");
  CHECK(doc.modified());
}

TEST_CASE("read-only freezes an in-flight progressive paste") {
  Document doc;
  Editor editor(doc);
  const std::string big(2u << 20, 'p');
  doc.insert(0, big);
  doc.mark_clean();
  // Yank the whole buffer: over the inline cap it streams into the payload
  // store, so the register holds references rather than bytes.
  REQUIRE(editor.select_range(0, big.size()));
  (void)editor.yank_selection();
  editor.wait_pending_edits();
  REQUIRE(editor.select_range(0, 0));
  REQUIRE(editor.paste_unnamed()); // > 1 MiB: progressive
  REQUIRE(editor.paste_active());
  const std::size_t streamed = doc.byte_length();
  REQUIRE(streamed > big.size());

  editor.set_read_only(true);
  editor.advance_paste(); // no-op under the latch
  CHECK(doc.byte_length() == streamed);

  // Releasing the latch lets the same job drain again.
  editor.set_read_only(false);
  while (editor.paste_active())
    editor.advance_paste();
  CHECK(doc.byte_length() == big.size() * 2);
}

TEST_CASE("a streaming paste keeps its originating view slot") {
  const std::string dir =
      otter::test::fresh_temp_dir("otter_paste_slot_affinity");
  Document doc;
  doc.insert(0, "head\n");
  Editor editor(doc);
  REQUIRE(editor.open_history(dir, otter::history::sha256_hex("head\n")));
  const std::string big(2u << 20, 'p');
  doc.insert(5, big);
  editor.on_click(5, false);
  CHECK(editor.select_range(5, 5 + big.size()));
  CHECK(editor.delete_selection()); // streamed cut -> register holds a ref
  editor.wait_pending_edits();

  // A second view starts at 0; the paste starts from view 0.
  editor.create_view();
  REQUIRE(editor.select_range(0, 0));
  editor.set_active_view(0);
  REQUIRE(editor.paste_unnamed());
  CHECK(editor.paste_active());

  // Focus moves to the other pane of the same buffer mid-paste.
  editor.set_active_view(1);
  while (editor.paste_active())
    editor.advance_paste();

  // The bytes and caret landed in the ORIGINATING view; the focused slot
  // never absorbed the stream.
  CHECK(editor.cursor(0).byte() > 0);
  CHECK(editor.cursor(1).byte() == 0);
  CHECK(editor.document().byte_length() == 5 + big.size());
}

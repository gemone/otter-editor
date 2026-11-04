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
#include "string_shadow.h"

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <random>
#include <string>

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
  CHECK(cur.line() == shadow::line_of(s, cb));
  CHECK(cur.char_col() == shadow::col_of(s, cb));
  CHECK(cur.byte_offset(doc) == cb);
}

} // namespace

TEST_CASE("editor starts empty") {
  Document doc;
  Editor editor(doc);
  CHECK(editor.cursor().line() == 0);
  CHECK(editor.cursor().char_col() == 0);
  CHECK(doc.line_count() == 1);
  CHECK(doc.byte_length() == 0);
}

TEST_CASE("text input advances the cursor by characters") {
  Document doc;
  Editor editor(doc);
  CHECK(editor.on_text_input("hello"));
  compare(editor, "hello", 5);

  CHECK(editor.on_text_input("日")); // 3 bytes, 1 char
  compare(editor, "hello日", 8);
  CHECK(editor.document().line_at(0) == "hello日");
  CHECK(editor.cursor().char_col() == 6);
  CHECK(editor.cursor().byte_offset(doc) == 8);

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
  editor.on_text_input("日本語");
  compare(editor, "日本語", 9);

  editor.on_key_action(Key_action::left); // (0,2) -> byte 6
  editor.on_key_action(Key_action::left); // (0,1) -> byte 3
  compare(editor, "日本語", 3);
  CHECK(editor.cursor().byte_offset(doc) == 3);

  editor.on_key_action(Key_action::backspace); // remove 日
  compare(editor, "本語", 0);
}

TEST_CASE("enter splits, backspace joins") {
  Document doc;
  Editor editor(doc);
  editor.on_text_input("ab");
  editor.on_key_action(Key_action::enter);
  compare(editor, "ab\n", 3);
  CHECK(editor.document().line_count() == 2);
  CHECK(editor.cursor().line() == 1);
  CHECK(editor.cursor().char_col() == 0);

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

  // up keeps the column: (1,2) -> (0,2)
  editor.on_key_action(Key_action::up);
  compare(editor, "0123456789\nab", 2);

  // down restores the capped column: (0,2) -> (1,2)
  editor.on_key_action(Key_action::down);
  compare(editor, "0123456789\nab", 13);

  // home/end
  editor.on_key_action(Key_action::home);
  compare(editor, "0123456789\nab", 11);
  editor.on_key_action(Key_action::end);
  compare(editor, "0123456789\nab", 13);
}

TEST_CASE("tab inserts spaces") {
  Document doc;
  Editor editor(doc);
  editor.on_key_action(Key_action::tab);
  compare(editor, "    ", 4);
  CHECK(editor.document().line_at(0) == "    ");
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

TEST_CASE("undo: typing bursts merge, enter breaks groups") {
  Document doc;
  Editor editor(doc);
  editor.on_text_input("a");
  editor.on_text_input("b");
  editor.on_text_input("日");
  compare(editor, "ab日", 5);
  CHECK(editor.undo()); // the whole burst is one step
  compare(editor, "", 0);
  CHECK_FALSE(editor.undo()); // nothing left
  CHECK(editor.redo());
  compare(editor, "ab日", 5);

  // enter is its own step: undo removes only the post-enter burst
  editor.on_key_action(Key_action::enter);
  editor.on_text_input("c");
  editor.on_text_input("d");
  compare(editor, "ab日\ncd", 8);
  CHECK(editor.undo());
  compare(editor, "ab日\n", 6);
  CHECK(editor.undo());
  compare(editor, "ab日", 5);
}

TEST_CASE("undo: idle flush seals an aged burst, live ones merge") {
  {
    Document doc;
    Editor editor(doc);
    editor.on_text_input("ab");
    editor.flush_idle_history(otter::history::now_ms() + 1000); // aged: seal
    editor.set_merge_window_ms(1'000'000); // keep record() from splitting
    editor.on_text_input("c");
    editor.on_text_input("d");
    compare(editor, "abcd", 4);
    CHECK(editor.undo()); // only "cd"
    compare(editor, "ab", 2);
    CHECK(editor.undo()); // the sealed "ab" burst
    compare(editor, "", 0);
    CHECK_FALSE(editor.undo());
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
    CHECK(editor.undo()); // one step: the flush did not split it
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
  compare(editor, "alpha\nbeta", 6); // caret back at the junction
  CHECK(editor.redo());
  compare(editor, "alphabeta", 5);

  // selection replace = erase + insert, undone together
  editor.on_click(0);
  editor.on_click(9, /*extend=*/true); // everything
  editor.on_text_input("X");
  compare(editor, "X", 1);
  CHECK(editor.undo());
  compare(editor, "alphabeta", 9); // pre-selection caret
  CHECK(editor.redo());
  compare(editor, "X", 1);
}

TEST_CASE("undo: a new edit clears the redo stack; reset clears history") {
  Document doc;
  Editor editor(doc);
  editor.on_text_input("a");
  CHECK(editor.undo());
  compare(editor, "", 0);
  editor.on_text_input("b"); // invalidates the redo of "a"
  CHECK_FALSE(editor.redo());
  CHECK(editor.undo());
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

  CHECK(editor.undo()); // join rolled back
  compare(editor, "al\nbeta", 2);
  CHECK(editor.undo()); // tail kill rolled back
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
  compare(editor, "one\nthree", 4);
  CHECK(editor.undo());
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
  compare(editor, "foo \nbaz", 4);
}

TEST_CASE("yank_line copies with the newline, paste_after is line-wise") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "one\ntwo");
  editor.on_click(0);
  std::string line;
  CHECK(editor.yank_line(line));
  CHECK(line == "one\n");

  // line-wise paste opens a line BELOW the current one (line 0)
  CHECK(editor.paste_after(line));
  compare(editor, "one\none\ntwo", 4); // caret at the pasted line's start
  CHECK(doc.line_count() == 3);

  // the last line has no trailing newline, so its yank is bare
  editor.on_click(8); // line 2, "two"
  std::string tail;
  CHECK(editor.yank_line(tail));
  CHECK(tail == "two");
}

TEST_CASE("line-wise paste after a final line without newline opens it") {
  Document doc;
  Editor editor(doc);
  doc.insert(0, "a\nb");
  editor.on_click(0);
  std::string line;
  REQUIRE(editor.yank_line(line));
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
  CHECK(editor.undo());        // only "def" went
  compare(editor, "abcXYZ", 6);
  CHECK(editor.undo()); // then the paste, not the preceding burst
  compare(editor, "abc", 3);
}

TEST_CASE("an empty paste does not split the typing burst") {
  Document doc;
  Editor editor(doc);
  editor.on_text_input("ab");
  CHECK_FALSE(editor.paste(""));
  editor.on_text_input("cd");
  CHECK(editor.undo()); // one burst: "ab" and "cd" go together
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
  std::string cut;
  editor.cut_selection(cut);
  CHECK(cut == "e");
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
    editor.mark_saved();
    CHECK(editor.at_saved_position());
  }

  {
    Document reopened;
    reopened.insert(0, "hello!");
    Editor editor(reopened);
    CHECK(editor.open_history(dir, otter::history::sha256_hex("hello!")));
    CHECK(editor.at_saved_position());
    CHECK(editor.undo());
    CHECK(reopened.text_in_range(0, reopened.byte_length()) == "hello");
    CHECK_FALSE(editor.at_saved_position());
    CHECK(editor.redo());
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
    editor.mark_saved();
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
    CHECK(editor.undo()); // the whole history survived the move
    CHECK(reopened.text_in_range(0, reopened.byte_length()) == "hello!");
  }
  std::filesystem::remove_all(dir_a);
}

TEST_CASE("fuzzy against string shadow") {
  Document doc;
  Editor editor(doc);
  std::string shadow;
  std::size_t cursor = 0; // byte position in the shadow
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

  const std::string kInput[] = {"a", "b", "x", " ", "日", "本"};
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
        if (cursor > 0)
          cursor = shadow::retreat(shadow, cursor);
        break;
      case Key_action::right: {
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
        const std::size_t col = std::min(shadow::col_of(shadow, cursor),
                                         shadow::line_len(shadow, target));
        cursor = shadow::line_start(shadow, target) +
                 shadow::bytes_of_cols(shadow, target, col);
        break;
      }
      case Key_action::home:
        cursor = shadow::line_start(shadow, shadow::line_of(shadow, cursor));
        break;
      case Key_action::end: {
        const std::size_t line = shadow::line_of(shadow, cursor);
        cursor =
            shadow::line_start(shadow, line) +
            shadow::bytes_of_cols(shadow, line, shadow::line_len(shadow, line));
        break;
      }
      case Key_action::backspace:
        sclose();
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
      case Key_action::enter:
        sclose();
        sel_erase();
        selecting = false;
        srec(true, cursor, "\n");
        shadow.insert(cursor, "\n");
        ++cursor;
        sclose();
        break;
      case Key_action::tab: // merges like typing: no close
        sel_erase();
        selecting = false;
        srec(true, cursor, "    ");
        shadow.insert(cursor, "    ");
        cursor += 4;
        break;
      }
    } else if (what < 9) {
      // undo (return values must agree: stack depths stay in lockstep)
      const bool e = editor.undo();
      const bool s = shadow_undo();
      CHECK(e == s);
    } else {
      const bool e = editor.redo();
      const bool s = shadow_redo();
      CHECK(e == s);
    }

    compare(editor, shadow, cursor);
    const auto range = editor.selection_range();
    CHECK(range.first == (selecting ? std::min(anchor, cursor) : cursor));
    CHECK(range.second == (selecting ? std::max(anchor, cursor) : cursor));
  }

  compare(editor, shadow, cursor);
}

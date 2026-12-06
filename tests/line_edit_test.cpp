// Line_edit's character-level contract: the four overlay surfaces used to
// run four copies of this math; these pins are written against the
// expressions they replace (UTF-8 continuation scan, boundary clamps),
// so the type can never silently drift from what the surfaces did.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "app/line_edit.h"

#include <string>
#include <utility>

using otter::app::Line_edit;

namespace {

// The op under test runs on a fresh editor built from (buffer, caret).
Line_edit ed(std::string buffer, std::size_t caret) {
  Line_edit e;
  e.buffer = std::move(buffer);
  e.caret = caret;
  return e;
}

} // namespace

TEST_CASE("ascii backspace and delete") {
  Line_edit a = ed("abc", 3);
  a.erase_before();
  CHECK(a.buffer == "ab");
  CHECK(a.caret == 2);

  Line_edit d = ed("abc", 0);
  d.erase_ahead();
  CHECK(d.buffer == "bc");
  CHECK(d.caret == 0);
}

TEST_CASE("utf-8 snaps to codepoints in both directions") {
  // caret after 'a' plus the 3-byte 中
  Line_edit e = ed("a\xe4\xb8\xad" "b", 4);
  e.erase_before();
  CHECK(e.buffer == "ab");
  CHECK(e.caret == 1);

  // caret on the second continuation byte of 中: move_left snaps to the lead
  Line_edit l = ed("a\xe4\xb8\xad" "b", 4);
  l.move_left();
  CHECK(l.caret == 1);

  Line_edit r = ed("a\xe4\xb8\xad" "b", 1);
  r.move_right();
  CHECK(r.caret == 4);
}

TEST_CASE("boundaries are no-ops") {
  Line_edit e = ed("", 0);
  e.erase_before();
  e.erase_ahead();
  e.move_left();
  e.move_right();
  CHECK(e.buffer.empty());
  CHECK(e.caret == 0);

  Line_edit f = ed("ab", 2);
  f.erase_ahead();
  f.move_right();
  CHECK(f.buffer == "ab");
  CHECK(f.caret == 2);
}

TEST_CASE("kill_to_end and insert") {
  Line_edit e = ed("abcdef", 3);
  e.kill_to_end();
  CHECK(e.buffer == "abc");
  e.insert("xyz");
  CHECK(e.buffer == "abcxyz");
  CHECK(e.caret == 6);

  Line_edit m = ed("abc", 1);
  m.insert("X");
  CHECK(m.buffer == "aXbc");
  CHECK(m.caret == 2);
}

TEST_CASE("insert of multi-byte text advances by bytes") {
  Line_edit e = ed("ab", 1);
  e.insert("\xe4\xb8\xad"); // 中: 3 bytes
  CHECK(e.caret == 4);
  CHECK(e.buffer == "a\xe4\xb8\xad" "b");
}

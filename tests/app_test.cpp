// Headless integration test: drive App's event loop with synthetic SDL
// events (SDL_VIDEODRIVER=dummy, no desktop interaction) and check that
// keyboard/IME input lands in the document and the run loop exits cleanly.
//
// Seed layout (from App::run): 4 lines —
//   0: "Otter — an SDL3 code editor in the making."
//   1: "编辑器: type to edit, arrows move, Esc quits."
//   2: ""
//   3: ""

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "app/app.h"
#include "document/document.h"
#include "env_helper.h"
#include "file/file.h"
#include "key/key.h"
#include "key_helpers.h"
#include "platform/uri.h"
#include "script/loader.h"
#include "script/mode_manager.h"
#include "sdl/sdl.h"
#include "string_shadow.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

using otter::app::App;
using otter::sdl::Key;

namespace {

// SDL is initialized once (App owns the Instance); doctest runs cases
// sequentially in one process, so set the dummy drivers before any of it.
const bool g_dummy_env = [] {
  otter::test::set_env_var("SDL_VIDEODRIVER", "dummy");
  otter::test::set_env_var("SDL_AUDIODRIVER", "dummy");
  // never pick up the developer's real init.lua in tests
  otter::test::set_env_var("OTTER_NO_CONFIG", "1");
  // nor the built-in plugin (modal cases load it explicitly)
  otter::test::set_env_var("OTTER_NO_PLUGIN", "1");
  // undo journals must never land in the developer's real data dir, and
  // every run starts clean (a leftover journal could replay old edits)
  const std::string data_dir =
      otter::test::fresh_temp_dir("otter_app_test_data");
  otter::test::set_env_var("OTTER_DATA_DIR", data_dir.c_str());
  return true;
}();

// Emacs-chord seams: each helper pushes the events of one binding.
void push_save() {
  otter::sdl::push_ctrl_key('x');
  otter::sdl::push_ctrl_key('s');
}
void push_quit_cmd() {
  otter::sdl::push_ctrl_key('x');
  otter::sdl::push_ctrl_key('c');
}
// macOS composes Option chords into text (Option+x emits "≈"): the app
// swallows that text at the chord, so tests must mirror the platform or
// the swallow flag eats the next pushed text instead.
void push_alt(char c, const char *composed) {
  otter::sdl::push_raw_key(c, false, false, /*alt=*/true);
  if (otter::sdl::composes_alt())
    otter::sdl::push_text_input(composed);
}
void push_alt_x() { push_alt('x', "≈"); }
void push_forget() {
  push_alt_x();
  otter::sdl::push_text_input("quit_forget");
  otter::sdl::push_key(Key::enter);
}
void push_undo() { otter::sdl::push_ctrl_key('/'); }
void push_redo() { otter::sdl::push_raw_key('/', true, true); }
void push_copy() { push_alt('w', "∑"); }
void push_cut() { otter::sdl::push_ctrl_key('w'); }
void push_paste() { otter::sdl::push_ctrl_key('y'); }

// The modal plugin ships beside this binary (tests.lua after_build).
const char *plugin_path() {
  // dummy-driver tests always have a base path; a failure would surface
  // as the plugin load REQUIRE below failing
  static std::string path = *otter::sdl::base_path() + "builtin/modal_vim.lua";
  return path.c_str();
}

std::string full_text(const otter::document::Document &doc) {
  return doc.text_in_range(0, doc.byte_length());
}

} // namespace

TEST_CASE("typed input drives the document through the event loop") {
  REQUIRE(g_dummy_env);
  // file-backed so the close guard's save-then-quit flow works headless
  const std::string path = otter::test::temp_path("otter_typed_test.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "Otter — an SDL3 code editor in the making.\n"
        << "\xe7\xbc\x96\xe8\xbe\x91\xe5\x99\xa8: "
        << "type to edit, arrows move, Esc quits.\n\n";
  }
  App app;
  REQUIRE(app.load_file(path));

  // typing starts at the cursor's initial position (0,0): before "Otter"
  for (int i = 0; i < 3; ++i)
    otter::sdl::push_text_input("hi ");
  otter::sdl::push_text_input("世界");
  // backspace right after typing removes the last typed character (界)
  otter::sdl::push_key(Key::backspace);
  otter::sdl::push_key(Key::end);
  otter::sdl::push_key(Key::enter);
  otter::sdl::push_text_input("tail");
  push_save(); // chord C-x C-s // save: the close guard then lets quit through
  otter::sdl::push_quit();

  REQUIRE(app.run() == 0);

  const auto &doc = app.document();
  const std::string text = full_text(doc);

  CHECK(text.find("hi hi hi ") == 0); // typed at line start
  CHECK(text.find("Otter — an SDL3") != std::string::npos); // seed intact
  CHECK(text.find("世") != std::string::npos);              // CJK landed
  CHECK(text.find("界") == std::string::npos); // backspace removed 界
  // enter split line 0 after the (edited) head; "tail" opens line 1
  CHECK(text.find("\ntail") != std::string::npos);
  CHECK(doc.line_count() == 5); // 4 seed lines + 1 split
  CHECK(app.editor().cursor().line() == 1);
}

TEST_CASE("backspace at column zero joins lines") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_join_test.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "Otter — an SDL3 code editor in the making.\n"
        << "\xe7\xbc\x96\xe8\xbe\x91\xe5\x99\xa8: "
        << "type to edit, arrows move, Esc quits.\n\n";
  }
  App app;
  REQUIRE(app.load_file(path));

  otter::sdl::push_key(Key::down);      // (0,0) -> (1,0): column kept
  otter::sdl::push_key(Key::backspace); // join line 1 into line 0
  push_save(); // chord C-x C-s // save: the close guard then lets quit through
  otter::sdl::push_quit();

  REQUIRE(app.run() == 0);

  const auto &doc = app.document();
  CHECK(doc.line_count() == 3); // 4 seed lines - 1 join
  CHECK(full_text(doc).find("making.编辑器") != std::string::npos);
  CHECK(app.editor().cursor().line() == 0); // caret at the junction
}

TEST_CASE("ctrl-alt-down adds a cursor below") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_multicursor_test.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "abc\ndef\n";
  }
  App app;
  REQUIRE(app.load_file(path));

  otter::sdl::push_raw_key(otter::key::kDown, false, true, /*alt=*/true);
  otter::sdl::push_text_input("Q");
  push_save();
  otter::sdl::push_quit();

  REQUIRE(app.run() == 0);
  CHECK(full_text(app.document()) == "Qabc\nQdef\n");
  CHECK(app.editor().cursor_count() == 2);
}

TEST_CASE("ctrl-shift-d selects the next occurrence") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_wordnext_test.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo bar foo\n";
  }
  App app;
  REQUIRE(app.load_file(path));

  otter::sdl::push_raw_key('d', true, /*ctrl=*/true); // select first "foo"
  otter::sdl::push_raw_key('d', true, true);          // add the second
  otter::sdl::push_text_input("X");
  push_save();
  otter::sdl::push_quit();

  REQUIRE(app.run() == 0);
  CHECK(full_text(app.document()) == "X bar X\n");
  CHECK(app.editor().cursor_count() == 2);
}

TEST_CASE("mouse wheel scrolls without editing") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_wheel_test.txt");
  {
    std::ofstream out(path, std::ios::binary);
    for (int i = 0; i < 400; ++i)
      out << "wheel line " << i << "\n";
  }

  App app;
  REQUIRE(app.load_file(path));
  const std::size_t before_bytes = app.document().byte_length();

  // fractional trackpad motion: 0.4 * 3 lines/unit accumulates; after two
  // events 2.4 -> 2 whole lines down (wheel_y<0 = view later content)
  otter::sdl::push_wheel(-0.4f);
  otter::sdl::push_wheel(-0.4f);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK(app.viewport().first_line() == 2);
  CHECK(app.document().byte_length() == before_bytes); // no edits

  // FLIPPED normalization: raw +1 flipped behaves like -1 normal
  // (natural scrolling: flick "up" views later content) -> 3 lines down
  App app2;
  REQUIRE(app2.load_file(path));
  otter::sdl::push_wheel(1.0f, true);
  otter::sdl::push_quit();
  REQUIRE(app2.run() == 0);
  CHECK(app2.viewport().first_line() == 3);

  // ...and flipped -1 scrolls up, clamping at the top
  App app4;
  REQUIRE(app4.load_file(path));
  otter::sdl::push_wheel(-1.0f, true);
  otter::sdl::push_quit();
  REQUIRE(app4.run() == 0);
  CHECK(app4.viewport().first_line() == 0);

  // huge single scroll clamps at line_count - rows
  App app3;
  REQUIRE(app3.load_file(path));
  otter::sdl::push_wheel(-1000.0f);
  otter::sdl::push_quit();
  REQUIRE(app3.run() == 0);
  const std::size_t rows = app3.viewport().visible_rows();
  CHECK(app3.viewport().first_line() == app3.document().line_count() - rows);
  CHECK(app3.editor().cursor().line() == 0); // caret untouched by wheel

  // after browsing past the caret, the next caret move snaps the view back
  App app6;
  REQUIRE(app6.load_file(path));
  otter::sdl::push_wheel(-1000.0f);
  otter::sdl::push_key(Key::down);
  otter::sdl::push_quit();
  REQUIRE(app6.run() == 0);
  CHECK(app6.editor().cursor().line() == 1);
  CHECK(app6.viewport().first_line() <= 1);
}

TEST_CASE("mouse click places the caret in the scrolled view") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_click_test.txt");
  {
    std::ofstream out(path, std::ios::binary);
    for (int i = 0; i < 400; ++i)
      out << "wheel line " << i << "\n";
  }

  // scroll away, then click the first visible row in the left margin: the
  // caret must land on first_line + 0, not absolute row 0
  App app;
  REQUIRE(app.load_file(path));
  otter::sdl::push_wheel(-10.5f); // 10.5 units * 3 lines = 31.5 -> 31 down
  otter::sdl::push_mouse_button(35.0f, 45.0f);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  CHECK(app.viewport().first_line() == 31);
  CHECK(app.editor().cursor().line() == 31);
  CHECK(app.editor().cursor().char_col() == 0);

  // far right: the caret sits at end-of-line (13 chars)
  App app2;
  REQUIRE(app2.load_file(path));
  otter::sdl::push_wheel(-10.5f);
  otter::sdl::push_mouse_button(2000.0f, 45.0f);
  otter::sdl::push_quit();
  REQUIRE(app2.run() == 0);
  CHECK(app2.editor().cursor().line() == 31);
  CHECK(app2.editor().cursor().char_col() == 13);

  // bottom-margin click on a short doc clamps onto the last line
  const std::string short_path =
      otter::test::temp_path("otter_click_short.txt");
  {
    std::ofstream out(short_path, std::ios::binary);
    out << "alpha\n第二行\nomega\n";
  }
  App app3;
  REQUIRE(app3.load_file(short_path));
  otter::sdl::push_mouse_button(100.0f, 700.0f);
  otter::sdl::push_quit();
  REQUIRE(app3.run() == 0);
  CHECK(app3.editor().cursor().line() == 3); // implied empty last line
  CHECK(app3.editor().cursor().char_col() == 0);
}

TEST_CASE("mouse selection: drag, double click, triple click, shift keys") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_sel_test.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo bar baz\nsecond line\n";
  }

  // drag across line 0: press at column 0, drag to the far right, release
  App app;
  REQUIRE(app.load_file(path));
  const std::size_t before = app.document().byte_length();
  otter::sdl::push_mouse_button(35.0f, 45.0f);
  otter::sdl::push_mouse_motion(2000.0f, 45.0f);
  otter::sdl::push_mouse_button(35.0f, 45.0f, 1, false);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  CHECK(app.editor().selection_range().first == 0);
  CHECK(app.editor().selection_range().second == 11); // "foo bar baz"
  CHECK(app.document().byte_length() == before);      // no edits

  // triple click grabs line 0 including its newline
  App app2;
  REQUIRE(app2.load_file(path));
  otter::sdl::push_mouse_button(2000.0f, 45.0f, 3);
  otter::sdl::push_quit();
  REQUIRE(app2.run() == 0);
  CHECK(app2.editor().selection_range().first == 0);
  CHECK(app2.editor().selection_range().second == 12);

  // double click at the far right picks the last word run
  App app3;
  REQUIRE(app3.load_file(path));
  otter::sdl::push_mouse_button(2000.0f, 45.0f, 2);
  otter::sdl::push_quit();
  REQUIRE(app3.run() == 0);
  CHECK(app3.editor().selection_range().first == 8); // "baz"
  CHECK(app3.editor().selection_range().second == 11);

  // shift+down extends from the click anchor, then typing replaces
  App app4;
  REQUIRE(app4.load_file(path));
  otter::sdl::push_mouse_button(35.0f, 45.0f); // caret (0,0)
  otter::sdl::push_key(Key::down, /*shift=*/true);
  otter::sdl::push_quit();
  REQUIRE(app4.run() == 0);
  CHECK(app4.editor().selection_range().first == 0);
  CHECK(app4.editor().selection_range().second == 12); // (1,0)

  App app5;
  REQUIRE(app5.load_file(path));
  otter::sdl::push_mouse_button(35.0f, 45.0f);
  otter::sdl::push_key(Key::down, /*shift=*/true);
  otter::sdl::push_text_input("Z");
  push_save(); // chord C-x C-s // save: the close guard then lets quit through
  otter::sdl::push_quit();
  REQUIRE(app5.run() == 0);
  CHECK(app5.editor().has_selection() == false);
  CHECK(full_text(app5.document()) == "Zsecond line\n");
}

TEST_CASE("clipboard: copy, cut and paste through the event loop") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_clip_test.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo bar baz\nsecond line\n";
  }

  // copy the dragged selection
  App app;
  REQUIRE(app.load_file(path));
  otter::sdl::push_mouse_button(35.0f, 45.0f);
  otter::sdl::push_mouse_motion(2000.0f, 45.0f);
  push_copy();
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  CHECK(otter::sdl::clipboard_text() == "foo bar baz");

  // cut the double-clicked word run
  App app2;
  REQUIRE(app2.load_file(path));
  otter::sdl::push_mouse_button(2000.0f, 45.0f, 2); // "baz"
  push_cut();
  push_save(); // chord C-x C-s // save: the close guard then lets quit through
  otter::sdl::push_quit();
  REQUIRE(app2.run() == 0);
  CHECK(otter::sdl::clipboard_text() == "baz");
  CHECK(full_text(app2.document()) == "foo bar \nsecond line\n");

  // paste lands at the caret and replaces the selection
  App app3;
  REQUIRE(app3.load_file(path));
  push_paste(); // caret (0,0): pastes before "foo"
  push_save();  // chord C-x C-s // save: the close guard then lets quit through
  otter::sdl::push_quit();
  REQUIRE(app3.run() == 0);
  CHECK(full_text(app3.document()).find("bazfoo") == 0);

  // an empty clipboard pastes nothing (re-seed: app3 saved over the file)
  REQUIRE(otter::sdl::set_clipboard_text(""));
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo bar baz\nsecond line\n";
  }
  App app4;
  REQUIRE(app4.load_file(path));
  push_paste();
  otter::sdl::push_quit();
  REQUIRE(app4.run() == 0);
  CHECK(full_text(app4.document()) == "foo bar baz\nsecond line\n");
}

TEST_CASE("undo/redo through the event loop") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_undo_test.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo bar baz\nsecond line\n";
  }

  // Each App owns the file's undo journal while it lives; scopes keep the
  // sessions sequential (a real app opens one file at a time).
  {
    // cut the dragged line, then undo restores it
    App app;
    REQUIRE(app.load_file(path));
    otter::sdl::push_mouse_button(35.0f, 45.0f);
    otter::sdl::push_mouse_motion(2000.0f, 45.0f);
    push_cut();
    push_undo();
    push_save(); // chord C-x C-s // save: the close guard then lets quit
    otter::sdl::push_quit();
    REQUIRE(app.run() == 0);
    CHECK(full_text(app.document()) == "foo bar baz\nsecond line\n");
  }

  {
    // ...and ctrl+shift+z (redo) removes it again
    App app2;
    REQUIRE(app2.load_file(path));
    otter::sdl::push_mouse_button(35.0f, 45.0f);
    otter::sdl::push_mouse_motion(2000.0f, 45.0f);
    push_cut();
    push_undo();
    push_redo();
    push_save(); // chord C-x C-s // save: the close guard then lets quit
    otter::sdl::push_quit();
    REQUIRE(app2.run() == 0);
    CHECK(full_text(app2.document()) == "\nsecond line\n");
  }

  // redo on a fresh document is a no-op (re-seed: app2 saved over it)
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo bar baz\nsecond line\n";
  }
  {
    App app3;
    REQUIRE(app3.load_file(path));
    push_redo();
    otter::sdl::push_quit();
    REQUIRE(app3.run() == 0);
    CHECK(full_text(app3.document()) == "foo bar baz\nsecond line\n");
  }
}

TEST_CASE("load_file replaces the document and skips the demo seed") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_load_test.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "alpha\n第二行\nomega\n";
  }

  App app;
  REQUIRE(app.load_file(path));
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  const auto &doc = app.document();
  CHECK(doc.line_count() == 4); // 3 lines + implied last
  CHECK(full_text(doc).find("第二行") != std::string::npos);
  CHECK(full_text(doc).find("Otter — an SDL3") ==
        std::string::npos); // demo seed suppressed

  // a missing file leaves the document untouched
  App app2;
  CHECK_FALSE(
      app2.load_file(otter::test::temp_path("otter_no_such_file_zz.txt")));
}

TEST_CASE("an empty file loaded before run is not seeded with the demo text") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_empty_seed.txt");
  {
    std::ofstream out(path, std::ios::binary);
  }

  App app;
  REQUIRE(app.load_file(path)); // main.cpp adopted an empty file
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK(app.document().byte_length() == 0);
  CHECK_FALSE(app.document().modified());
}

TEST_CASE("load_file refuses to replace a dirty buffer") {
  REQUIRE(g_dummy_env);
  const std::string path_a = otter::test::temp_path("otter_dirty_load_a.txt");
  const std::string path_b = otter::test::temp_path("otter_dirty_load_b.txt");
  {
    std::ofstream out(path_a, std::ios::binary);
    out << "alpha\n";
  }
  {
    std::ofstream out(path_b, std::ios::binary);
    out << "beta\n";
  }

  App app;
  REQUIRE(app.load_file(path_a));
  // pushed events are not processed until run(), so dirty the buffer
  // through the editor directly to probe the guard now
  REQUIRE(app.editor().on_text_input("X"));
  CHECK(full_text(app.document()) == "Xalpha\n");
  CHECK_FALSE(app.load_file(path_b)); // the dirty buffer is not replaced
  CHECK(full_text(app.document()) == "Xalpha\n");

  push_forget(); // leave, discarding the edit
  REQUIRE(app.run() == 0);
  REQUIRE(app.document().modified()); // the buffer bytes are untouched
}

#ifndef _WIN32
TEST_CASE("a failed save keeps the document dirty and the file intact") {
  REQUIRE(g_dummy_env);
  if (::geteuid() == 0)
    return; // root ignores the directory mode: the write cannot fail

  const std::string dir = otter::test::temp_path("otter_save_fail_dir");
  std::filesystem::create_directories(dir);
  ::chmod(dir.c_str(), 0700); // reset a mode a previous run may have left
  const std::string path = dir + "/file.txt";
  {
    std::ofstream out(path, std::ios::binary);
    out << "original\n";
  }

  App app;
  REQUIRE(app.load_file(path));
  REQUIRE(::chmod(dir.c_str(), 0500) == 0); // the tmp file cannot be created
  struct Restore {
    std::string dir;
    ~Restore() { ::chmod(dir.c_str(), 0700); }
  } guard{dir};

  otter::sdl::push_text_input("X"); // dirty
  push_save();                      // C-x C-s: the write fails
  push_forget();                    // the failed write re-asks, not quits
  // Once the save has failed the guard re-asks; a quit_forget with no save
  // in flight then discards the edit and exits.
  std::atomic<bool> done{false};
  std::thread reissue([&] {
    while (!done.load(std::memory_order_relaxed)) {
      std::this_thread::sleep_for(std::chrono::milliseconds(25));
      if (!done.load(std::memory_order_relaxed))
        push_forget();
    }
  });
  REQUIRE(app.run() == 0);
  done = true;
  reissue.join();

  CHECK(app.document().modified());
  std::string on_disk;
  {
    std::ifstream in(path, std::ios::binary);
    std::getline(in, on_disk);
  }
  CHECK(on_disk == "original");
  bool temp_left = false;
  for (const auto &entry : std::filesystem::directory_iterator(dir))
    if (entry.path().filename().string().find(otter::file::kTemp_infix) !=
        std::string::npos)
      temp_left = true;
  CHECK_FALSE(temp_left);
}
#endif

TEST_CASE("a save snapshots the buffer; later edits stay unsaved") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_snapshot_save.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "original\n";
  }

  App app;
  REQUIRE(app.load_file(path));
  otter::sdl::push_text_input("X"); // part of the snapshot
  push_save();                      // starts the background write
  otter::sdl::push_text_input("Y"); // lands after the snapshot
  push_forget();                    // re-asks: the buffer is not the snapshot
  // Once the save lands the guard re-asks, so keep issuing quit_forget
  // until one arrives with no save in flight (the loop is busy until then).
  std::atomic<bool> done{false};
  std::thread reissue([&] {
    while (!done.load(std::memory_order_relaxed)) {
      std::this_thread::sleep_for(std::chrono::milliseconds(25));
      if (!done.load(std::memory_order_relaxed))
        push_forget();
    }
  });
  REQUIRE(app.run() == 0);
  done = true;
  reissue.join();

  // the buffer kept the later edit; the file holds only the snapshot
  CHECK(full_text(app.document()) == "XYoriginal\n");
  CHECK(app.document().modified());
  std::string on_disk;
  {
    std::ifstream in(path, std::ios::binary);
    std::getline(in, on_disk);
  }
  CHECK(on_disk == "Xoriginal");

  { // reopening shows the snapshot bytes, not the later edit
    App reopened;
    REQUIRE(reopened.load_file(path));
    CHECK(full_text(reopened.document()) == "Xoriginal\n");
  }
}

TEST_CASE("an edit made after quit_forget is saved, not lost with the race") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_forget_race.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "base\n";
  }

  App app;
  REQUIRE(app.load_file(path));
  otter::sdl::push_text_input("A"); // part of the sealed snapshot
  push_save();                      // the background write starts here
  push_forget();                    // quit_forget names that snapshot
  // Queued behind the chord above, so it lands while the write is still in
  // flight: the snapshot cannot carry it. The app must not exit when the
  // write lands (that would silently lose this edit), so reissue the save
  // until it carries the edit; the quit then exits once that save is clean.
  otter::sdl::push_text_input("B");
  std::atomic<bool> done{false};
  std::thread reissue([&] {
    while (!done.load(std::memory_order_relaxed)) {
      std::this_thread::sleep_for(std::chrono::milliseconds(25));
      if (done.load(std::memory_order_relaxed))
        break;
      push_save();     // C-x C-s: refused while the previous write runs
      push_quit_cmd(); // C-x C-c: exits after the reissued save completes
    }
  });
  REQUIRE(app.run() == 0);
  done = true;
  reissue.join();

  CHECK(full_text(app.document()) == "ABbase\n");
  CHECK_FALSE(app.document().modified());
  std::string on_disk;
  {
    std::ifstream in(path, std::ios::binary);
    std::getline(in, on_disk);
  }
  // pre-fix the app quit at the first save's completion: disk held "Abase"
  CHECK(on_disk == "ABbase");
}

TEST_CASE("close guard blocks unsaved changes; ctrl+s saves to disk") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_guard_test.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "original\n";
  }

  App app;
  REQUIRE(app.load_file(path));
  otter::sdl::push_text_input("X"); // dirty
  otter::sdl::push_quit();          // refused by the close guard
  push_save();                      // saves to the session's path
  otter::sdl::push_quit();          // clean now: exits
  REQUIRE(app.run() == 0);
  // if the guard were broken, the FIRST quit would exit before the save
  // ran and the disk would still hold the original content
  std::string on_disk;
  {
    std::ifstream in(path, std::ios::binary);
    std::getline(in, on_disk);
  }
  CHECK(on_disk == "Xoriginal");
  CHECK_FALSE(app.document().modified());
}

// -- keymap dispatch ---------------------------------------------------------

TEST_CASE("default bindings load: base and mx wiring; modal keys are plugin "
          "territory") {
  REQUIRE(g_dummy_env);
  App app;
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  const auto bound = [&](const char *seq) {
    return app.base_keymap().lookup(otter::test::seq_of(seq));
  };
  const auto named = [&](const char *n) {
    const auto *cmd = app.commands().find_by_name(n);
    REQUIRE(cmd != nullptr);
    return cmd->id;
  };
  // Emacs-first base survives the plugin split
  CHECK(bound("ctrl-x ctrl-s").value() == named("save_file"));
  CHECK(bound("ctrl-w").value() == named("cut_selection"));
  CHECK(bound("ctrl-/").value() == named("undo"));
  CHECK(bound("<esc>").value() == named("cancel"));
  CHECK(bound("alt-x").value() == named("open_mx"));
  // the engine adds the selection-shape and mode-return primitives
  CHECK(app.commands().find_by_name("select_line") != nullptr);
  CHECK(app.commands().find_by_name("select_charwise") != nullptr);
  CHECK(app.commands().find_by_name("switch_back") != nullptr);
  // vim-specialized combos are GONE from the engine
  CHECK(app.commands().find_by_name("open_line_below") == nullptr);
  CHECK(app.commands().find_by_name("append_and_exit") == nullptr);
  CHECK(app.commands().find_by_name("change_selection") == nullptr);
  CHECK(app.commands().find_by_name("yank_selection") == nullptr);
  // the mx echo line keeps its vocabulary (engine mechanism)
  const auto *mx = app.states().find("mx");
  REQUIRE(mx != nullptr);
  CHECK(mx->keymap.lookup(otter::test::seq_of("ctrl-n")).value() ==
        named("mx_next"));
  // no modal states without the plugin: zero states is the baseline
  CHECK(app.states().find("normal") == nullptr);
  CHECK(app.states().find("insert") == nullptr);
  CHECK(app.states().active() == nullptr);
}

TEST_CASE("modal plugin: hjkl move and i enters insert") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_normal_test.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  App app;
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  // NORMAL stops SDL text input, so its keys produce no text events
  otter::sdl::push_raw_key('l');
  otter::sdl::push_raw_key('l');
  otter::sdl::push_raw_key('j');
  otter::sdl::push_raw_key('i');
  otter::sdl::push_text_input("X");
  push_save();
  push_quit_cmd();
  REQUIRE(app.run() == 0);

  CHECK(full_text(app.document()) == "one\ntwXo\nthree\n");
  CHECK(app.editor().cursor().char_col() == 3);
  CHECK(app.editor().cursor().line() == 1);
}

TEST_CASE("modal plugin: G and g g jump through the document") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_seq_test.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  App app;
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('g', /*shift=*/true); // G -> doc end
  otter::sdl::push_raw_key('g');                 // g -> pending
  otter::sdl::push_raw_key('g');                 // g -> move_doc_start
  push_save();
  push_quit_cmd();
  REQUIRE(app.run() == 0);

  CHECK(app.editor().cursor().line() == 0);
  CHECK(app.editor().cursor().char_col() == 0);
}

TEST_CASE("modal plugin: esc cancels a pending g-sequence without quitting") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_esc_pending.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  App app;
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('g');     // pending [g]
  otter::sdl::push_key(Key::escape); // cancels; must NOT quit
  otter::sdl::push_raw_key('j');     // plain move again: (0,0) -> (1,0)
  push_save();
  push_quit_cmd();
  REQUIRE(app.run() == 0); // reached: esc did not exit

  CHECK(app.editor().cursor().line() == 1);
  CHECK(app.editor().cursor().char_col() == 0);
  CHECK(full_text(app.document()) == "one\ntwo\nthree\n"); // unedited
}

TEST_CASE("M-x: filter by name, enter runs, esc dismisses") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_mx_test.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  App app;
  REQUIRE(app.load_file(path));

  // open, type a non-matching query, dismiss with esc: still running
  push_alt_x();
  otter::sdl::push_text_input("zzz_no_such");
  otter::sdl::push_key(Key::escape); // mx_cancel -> back to no state
  // insert must work again (redirect policy gone with the state)
  otter::sdl::push_text_input("Z");
  // and a real query that selects and runs "move_doc_end"
  push_alt_x();
  otter::sdl::push_text_input("move_doc_end");
  otter::sdl::push_key(Key::enter);
  push_save();
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK(full_text(app.document()) == "Zone\ntwo\nthree\n");
  // "one\ntwo\nthree\n" has a trailing empty line 3 — doc end sits there
  CHECK(app.editor().cursor().line() == 3);
  CHECK(app.editor().cursor().char_col() == 0);
  CHECK(app.states().active() == nullptr);
}

// -- the esc ladder
// ------------------------------------------------------------

TEST_CASE("esc clears a selection before it could ever quit") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_esc_selection.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one two three\n";
  }
  App app;
  REQUIRE(app.load_file(path));

  otter::sdl::push_key(Key::right, /*shift=*/true); // select "o"
  otter::sdl::push_key(Key::right, /*shift=*/true); // .. "on"
  otter::sdl::push_key(Key::escape);                // clears the selection
  // the app must STILL be running here; the queued quit proves it ran on
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK_FALSE(app.editor().has_selection()); // dropped by esc, not by quit
  CHECK(app.editor().cursor().char_col() == 2);
  CHECK(full_text(app.document()) == "one two three\n"); // unedited
}

TEST_CASE("esc dismisses a status notice; quitting is C-x C-c, never esc") {
  REQUIRE(g_dummy_env);
  App app;
  // a failed open leaves a clean document plus the warning notice
  REQUIRE_FALSE(
      app.load_file(otter::test::temp_path("otter_no_such_file_esc.txt")));

  otter::sdl::push_key(Key::escape); // dismisses the notice, must NOT quit
  otter::sdl::push_key(Key::escape); // nothing left to cancel: a no-op
  push_quit_cmd();                   // the keyboard quit path
  REQUIRE(app.run() == 0);
}

TEST_CASE("C-x C-c runs the close guard like the window X") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_ctrlq_guard.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "original\n";
  }
  App app;
  REQUIRE(app.load_file(path));
  otter::sdl::push_text_input("X"); // dirty
  push_quit_cmd();                  // blocked: notice, still running
  push_save();                      // save
  push_quit_cmd();                  // clean: exits
  REQUIRE(app.run() == 0);
  CHECK_FALSE(app.document().modified());
}

TEST_CASE("modal plugin: normal esc never falls through to quit") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_esc_normal.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  App app;
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_key(Key::escape); // clear_selection no-op
  otter::sdl::push_key(Key::escape);
  otter::sdl::push_quit(); // the window X still exits
  REQUIRE(app.run() == 0);
  CHECK(app.states().active_name() == "normal");
}

// -- M-x owns the keyboard (redirect states never fall through) ---------------

TEST_CASE("mx: backspace edits the query, never the document") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_mx_own.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "hello\n";
  }
  App app;
  REQUIRE(app.load_file(path));

  push_alt_x(); // open M-x
  otter::sdl::push_text_input("mo");
  otter::sdl::push_key(Key::backspace); // erases the 'o', not the doc
  otter::sdl::push_key(Key::escape);    // mx_cancel back to normal
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK(full_text(app.document()) == "hello\n"); // body untouched by bspc
  CHECK(app.states().active() == nullptr);       // esc returned to base
}

TEST_CASE("mx: base chords do not fire under the echo line") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_mx_chords.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "body\n";
  }
  App app;
  REQUIRE(app.load_file(path));
  otter::sdl::push_text_input("X"); // dirty the document first

  push_alt_x();
  push_save();                     // must NOT save while mx is up
  otter::sdl::push_key(Key::left); // must NOT move the body caret
  otter::sdl::push_key(Key::escape);
  otter::sdl::push_quit(); // still dirty: refused by the guard
  push_save();
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK(app.document().modified() == false);    // only the last ctrl+s saved
  CHECK(app.editor().cursor().char_col() == 1); // caret after the typed X
}

TEST_CASE("mx: backspace refilters, CJK query erases whole characters") {
  REQUIRE(g_dummy_env);
  App app;
  push_alt_x();
  otter::sdl::push_text_input("mo\xc3\xb8"); // "mo" + a 2-byte char
  // two backspaces: one drops the 2-byte char, one drops 'o' -> "m"
  otter::sdl::push_key(Key::backspace);
  otter::sdl::push_key(Key::backspace);
  otter::sdl::push_text_input("ove");
  otter::sdl::push_key(Key::enter);  // "move..." matches plenty; runs #1
  otter::sdl::push_key(Key::escape); // ensure any leftover mode clears
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  // the query never reached the document (no file: demo seed, still clean)
  CHECK_FALSE(app.document().modified());
  CHECK(app.states().active() == nullptr);
}

// -- dirty tracking: undo restores the save point; discard quits --------

TEST_CASE("undoing back to the saved content unblocks quitting") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_undo_quit.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "original\n";
  }
  App app;
  REQUIRE(app.load_file(path));

  otter::sdl::push_text_input("XXX"); // dirty
  push_quit_cmd();                    // blocked by the guard (notice)
  push_undo();                        // undo: content equals disk again
  push_quit_cmd();                    // exits WITHOUT any save
  REQUIRE(app.run() == 0);

  std::string on_disk;
  {
    std::ifstream in(path, std::ios::binary);
    std::getline(in, on_disk);
  }
  CHECK(on_disk == "original"); // never saved over
}

TEST_CASE("M-x quit_forget discards unsaved changes and exits at once") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_forget_quit.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "keep me\n";
  }
  {
    App app;
    REQUIRE(app.load_file(path));
    // type and save (base > 0, the checkpoint rotates the WAL), then leave
    // one closed unsaved burst: "junk\n" is in the journal at exit
    REQUIRE(app.editor().on_text_input("A"));
    push_save();
    otter::sdl::push_text_input("junk");
    otter::sdl::push_key(Key::enter); // closes the burst
    push_forget(); // M-x quit_forget: re-asks, the burst is past the snapshot
    // Once the save lands the guard re-asks, so keep issuing quit_forget
    // until one arrives with no save in flight (the loop is busy until then).
    std::atomic<bool> done{false};
    std::thread reissue([&] {
      while (!done.load(std::memory_order_relaxed)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
        if (!done.load(std::memory_order_relaxed))
          push_forget();
      }
    });
    REQUIRE(app.run() == 0);
    done = true;
    reissue.join();
  }

  std::string on_disk;
  {
    std::ifstream in(path, std::ios::binary);
    std::getline(in, on_disk);
  }
  CHECK(on_disk == "Akeep me"); // never saved over

  { // reopening must not resurrect the discarded burst
    App app;
    REQUIRE(app.load_file(path));
    CHECK(full_text(app.document()) == "Akeep me\n");
    push_undo(); // the pre-save history survives: back to the loaded bytes
    push_forget();
    REQUIRE(app.run() == 0);
    CHECK(full_text(app.document()) == "keep me\n");
    CHECK(full_text(app.document()).find("junk") == std::string::npos);
  }
}

// -- real-keyboard event patterns
// ------------------------------------------------ Real SDL delivers a key_down
// AND a text_input for every printable press; the seams above push text alone.
// These cases push BOTH, like a desktop.

TEST_CASE("real events: mx query takes each character exactly once") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_real_mx.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\n";
  }
  App app;
  REQUIRE(app.load_file(path));

  push_alt_x();
  // type "move_doc_end" the way a real keyboard does: key + text pairs
  for (const char c : std::string("move_doc_end")) {
    otter::sdl::push_raw_key(static_cast<unsigned char>(c));
    otter::sdl::push_text_input(std::string(1, c));
  }
  otter::sdl::push_key(Key::enter); // run the filtered match
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  // with the old double-feed the query read "mmoonnee..." and matched
  // nothing; only a clean query runs move_doc_end
  CHECK(app.editor().cursor().line() == 1); // doc end: past "one\n"
  CHECK(full_text(app.document()) == "one\n");
}

TEST_CASE("real events: edit, save, re-edit, undo back — quit without saving") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_real_dirty.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "base\n";
  }
  App app;
  REQUIRE(app.load_file(path));

  for (const char c : std::string("hi ")) { // first edit
    otter::sdl::push_raw_key(static_cast<unsigned char>(c));
    otter::sdl::push_text_input(std::string(1, c));
  }
  push_save();                            // save: disk now "hi base\n"
  for (const char c : std::string("X")) { // second edit
    otter::sdl::push_raw_key('X');
    otter::sdl::push_text_input("X");
  }
  push_undo();     // undo the second edit only
  push_quit_cmd(); // content == disk: must exit, no save
  REQUIRE(app.run() == 0);

  std::string on_disk;
  {
    std::ifstream in(path, std::ios::binary);
    std::getline(in, on_disk);
  }
  CHECK(on_disk == "hi base"); // neither the X nor a second save landed
}

TEST_CASE("a body click pulls focus out of the M-x line") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_click_defocus.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "alpha\nbeta\n";
  }
  App app;
  REQUIRE(app.load_file(path));

  push_alt_x();                                 // M-x up
  otter::sdl::push_mouse_button(300.0f, 45.0f); // click body
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK(app.states().active() == nullptr); // the echo line yielded
  CHECK(full_text(app.document()) == "alpha\nbeta\n");
}

TEST_CASE("mx exits: C-g works, the wheel pages candidates not the body") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_mx_surface.txt");
  {
    std::ofstream out(path, std::ios::binary);
    for (int i = 0; i < 200; ++i)
      out << "line " << i << "\n";
  }
  App app;
  REQUIRE(app.load_file(path));

  push_alt_x(); // M-x
  // the wheel under the echo line pages candidates: the BODY must not
  // scroll even though the caret sits on line 0
  otter::sdl::push_wheel(3.0f);
  otter::sdl::push_wheel(-2.0f);
  // C-g leaves (Emacs minibuffer exit), back to where we came from
  otter::sdl::push_ctrl_key('g');
  push_quit_cmd();
  REQUIRE(app.run() == 0);

  CHECK(app.states().active() == nullptr);
  CHECK(app.viewport().first_line() == 0); // the body never moved
}

TEST_CASE("mx speaks the base vocabulary: C-n/C-p drive the candidates") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_mx_vocab.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "abc\n";
  }
  App app;
  REQUIRE(app.load_file(path));

  // caret to (0,2): C-f twice, then open the palette
  otter::sdl::push_ctrl_key('f');
  otter::sdl::push_ctrl_key('f');
  push_alt_x();
  otter::sdl::push_text_input("delete_char"); // [delete_char_back, _fwd]
  otter::sdl::push_ctrl_key('n');             // select _FWD (index 1)
  otter::sdl::push_key(Key::enter);           // run it (dirties the doc)
  push_save(); // the close guard then lets quit through
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  // _fwd removes the 'c' UNDER the caret; the list's first entry
  // (delete_char_back) would have removed 'b' leaving "ac"
  CHECK(full_text(app.document()) == "ab\n");
  CHECK(app.editor().cursor().char_col() == 2);
}

// -- a consumed key's text dies with it
// ------------------------------------------------ Real SDL pairs every
// printable key_down with a text_input. When the keymap layer consumes the
// key (a sequence that matched or died, a bound bare printable), that text
// must never reach the document on top of what the command did.

TEST_CASE("real events: a matched base sequence types nothing after itself") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_seq_leak_test.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  App app;
  REQUIRE(app.load_file(path));
  // defaults keep their multi-key bindings on ctrl chords; bind a bare
  // sequence in base the way a user config would
  const auto *cmd = app.commands().find_by_name("move_doc_start");
  REQUIRE(cmd != nullptr);
  REQUIRE(app.base_keymap().bind(otter::test::seq_of("g g"), cmd->id));
  // move the caret off the start so the command has a visible effect
  otter::sdl::push_key(Key::down);
  otter::sdl::push_key(Key::end);

  // g, g as key+text pairs: the command runs, the trailing 'g' must not
  for (int i = 0; i < 2; ++i) {
    otter::sdl::push_raw_key('g');
    otter::sdl::push_text_input("g");
  }
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK(app.editor().cursor().line() == 0); // move_doc_start ran
  CHECK(app.editor().cursor().char_col() == 0);
  CHECK(full_text(app.document()) == "one\ntwo\nthree\n"); // no 'g' typed
}

TEST_CASE("real events: a stray key ending a sequence types nothing") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_seq_stray_test.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  App app;
  REQUIRE(app.load_file(path));
  const auto *cmd = app.commands().find_by_name("move_doc_start");
  REQUIRE(cmd != nullptr);
  REQUIRE(app.base_keymap().bind(otter::test::seq_of("g g"), cmd->id));

  // 'g' opens the sequence (its text swallowed by the pending rule), then
  // a paired 'z' that continues nothing: both the key and its text die
  otter::sdl::push_raw_key('g');
  otter::sdl::push_text_input("g");
  otter::sdl::push_raw_key('z');
  otter::sdl::push_text_input("z");
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK(full_text(app.document()) == "one\ntwo\nthree\n"); // no 'z' typed
  CHECK(app.editor().cursor().line() == 0); // nothing ran, nothing moved
}

TEST_CASE("real events: a bound bare key runs without typing its letter") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_bare_leak_test.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  App app;
  REQUIRE(app.load_file(path));
  const auto *cmd = app.commands().find_by_name("move_doc_end");
  REQUIRE(cmd != nullptr);
  REQUIRE(app.base_keymap().bind(otter::test::seq_of("q"), cmd->id));
  otter::sdl::push_key(Key::down); // (0,0) -> (1,0): the effect is visible

  otter::sdl::push_raw_key('q');
  otter::sdl::push_text_input("q");
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK(app.editor().cursor().line() == 3);                // move_doc_end ran
  CHECK(full_text(app.document()) == "one\ntwo\nthree\n"); // no 'q' typed
}

TEST_CASE("wheel under M-x skips missing pager commands, never crashes") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_mx_unreg_wheel.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\n";
  }
  // a config that unregisters both wheel pagers used to null-deref on the
  // next wheel tick under the echo line
  const std::string cfg = otter::test::temp_path("otter_mx_unreg_wheel.lua");
  {
    std::ofstream out(cfg, std::ios::binary);
    out << "otter.command.unregister(\"mx_prev\")\n"
           "otter.command.unregister(\"mx_next\")\n";
  }
  App app;
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_config(cfg));

  push_alt_x();                      // M-x up
  otter::sdl::push_wheel(3.0f);      // up: mx_prev is gone — skipped
  otter::sdl::push_wheel(-2.0f);     // down: mx_next is gone — skipped
  otter::sdl::push_key(Key::escape); // leave the echo line
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0); // the old lookup->id deref crashed the process

  CHECK(full_text(app.document()) == "one\ntwo\n");
  CHECK(app.viewport().first_line() == 0); // the body never scrolled
}

// -- modal plugin (loads builtin/modal_vim.lua shipped beside this binary) --

TEST_CASE("modal plugin: normal is the default state with the full vim face") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_modal_basic.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  App app;
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  REQUIRE(app.states().find("normal") != nullptr);
  REQUIRE(app.states().find("insert") != nullptr);
  REQUIRE(app.states().find("visual") != nullptr);
  CHECK(app.states().active_name() == "normal"); // the plugin's tail switch

  // typed letters are swallowed in normal; i enters insert; text lands
  otter::sdl::push_text_input("x"); // swallowed by the state policy
  otter::sdl::push_raw_key('i');
  otter::sdl::push_text_input("X");  // inserted
  otter::sdl::push_key(Key::escape); // back to normal
  push_save();
  push_quit_cmd();
  REQUIRE(app.run() == 0);

  CHECK(full_text(app.document()) == "Xone\ntwo\nthree\n");
  CHECK(app.states().active_name() == "normal");
}

TEST_CASE("modal plugin: o opens a line below and A appends at line end") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_modal_open.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\n";
  }
  App app;
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('o'); // new line below, insert
  otter::sdl::push_text_input("deep");
  otter::sdl::push_key(Key::escape);
  otter::sdl::push_raw_key('g'); // gg: doc start
  otter::sdl::push_raw_key('g');
  otter::sdl::push_raw_key('$');       // end of "one"
  otter::sdl::push_raw_key('a', true); // A: append at line end
  otter::sdl::push_text_input("!");
  otter::sdl::push_key(Key::escape);
  push_save();
  push_quit_cmd();
  REQUIRE(app.run() == 0);

  CHECK(full_text(app.document()) == "one!\ndeep\n");
}

TEST_CASE("modal plugin: V marks lines; visual d cuts them whole") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_modal_visual.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "alpha\nbeta\ngamma\n";
  }
  App app;
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('j');                 // line 1 (beta)
  otter::sdl::push_raw_key('v', /*shift=*/true); // V: mark beta
  otter::sdl::push_raw_key('j');                 // extend to gamma
  otter::sdl::push_raw_key('d'); // visual d: cut both lines + newlines
  otter::sdl::push_raw_key('p'); // the cut rides the register: paste it back
  push_save();
  push_quit_cmd();
  REQUIRE(app.run() == 0);

  CHECK(otter::sdl::clipboard_text() == "beta\ngamma\n"); // the cut carried
  CHECK(full_text(app.document()) == "alpha\nbeta\ngamma\n");
  CHECK(app.states().active_name() == "normal"); // esc-less exit stays normal
}

TEST_CASE("modal plugin: visual d cuts charwise and p restores it") {
  REQUIRE(g_dummy_env);
  const std::string path =
      otter::test::temp_path("otter_modal_visual_char.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\n";
  }
  App app;
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  // v marks FROM the cursor (empty at first, like vim): ll covers "on"
  otter::sdl::push_raw_key('v');
  otter::sdl::push_raw_key('l');
  otter::sdl::push_raw_key('l');
  otter::sdl::push_raw_key('d'); // cut "on" into the register
  otter::sdl::push_raw_key('p'); // the cut rides the register: paste it back
  push_save();
  push_quit_cmd();
  REQUIRE(app.run() == 0);

  CHECK(otter::sdl::clipboard_text() == "on");      // the cut carried
  CHECK(full_text(app.document()) == "one\ntwo\n"); // p restored the cut
  CHECK(app.states().active_name() == "normal");
}

TEST_CASE("modal plugin: visual c cuts, types over, register keeps the cut") {
  REQUIRE(g_dummy_env);
  const std::string path =
      otter::test::temp_path("otter_modal_visual_change.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\n";
  }
  App app;
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('v');
  otter::sdl::push_raw_key('l');
  otter::sdl::push_raw_key('l');     // cover "on"
  otter::sdl::push_raw_key('c');     // cut + insert
  otter::sdl::push_text_input("X");  // typed over the cut
  otter::sdl::push_key(Key::escape); // insert exits to normal, not visual
  otter::sdl::push_raw_key('p');     // the register still holds "on"
  push_save();
  push_quit_cmd();
  REQUIRE(app.run() == 0);

  CHECK(full_text(app.document()) == "Xone\ntwo\n");
  CHECK(app.states().active_name() == "normal"); // esc lands in normal
}

TEST_CASE("modal plugin: insert exits via esc, ctrl-c and ctrl-[") {
  REQUIRE(g_dummy_env);
  const std::string path =
      otter::test::temp_path("otter_modal_insert_exit.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "x\n";
  }
  App app;
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  // esc, C-c, C-[ — three exits, one loop of i/type/exit rounds
  otter::sdl::push_raw_key('i');
  otter::sdl::push_text_input("a");
  otter::sdl::push_key(Key::escape);
  otter::sdl::push_raw_key('i');
  otter::sdl::push_text_input("b");
  otter::sdl::push_ctrl_key('c');
  otter::sdl::push_raw_key('i');
  otter::sdl::push_text_input("c");
  otter::sdl::push_raw_key('[', false, /*ctrl=*/true);
  push_save();
  push_quit_cmd();
  REQUIRE(app.run() == 0);

  CHECK(full_text(app.document()) == "abcx\n");
}

TEST_CASE("modal plugin: A and o enter insert with no stray text") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_modal_leak.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "tail\n";
  }
  App app;
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  // NORMAL stops text input, so A/o produce no text of their own; only the
  // genuine typing that follows may land.
  otter::sdl::push_raw_key('a', /*shift=*/true);
  otter::sdl::push_text_input("hi");
  otter::sdl::push_key(Key::escape); // back to NORMAL first
  otter::sdl::push_raw_key('o');     // o opens a line below (normal semantics)
  otter::sdl::push_text_input("second");
  push_save();
  push_quit_cmd();
  REQUIRE(app.run() == 0);

  CHECK(full_text(app.document()) == "tailhi\nsecond\n");
}

TEST_CASE("holding ctrl mid-sequence never kills the pending") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_modkey.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "ok\n";
  }
  App app;
  REQUIRE(app.load_file(path));

  // C-x starts a sequence; the user then HOLDS ctrl — SDL delivers a
  // key_down for the modifier itself (the LCTRL scancode) — and only
  // then presses c. The chord must survive the modifier press and run
  // the quit command (saved first: the close guard would block it).
  push_save();
  otter::sdl::push_ctrl_key('x');       // C-x -> pending
  otter::sdl::push_raw_key(0x400000E0); // holding ctrl (LCTRL key_down)
  otter::sdl::push_ctrl_key('c');       // the real key: quit
  REQUIRE(app.run() == 0);
}

TEST_CASE("modal plugin: insert C-h and C-w edit before the caret") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_insert_rw.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "seed\n";
  }
  App app;
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('o'); // open a line, insert mode
  otter::sdl::push_text_input("ne two");
  otter::sdl::push_ctrl_key('w'); // kill "two"
  otter::sdl::push_text_input("x");
  otter::sdl::push_ctrl_key('h'); // kill the x
  otter::sdl::push_text_input("!");
  push_save();
  push_quit_cmd();
  REQUIRE(app.run() == 0);

  CHECK(full_text(app.document()) == "seed\nne !\n");
}

TEST_CASE("mouse bindings are rebindable like any chord") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_mouse_rebind.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo bar\nsecond line\n";
  }
  App app;
  REQUIRE(app.load_file(path));

  // replace the default click (place caret) with word selection
  auto seq = otter::key::parse_seq("<mouse-left>");
  REQUIRE(seq);
  const otter::command::Command *cmd =
      app.commands().find_by_name("mouse_select_word");
  REQUIRE(cmd != nullptr);
  REQUIRE(app.base_keymap().bind(*seq, cmd->id));

  otter::sdl::push_mouse_button(35.0f, 45.0f); // column 0
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  const auto text = app.editor().copy_selection();
  REQUIRE(text);
  CHECK(*text == "foo");
}

TEST_CASE("wheel bindings are rebindable like any chord") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_wheel_rebind.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  App app;
  REQUIRE(app.load_file(path));

  auto seq = otter::key::parse_seq("<wheel-down>");
  REQUIRE(seq);
  const otter::command::Command *cmd =
      app.commands().find_by_name("select_all");
  REQUIRE(cmd != nullptr);
  REQUIRE(app.base_keymap().bind(*seq, cmd->id));

  otter::sdl::push_wheel(-1.0f); // three notches, each -> select_all
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  const auto text = app.editor().copy_selection();
  REQUIRE(text);
  CHECK(*text == "one\ntwo\nthree\n");
  CHECK(app.viewport().first_line() == 0); // the default scroll is gone
}

TEST_CASE("ctrl-alt-up retracts the cursor below") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_cursor_pop.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "abc\ndef\nghi\n";
  }
  App app;
  REQUIRE(app.load_file(path));

  otter::sdl::push_raw_key(otter::key::kDown, false, true, /*alt=*/true);
  otter::sdl::push_raw_key(otter::key::kDown, false, true, true);
  otter::sdl::push_raw_key(otter::key::kUp, false, true, true); // retract
  otter::sdl::push_text_input("Q");
  push_save();
  otter::sdl::push_quit();

  REQUIRE(app.run() == 0);
  CHECK(full_text(app.document()) == "Qabc\nQdef\nghi\n");
  CHECK(app.editor().cursor_count() == 2);
}

TEST_CASE("modal plugin: ctrl-shift-d selections survive i and replace") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_modal_wordnext.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo bar foo\n";
  }
  App app;
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path())); // NORMAL is the active state

  otter::sdl::push_raw_key('d', true, /*ctrl=*/true); // select first "foo"
  otter::sdl::push_raw_key('d', true, true);          // add the second
  otter::sdl::push_raw_key('i');                      // normal -> insert
  otter::sdl::push_text_input("BAR");
  otter::sdl::push_key(Key::escape);
  push_save();
  otter::sdl::push_quit();

  REQUIRE(app.run() == 0);
  CHECK(full_text(app.document()) == "BAR bar BAR\n");
}

TEST_CASE("edits at the middle and end of a file save correctly") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_mid_end_test.txt");
  std::string text;
  for (int i = 0; i < 500; ++i)
    text += "row " + std::to_string(i) + " abcdefghij\n";
  {
    std::ofstream out(path, std::ios::binary);
    out << text;
  }

  App app;
  REQUIRE(app.load_file(path));
  const std::size_t mid = shadow::line_start(text, 250) + 4; // inside "row N"
  const std::size_t end = text.size(); // after the final newline
  app.editor().on_click(mid);
  REQUIRE(app.editor().add_cursor_at(end));
  otter::sdl::push_text_input("ZZ");
  push_save();
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  std::string want = text;
  std::size_t delta = 0;
  for (std::size_t pos : {mid, end}) {
    want.insert(pos + delta, "ZZ");
    delta += 2;
  }
  CHECK(full_text(app.document()) == want);
  std::ifstream in(path, std::ios::binary);
  const std::string on_disk((std::istreambuf_iterator<char>(in)),
                            std::istreambuf_iterator<char>());
  CHECK(on_disk == want);
}

TEST_CASE("emoji typed through the event loop save intact") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_emoji_test.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "a\n";
  }

  App app;
  REQUIRE(app.load_file(path));
  otter::sdl::push_text_input("😀🚀");
  otter::sdl::push_key(Key::backspace); // deletes the whole 4-byte 🚀
  otter::sdl::push_text_input("🎉");
  push_save();
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK(full_text(app.document()) == "😀🎉a\n");
  std::ifstream in(path, std::ios::binary);
  const std::string on_disk((std::istreambuf_iterator<char>(in)),
                            std::istreambuf_iterator<char>());
  CHECK(on_disk == "😀🎉a\n");
}

TEST_CASE("modal plugin: a multi-byte IME commit undoes and redoes once") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_ime_commit.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "seed\n";
  }
  App app;
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('i');         // enter insert
  otter::sdl::push_text_input("你哈哦"); // one IME commit (3 code points)
  otter::sdl::push_key(Key::escape);     // back to normal
  otter::sdl::push_raw_key('u');         // one undo step
  otter::sdl::push_ctrl_key('r');        // redo (plugin normal: ctrl-r)
  push_save();
  push_quit_cmd();
  REQUIRE(app.run() == 0);

  CHECK(full_text(app.document()) == "你哈哦seed\n");
}

TEST_CASE("modal plugin: a mode switch ends the typing undo run") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_mode_undo.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "seed\n";
  }
  App app;
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('i');
  otter::sdl::push_text_input("ab");
  otter::sdl::push_key(Key::escape);
  otter::sdl::push_raw_key('i');
  otter::sdl::push_text_input("cd");
  otter::sdl::push_key(Key::escape);
  otter::sdl::push_raw_key('u'); // undo only the second burst
  push_save();
  push_quit_cmd();
  REQUIRE(app.run() == 0);

  CHECK(full_text(app.document()) == "abseed\n");
}

TEST_CASE("IME preedit draws at the caret and never edits the document") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_preedit.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "seed\n";
  }
  App app;
  REQUIRE(app.load_file(path));

  // no state active: insert policy keeps the composition for drawing.
  // SDL reports offsets in CHARACTERS: one "你" char in = 3 bytes.
  otter::sdl::push_text_editing("你a", 1, 1);
  otter::sdl::push_quit(); // a clean buffer lets the window X through
  REQUIRE(app.run() == 0);

  CHECK(app.preedit() == "你a"); // still held when the loop exited
  CHECK(app.preedit_cursor() == 3);
  CHECK(full_text(app.document()) == "seed\n");
}

TEST_CASE("modal plugin: a commit ends the composition; esc cancels it") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_preedit_commit.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "seed\n";
  }
  App app;
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('i');
  otter::sdl::push_text_editing("nihc", 4, 0);
  otter::sdl::push_text_input("你"); // commit: the preedit goes away
  otter::sdl::push_text_editing("hao", 3, 0);
  otter::sdl::push_key(Key::escape); // esc cancels the live composition
  push_save();
  push_quit_cmd();
  REQUIRE(app.run() == 0);

  CHECK(full_text(app.document()) == "你seed\n");
  CHECK(app.preedit().empty());
}

TEST_CASE("modal plugin: normal ignores IME composition updates") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_preedit_normal.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "seed\n";
  }
  App app;
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  // normal swallows text input, so its composition must not be drawn
  otter::sdl::push_text_editing("nihao", 5, 0);
  push_quit_cmd();
  REQUIRE(app.run() == 0);

  CHECK(app.preedit().empty());
  CHECK(full_text(app.document()) == "seed\n");
}

TEST_CASE("the default stream threshold is 1 MiB") {
  REQUIRE(g_dummy_env);
  const std::string small = otter::test::temp_path("otter_threshold_small.txt");
  const std::string big = otter::test::temp_path("otter_threshold_big.txt");
  {
    std::ofstream out(small, std::ios::binary | std::ios::trunc);
    out << std::string(512 * 1024, 'a');
  }
  {
    std::ofstream out(big, std::ios::binary | std::ios::trunc);
    out << std::string(1024 * 1024, 'a');
  }
  {
    App app;
    REQUIRE(app.load_file(small));
    CHECK_FALSE(app.document().streaming());
  }
  {
    App app;
    REQUIRE(app.load_file(big));
    CHECK(app.document().streaming()); // >= 1 MiB maps
  }
  std::filesystem::remove(small);
  std::filesystem::remove(big);
}

TEST_CASE("streamed files edit, save and reopen through the app") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_stream_app.txt");
  std::string text;
  for (int i = 0; i < 400; ++i) {
    text += "line ";
    text += std::to_string(i);
    text += " 中文\n";
  }
  {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << text;
  }

  {
    App app;
    app.set_stream_threshold(0); // force the mmap path for this fixture
    REQUIRE(app.load_file(path));
    REQUIRE(app.document().streaming());

    otter::sdl::push_text_input("X");
    push_save();
    push_quit_cmd();
    REQUIRE(app.run() == 0);
  }
  {
    std::ifstream in(path, std::ios::binary);
    const std::string saved((std::istreambuf_iterator<char>(in)), {});
    CHECK(saved == "X" + text);
  }

  // Reopen: streaming again, content exact, and the journal attached on the
  // first save carries the typing step. The previous App is gone, so the
  // journal lock and the old mapping are released.
  {
    App app2;
    app2.set_stream_threshold(0);
    REQUIRE(app2.load_file(path));
    CHECK(app2.document().streaming());
    CHECK(full_text(app2.document()) == "X" + text);

    push_undo();
    push_save();
    push_quit_cmd();
    REQUIRE(app2.run() == 0);
  }
  {
    std::ifstream in(path, std::ios::binary);
    const std::string undone((std::istreambuf_iterator<char>(in)), {});
    CHECK(undone == text);
  }
  std::filesystem::remove(path);
}

TEST_CASE("cpp documents are synced to a language server") {
  REQUIRE(g_dummy_env);
  if (std::getenv("OTTER_LSP") == nullptr)
    return; // opt-in: needs clangd and a working subprocess environment

  const std::string path = otter::test::temp_path("otter_lsp_app.cpp");
  {
    // binary: Windows text mode would turn the LF into CRLF and shift every
    // byte offset the assertions below compute from `text`.
    std::ofstream out(path, std::ios::binary);
    out << "int main() { int x = ; return 0; }\n";
  }

  App app;
  REQUIRE(app.load_file(path));
  CHECK(app.lsp().has_client_for(app.document()));

  const std::string uri = otter::platform::path_to_uri(path);
  for (int i = 0; i < 200 && app.lsp().diagnostics().error_count(uri) == 0;
       ++i) {
    app.lsp().tick();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  CHECK(app.lsp().diagnostics().error_count(uri) > 0);
  std::filesystem::remove(path);
}

TEST_CASE("completion, goto and hover work against clangd") {
  REQUIRE(g_dummy_env);
  if (std::getenv("OTTER_LSP") == nullptr)
    return; // opt-in: needs clangd and a working subprocess environment

  const std::string path = otter::test::temp_path("otter_lsp_features.cpp");
  const std::string text = "int add(int a, int b) { return a + b; }\n"
                           "struct Point { int x; int y; };\n"
                           "int main() {\n"
                           "  Point p;\n"
                           "  int sum = add(1, 2);\n"
                           "  p.\n"
                           "  return sum;\n"
                           "}\n";
  {
    // binary: Windows text mode would turn the LF into CRLF and shift every
    // byte offset the assertions below compute from `text`.
    std::ofstream out(path, std::ios::binary);
    out << text;
  }

  App app;
  REQUIRE(app.load_file(path));
  auto pump = [&app](auto done) {
    for (int i = 0; i < 400 && !done(); ++i) {
      app.lsp().tick();
      std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
  };
  pump([&app] {
    auto *client = app.lsp().client_for(app.document());
    return client != nullptr &&
           client->state() == otter::lsp::LspClient::State::initialized;
  });
  auto *client = app.lsp().client_for(app.document());
  REQUIRE(client != nullptr);
  REQUIRE(client->state() == otter::lsp::LspClient::State::initialized);

  // Completion after "p." offers the members x and y.
  const std::size_t after_dot = text.find("  p.\n") + 4;
  app.editor().select_range(after_dot, after_dot);
  auto *completion = app.commands().find_by_name("lsp_completion");
  REQUIRE(completion != nullptr);
  CHECK(app.commands().execute(completion->id).has_value());
  pump([&app] { return app.completion_popup_open(); });
  REQUIRE(app.completion_popup_open());
  CHECK(app.completion_popup_size() > 0);
  CHECK(app.completion_has_item("x"));
  CHECK(app.completion_has_item("y"));

  // Definition: from the call site to the function name.
  const std::size_t call = text.find("add(1, 2)");
  const std::size_t definition = text.find("int add") + 4;
  app.editor().select_range(call, call);
  auto *goto_command = app.commands().find_by_name("lsp_goto_definition");
  REQUIRE(goto_command != nullptr);
  CHECK(app.commands().execute(goto_command->id).has_value());
  pump([&app, call] {
    return app.editor().cursor().byte_offset(app.document()) != call;
  });
  const std::size_t landed = app.editor().cursor().byte_offset(app.document());
  CHECK(landed >= definition);
  CHECK(landed <= definition + 3); // the "add" token

  // Hover on the call names the function.
  app.editor().select_range(call, call);
  auto *hover = app.commands().find_by_name("lsp_hover");
  REQUIRE(hover != nullptr);
  CHECK(app.commands().execute(hover->id).has_value());
  pump([&app] { return app.hover_popup_open(); });
  REQUIRE(app.hover_popup_open());
  CHECK(app.hover_popup_text().find("add") != std::string::npos);
  std::filesystem::remove(path);
}

TEST_CASE("render hooks fire around every draw") {
  REQUIRE(g_dummy_env);
  App app;
  REQUIRE(app.script() != nullptr);
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"(
    BEFORE, AFTER = 0, 0
    otter.event.on("on_before_render", function() BEFORE = BEFORE + 1 end)
    otter.event.on("on_after_render", function() AFTER = AFTER + 1 end)
  )");
  // quit arrives a few frames in, so several draws happen
  std::atomic<bool> done{false};
  std::thread reissue([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    otter::sdl::push_quit();
  });
  REQUIRE(app.run() == 0);
  done.store(true);
  reissue.join();
  const int before = view["BEFORE"].get<int>();
  const int after = view["AFTER"].get<int>();
  CHECK(before >= 1);
  CHECK(before == after); // every draw runs both, in order
}

TEST_CASE("mergeable hooks fire once per frame, without arguments") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_hooks_file.txt");
  {
    std::ofstream out(path, std::ios::binary);
    for (int i = 0; i < 400; ++i)
      out << "hook line " << i << "\n";
  }
  App app;
  REQUIRE(app.load_file(path));
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"(
    TEXT, CURSOR, SEL, VIS = 0, 0, 0, 0
    otter.event.on("on_text_change", function(...) TEXT = TEXT + 1 end)
    otter.event.on("on_cursor_move", function(...) CURSOR = CURSOR + 1 end)
    otter.event.on("on_selection_change", function(...) SEL = SEL + 1 end)
    otter.event.on("on_visible_range_changed", function(...) VIS = VIS + 1 end)
  )");
  otter::sdl::push_text_input("a"); // one-frame batch of two edits
  otter::sdl::push_text_input("b");
  otter::sdl::push_wheel(-2.0f);   // the visible window moves
  otter::sdl::push_key(Key::down); // the caret moves
  push_save(); // the close guard lets quit through once the bytes land
  // The quit arrives a few frames in: the mergeable set needs one
  // service_timers pass between the event batch and the exit.
  std::atomic<bool> done{false};
  std::thread reissue([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    otter::sdl::push_quit();
  });
  REQUIRE(app.run() == 0);
  done.store(true);
  reissue.join();
  const int text_count = view["TEXT"].get<int>();
  const int cursor_count = view["CURSOR"].get<int>();
  const int sel_count = view["SEL"].get<int>();
  const int vis_count = view["VIS"].get<int>();
  // Both edits landed in one frame: the hook queued twice, fired once.
  CHECK(text_count == 1);
  CHECK(cursor_count >= 1);
  CHECK(sel_count >= 1);
  CHECK(vis_count >= 1);
}

TEST_CASE("load_file turns old doc objects inert and re-opens the engine") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_lifecycle.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "alpha\nbeta\n";
  }
  App app;
  REQUIRE(app.script() != nullptr);
  sol::state_view view(app.script()->lua_state()->raw());
  // The handle is captured BEFORE run() seeds the demo text; the same
  // object must see the seed and then die at the buffer swap.
  view.safe_script("D = otter._internal.focused_doc()");
  otter::sdl::push_quit(); // the seed buffer is clean: quit passes
  REQUIRE(app.run() == 0);
  sol::protected_function_result seeded = view.safe_script("return D:line(0)");
  REQUIRE(seeded.valid());
  CHECK(seeded.get<std::string>().find("Otter") == 0);
  REQUIRE(app.load_file(path));
  // The pre-open object is inert; a fresh sugar call answers again.
  sol::protected_function_result dead =
      view.safe_script("return D:line(0)", sol::script_pass_on_error);
  REQUIRE_FALSE(dead.valid());
  // Copy-initialize the error (MSVC rejects the functional cast: the
  // result converts to several sol::error constructors).
  const sol::error dead_error = dead;
  CHECK(std::string(dead_error.what()).find("doc object has no document") !=
        std::string::npos);
  sol::protected_function_result fresh =
      view.safe_script("return otter.buffer.line_count()");
  REQUIRE(fresh.valid());
  CHECK(fresh.get<int>() == 3); // "alpha\nbeta\n" = two newlines, 3 lines
  CHECK(app.script()->path_of(&app.document()) == path);
}

TEST_CASE("dispatch order: state beats mode layers, mode layers beat base") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_b2_mode_dispatch.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  App app;
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    STATE_Z = 0
    otter.mode.define("probe", {
      extensions = {".txt"},
      keys = { z = "move_doc_end" },
    })
    otter.keymap.bind({ z = "move_doc_start" })
    otter.state.define("shadow", {
      z = function() STATE_Z = STATE_Z + 1 end,
      ["<esc>"] = "exit_state",
    })
    otter.keymap.bind({
      ["ctrl-q"] = function() otter.state.switch("shadow") end,
    })
  )lua");
  REQUIRE(view["STATE_Z"].get_or(0) == 0);
  REQUIRE(app.load_file(path)); // the major mode attaches to the .txt path
  const std::size_t end_line = app.document().line_count() - 1;

  // 1. no state: the mode layer answers, base's z never fires
  otter::sdl::push_raw_key('z');
  // 2. switch to the shadow state, press z: the STATE's binding answers
  //    (bare ctrl-q — the anon base binding switches the state)
  otter::sdl::push_raw_key('q', false, true);
  otter::sdl::push_raw_key('z');
  // 3. esc leaves the state (its binding)
  otter::sdl::push_key(Key::escape);
  push_save();
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK(app.editor().cursor().line() == end_line); // mode layer beat base
  CHECK(view["STATE_Z"].get<int>() == 1);          // the state beat the mode
}

TEST_CASE("pending owner: a mode-layer sequence feeds only its owner") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_b2_owner_seq.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  App app;
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    BASE_G = 0
    otter.mode.define("probe", {
      extensions = {".txt"},
      keys = { g = { g = "move_doc_start" } },
    })
    otter.keymap.bind({ g = function() BASE_G = BASE_G + 1 end })
  )lua");
  REQUIRE(app.load_file(path));

  otter::sdl::push_raw_key('g');
  otter::sdl::push_raw_key('g'); // the continuation feeds the owner only
  push_save();
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  // "g g" completed through the mode layer (doc start), and base's g —
  // the lower layer that would have matched the first key — never saw
  // either key: the owner memory kept the sequence in its layer.
  CHECK(app.editor().cursor().line() == 0);
  CHECK(view["BASE_G"].get<int>() == 0);
}

TEST_CASE("pending owner: the which-key panel reads the owner layer") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_b2_owner_panel.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  App app;
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    otter.mode.define("probe", {
      extensions = {".txt"},
      keys = { g = { g = "move_doc_start" } },
    })
  )lua");
  REQUIRE(app.load_file(path));

  push_save();                   // clean the loaded buffer so the quit passes
  otter::sdl::push_raw_key('g'); // the sequence starts in the mode layer
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  // The pending lives in the mode layer, and the owner pointer — the
  // same source the which-key panel draws from — says so.
  const otter::keymap::Keymap *owner = app.pending_owner();
  REQUIRE(owner != nullptr);
  CHECK(owner == app.script()->mode_manager()->keymap_for_mode("probe"));
  CHECK(owner->has_pending());
  CHECK(owner->pending() == otter::test::seq_of("g"));
}

TEST_CASE("pending owner: removing the owning state drops the memory") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_b2_owner_state.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  App app;
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    GONE = false
    otter.state.define("probe", {
      g = {
        g = "move_doc_start",
        ["ctrl-r"] = function()
          otter.state.remove("probe")
          GONE = otter.state.current() == nil
        end,
      },
    })
    otter.keymap.bind({ g = "move_doc_end", ["ctrl-q"] = function()
      otter.state.switch("probe")
    end })
  )lua");
  REQUIRE(app.load_file(path));

  // Arm a pending in the probe state's keymap, then remove the state out
  // from under it: the owner memory must drop by NAME (the State and its
  // by-value Keymap died), or the next loop iteration dereferences freed
  // memory (see pending_keymap's state guard).
  otter::sdl::push_raw_key('q', false, true); // ctrl-q -> the probe state
  otter::sdl::push_raw_key('g');              // "g" arms the pending there
  // "g ctrl-r" matches IN the owner layer: the command erases the state
  // (the active one exits first, then the State object is destroyed)
  otter::sdl::push_raw_key('r', false, true);
  // the memory dropped: this fresh key dispatches from the chain top
  otter::sdl::push_raw_key('g'); // base's g -> move_doc_end
  push_save();
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK(view["GONE"].get<bool>());       // the removal ran and exited it
  CHECK(app.pending_owner() == nullptr); // the stale memory did not survive
  CHECK(app.editor().cursor().line() ==
        app.document().line_count() - 1); // the trailing g reached base
}

TEST_CASE(
    "keys trigger: the first press loads the plugin and replays the key") {
  REQUIRE(g_dummy_env);
  const std::string config_dir =
      otter::test::fresh_temp_dir("otter_b2_keys_trigger");
  otter::test::set_env_var("OTTER_CONFIG_DIR", config_dir.c_str());
  otter::test::unset_env_var(
      "OTTER_NO_CONFIG"); // the scan lives behind this escape
  const std::string plugins_dir =
      (std::filesystem::path(config_dir) / "plugins").string();
  std::filesystem::create_directories(plugins_dir);
  {
    std::ofstream out(plugins_dir + "/trigger_plug.lua", std::ios::binary);
    out << R"lua(
otter.plugin.define{ keys = {"z"} }
otter.keymap.bind({ z = "move_doc_end" })
)lua";
  }
  const std::string path = otter::test::temp_path("otter_b2_keys_trigger.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  App app;
  REQUIRE(app.load_file(path));

  // The first press misses every keymap layer: the keys trigger loads
  // the plugin, and the SAME key re-dispatches so its fresh binding
  // answers the very press that loaded it.
  otter::sdl::push_raw_key('z');
  push_save();
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK(app.script()->loader()->is_loaded("trigger_plug"));
  CHECK(app.script()->loader()->pending_count() == 0);
  CHECK(app.editor().cursor().line() ==
        app.document().line_count() - 1); // the replayed key moved the caret
  otter::test::unset_env_var("OTTER_CONFIG_DIR");
  otter::test::set_env_var("OTTER_NO_CONFIG", "1");
}

TEST_CASE("on_key_press returning false swallows the key") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_b2_key_press.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  App app;
  REQUIRE(app.load_file(path));
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    PRESSED, RAN = 0, 0
    otter.event.on("on_key_press", function()
      PRESSED = PRESSED + 1
      if PRESSED == 1 then return false end
    end)
    otter.keymap.bind({ z = function() RAN = RAN + 1 end })
  )lua");

  otter::sdl::push_raw_key('z');
  otter::sdl::push_raw_key('z');
  push_save();
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK(view["PRESSED"].get<int>() == 4);
  CHECK(view["RAN"].get<int>() == 1);
}

TEST_CASE(
    "on_key_unhandled fires when no layer and no policy handled the key") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_b2_unhandled.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  App app;
  REQUIRE(app.load_file(path));
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    UNHANDLED = 0
    otter.event.on("on_key_unhandled", function() UNHANDLED = UNHANDLED + 1 end)
  )lua");

  // Two bare <f5> presses: bound nowhere, they are unhandled. The save
  // chord (C-x C-s) is bound, and ctrl-a is bound — neither counts.
  otter::sdl::push_raw_key(otter::key::f_key(5));
  otter::sdl::push_raw_key(otter::key::f_key(5));
  otter::sdl::push_raw_key('a', false, true);
  push_save();
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK(view["UNHANDLED"].get<int>() == 2);
}

TEST_CASE("on_undo and on_redo fire from their commands") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_b2_undo_redo.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  App app;
  REQUIRE(app.load_file(path));
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    UNDO, REDO = 0, 0
    otter.event.on("on_undo", function() UNDO = UNDO + 1 end)
    otter.event.on("on_redo", function() REDO = REDO + 1 end)
  )lua");

  app.editor().on_text_input("X"); // one edit to undo
  const auto *undo = app.commands().find_by_name("undo");
  const auto *redo = app.commands().find_by_name("redo");
  REQUIRE(undo != nullptr);
  REQUIRE(redo != nullptr);
  REQUIRE(app.commands().execute(undo->id).has_value());
  CHECK(view["UNDO"].get<int>() == 1);
  REQUIRE(app.commands().execute(redo->id).has_value());
  CHECK(view["REDO"].get<int>() == 1);
  CHECK(full_text(app.document()) == "Xone\ntwo\nthree\n"); // redo restored
}

TEST_CASE("on_open and on_load fire on a successful load_file, with the path") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_b2_open_load.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  App app;
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OPEN, LOAD = "", ""
    otter.event.on("on_open", function(p) OPEN = p end)
    otter.event.on("on_load", function(p) LOAD = p end)
  )lua");
  REQUIRE(app.load_file(path));

  CHECK(view["OPEN"].get<std::string>() == path);
  CHECK(view["LOAD"].get<std::string>() == path);
}

TEST_CASE("on_before_save vetoes once; on_save/on_after_save carry the path") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_b2_save_hooks.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  App app;
  REQUIRE(app.load_file(path));
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    VETO, SAVED, AFTER = 0, 0, 0
    SAVED_PATH, AFTER_PATH = "", ""
    otter.event.on("on_before_save", function(p)
      VETO = VETO + 1
      if VETO == 1 then return false end
    end)
    otter.event.on("on_save", function(p)
      SAVED = SAVED + 1
      SAVED_PATH = p
    end)
    otter.event.on("on_after_save", function(p)
      AFTER = AFTER + 1
      AFTER_PATH = p
    end)
  )lua");

  otter::sdl::push_text_input("X"); // one edit: the buffer is dirty
  push_save();                      // vetoed: no write, notice, dirty stays
  push_save();                      // allowed: the write lands
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK(view["VETO"].get<int>() == 2);
  CHECK(view["SAVED"].get<int>() == 1);
  CHECK(view["SAVED_PATH"].get<std::string>() == path);
  CHECK(view["AFTER"].get<int>() == 1);
  CHECK(view["AFTER_PATH"].get<std::string>() == path);
  std::ifstream in(path, std::ios::binary);
  std::string on_disk((std::istreambuf_iterator<char>(in)),
                      std::istreambuf_iterator<char>());
  CHECK(on_disk == "Xone\ntwo\nthree\n");
}

TEST_CASE("on_theme_changed fires on re-application") {
  REQUIRE(g_dummy_env);
  App app;
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    THEME = 0
    otter.event.on("on_theme_changed", function() THEME = THEME + 1 end)
  )lua");
  app.apply_theme();
  CHECK(view["THEME"].get<int>() == 1);
}

// -- batch B3: the four ask-points (indent / format / statusline / hover) --

TEST_CASE("indent slot drives Tab and Enter; one undo step per action") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_b3_indent.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "    deep\nflat\n";
  }
  App app;
  REQUIRE(app.load_file(path));
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    otter.slots.register("indent.compute", function(line, prev_line, doc)
      return 3
    end)
  )lua");

  // Tab on "flat" (line 1, byte 9): the slot's 3 columns replace the
  // 0-blank run; the caret follows the new blanks.
  app.editor().select_range(9, 9);
  otter::sdl::push_key(Key::tab);
  otter::sdl::push_key(Key::enter);
  push_undo();
  push_save(); // the close guard lets quit through once the bytes land
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  // the enter landed as "\n" + the slot's three blanks and undoes as one
  // step, leaving the tab's re-indent in place
  CHECK(full_text(app.document()) == "    deep\n   flat\n");
}

TEST_CASE("a nil indent slot falls to the built-in default") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_b3_indent_nil.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "  one\nflat\n";
  }
  App app;
  REQUIRE(app.load_file(path));
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    otter.slots.register("indent.compute", function()
      return nil
    end)
  )lua");

  // the default copies the previous line's blanks: "flat" gains the two
  app.editor().select_range(6, 6);
  otter::sdl::push_key(Key::tab);
  push_save(); // the close guard lets quit through once the bytes land
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  CHECK(full_text(app.document()) == "  one\n  flat\n");
}

TEST_CASE("format.before_save applies as one undo step and writes formatted") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_b3_format.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "alpha\nbeta\ngamma\n";
  }
  App app;
  REQUIRE(app.load_file(path));
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    otter.slots.register("format.before_save", function(doc)
      local s = doc:text_in_range(0, doc:byte_length())
      local i = s:find("beta")
      return { { start = i - 1, finish = i - 1 + 4, text = "BETA" } }
    end)
  )lua");

  otter::sdl::push_text_input("X"); // dirty the buffer
  push_save();                      // the slot rewrites "beta" pre-snapshot
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  std::ifstream in(path, std::ios::binary);
  std::string on_disk((std::istreambuf_iterator<char>(in)),
                      std::istreambuf_iterator<char>());
  CHECK(on_disk == "Xalpha\nBETA\ngamma\n"); // the snapshot carried the format

  // the whole format batch is ONE undo step (the typing before it is the
  // second), verified directly on the exited app
  REQUIRE(app.editor().undo());
  CHECK(full_text(app.document()) == "Xalpha\nbeta\ngamma\n");
  REQUIRE(app.editor().undo());
  CHECK(full_text(app.document()) == "alpha\nbeta\ngamma\n");
}

TEST_CASE("a failing or nil format slot still saves the file unchanged") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_b3_format_err.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "alpha\nbeta\n";
  }
  {
    App app; // the slot raises: the save must proceed unformatted
    REQUIRE(app.load_file(path));
    sol::state_view view(app.script()->lua_state()->raw());
    view.safe_script(R"lua(
      otter.slots.register("format.before_save", function(doc)
        error("boom")
      end)
    )lua");
    otter::sdl::push_text_input("X");
    push_save();
    otter::sdl::push_quit();
    REQUIRE(app.run() == 0);
  }
  {
    App app2; // a nil answer skips the same way
    REQUIRE(app2.load_file(path));
    sol::state_view view2(app2.script()->lua_state()->raw());
    view2.safe_script(R"lua(
      otter.slots.register("format.before_save", function(doc)
        return nil
      end)
    )lua");
    otter::sdl::push_text_input("Y");
    push_save();
    otter::sdl::push_quit();
    REQUIRE(app2.run() == 0);
  }
  std::ifstream in(path, std::ios::binary);
  std::string on_disk((std::istreambuf_iterator<char>(in)),
                      std::istreambuf_iterator<char>());
  CHECK(on_disk == "YXalpha\nbeta\n"); // both saves landed, neither formatted
}

TEST_CASE("statusline slot feeds every draw and errors fall back") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_b3_statusline.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\n";
  }
  {
    App app;
    REQUIRE(app.load_file(path));
    sol::state_view view(app.script()->lua_state()->raw());
    view.safe_script(R"lua(
    SEEN_BADGE, SEEN_DIRTY, CALLS = "", nil, 0
    otter.slots.register("statusline.render", function(ed)
      CALLS = CALLS + 1
      SEEN_BADGE = ed.mode_badge
      SEEN_DIRTY = ed.dirty
      -- a whole-window powerline bar (ruling 9's target user): the frame
      -- must FIT it, never draw it raw off-window
      return string.rep("SL", 2000) .. " " .. ed.line .. ":" .. ed.col
    end)
  )lua");
    std::atomic<bool> done{false};
    std::thread reissue([&] {
      std::this_thread::sleep_for(std::chrono::milliseconds(30));
      otter::sdl::push_quit();
    });
    REQUIRE(app.run() == 0);
    done.store(true);
    reissue.join();
    const int calls = view["CALLS"].get<int>();
    CHECK(calls >= 1); // the draw path asked the slot
    // ruling 9's truncation contract: the drawn string is the FITTED
    // answer (bounded by the window width, ellipsized), never the raw
    // whole-window bar
    const std::string &drawn = app.drawn_statusline();
    CHECK_FALSE(drawn.empty());
    CHECK(drawn.size() < 4004); // truncated: the slot returned 4004 chars
    CHECK(drawn.compare(drawn.size() - 3, 3, "...") == 0); // ellipsized
  }
  {
    // an erroring slot degrades to the built-in bar: the frame survives
    App app2;
    REQUIRE(app2.load_file(path));
    sol::state_view view2(app2.script()->lua_state()->raw());
    view2.safe_script(R"lua(
      CALLS = 0
      otter.slots.register("statusline.render", function(ed)
        CALLS = CALLS + 1
        error("boom")
      end)
    )lua");
    std::atomic<bool> done2{false};
    std::thread reissue2([&] {
      std::this_thread::sleep_for(std::chrono::milliseconds(30));
      otter::sdl::push_quit();
    });
    REQUIRE(app2.run() == 0);
    done2.store(true);
    reissue2.join();
    CHECK(view2["CALLS"].get<int>() >= 1);  // still consulted, still safe
    CHECK(app2.drawn_statusline().empty()); // the built-in bar drew
  }
}

TEST_CASE("hover.content answers before the LSP pipeline") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_b3_hover.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "hover me\n";
  }
  {
    App app; // the slot's string takes the existing hover panel
    REQUIRE(app.load_file(path));
    sol::state_view view(app.script()->lua_state()->raw());
    view.safe_script(R"lua(
      otter.slots.register("hover.content", function(doc, byte)
        return "lua hover " .. byte
      end)
    )lua");
    auto *hover = app.commands().find_by_name("lsp_hover");
    REQUIRE(hover != nullptr);
    CHECK(app.commands().execute(hover->id).has_value());
    REQUIRE(app.hover_popup_open());
    CHECK(app.hover_popup_text().find("lua hover") != std::string::npos);
  }
  {
    App app2; // nil falls through to LSP: no server for .txt, no panel
    REQUIRE(app2.load_file(path));
    sol::state_view view2(app2.script()->lua_state()->raw());
    view2.safe_script(R"lua(
      otter.slots.register("hover.content", function(doc, byte)
        return nil
      end)
    )lua");
    auto *hover2 = app2.commands().find_by_name("lsp_hover");
    REQUIRE(hover2 != nullptr);
    CHECK(app2.commands().execute(hover2->id).has_value());
    CHECK_FALSE(app2.hover_popup_open());
  }
}

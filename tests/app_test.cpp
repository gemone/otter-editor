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
#include "sdl/sdl.h"

#include <cstdlib>
#include <fstream>
#include <string>

using otter::app::App;
using otter::sdl::Key;

namespace {

// SDL is initialized once (App owns the Instance); doctest runs cases
// sequentially in one process, so set the dummy drivers before any of it.
const bool g_dummy_env = [] {
  setenv("SDL_VIDEODRIVER", "dummy", 1);
  setenv("SDL_AUDIODRIVER", "dummy", 1);
  return true;
}();

std::string full_text(const otter::document::Document &doc) {
  return doc.text_in_range(0, doc.byte_length());
}

} // namespace

TEST_CASE("typed input drives the document through the event loop") {
  REQUIRE(g_dummy_env);
  App app;

  // typing starts at the cursor's initial position (0,0): before "Otter"
  for (int i = 0; i < 3; ++i)
    otter::sdl::push_text_input("hi ");
  otter::sdl::push_text_input("世界");
  // backspace right after typing removes the last typed character (界)
  otter::sdl::push_key(Key::backspace);
  otter::sdl::push_key(Key::end);
  otter::sdl::push_key(Key::enter);
  otter::sdl::push_text_input("tail");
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
  App app;

  otter::sdl::push_key(Key::down);      // (0,0) -> (1,0): column kept
  otter::sdl::push_key(Key::backspace); // join line 1 into line 0
  otter::sdl::push_quit();

  REQUIRE(app.run() == 0);

  const auto &doc = app.document();
  CHECK(doc.line_count() == 3); // 4 seed lines - 1 join
  CHECK(full_text(doc).find("making.编辑器") != std::string::npos);
  CHECK(app.editor().cursor().line() == 0); // caret at the junction
}

TEST_CASE("load_file replaces the document and skips the demo seed") {
  REQUIRE(g_dummy_env);
  const std::string path = "/tmp/otter_load_test.txt";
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
  CHECK_FALSE(app2.load_file("/tmp/otter_no_such_file_zz.txt"));
}

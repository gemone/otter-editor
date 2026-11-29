// The terminal core wrapper: pure vocabulary tests (key/mod/UTF-8
// mapping) always run; the real-PTY smoke spawns a shell and is gated by
// OTTER_TERMINAL=1 so the default suite never depends on a console.
//
// The gated case is the integration proof for both librio's build and our
// link (the package's system links), not a rendering test.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <chrono>
#include <cstdlib>
#include <string>
#include <thread>

#include "key/key.h"
#include "terminal/rio.h"

using namespace otter::terminal;

TEST_CASE("a key maps onto librio's tag vocabulary") {
  Key_event out;
  REQUIRE(map_key(otter::key::Key{otter::key::kRet, 0}, out));
  CHECK(out.tag == Key_tag::enter);
  REQUIRE(map_key(otter::key::Key{otter::key::kUp, 0}, out));
  CHECK(out.tag == Key_tag::up);
  REQUIRE(map_key(otter::key::Key{otter::key::kDel, 0}, out));
  CHECK(out.tag == Key_tag::del);
  REQUIRE(map_key(otter::key::Key{otter::key::f_key(5), 0}, out));
  CHECK(out.tag == Key_tag::function);
  CHECK(out.function_key == 5);
  REQUIRE(map_key(otter::key::Key{otter::key::f_key(13), 0}, out));
  CHECK(out.tag == Key_tag::function);
  CHECK(out.function_key == 13);
  REQUIRE(map_key(otter::key::Key{'a', otter::key::mod_ctrl}, out));
  CHECK(out.tag == Key_tag::character);
  CHECK(out.codepoint == 'a');
  CHECK(out.mods == 1u << 1); // RIO_MOD_CTRL
  // Modifier keys and the pointer pseudo-keys have no terminal encoding.
  CHECK_FALSE(map_key(otter::key::Key{otter::key::kLCtrl, 0}, out));
  CHECK_FALSE(map_key(otter::key::Key{otter::key::kMouseLeft, 0}, out));
}

TEST_CASE("only a text-producing press waits for the text event") {
  using otter::key::mod_alt;
  using otter::key::mod_ctrl;
  using otter::key::mod_shift;
  // Plain and shifted printables produce text on every platform.
  CHECK(text_producing(otter::key::Key{'a', 0}, false));
  CHECK(text_producing(otter::key::Key{'a', mod_shift}, false));
  // Ctrl chords never produce text.
  CHECK_FALSE(text_producing(otter::key::Key{'a', mod_ctrl}, false));
  // Alt is the platform rule: macOS Option composes into text, X11/Win
  // does not.
  CHECK(text_producing(otter::key::Key{'a', mod_alt}, true));
  CHECK_FALSE(text_producing(otter::key::Key{'a', mod_alt}, false));
  // Specials never do.
  CHECK_FALSE(text_producing(otter::key::Key{otter::key::kRet, 0}, false));
}

TEST_CASE("UTF-8 encoding covers the four lengths and rejects surrogates") {
  char out[4];
  CHECK(encode_utf8('A', out) == 1);
  CHECK(out[0] == 'A');
  CHECK(encode_utf8(0x00E9, out) == 2); // é
  CHECK(encode_utf8(0x4E2D, out) == 3); // 中
  CHECK(encode_utf8(0x1F600, out) == 4); // 😀
  CHECK(encode_utf8(0xD800, out) == 0);
  CHECK(encode_utf8(0x110000, out) == 0);
}

TEST_CASE("a real PTY child renders its output") {
  if (std::getenv("OTTER_TERMINAL") == nullptr) {
    MESSAGE("skipped: set OTTER_TERMINAL=1 to run the PTY smoke test");
    return;
  }
  auto engine = Engine::create([] {});
  REQUIRE(engine != nullptr);
  REQUIRE(engine->valid());

  Surface_config config;
#ifdef _WIN32
  config.shell = "cmd.exe";
  config.args = {"/c", "echo hello"};
#else
  config.shell = "/bin/sh";
  config.args = {"-c", "printf 'hello\\n'"};
#endif
  config.cols = 40;
  config.rows = 10;
  config.scrollback = 100;
  auto surface = Surface::spawn(*engine, config);
  REQUIRE(surface != nullptr);

  // Poll for the line: the PTY reader is a background thread, and the
  // render state only advances when the UI thread pulls.
  bool found = false;
  for (int attempt = 0; attempt < 200 && !found; ++attempt) {
    surface->update();
    for (std::uint16_t line = 0; line < surface->lines() && !found; ++line) {
      std::string row;
      for (std::uint16_t col = 0; col < surface->columns(); ++col) {
        const Cell cell = surface->cell(line, col);
        char bytes[4];
        const std::size_t n = encode_utf8(cell.codepoint, bytes);
        row.append(bytes, n);
      }
      found = row.find("hello") != std::string::npos;
    }
    if (!found)
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  CHECK(found);
}

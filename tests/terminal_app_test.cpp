// App-level terminal wiring: the built-in panel exists hidden, the toggle
// shows and focuses it, and close terminates the shell. The real-PTY cases
// are gated by OTTER_TERMINAL=1 so the default suite never spawns a shell;
// the core's own rendering test lives in terminal_test.cpp.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <chrono>
#include <cstdlib>
#include <thread>

#include "app/app.h"
#include "app_helper.h"

using otter::app::App;
using otter::ui::Widget_kind;

// The App-level isolation (headless driver, private config dir, no real
// session): without it the suite's Apps restore and save the developer's
// real workspace session.
const bool g_env = otter::test::headless_app_env("otter_terminal_app_data");

TEST_CASE("the terminal panel is built in, hidden, and of kind terminal") {
  App app;
  auto *panel = app.focus_manager().find("terminal");
  REQUIRE(panel != nullptr);
  CHECK(panel->kind() == Widget_kind::terminal);
  CHECK_FALSE(panel->visible());
  CHECK_FALSE(app.terminal_running());
}

TEST_CASE("open starts and focuses the shell; close terminates it") {
  if (std::getenv("OTTER_TERMINAL") == nullptr) {
    MESSAGE("skipped: set OTTER_TERMINAL=1 to run the terminal wiring test");
    return;
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.terminal_open());
  CHECK(app.terminal_running());
  REQUIRE(app.focus_manager().focus() != nullptr);
  CHECK(app.focus_manager().focus()->id() == "terminal");
  // The panel is visible in the layout now.
  CHECK(app.focus_manager().find("terminal")->visible());
  CHECK(app.terminal_send("true\n"));
  // No frame pump here: pump_frame_for_test requires the window that run()
  // creates. The PTY rendering itself is covered by terminal_test.
  CHECK(app.terminal_close());
  CHECK_FALSE(app.terminal_running());
  CHECK_FALSE(app.focus_manager().find("terminal")->visible());
}

TEST_CASE("ctrl-backtick toggles the terminal from the editor") {
  if (std::getenv("OTTER_TERMINAL") == nullptr) {
    MESSAGE("skipped: set OTTER_TERMINAL=1 to run the terminal wiring test");
    return;
  }
  App app;
  otter::test::hide_files_panel(app);
  // The US-layout chord: SDL reports the grave keycode (0x60) + ctrl.
  otter::sdl::push_raw_key('`', /*shift=*/false, /*ctrl=*/true);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  auto *panel = app.focus_manager().find("terminal");
  REQUIRE(panel != nullptr);
  CHECK(panel->visible());
  CHECK(app.terminal_running());
}

TEST_CASE("a shell that exits closes the terminal panel") {
  if (std::getenv("OTTER_TERMINAL") == nullptr) {
    MESSAGE("skipped: set OTTER_TERMINAL=1 to run the terminal wiring test");
    return;
  }
  App app;
  otter::test::hide_files_panel(app);
  std::thread driver([] {
    otter::sdl::push_raw_key('`', /*shift=*/false, /*ctrl=*/true);
    // Retry the exit command for a few seconds instead of typing it once:
    // spawning the shell takes longer under load (a loaded Windows VM), and
    // text arriving before the surface exists is dropped. Re-sending is
    // harmless — once the shell is gone the extra text has nowhere to go.
    // A ConPTY passes text verbatim and Windows shells treat only CR as
    // Enter, so the payload differs per platform.
    for (int attempt = 0; attempt < 20; ++attempt) {
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
#ifdef _WIN32
      otter::sdl::push_text_input("exit\r");
#else
      otter::sdl::push_text_input("exit\n");
#endif
    }
    otter::sdl::push_quit();
  });
  REQUIRE(app.run() == 0);
  driver.join();
  auto *panel = app.focus_manager().find("terminal");
  REQUIRE(panel != nullptr);
  CHECK_FALSE(panel->visible());
  CHECK_FALSE(app.terminal_running());
}

TEST_CASE("the toggle keeps a hidden shell running") {
  if (std::getenv("OTTER_TERMINAL") == nullptr) {
    MESSAGE("skipped: set OTTER_TERMINAL=1 to run the terminal wiring test");
    return;
  }
  App app;
  otter::test::hide_files_panel(app);
  otter::test::run_command(app, "toggle_terminal_panel");
  CHECK(app.terminal_running());
  CHECK(app.focus_manager().find("terminal")->visible());
  // Hiding leaves the process alive (VS Code's behavior); an explicit close
  // is what terminates it.
  otter::test::run_command(app, "toggle_terminal_panel");
  CHECK_FALSE(app.focus_manager().find("terminal")->visible());
  CHECK(app.terminal_running());
  otter::test::run_command(app, "terminal_close");
  CHECK_FALSE(app.terminal_running());
}

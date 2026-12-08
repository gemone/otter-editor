// Manual render/scroll benchmark (not part of `xmake test`): headless SDL
// dummy driver, opens a real source file, and drives a wheel-scroll burst at
// ~60 notches/s for 5 s. Pair with OTTER_RENDER_STATS (set below) and
// /usr/bin/time or perf:
//
//   xmake build -y bench_render
//   perf stat -e task-clock,cycles,instructions \
//     ./build/linux/x86_64/release/bench_render "$PWD/src/app/app.cpp"
//
// The app prints frame/geometry time and text-draw counters at exit; the
// benchmark adds its own process CPU total.

#include "app/app.h"
#include "sdl/sdl.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <cstdlib>
#include <ctime>
#include <string>
#include <thread>

namespace {

void set_env(const char *name, const char *value) {
#ifdef _WIN32
  _putenv_s(name, value);
#else
  setenv(name, value, 1);
#endif
}

} // namespace

int main(int argc, char **argv) {
  // A deterministic, config-free, binary-identical loop: the dummy driver
  // never opens a real window, the user's session/init.lua stay out, and the
  // render stats print at exit. OTTER_BENCH_REAL=1 uses the real video driver
  // (to attribute SDL_RenderPresent to the compositor vs the dummy driver).
  if (std::getenv("OTTER_BENCH_REAL") == nullptr)
    set_env("SDL_VIDEODRIVER", "dummy");
  set_env("OTTER_NO_SESSION", "1");
  set_env("OTTER_NO_CONFIG", "1");
  // A benchmark run must not spawn a discovery subprocess mid-measurement.
  set_env("OTTER_NO_GIT", "1");
  set_env("OTTER_RENDER_STATS", "1");

  // Modes: default = wheel scroll; `edit <path>` = typing burst at a fast
  // human rate (25 chars/s) into the opened file, the CPU number behind the
  // "editing stays under 5%" target; `tabs <n> <path>` = open n copies of
  // the file first, so the per-frame tab-strip work is part of the frame.
  const bool edit_mode = argc > 1 && std::string(argv[1]) == "edit";
  const bool tabs_mode = argc > 1 && std::string(argv[1]) == "tabs";
  // `idle` = open the terminal panel and do NOTHING for 5 s: the cost of an
  // idle session with a live shell (the 16 ms PTY poll is the only wakeup).
  const bool idle_mode = argc > 1 && std::string(argv[1]) == "idle";
  // `term` = open the terminal and stream a lot of output for 5 s: the
  // incremental-composition path (terminal-only frames repaint just the
  // terminal rect). OTTER_NO_FRAME_TARGET=1 is the direct-path baseline.
  const bool term_mode = argc > 1 && std::string(argv[1]) == "term";
  int tab_count = 1;
  int path_arg = (edit_mode || idle_mode || term_mode) ? 2 : 1;
  if (tabs_mode) {
    tab_count = argc > 2 ? std::atoi(argv[2]) : 8;
    path_arg = 3;
  }
  const std::string path =
      argc > path_arg ? argv[path_arg] : "src/app/app.cpp";
  std::fprintf(stderr, "[bench] mode=%s tabs=%d stats_env=%s video=%s\n",
               edit_mode ? "edit"
                   : (tabs_mode ? "tabs" : (idle_mode ? "idle" : (term_mode ? "term" : "scroll"))),
               tab_count,
               std::getenv("OTTER_RENDER_STATS") != nullptr ? "on" : "off",
               std::getenv("SDL_VIDEODRIVER") != nullptr
                   ? std::getenv("SDL_VIDEODRIVER")
                   : "(default)");
  otter::app::App app;
  if (!app.load_file(path)) {
    std::fprintf(stderr, "bench_render: cannot open %s\n", path.c_str());
    return 1;
  }
  // Full-width editor by default; OTTER_BENCH_FILES=1 keeps the sidebar so
  // a "large project" run also pays the file-tree panel's per-frame work.
  if (std::getenv("OTTER_BENCH_FILES") == nullptr)
    app.set_panel_visible("files", false);
  if (term_mode) {
    if (!app.terminal_open())
      std::fprintf(stderr, "bench_render: terminal unavailable\n");
    else
      app.terminal_send(
          "for i in $(seq 1 200000); do echo \"line $i padding padding\"; done\n");
  }
  if (idle_mode) {
    if (!app.terminal_open())
      std::fprintf(stderr, "bench_render: terminal unavailable\n");
  }
  if (tabs_mode) {
    // Distinct paths: opening an already-open file switches to its tab.
    for (int i = 1; i < tab_count; ++i) {
      // Copies live under the temp dir, never beside the source tree.
      const std::string copy = (std::filesystem::temp_directory_path() /
                                ("otter_bench_tab" + std::to_string(i) +
                                 std::filesystem::path(path).extension().string()))
                                   .string();
      std::error_code ec;
      std::filesystem::copy_file(path, copy,
                                 std::filesystem::copy_options::overwrite_existing,
                                 ec);
      if (ec || !app.load_file(copy))
        std::fprintf(stderr, "bench_render: tab %d failed\n", i);
    }
    std::fprintf(stderr, "[bench] open_tabs=%zu\n", app.tab_count());
  }

  // OTTER_BENCH_SECONDS stretches the driven window: an idle run long
  // enough to amortize startup is the CPU evidence for the "idle stays
  // near zero" target (frame count alone cannot show it).
  int bench_seconds = 5;
  if (const char *raw = std::getenv("OTTER_BENCH_SECONDS"); raw != nullptr) {
    const int parsed = std::atoi(raw);
    if (parsed > 0)
      bench_seconds = parsed;
  }
  const std::clock_t cpu_begin = std::clock();
  std::thread driver([edit_mode, idle_mode, term_mode, bench_seconds] {
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    // Typing drives the INSERT state: the built-in normal state would treat
    // a bare letter as a vim command and swallow its text.
    if (edit_mode)
      otter::sdl::push_raw_key('i', /*shift=*/false, /*ctrl=*/false);
    const auto end = std::chrono::steady_clock::now() +
                     std::chrono::seconds(bench_seconds);
    // A printable press is a key_down plus the platform's text event (SDL
    // pairs them); typing moves the caret down a line first so each key
    // inserts into the middle of the buffer, not just at one point.
    while (std::chrono::steady_clock::now() < end) {
      if (idle_mode || term_mode) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        continue;
      }
      if (edit_mode) {
        otter::sdl::push_raw_key('x', /*shift=*/false, /*ctrl=*/false);
        otter::sdl::push_text_input("x");
      } else {
        otter::sdl::push_wheel(-1.0f); // one notch down (3 body lines)
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(40));
    }
    // A dirty buffer (edit mode) turns a quit event into the save-changes
    // card; the discard path (M-x quit_forget) is the test suites' own
    // escape and quits without a card.
    if (edit_mode) {
      otter::sdl::push_raw_key('x', /*shift=*/false, /*ctrl=*/false,
                               /*alt=*/true);
      otter::sdl::push_text_input("quit_forget");
      otter::sdl::push_key(otter::sdl::Key::enter);
    } else {
      otter::sdl::push_quit();
    }
    // Safety net: if the app swallowed the request (an unexpected card, a
    // chord that opened a dialog), keep asking instead of leaving a headless
    // process behind (a stray bench was found still running days later).
    for (int i = 0; i < 60; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(500));
      otter::sdl::push_quit();
      otter::sdl::push_key(otter::sdl::Key::escape); // close any card
      otter::sdl::push_key(otter::sdl::Key::enter);  // then accept [y/N]
      otter::sdl::push_key(otter::sdl::Key::enter);
    }
  });
  const int rc = app.run();
  driver.join();
  const double cpu_s =
      static_cast<double>(std::clock() - cpu_begin) / CLOCKS_PER_SEC;
  std::fprintf(stderr, "[bench] file=%s cpu_s=%.2f\n", path.c_str(), cpu_s);
  return rc;
}

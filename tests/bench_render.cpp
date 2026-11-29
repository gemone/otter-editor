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
  set_env("OTTER_RENDER_STATS", "1");

  const std::string path = argc > 1 ? argv[1] : "src/app/app.cpp";
  std::fprintf(stderr, "[bench] stats_env=%s video=%s\n",
               std::getenv("OTTER_RENDER_STATS") != nullptr ? "on" : "off",
               std::getenv("SDL_VIDEODRIVER") != nullptr
                   ? std::getenv("SDL_VIDEODRIVER")
                   : "(default)");
  otter::app::App app;
  if (!app.load_file(path)) {
    std::fprintf(stderr, "bench_render: cannot open %s\n", path.c_str());
    return 1;
  }
  // Full-width editor: the scroll workload should not include the sidebar.
  app.set_panel_visible("files", false);

  const std::clock_t cpu_begin = std::clock();
  std::thread driver([] {
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    const auto end =
        std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < end) {
      otter::sdl::push_wheel(-1.0f); // one notch down (3 body lines)
      std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    otter::sdl::push_quit();
  });
  const int rc = app.run();
  driver.join();
  const double cpu_s =
      static_cast<double>(std::clock() - cpu_begin) / CLOCKS_PER_SEC;
  std::fprintf(stderr, "[bench] file=%s cpu_s=%.2f\n", path.c_str(), cpu_s);
  return rc;
}

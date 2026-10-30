#include "app/app.h"
#include "sdl/sdl.h"

#include <exception>

int main() {
  try {
    otter::app::App app;
    return app.run();
  } catch (const std::exception &e) {
    // Ctor failures (SDL/TTF init, window creation before run()'s own guard).
    otter::sdl::log(e.what());
    return 1;
  } catch (...) {
    return 1;
  }
}

#include "app/App.h"

#include <SDL3/SDL_log.h>
#include <exception>

int main() {
  try {
    otter::app::App app;
    return app.run();
  } catch (const std::exception &e) {
    SDL_Log("%s", e.what());
    return 1;
  }
}

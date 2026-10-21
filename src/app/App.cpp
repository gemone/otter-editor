#include "app/App.h"

#include "app/Window.h"

#include <SDL3/SDL_error.h>
#include <SDL3/SDL_init.h>
#include <SDL3/SDL_keycode.h>
#include <SDL3/SDL_render.h>
#include <stdexcept>
#include <string>

namespace otter::app {

// Owns the SDL subsystem so it is shut down even if the window setup throws.
class SdlGuard {
public:
  SdlGuard() {
    if (!SDL_Init(SDL_INIT_VIDEO)) {
      throw std::runtime_error(std::string("SDL_Init failed: ") +
                               SDL_GetError());
    }
  }

  ~SdlGuard() { SDL_Quit(); }

  SdlGuard(const SdlGuard &) = delete;
  SdlGuard &operator=(const SdlGuard &) = delete;
};

App::App()
    : sdl_(std::make_unique<SdlGuard>()),
      window_(std::make_unique<Window>("Otter", 1280, 720)) {}

App::~App() = default;

int App::run() {
  running_ = true;

  while (running_) {
    SDL_Event event;
    while (SDL_PollEvent(&event)) {
      if (!handle_event(event)) {
        running_ = false;
        break;
      }
    }
    if (!running_) {
      break;
    }

    SDL_Renderer *renderer = window_->sdl_renderer();
    SDL_SetRenderDrawColor(renderer, 30, 30, 30, 255);
    SDL_RenderClear(renderer);
    SDL_RenderPresent(renderer);
  }

  return 0;
}

bool App::handle_event(const SDL_Event &event) {
  switch (event.type) {
  case SDL_EVENT_QUIT:
    return false;
  case SDL_EVENT_KEY_DOWN:
    if (event.key.key == SDLK_ESCAPE) {
      return false;
    }
    break;
  default:
    break;
  }

  return true;
}
} // namespace otter::app

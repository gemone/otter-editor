#include "app/App.h"

#include "app/Window.h"
#include "render/BackendFactory.h"

#include <SDL3/SDL_error.h>
#include <SDL3/SDL_events.h>
#include <SDL3/SDL_init.h>
#include <SDL3/SDL_keycode.h>
#include <SDL3_ttf/SDL_ttf.h>
#include <memory>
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
    if (!TTF_Init()) {
      std::string err = SDL_GetError();
      SDL_Quit();
      throw std::runtime_error("TTF_Init failed: " + err);
    }
  }

  // Tear down in reverse order of initialization.
  ~SdlGuard() {
    TTF_Quit();
    SDL_Quit();
  }

  SdlGuard(const SdlGuard &) = delete;
  SdlGuard &operator=(const SdlGuard &) = delete;
};

App::App()
    : sdl_(std::make_unique<SdlGuard>()),
      window_(std::make_unique<Window>("Otter", 1280, 720)),
      backend_(render::BackendFactory::create(window_->sdl_renderer())) {}

App::~App() = default;

int App::run() {
  running_ = true;

  while (running_) {
    SDL_Event event;
    while (SDL_PollEvent(&event)) {
      if (!handle_event(event)) {
        running_ = false;
      }
    }

    if (!running_) {
      break;
    }

    backend_->clear({30, 30, 30, 255});
    backend_->draw_text(40.0f, 40.0f, "Hello Otter", {220, 200, 200, 255});
    backend_->draw_rect(100.0f, 100.0f, 200.0f, 120.f, {200, 80, 80, 255});
    backend_->present();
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

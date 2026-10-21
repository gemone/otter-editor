#pragma once

#include "render/Backend.h"
#include <SDL3/SDL_events.h>
#include <memory>

namespace otter::app {
class Window;
class SdlGuard;

class App {
public:
  App();
  ~App();

  App(const App &) = delete;
  App &operator=(const App &) = delete;
  App(App &&) = delete;
  App &operator=(App &&) = delete;

  int run();

private:
  bool handle_event(const SDL_Event &event);

  // Declared first so SDL outlives the window.
  std::unique_ptr<SdlGuard> sdl_;
  std::unique_ptr<Window> window_;
  // Declared after window_: FallbackBackend borrows the SDL_Renderer owned by
  // Window and must be destroyed before it.
  std::unique_ptr<render::Backend> backend_;
  bool running_ = false;
};
} // namespace otter::app

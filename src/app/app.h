// Application shell: owns the SDL lifetime, the window and the backend.

#pragma once

#include <memory>

#include "sdl/sdl.h"

namespace otter::render {
class Backend;
}

namespace otter::app {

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
  static bool handle_event(const sdl::Event &event);

  // Declared first so SDL outlives the window.
  sdl::Instance sdl_;
  std::unique_ptr<sdl::Window> window_;
  // Declared after window_: the backend borrows the renderer owned by
  // Window and must be destroyed before it.
  std::unique_ptr<render::Backend> backend_;
};

} // namespace otter::app

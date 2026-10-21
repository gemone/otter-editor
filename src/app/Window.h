#pragma once

struct SDL_Window;
struct SDL_Renderer;

namespace otter::app {
class Window {
public:
  Window(const char *title, int width, int height);
  ~Window();

  Window(const Window &) = delete;
  Window &operator=(const Window &) = delete;
  Window(Window &&) = delete;
  Window &operator=(Window &&) = delete;

  SDL_Window *sdl_window() const { return window_; }
  SDL_Renderer *sdl_renderer() const { return renderer_; }

private:
  SDL_Window *window_ = nullptr;
  SDL_Renderer *renderer_ = nullptr;
};
} // namespace otter::app

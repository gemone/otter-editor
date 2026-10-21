#include "app/Window.h"

#include <SDL3/SDL_error.h>
#include <SDL3/SDL_render.h>
#include <SDL3/SDL_video.h>
#include <stdexcept>
#include <string>

namespace otter::app {
Window::Window(const char *title, int width, int height) {
  window_ = SDL_CreateWindow(title, width, height, SDL_WINDOW_RESIZABLE);
  if (!window_) {
    throw std::runtime_error(std::string("SDL_CreateWindow failed: ") +
                             SDL_GetError());
  }

  renderer_ = SDL_CreateRenderer(window_, nullptr);
  if (!renderer_) {
    std::string err = SDL_GetError();
    SDL_DestroyWindow(window_);
    window_ = nullptr;
    throw std::runtime_error("SDL_CreateRenderer failed: " + err);
  }
}
Window::~Window() {
  if (renderer_) {
    SDL_DestroyRenderer(renderer_);
    renderer_ = nullptr;
  }
  if (window_) {
    SDL_DestroyWindow(window_);
    window_ = nullptr;
  }
}
} // namespace otter::app

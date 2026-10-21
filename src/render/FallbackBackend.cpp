#include "render/FallbackBackend.h"

#include <SDL3/SDL_rect.h>
#include <SDL3/SDL_render.h>
#include <stdexcept>

namespace otter::render {
FallbackBackend::FallbackBackend(SDL_Renderer *renderer) : renderer_(renderer) {
  if (!renderer_) {
    throw std::invalid_argument("FallbackBackend: renderer is null");
  }
}

void FallbackBackend::clear(Color c) {
  SDL_SetRenderDrawColor(renderer_, c.r, c.g, c.b, c.a);
  SDL_RenderClear(renderer_);
}

void FallbackBackend::draw_rect(float x, float y, float w, float h, Color c) {
  SDL_SetRenderDrawColor(renderer_, c.r, c.g, c.b, c.a);
  SDL_FRect rect{x, y, w, h};
  SDL_RenderFillRect(renderer_, &rect);
}

void FallbackBackend::present() { SDL_RenderPresent(renderer_); }

} // namespace otter::render

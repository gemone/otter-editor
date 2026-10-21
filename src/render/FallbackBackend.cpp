#include "render/FallbackBackend.h"

#include <SDL3/SDL_filesystem.h>
#include <SDL3/SDL_rect.h>
#include <SDL3/SDL_render.h>
#include <memory>
#include <stdexcept>
#include <string>

namespace otter::render {
namespace {
// Resolve the font next to the executable so the binary stays relocatable.
// xmake copies it there in after_build; OTTER_DEFAULT_FONT is its file name.
std::string default_font_path() {
  const char *base = SDL_GetBasePath();
  if (!base) {
    throw std::runtime_error("SDL_GetBasePath failed: " +
                             std::string(SDL_GetError()));
  }
  return std::string(base) + OTTER_DEFAULT_FONT;
}
} // namespace

FallbackBackend::FallbackBackend(SDL_Renderer *renderer) : renderer_(renderer) {
  if (!renderer_) {
    throw std::invalid_argument("FallbackBackend: renderer is null");
  }
  text_renderer_ =
      std::make_unique<TextRenderer>(renderer_, default_font_path(), 16.0f);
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

void FallbackBackend::draw_text(float x, float y, std::string_view text,
                                Color c) {
  text_renderer_->draw_text(x, y, text, c);
}

void FallbackBackend::present() { SDL_RenderPresent(renderer_); }

} // namespace otter::render

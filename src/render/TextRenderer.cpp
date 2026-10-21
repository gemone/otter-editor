#include "render/TextRenderer.h"

#include "render/Backend.h"

#include <SDL3/SDL_error.h>
#include <SDL3/SDL_log.h>
#include <SDL3_ttf/SDL_ttf.h>
#include <stdexcept>

namespace otter::render {
TextRenderer::TextRenderer(SDL_Renderer *renderer, const std::string &fontPath,
                           float pixelSize)
    : renderer_(renderer) {
  if (!renderer_) {
    throw std::invalid_argument("TextRenderer: renderer is null");
  }

  font_ = TTF_OpenFont(fontPath.c_str(), pixelSize);
  if (!font_) {
    throw std::runtime_error("TTF_OpenFont failed for '" + fontPath +
                             "': " + SDL_GetError());
  }

  engine_ = TTF_CreateRendererTextEngine(renderer_);
  if (!engine_) {
    std::string err = SDL_GetError();
    TTF_CloseFont(font_);
    font_ = nullptr;
    throw std::runtime_error("TTF_CreateRendererTextEngine failed: " + err);
  }
}

TextRenderer::~TextRenderer() {
  if (engine_) {
    TTF_DestroyRendererTextEngine(engine_);
    engine_ = nullptr;
  }

  if (font_) {
    TTF_CloseFont(font_);
    font_ = nullptr;
  }
}

void TextRenderer::draw_text(float x, float y, std::string_view text,
                             Color color) {
  TTF_Text *text_obj = TTF_CreateText(engine_, font_, text.data(), text.size());
  if (!text_obj) {
    SDL_Log("TTF_CreateText failed: %s", SDL_GetError());
    return;
  }

  if (!TTF_SetTextColor(text_obj, color.r, color.g, color.b, color.a)) {
    SDL_Log("TTF_SetTextColor failed: %s", SDL_GetError());
    TTF_DestroyText(text_obj);
    return;
  }

  if (!TTF_DrawRendererText(text_obj, x, y)) {
    SDL_Log("TTF_DrawRendererText failed: %s", SDL_GetError());
  }

  TTF_DestroyText(text_obj);
}
} // namespace otter::render

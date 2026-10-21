#pragma once

#include <string>
#include <string_view>

struct SDL_Renderer;
struct TTF_Font;
struct TTF_TextEngine;

namespace otter::render {
struct Color;

class TextRenderer {
public:
  TextRenderer(SDL_Renderer *renderer, const std::string &fontPath,
               float pixelSize);
  ~TextRenderer();

  TextRenderer(const TextRenderer &) = delete;
  TextRenderer &operator=(const TextRenderer &) = delete;

  void draw_text(float x, float y, std::string_view text, Color color);

private:
  SDL_Renderer *renderer_ = nullptr;
  TTF_Font *font_ = nullptr;
  TTF_TextEngine *engine_ = nullptr;
};
} // namespace otter::render

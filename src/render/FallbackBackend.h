#pragma once

#include "render/Backend.h"
#include "render/TextRenderer.h"
#include <memory>

struct SDL_Renderer;

namespace otter::render {
class FallbackBackend final : public Backend {
public:
  explicit FallbackBackend(SDL_Renderer *renderer);
  ~FallbackBackend() override = default;

  void clear(Color) override;
  void draw_rect(float x, float y, float w, float h, Color) override;
  void draw_text(float x, float y, std::string_view text, Color) override;
  void present() override;

private:
  SDL_Renderer *renderer_ = nullptr;
  std::unique_ptr<TextRenderer> text_renderer_;
};
} // namespace otter::render

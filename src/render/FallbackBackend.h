#pragma once

#include "render/Backend.h"
struct SDL_Renderer;

namespace otter::render {
class FallbackBackend final : public Backend {
public:
  explicit FallbackBackend(SDL_Renderer *renderer);
  ~FallbackBackend() override = default;

  void clear(Color) override;
  void draw_rect(float x, float y, float w, float h, Color) override;
  void present() override;

private:
  SDL_Renderer *renderer_ = nullptr;
};
} // namespace otter::render

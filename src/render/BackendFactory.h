#pragma once

#include "render/Backend.h"
#include <memory>

struct SDL_Renderer;

namespace otter::render {
class BackendFactory {
public:
  static std::unique_ptr<Backend> create(SDL_Renderer *renderer);
};
} // namespace otter::render

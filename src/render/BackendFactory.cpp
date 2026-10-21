#include "render/BackendFactory.h"

#include "render/Backend.h"
#include "render/FallbackBackend.h"
#include <memory>

namespace otter::render {

std::unique_ptr<Backend> BackendFactory::create(SDL_Renderer *renderer) {
  return std::make_unique<FallbackBackend>(renderer);
}

} // namespace otter::render

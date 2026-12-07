#include "render/svg.h"

#include <cmath>
#include <string>

#define NANOSVG_IMPLEMENTATION
#include <nanosvg.h>
#define NANOSVGRAST_IMPLEMENTATION
#include <nanosvgrast.h>

namespace otter::render {

std::optional<Raster_image> rasterize_svg(std::string_view bytes,
                                          float target_height) {
  if (bytes.empty() || target_height <= 0.0f)
    return std::nullopt;
  // nsvgParse mutates its input (NUL-terminates), so it takes a copy.
  std::string text(bytes);
  NSVGimage *image = nsvgParse(text.data(), "px", 96.0f);
  if (image == nullptr || image->width <= 0.0f || image->height <= 0.0f) {
    if (image != nullptr)
      nsvgDelete(image);
    return std::nullopt;
  }
  const float scale = target_height / image->height;
  Raster_image out;
  out.width = static_cast<int>(std::lround(image->width * scale));
  out.height = static_cast<int>(std::lround(target_height));
  if (out.width <= 0 || out.height <= 0) {
    nsvgDelete(image);
    return std::nullopt;
  }
  out.pixels.resize(static_cast<std::size_t>(out.width) * out.height * 4);
  NSVGrasterizer *rasterizer = nsvgCreateRasterizer();
  if (rasterizer == nullptr) {
    nsvgDelete(image);
    return std::nullopt;
  }
  nsvgRasterize(rasterizer, image, 0.0f, 0.0f, scale, out.pixels.data(),
                out.width, out.height,
                static_cast<int>(out.width) * 4);
  nsvgDeleteRasterizer(rasterizer);
  nsvgDelete(image);
  return out;
}

} // namespace otter::render

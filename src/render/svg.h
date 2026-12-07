// SVG rasterization for the dashboard's logo: nanosvg parses the document,
// the rasterizer fills a straight-alpha RGBA buffer at the requested
// height (width follows the document's aspect). Pure bytes in, bytes out:
// no SDL, no backend.
#pragma once

#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

namespace otter::render {

struct Raster_image {
  int width = 0, height = 0;
  std::vector<std::uint8_t> pixels; // RGBA, row-major, top-left origin
};

[[nodiscard]] std::optional<Raster_image>
rasterize_svg(std::string_view bytes, float target_height);

} // namespace otter::render

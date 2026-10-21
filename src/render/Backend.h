#pragma once

#include <cstdint>
#include <string_view>

namespace otter::render {
struct Color {
  std::uint8_t r, g, b, a;
};

class Backend {
public:
  virtual ~Backend() = default;

  Backend(const Backend &) = delete;
  Backend &operator=(const Backend &) = delete;
  Backend(Backend &&) = delete;
  Backend &operator=(Backend &&) = delete;

  virtual void clear(Color) = 0;
  virtual void draw_rect(float x, float y, float w, float h, Color) = 0;
  virtual void draw_text(float x, float y, std::string_view text, Color) = 0;
  virtual void present() = 0;

protected:
  Backend() = default;
};

} // namespace otter::render

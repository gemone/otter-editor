// Rendering abstraction: a Backend interface plus a TTF-based text renderer.
// No SDL type appears in the public surface — the draw primitives are the
// five Backend methods below.

#pragma once

#include <cstdint>
#include <expected>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "render/style.h"
#include "sdl/sdl.h"

namespace otter::log {
class Logger;
}

namespace otter::render {

// Construction failures are the SDL boundary's errors, passed through
// unchanged; callers log with sdl::message.
using Error = sdl::Error;
template <class T> using Result = std::expected<T, Error>;

struct Color {
  std::uint8_t r, g, b, a;
};

// The one Style -> Color conversion every chrome surface uses; duplicating
// the {s.r, s.g, s.b, s.a} literal is how the panels drifted apart before.
inline Color color_of(const Style &style) {
  return {style.r, style.g, style.b, style.a};
}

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
  virtual float line_height() const = 0;
  virtual float text_ascent() const = 0;
  virtual float measure_text(std::string_view text) const = 0;

protected:
  Backend() = default;
};

class TextRenderer {
  static const otter::log::Logger log_;

public:
  // `fallback_font_paths` (optional, tried in order) cover glyphs the
  // primary font lacks: Unifont for CJK in the BMP, Unifont Upper for
  // plane-1 code points such as emoji.
  [[nodiscard]] static Result<std::unique_ptr<TextRenderer>>
  create(sdl::Renderer renderer, const std::string &font_path, float pixel_size,
         const std::vector<std::string> &fallback_font_paths = {});

  // Reuse the internal text object across frames; only the first call
  // allocates. Returns false if drawing failed (logged once per failure).
  bool draw_text(float x, float y, std::string_view text, Color color);

  float line_height() const;
  float text_ascent() const;
  float measure_text(std::string_view text) const;

private:
  TextRenderer(sdl::Font font, sdl::Text_engine engine);

  sdl::Font font_;
  sdl::Text_engine engine_;
  std::unique_ptr<sdl::Text> text_;
};

class BackendFactory {
public:
  [[nodiscard]] static Result<std::unique_ptr<Backend>>
  create(sdl::Renderer renderer, const std::string &font_path,
         const std::vector<std::string> &fallback_font_paths = {});
};

} // namespace otter::render

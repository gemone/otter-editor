#include "render/render.h"

#include <exception>
#include <memory>
#include <string>
#include <string_view>

namespace otter::render {

// Internal to this translation unit: nothing outside names it.
class FallbackBackend final : public Backend {
public:
  FallbackBackend(sdl::Renderer renderer, const std::string &font_path,
                  const std::string &fallback_font_path)
      : renderer_(renderer) {
    text_renderer_ = std::make_unique<TextRenderer>(renderer, font_path, 16.0f,
                                                    fallback_font_path);
  }

  void clear(Color c) override {
    renderer_.set_draw_color({c.r, c.g, c.b, c.a});
    renderer_.clear();
  }

  void draw_rect(float x, float y, float w, float h, Color c) override {
    renderer_.set_draw_color({c.r, c.g, c.b, c.a});
    renderer_.fill_rect({x, y, w, h});
  }

  void draw_text(float x, float y, std::string_view text, Color c) override {
    text_renderer_->draw_text(x, y, text, c);
  }

  void present() override { renderer_.present(); }

  float line_height() const override { return text_renderer_->line_height(); }

  float text_ascent() const override { return text_renderer_->text_ascent(); }

  float measure_text(std::string_view text) const override {
    return text_renderer_->measure_text(text);
  }

private:
  sdl::Renderer renderer_;
  std::unique_ptr<TextRenderer> text_renderer_;
};

std::unique_ptr<Backend>
BackendFactory::create(sdl::Renderer renderer, const std::string &font_path,
                       const std::string &fallback_font_path) {
  return std::make_unique<FallbackBackend>(renderer, font_path,
                                           fallback_font_path);
}

TextRenderer::TextRenderer(sdl::Renderer renderer, const std::string &font_path,
                           float pixel_size,
                           const std::string &fallback_font_path)
    : font_(font_path, pixel_size), engine_(renderer) {
  if (!fallback_font_path.empty())
    font_.add_fallback(fallback_font_path);
}

bool TextRenderer::draw_text(float x, float y, std::string_view text,
                             Color color) {
  try {
    if (!text_) {
      text_ = std::make_unique<sdl::Text>(engine_, font_, text);
    } else {
      text_->set_text(text);
    }
    if (!text_->set_color({color.r, color.g, color.b, color.a})) {
      sdl::log("TTF_SetTextColor failed");
      return false;
    }
    text_->draw(x, y);
    return true;
  } catch (const std::exception &e) {
    sdl::log(e.what());
    text_.reset();
    return false;
  }
}

float TextRenderer::line_height() const { return font_.line_height(); }

float TextRenderer::text_ascent() const { return font_.ascent(); }

float TextRenderer::measure_text(std::string_view text) const {
  return font_.measure_text(text);
}

} // namespace otter::render

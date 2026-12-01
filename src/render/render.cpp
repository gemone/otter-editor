#include "render/render.h"

#include "log/log.h"

#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace otter::render {

const otter::log::Logger TextRenderer::log_;

namespace {
// UI-thread counters (no atomics): the renderer is single-threaded.
Text_stats g_text_stats;
} // namespace

Text_stats text_stats() { return g_text_stats; }

void note_segment() { ++g_text_stats.segments; }

// Internal to this translation unit: nothing outside names it.
class FallbackBackend final : public Backend {
public:
  class Sdl_target final : public Target {
  public:
    explicit Sdl_target(sdl::Texture texture) : texture_(std::move(texture)) {}
    int width() const override { return texture_.size().first; }
    int height() const override { return texture_.size().second; }
    sdl::Texture texture_;
  };

  FallbackBackend(sdl::Renderer renderer,
                  std::unique_ptr<TextRenderer> text_renderer)
      : renderer_(renderer), text_renderer_(std::move(text_renderer)) {}

  void clear(Color c) override {
    renderer_.set_draw_color({c.r, c.g, c.b, c.a});
    renderer_.clear();
  }

  void draw_rect(float x, float y, float w, float h, Color c) override {
    ++g_text_stats.rect_calls;
    renderer_.set_draw_color({c.r, c.g, c.b, c.a});
    renderer_.fill_rect({x, y, w, h});
  }

  void draw_text(float x, float y, std::string_view text, Color c) override {
    text_renderer_->draw_text(x, y, text, c);
  }

  void present() override { renderer_.present(); }

  std::unique_ptr<Target> create_target(int width, int height) override {
    auto texture = renderer_.create_target(width, height);
    if (!texture)
      return nullptr;
    return std::make_unique<Sdl_target>(std::move(*texture));
  }
  bool bind_target(Target *target) override {
    return renderer_.set_target(
        target == nullptr ? nullptr
                          : &static_cast<Sdl_target *>(target)->texture_);
  }
  void draw_target(Target &target, float x, float y) override {
    renderer_.draw_texture(static_cast<Sdl_target &>(target).texture_, x, y);
  }
  void set_clip(float x, float y, float w, float h) override {
    renderer_.set_clip({x, y, w, h});
  }
  void clear_clip() override { renderer_.clear_clip(); }
  std::pair<int, int> output_size() const override {
    return renderer_.output_size();
  }

  float line_height() const override { return text_renderer_->line_height(); }

  float text_ascent() const override { return text_renderer_->text_ascent(); }

  float measure_text(std::string_view text) const override {
    return text_renderer_->measure_text(text);
  }

private:
  sdl::Renderer renderer_;
  std::unique_ptr<TextRenderer> text_renderer_;
};

Result<std::unique_ptr<Backend>>
BackendFactory::create(sdl::Renderer renderer, const std::string &font_path,
                       const std::vector<std::string> &fallback_font_paths) {
  auto text =
      TextRenderer::create(renderer, font_path, 16.0f, fallback_font_paths);
  if (!text)
    return std::unexpected(text.error());
  return std::unique_ptr<Backend>(
      new FallbackBackend(renderer, std::move(*text)));
}

TextRenderer::TextRenderer(sdl::Font font, sdl::Text_engine engine)
    : font_(std::move(font)), engine_(std::move(engine)) {}

Result<std::unique_ptr<TextRenderer>>
TextRenderer::create(sdl::Renderer renderer, const std::string &font_path,
                     float pixel_size,
                     const std::vector<std::string> &fallback_font_paths) {
  auto font = sdl::Font::create(font_path, pixel_size);
  if (!font)
    return std::unexpected(font.error());
  auto engine = sdl::Text_engine::create(renderer);
  if (!engine)
    return std::unexpected(engine.error());
  auto text_renderer = std::unique_ptr<TextRenderer>(
      new TextRenderer(std::move(*font), std::move(*engine)));
  for (const std::string &path : fallback_font_paths) {
    if (!path.empty())
      text_renderer->font_.add_fallback(path);
  }
  return text_renderer;
}

bool TextRenderer::draw_text(float x, float y, std::string_view text,
                             Color color) {
  ++g_text_stats.draw_calls;
  auto it = draw_cache_.find(Draw_view{text});
  if (it == draw_cache_.end()) {
    ++g_text_stats.draw_misses;
    auto created = sdl::Text::create(engine_, font_, text);
    if (!created) {
      log_.warning(sdl::message(created.error()));
      return false;
    }
    // Evict BEFORE inserting: eviction may erase an arbitrary entry, and an
    // iterator taken before it could be the victim (use-after-free).
    if (draw_cache_.size() >= kDrawCacheEntries ||
        draw_bytes_ >= kDrawCacheBytes)
      evict_draw();
    // ~256 B is the per-handle overhead on top of the string itself; the
    // byte cap is an estimate, not an exact TTF allocation.
    const std::size_t bytes = text.size() + 256;
    draw_bytes_ += bytes;
    Draw_key key{std::string(text)};
    it = draw_cache_
             .emplace(std::move(key),
                      Draw_entry{std::move(*created), bytes})
             .first;
  }
  // The colour is per draw, not part of the shape: setting it never dirties
  // the text layout, and it keeps one shaped run shared across every syntax
  // colour the same token appears in.
  if (auto colored = it->second.text->set_color(
          {color.r, color.g, color.b, color.a});
      !colored) {
    log_.warning(sdl::message(colored.error()));
    return false;
  }
  it->second.text->draw(x, y);
  return true;
}

void TextRenderer::evict_draw() {
  while ((draw_cache_.size() > kDrawCacheEntries ||
          draw_bytes_ > kDrawCacheBytes) &&
         !draw_cache_.empty()) {
    auto victim = draw_cache_.begin();
    draw_bytes_ -= victim->second.bytes;
    draw_cache_.erase(victim);
  }
}

float TextRenderer::line_height() const { return font_.line_height(); }

float TextRenderer::text_ascent() const { return font_.ascent(); }

float TextRenderer::measure_text(std::string_view text) const {
  ++g_text_stats.measure_calls;
  auto it = measure_cache_.find(text);
  if (it != measure_cache_.end())
    return it->second;
  ++g_text_stats.measure_misses;
  const float width = font_.measure_text(text);
  if (measure_cache_.size() >= kMeasureCacheEntries)
    measure_cache_.erase(measure_cache_.begin());
  measure_cache_.emplace(std::string(text), width);
  return width;
}

} // namespace otter::render

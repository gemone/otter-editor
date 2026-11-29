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

namespace {
std::uint32_t pack_color(Color color) {
  return (static_cast<std::uint32_t>(color.r) << 24) |
         (static_cast<std::uint32_t>(color.g) << 16) |
         (static_cast<std::uint32_t>(color.b) << 8) |
         static_cast<std::uint32_t>(color.a);
}
} // namespace

std::size_t TextRenderer::Draw_hash::operator()(const Draw_view &view) const {
  std::size_t h = std::hash<std::string_view>{}(view.text);
  h ^= static_cast<std::size_t>(view.color) + 0x9e3779b97f4a7c15ULL +
       (h << 6) + (h >> 2);
  return h;
}

std::size_t TextRenderer::Draw_hash::operator()(const Draw_key &key) const {
  return (*this)(Draw_view{key.text, key.color});
}

// Internal to this translation unit: nothing outside names it.
class FallbackBackend final : public Backend {
public:
  FallbackBackend(sdl::Renderer renderer,
                  std::unique_ptr<TextRenderer> text_renderer)
      : renderer_(renderer), text_renderer_(std::move(text_renderer)) {}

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
  const std::uint32_t packed = pack_color(color);
  auto it = draw_cache_.find(Draw_view{text, packed});
  if (it == draw_cache_.end()) {
    ++g_text_stats.draw_misses;
    auto created = sdl::Text::create(engine_, font_, text);
    if (!created) {
      log_.warning(sdl::message(created.error()));
      return false;
    }
    std::unique_ptr<sdl::Text> shaped = std::move(*created);
    if (auto colored = shaped->set_color({color.r, color.g, color.b, color.a});
        !colored) {
      log_.warning(sdl::message(colored.error()));
      return false;
    }
    // ~256 B is the per-handle overhead on top of the string itself; the
    // byte cap is an estimate, not an exact TTF allocation.
    const std::size_t bytes = text.size() + 256;
    draw_bytes_ += bytes;
    Draw_key key{std::string(text), packed};
    it = draw_cache_.emplace(std::move(key), Draw_entry{std::move(shaped), bytes})
             .first;
    if (draw_cache_.size() > kDrawCacheEntries ||
        draw_bytes_ > kDrawCacheBytes)
      evict_draw();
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

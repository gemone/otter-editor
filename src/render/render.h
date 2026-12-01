// Rendering abstraction: a Backend interface plus a TTF-based text renderer.
// No SDL type appears in the public surface — the draw primitives are the
// five Backend methods below.

#pragma once

#include <cstdint>
#include <expected>
#include <memory>
#include <string>
#include <utility>
#include <string_view>
#include <unordered_map>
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

  bool operator==(const Color &other) const = default;
};

// The one Style -> Color conversion every chrome surface uses; duplicating
// the {s.r, s.g, s.b, s.a} literal is how the panels drifted apart before.
inline Color color_of(const Style &style) {
  return {style.r, style.g, style.b, style.a};
}

// An offscreen frame target. Backends that can render to a texture expose
// one (SDL's software and GPU renderers both do); backends without support
// return null and the App draws straight to the window.
class Target {
public:
  virtual ~Target() = default;
  Target(const Target &) = delete;
  Target &operator=(const Target &) = delete;
  Target(Target &&) = delete;
  Target &operator=(Target &&) = delete;

  [[nodiscard]] virtual int width() const = 0;
  [[nodiscard]] virtual int height() const = 0;

protected:
  Target() = default;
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
  virtual float line_height() const = 0;
  virtual float text_ascent() const = 0;
  virtual float measure_text(std::string_view text) const = 0;

  // Incremental-rendering primitives. A backend that cannot render offscreen
  // leaves these defaults: create_target returns null and the App falls back
  // to one full-window pass (so every existing test fake keeps working).
  [[nodiscard]] virtual std::unique_ptr<Target> create_target(int /*width*/,
                                                              int /*height*/) {
    return nullptr;
  }
  virtual bool bind_target(Target * /*target*/) { return false; }
  virtual void draw_target(Target & /*target*/, float /*x*/, float /*y*/) {}
  // Clip subsequent drawing to this window-space rect (empty disables).
  virtual void set_clip(float /*x*/, float /*y*/, float /*w*/, float /*h*/) {}
  virtual void clear_clip() {}
  // The drawable output size; on HiDPI it differs from the client size.
  [[nodiscard]] virtual std::pair<int, int> output_size() const { return {0, 0}; }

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

  // Draw a string. The cost that matters is TTF shaping (TTF_SetTextString),
  // so shaped runs are cached by (text, colour): a scrolling editor re-draws
  // the same lines and segments every frame, and only a cache miss re-shapes.
  // Returns false if drawing failed (logged once per failure).
  bool draw_text(float x, float y, std::string_view text, Color color);

  float line_height() const;
  float text_ascent() const;
  // Cached advance width: TTF_GetStringSize is per-call otherwise, and the
  // editor measures the same prefixes many times per row.
  float measure_text(std::string_view text) const;

private:
  TextRenderer(sdl::Font font, sdl::Text_engine engine);

  // A cached sdl::Text bakes the STRING only; the colour is a per-draw
  // attribute (TTF_SetTextColor writes four floats and does not dirty the
  // layout), so one shaped run serves every syntax colour it appears in.
  // Transparent lookup probes the map with a string_view, no temp key.
  struct Draw_view {
    std::string_view text;
  };
  struct Draw_key {
    std::string text;
    bool operator==(const Draw_key &) const = default;
  };
  struct Draw_hash {
    using is_transparent = void;
    std::size_t operator()(const Draw_key &key) const {
      return std::hash<std::string_view>{}(key.text);
    }
    std::size_t operator()(const Draw_view &view) const {
      return std::hash<std::string_view>{}(view.text);
    }
  };
  struct Draw_eq {
    using is_transparent = void;
    bool operator()(const Draw_key &a, const Draw_key &b) const {
      return a.text == b.text;
    }
    bool operator()(const Draw_key &a, const Draw_view &b) const {
      return a.text == b.text;
    }
    bool operator()(const Draw_view &a, const Draw_key &b) const {
      return a.text == b.text;
    }
  };
  struct Draw_entry {
    std::unique_ptr<sdl::Text> text;
    std::size_t bytes = 0;
  };
  struct Str_hash {
    using is_transparent = void;
    std::size_t operator()(std::string_view text) const {
      return std::hash<std::string_view>{}(text);
    }
  };
  struct Str_eq {
    using is_transparent = void;
    bool operator()(std::string_view a, std::string_view b) const {
      return a == b;
    }
  };

  // Bounded caches: arbitrary (unordered) eviction when over either cap.
  // The working set is the visible screen plus a few frames; the caps only
  // exist so a pathological document cannot grow memory without bound.
  static constexpr std::size_t kDrawCacheEntries = 4096;
  static constexpr std::size_t kDrawCacheBytes = 16u << 20;
  static constexpr std::size_t kMeasureCacheEntries = 16384;

  void evict_draw();

  sdl::Font font_;
  sdl::Text_engine engine_;
  std::unordered_map<Draw_key, Draw_entry, Draw_hash, Draw_eq> draw_cache_;
  std::size_t draw_bytes_ = 0;
  mutable std::unordered_map<std::string, float, Str_hash, Str_eq>
      measure_cache_;
};

class BackendFactory {
public:
  [[nodiscard]] static Result<std::unique_ptr<Backend>>
  create(sdl::Renderer renderer, const std::string &font_path,
         const std::vector<std::string> &fallback_font_paths = {});
};

// Process-wide text-draw counters (UI thread only; read at exit by
// OTTER_RENDER_STATS). `misses` counts calls that had to re-shape the one
// shared TTF_Text object — the baseline before the shape cache existed.
struct Text_stats {
  std::uint64_t draw_calls = 0;
  std::uint64_t draw_misses = 0;
  std::uint64_t measure_calls = 0;
  std::uint64_t measure_misses = 0;
  std::uint64_t segments = 0;
  // Backend submission counts per frame (a GPU backend merges only
  // CONSECUTIVE same-material draws, so interleaving rects and text is what
  // decides the real draw-call count).
  std::uint64_t rect_calls = 0;
};
Text_stats text_stats();
// Segment construction counter (render/segment.cpp), folded into Text_stats.
void note_segment();

} // namespace otter::render

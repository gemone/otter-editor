// Theme definition + the applied form (style table and capture -> style
// map). Loading is JSON (themes/dark.json); a missing file is not an
// error — the built-in default theme keeps the current look.

#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_map>

#include "render/render.h"
#include "render/style.h"

namespace otter::render {

// Transparent string hashing for the capture maps: capture_style probes
// them once per highlighted span per frame, and a std::string temporary per
// lookup showed up in the post-edit prep time.
struct Transparent_string_hash {
  using is_transparent = void;
  std::size_t operator()(std::string_view text) const {
    return std::hash<std::string_view>{}(text);
  }
  std::size_t operator()(const std::string &text) const {
    return std::hash<std::string_view>{}(text);
  }
};
struct Transparent_string_eq {
  using is_transparent = void;
  bool operator()(std::string_view a, std::string_view b) const {
    return a == b;
  }
};

using Capture_map = std::unordered_map<std::string, std::string,
                                       Transparent_string_hash,
                                       Transparent_string_eq>;
using Applied_capture_map = std::unordered_map<std::string, std::uint32_t,
                                               Transparent_string_hash,
                                               Transparent_string_eq>;
// Numeric chrome knobs (border widths, paddings) keyed the same way the
// colour names are.
using Metric_map = std::unordered_map<std::string, float,
                                      Transparent_string_hash,
                                      Transparent_string_eq>;

struct ThemeStyleDef {
  std::uint8_t r = 0, g = 0, b = 0, a = 255;
  bool bold = false, italic = false, underline = false;
};

struct ThemeDef {
  std::string name;
  std::unordered_map<std::string, ThemeStyleDef> styles;
  Capture_map captures; // capture -> style
  Metric_map metrics;   // "panel.border.width" -> 2, ...
};

struct Applied_theme {
  StyleTable styles;
  Applied_capture_map captures; // capture -> id
  Metric_map metrics;
};

// Panel chrome resolution. A widget asks for "<group>.<id>.<key>" first, then
// "<group>.<key>", then the built-in fallback, so a theme can restyle ONE
// panel without disturbing the rest (e.g. panel.files.background, with
// panel.background as the shared default). `id` may be empty.
//
// Header-inline on purpose: the render-free `ui` library (output_view) must
// use it without gaining a link dependency on the render library.
namespace chrome_detail {
// Composes "<base>.<key>" or "<base>.<id>.<key>" into a stack buffer. The
// lookups run a handful of times per frame; a std::string temporary per probe
// would be pure allocation noise. Empty when the name would overflow.
inline std::string_view compose(std::string_view base, std::string_view id,
                                std::string_view key, char *buffer,
                                std::size_t capacity) {
  constexpr int kMaxPart = 96; // each part is a theme key, never this long
  const int written =
      id.empty()
          ? std::snprintf(buffer, capacity, "%.*s.%.*s",
                          static_cast<int>(std::min<std::size_t>(base.size(),
                                                                kMaxPart)),
                          base.data(),
                          static_cast<int>(std::min<std::size_t>(key.size(),
                                                                kMaxPart)),
                          key.data())
          : std::snprintf(buffer, capacity, "%.*s.%.*s.%.*s",
                          static_cast<int>(std::min<std::size_t>(base.size(),
                                                                kMaxPart)),
                          base.data(),
                          static_cast<int>(std::min<std::size_t>(id.size(),
                                                                kMaxPart)),
                          id.data(),
                          static_cast<int>(std::min<std::size_t>(key.size(),
                                                                kMaxPart)),
                          key.data());
  if (written <= 0 || static_cast<std::size_t>(written) >= capacity)
    return {};
  return std::string_view(buffer, static_cast<std::size_t>(written));
}
} // namespace chrome_detail

inline render::Color chrome_color(const StyleTable *styles,
                                  std::string_view group, std::string_view id,
                                  std::string_view key,
                                  render::Color fallback) {
  if (styles == nullptr)
    return fallback;
  char name[192];
  if (!id.empty()) {
    if (const std::string_view specific =
            chrome_detail::compose(group, id, key, name, sizeof name);
        !specific.empty()) {
      const std::uint32_t found = styles->find(specific);
      if (found != StyleTable::kDefaultStyleId)
        return color_of(styles->get(found));
    }
  }
  if (const std::string_view shared =
          chrome_detail::compose(group, {}, key, name, sizeof name);
      !shared.empty()) {
    const std::uint32_t found = styles->find(shared);
    if (found != StyleTable::kDefaultStyleId)
      return color_of(styles->get(found));
  }
  return fallback;
}

inline float chrome_metric(const Metric_map *metrics, std::string_view group,
                           std::string_view id, std::string_view key,
                           float fallback) {
  if (metrics == nullptr)
    return fallback;
  char name[192];
  if (!id.empty()) {
    if (const std::string_view specific =
            chrome_detail::compose(group, id, key, name, sizeof name);
        !specific.empty()) {
      const auto it = metrics->find(specific);
      if (it != metrics->end())
        return it->second;
    }
  }
  if (const std::string_view shared =
          chrome_detail::compose(group, {}, key, name, sizeof name);
      !shared.empty()) {
    const auto it = metrics->find(shared);
    if (it != metrics->end())
      return it->second;
  }
  return fallback;
}

inline float chrome_metric(const Applied_theme &theme, std::string_view group,
                           std::string_view id, std::string_view key,
                           float fallback) {
  return chrome_metric(&theme.metrics, group, id, key, fallback);
}

// Null-safe form for ui::Chrome (a null theme means "built-in defaults").
inline float chrome_metric(const Applied_theme *theme, std::string_view group,
                           std::string_view id, std::string_view key,
                           float fallback) {
  return theme == nullptr
             ? fallback
             : chrome_metric(&theme->metrics, group, id, key, fallback);
}

// The pre-theme palette (scope colors currently used by the editor).
ThemeDef default_theme();

bool load_theme(const std::string &path, ThemeDef &out);

void apply_theme(const ThemeDef &theme, Applied_theme &out);

// Exact capture, then progressively stripped suffixes
// ("function.call.builtin" -> "function.call" -> "function"), else 0.
std::uint32_t capture_style(const Applied_theme &theme,
                            std::string_view capture);

} // namespace otter::render

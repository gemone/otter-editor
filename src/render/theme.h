// Theme definition + the applied form (style table and capture -> style
// map). Loading is JSON (themes/dark.json); a missing file is not an
// error — the built-in default theme keeps the current look.

#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>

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

struct ThemeStyleDef {
  std::uint8_t r = 0, g = 0, b = 0, a = 255;
  bool bold = false, italic = false, underline = false;
};

struct ThemeDef {
  std::string name;
  std::unordered_map<std::string, ThemeStyleDef> styles;
  Capture_map captures; // capture -> style
};

struct Applied_theme {
  StyleTable styles;
  Applied_capture_map captures; // capture -> id
};

// The pre-theme palette (scope colors currently used by the editor).
ThemeDef default_theme();

bool load_theme(const std::string &path, ThemeDef &out);

void apply_theme(const ThemeDef &theme, Applied_theme &out);

// Exact capture, then progressively stripped suffixes
// ("function.call.builtin" -> "function.call" -> "function"), else 0.
std::uint32_t capture_style(const Applied_theme &theme,
                            std::string_view capture);

} // namespace otter::render

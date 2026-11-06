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

struct ThemeStyleDef {
  std::uint8_t r = 0, g = 0, b = 0, a = 255;
  bool bold = false, italic = false, underline = false;
};

struct ThemeDef {
  std::string name;
  std::unordered_map<std::string, ThemeStyleDef> styles;
  std::unordered_map<std::string, std::string> captures; // capture -> style
};

struct Applied_theme {
  StyleTable styles;
  std::unordered_map<std::string, std::uint32_t> captures; // capture -> id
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

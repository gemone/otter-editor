#include "render/theme.h"
#include "platform/path.h"

#include <fstream>
#include <sstream>

#include <nlohmann/json.hpp>

namespace otter::render {

namespace {

ThemeStyleDef rgb(std::uint8_t r, std::uint8_t g, std::uint8_t b) {
  ThemeStyleDef out;
  out.r = r;
  out.g = g;
  out.b = b;
  return out;
}

ThemeStyleDef rgba(std::uint8_t r, std::uint8_t g, std::uint8_t b,
                   std::uint8_t a) {
  ThemeStyleDef out = rgb(r, g, b);
  out.a = a;
  return out;
}

bool parse_hex(std::string_view text, ThemeStyleDef &out) {
  if (!text.empty() && text.front() == '#')
    text.remove_prefix(1);
  if (text.size() != 6 && text.size() != 8)
    return false;
  const auto nibble = [](char c) -> int {
    if (c >= '0' && c <= '9')
      return c - '0';
    if (c >= 'a' && c <= 'f')
      return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
      return c - 'A' + 10;
    return -1;
  };
  std::uint8_t *channels[4] = {&out.r, &out.g, &out.b, &out.a};
  for (std::size_t i = 0; i < text.size() / 2; ++i) {
    const int hi = nibble(text[2 * i]);
    const int lo = nibble(text[2 * i + 1]);
    if (hi < 0 || lo < 0)
      return false;
    *channels[i] = static_cast<std::uint8_t>(hi * 16 + lo);
  }
  if (text.size() == 6)
    out.a = 255;
  return true;
}

} // namespace

ThemeDef default_theme() {
  ThemeDef theme;
  theme.name = "otter-dark";
  theme.styles = {
      // The palette samples the logo: cream text on teal-ink surfaces,
      // copper as the accent (focus border, tree selection, search match).
      {"default", rgb(230, 225, 211)},
      {"keyword", rgb(207, 154, 98)},
      {"string", rgb(143, 181, 115)},
      {"comment", rgb(85, 112, 125)},
      {"number", rgb(209, 154, 102)},
      {"function", rgb(86, 163, 196)},
      {"type", rgb(229, 192, 123)},
      {"constant", rgb(209, 154, 102)},
      {"operator", rgb(79, 160, 172)},
      {"diag.error", rgb(224, 108, 117)},
      {"diag.warning", rgb(229, 192, 123)},
      {"diag.info", rgb(86, 163, 196)},
      {"diag.hint", rgb(79, 160, 172)},
      {"window.background", rgb(13, 27, 35)},
      {"line.number", rgb(78, 98, 109)},
      {"line.number.current", rgb(230, 225, 211)},
      {"line.current", rgb(20, 38, 46)},
      {"tree.text", rgb(169, 182, 186)},
      {"tree.selection", rgba(192, 140, 92, 102)},
      {"editor.selection", rgba(192, 140, 92, 102)},
      {"panel.separator", rgb(36, 52, 61)},
      {"panel.focus", rgb(192, 140, 92)},
      {"panel.editor.gutter.background", rgb(10, 22, 29)},
      {"panel.files.background", rgb(10, 22, 29)},
      {"panel.output.background", rgb(13, 27, 35)},
      {"tab.strip.bg", rgb(18, 34, 41)},
      {"tab.active.bg", rgb(26, 46, 56)},
      {"tab.title", rgb(125, 143, 150)},
      {"tab.title.active", rgb(230, 225, 211)},
      {"message.info", rgb(138, 155, 163)},
      {"message.success", rgb(143, 181, 115)},
      {"message.warn", rgb(224, 180, 92)},
      {"message.error", rgb(224, 108, 117)},
      {"message.progress", rgb(138, 155, 163)},
      // The redirect-surface vocabulary: bands, cards, the M-x panel,
      // prompts, completion popups and the statusline all resolve these
      // shared names, so one palette rules every floating chrome.
      {"overlay.background", rgb(18, 34, 41)},
      {"overlay.border", rgb(36, 52, 61)},
      {"overlay.text", rgb(230, 225, 211)},
      {"overlay.text.selected", rgb(242, 232, 213)},
      {"overlay.dim", rgb(125, 143, 150)},
      {"overlay.selection", rgb(26, 46, 56)},
      {"overlay.accent", rgb(192, 140, 92)},
      {"status.background", rgb(18, 34, 41)},
      {"status.fg", rgb(138, 155, 163)},
      {"status.accent", rgb(230, 225, 211)},
      {"scrollbar.track", rgb(20, 37, 45)},
      {"scrollbar.thumb", rgb(78, 98, 109)},
      {"search.match", rgba(192, 140, 92, 85)},
      {"icon.dir", rgb(86, 163, 196)},
      {"icon.source", rgb(143, 181, 115)},
      {"icon.doc", rgb(181, 137, 201)},
      {"icon.config", rgb(209, 154, 102)},
      {"icon.image", rgb(79, 160, 172)},
      {"icon.binary", rgb(138, 148, 153)},
      {"icon.unknown", rgb(78, 98, 109)},
      {"terminal.foreground", rgb(230, 225, 211)},
      {"terminal.background", rgb(15, 32, 41)},
      {"terminal.cursor", rgb(230, 225, 211)},
      {"terminal.selection", rgba(192, 140, 92, 120)},
      {"terminal.status", rgb(125, 143, 150)},
      {"markup.heading", rgb(207, 154, 98)},
      {"markup.code", rgb(143, 181, 115)},
      {"markup.link", rgb(86, 163, 196)},
      {"markup.quote", rgb(85, 112, 125)},
      {"markup.list", rgb(79, 160, 172)},
      {"markup.rule", rgb(36, 52, 61)},
      {"panel.dashboard.background", rgb(13, 27, 35)},
      {"panel.dashboard.text", rgb(230, 225, 211)},
      {"panel.dashboard.selection", rgb(26, 46, 56)},
  };
  // Diagnostics underline their range (the renderer draws the line when
  // the style asks for it); themes/dark.json carries the same flags.
  theme.styles["diag.error"].underline = true;
  theme.styles["diag.warning"].underline = true;
  theme.captures = {
      {"keyword", "keyword"},   {"string", "string"},
      {"comment", "comment"},   {"number", "number"},
      {"function", "function"}, {"type", "type"},
      {"constant", "constant"}, {"operator", "operator"},
  };
  return theme;
}

bool load_theme(const std::string &path, ThemeDef &out) {
  std::ifstream in(platform::path_from_utf8(path));
  if (!in)
    return false;
  std::ostringstream buffer;
  buffer << in.rdbuf();
  const std::string text = buffer.str();

  nlohmann::json json = nlohmann::json::parse(text, nullptr, false);
  if (json.is_discarded() || !json.is_object())
    return false;

  ThemeDef theme;
  // A present-but-mistyped field ("r": "198", "bold": 1, "name": 5) makes
  // nlohmann throw; a bad theme must not take the editor down before its
  // window exists, so treat it like an unreadable file.
  try {
    theme.name = json.value("name", std::string{});
    if (const auto it = json.find("styles");
        it != json.end() && it->is_object()) {
      for (const auto &[name, node] : it->items()) {
        if (!node.is_object())
          continue;
        ThemeStyleDef def;
        if (const auto color = node.find("fg");
            color != node.end() && color->is_string()) {
          if (!parse_hex(color->get<std::string>(), def))
            continue;
        } else {
          def.r = static_cast<std::uint8_t>(node.value("r", 0));
          def.g = static_cast<std::uint8_t>(node.value("g", 0));
          def.b = static_cast<std::uint8_t>(node.value("b", 0));
          def.a = static_cast<std::uint8_t>(node.value("a", 255));
        }
        def.bold = node.value("bold", false);
        def.italic = node.value("italic", false);
        def.underline = node.value("underline", false);
        theme.styles.emplace(name, def);
      }
    }
    if (const auto it = json.find("captures");
        it != json.end() && it->is_object()) {
      for (const auto &[capture, style] : it->items())
        if (style.is_string())
          theme.captures.emplace(capture, style.get<std::string>());
    }
    // Numeric chrome knobs: panel border widths, paddings. Only numbers are
    // accepted; a malformed entry is ignored rather than failing the theme.
    if (const auto it = json.find("metrics");
        it != json.end() && it->is_object()) {
      for (const auto &[name, node] : it->items())
        if (node.is_number())
          theme.metrics.emplace(name, node.get<float>());
    }
  } catch (const nlohmann::json::exception &) {
    return false;
  }
  out = std::move(theme);
  return true;
}

void apply_theme(const ThemeDef &theme, Applied_theme &out) {
  out.styles.clear();
  out.captures.clear();
  out.metrics = theme.metrics;

  std::unordered_map<std::string, std::uint32_t> ids;
  ids.emplace("default", StyleTable::kDefaultStyleId);
  for (const auto &[name, def] : theme.styles) {
    if (name == "default") {
      Style style;
      style.r = def.r;
      style.g = def.g;
      style.b = def.b;
      style.a = def.a;
      style.bold = def.bold;
      style.italic = def.italic;
      style.underline = def.underline;
      out.styles.set_default(style);
      continue;
    }
    Style style;
    style.r = def.r;
    style.g = def.g;
    style.b = def.b;
    style.a = def.a;
    style.bold = def.bold;
    style.italic = def.italic;
    style.underline = def.underline;
    ids.emplace(name, out.styles.define(name, style));
  }
  for (const auto &[capture, style_name] : theme.captures) {
    const auto it = ids.find(style_name);
    if (it != ids.end())
      out.captures.emplace(capture, it->second);
  }
}

std::uint32_t capture_style(const Applied_theme &theme,
                            std::string_view capture) {
  while (!capture.empty()) {
    // Transparent lookup: no std::string temporary per probe (this runs
    // once per highlighted span per frame).
    const auto it = theme.captures.find(capture);
    if (it != theme.captures.end())
      return it->second;
    const std::size_t dot = capture.rfind('.');
    if (dot == std::string_view::npos)
      break;
    capture = capture.substr(0, dot);
  }
  return StyleTable::kDefaultStyleId;
}

} // namespace otter::render

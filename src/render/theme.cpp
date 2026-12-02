#include "render/theme.h"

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
      {"default", rgb(208, 208, 208)},
      {"keyword", rgb(198, 120, 221)},
      {"string", rgb(152, 195, 121)},
      {"comment", rgb(92, 110, 125)},
      {"number", rgb(209, 154, 102)},
      {"function", rgb(97, 175, 239)},
      {"type", rgb(229, 192, 123)},
      {"constant", rgb(209, 154, 102)},
      {"operator", rgb(86, 182, 194)},
      {"diag.error", rgb(224, 108, 117)},
      {"diag.warning", rgb(229, 192, 123)},
      {"diag.info", rgb(97, 175, 239)},
      {"diag.hint", rgb(86, 182, 194)},
      // Chrome palette. Widgets resolve these BY NAME and keep their
      // pre-theme constants as fallbacks, so a theme that omits one still
      // renders exactly as before. Both gutter tints stay clear of the tree
      // rows (the panels used to blend together): normal numbers are dim, the
      // caret line is near-white, and the tree text sits between them. The
      // tree selection band is a translucent blue unlike the gutter tint.
      {"line.number", rgb(120, 120, 120)},
      {"line.number.current", rgb(240, 240, 240)},
      {"tree.text", rgb(176, 176, 176)},
      {"tree.selection", rgba(64, 96, 200, 90)},
      {"panel.separator", rgb(90, 90, 90)},
      // Message-centre modal popup card: its fill and 1px border. A theme
      // that omits them keeps the palette's exact look (app resolves with
      // kPanelBg/panel.separator fallbacks).
      {"message.popup.bg", rgb(24, 24, 24)},
      {"message.popup.border", rgb(90, 90, 90)},
      // Overlay scrollbar palette; the panel falls back to the chrome
      // separator/line-number colors when a theme omits these.
      {"scrollbar.track", rgb(52, 52, 52)},
      {"scrollbar.thumb", rgb(120, 120, 120)},
      // File-tree icon palette. Each id maps to one icon category; a theme
      // that omits an id falls back to the default text colour (the panel
      // resolves the name, not a baked-in colour).
      {"icon.dir", rgb(97, 175, 239)},
      {"icon.source", rgb(152, 195, 121)},
      {"icon.doc", rgb(198, 120, 221)},
      {"icon.config", rgb(209, 154, 102)},
      {"icon.image", rgb(86, 182, 194)},
      {"icon.binary", rgb(140, 140, 140)},
      {"icon.unknown", rgb(120, 120, 120)},
      // Terminal panel (stage 15): the resolved foreground/background/cursor
      // and the selection wash. A theme that omits them keeps the terminal's
      // xterm-flavored defaults.
      {"terminal.foreground", rgb(208, 208, 208)},
      {"terminal.background", rgb(30, 30, 30)},
      {"terminal.cursor", rgb(208, 208, 208)},
      {"terminal.selection", rgba(64, 96, 200, 120)},
      {"terminal.status", rgb(170, 170, 170)},
      // Markdown surfaces (LSP hover/diagnostics, message cards). The parser
      // emits these names per run; a theme that omits one keeps the inline
      // fallback colours the drawer passes.
      {"markup.heading", rgb(198, 120, 221)},
      {"markup.code", rgb(152, 195, 121)},
      {"markup.link", rgb(97, 175, 239)},
      {"markup.quote", rgb(92, 110, 125)},
      {"markup.list", rgb(86, 182, 194)},
      {"markup.rule", rgb(92, 110, 125)},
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
  std::ifstream in(path);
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

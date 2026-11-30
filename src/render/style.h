// Named text styles. The table is the single indirection between a
// property value ("face": id) and the color/attributes used to draw it.

#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace otter::render {

struct Style {
  std::uint8_t r = 208, g = 208, b = 208, a = 255;
  bool bold = false;
  bool italic = false;
  bool underline = false;

  bool operator==(const Style &) const = default;
};

class StyleTable {
public:
  static constexpr std::uint32_t kDefaultStyleId = 0;

  // Style 0 is the document default. Defining an existing name updates it
  // in place and keeps its id stable (themes can be re-applied).
  //
  // Header-inline: the render-free `ui` library resolves panel chrome through
  // theme.h, so these primitives must not pull the render library in.
  std::uint32_t define(std::string_view name, Style style) {
    if (const auto it = name_to_id_.find(name); it != name_to_id_.end()) {
      styles_[it->second] = style;
      return it->second;
    }
    const auto id = static_cast<std::uint32_t>(styles_.size());
    styles_.push_back(style);
    name_to_id_.emplace(std::string(name), id);
    return id;
  }
  void set_default(Style style) { styles_[kDefaultStyleId] = style; }

  // Out-of-range ids fall back to the default style.
  const Style &get(std::uint32_t id) const {
    return id < styles_.size() ? styles_[id] : styles_[kDefaultStyleId];
  }

  // kDefaultStyleId when unknown. Transparent lookup: the renderer's
  // per-span face resolution passes a string_view without building a
  // temporary std::string.
  std::uint32_t find(std::string_view name) const {
    const auto it = name_to_id_.find(name);
    return it == name_to_id_.end() ? kDefaultStyleId : it->second;
  }

  // Keeps the default style, drops every named one.
  void clear() {
    styles_.assign(1, Style{});
    name_to_id_.clear();
  }

private:
  std::vector<Style> styles_{Style{}};
  // std::less<> makes find/define accept a string_view directly (no
  // per-lookup temporary); the table holds a dozen names, so the tree's
  // log n is irrelevant.
  std::map<std::string, std::uint32_t, std::less<>> name_to_id_;
};

} // namespace otter::render

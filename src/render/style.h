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
  std::uint32_t define(std::string_view name, Style style);
  void set_default(Style style);

  // Out-of-range ids fall back to the default style.
  const Style &get(std::uint32_t id) const;

  // kDefaultStyleId when unknown. Transparent lookup: the renderer's
  // per-span face resolution passes a string_view without building a
  // temporary std::string.
  std::uint32_t find(std::string_view name) const;

  // Keeps the default style, drops every named one.
  void clear();

private:
  std::vector<Style> styles_{Style{}};
  // std::less<> makes find/define accept a string_view directly (no
  // per-lookup temporary); the table holds a dozen names, so the tree's
  // log n is irrelevant.
  std::map<std::string, std::uint32_t, std::less<>> name_to_id_;
};

} // namespace otter::render

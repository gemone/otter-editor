#include "render/style.h"

namespace otter::render {

std::uint32_t StyleTable::define(std::string_view name, Style style) {
  if (const auto it = name_to_id_.find(std::string(name));
      it != name_to_id_.end()) {
    styles_[it->second] = style;
    return it->second;
  }
  const auto id = static_cast<std::uint32_t>(styles_.size());
  styles_.push_back(style);
  name_to_id_.emplace(std::string(name), id);
  return id;
}

void StyleTable::set_default(Style style) { styles_[kDefaultStyleId] = style; }

const Style &StyleTable::get(std::uint32_t id) const {
  return id < styles_.size() ? styles_[id] : styles_[kDefaultStyleId];
}

std::uint32_t StyleTable::find(std::string_view name) const {
  const auto it = name_to_id_.find(std::string(name));
  return it == name_to_id_.end() ? kDefaultStyleId : it->second;
}

void StyleTable::clear() {
  styles_.assign(1, Style{});
  name_to_id_.clear();
}

} // namespace otter::render

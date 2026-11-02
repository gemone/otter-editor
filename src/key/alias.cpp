#include "key/alias.h"

#include <stdexcept>
#include <utility>

namespace otter::key::alias {

void Name_registry::alias(std::string_view name, std::string_view expansion,
                          bool override) {
  const std::string key(name);
  if (key.size() <= 1)
    throw std::invalid_argument("alias name must be longer than one char: " +
                                key);
  if (key == "leader" || key == "_self")
    throw std::invalid_argument("reserved alias name: " + key);
  if (!override && aliases_.contains(key))
    throw std::invalid_argument("duplicate alias: " + key);

  // parse NOW: forward references and syntax errors surface at definition
  // time, and the stored form is fully expanded (resolve() stays O(1))
  aliases_.insert_or_assign(key, parse_seq(expansion, this));
}

bool Name_registry::unalias(std::string_view name) {
  return aliases_.erase(std::string(name)) != 0;
}

std::optional<KeySequence> Name_registry::resolve(std::string_view name) const {
  const auto it = aliases_.find(std::string(name));
  if (it == aliases_.end())
    return std::nullopt;
  return it->second;
}

std::vector<std::pair<std::string, KeySequence>> Name_registry::list() const {
  std::vector<std::pair<std::string, KeySequence>> out;
  out.reserve(aliases_.size());
  for (const auto &[name, seq] : aliases_)
    out.emplace_back(name, seq);
  return out;
}

} // namespace otter::key::alias

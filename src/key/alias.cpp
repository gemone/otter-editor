#include "key/alias.h"

#include <utility>

namespace otter::key::alias {

std::string message(const Error &error) {
  switch (error.code) {
  case Error_code::name_too_short:
    return "alias name must be longer than one char: '" + error.name + "'";
  case Error_code::reserved_name:
    return "reserved alias name: '" + error.name + "'";
  case Error_code::duplicate:
    return "duplicate alias: '" + error.name + "'";
  case Error_code::invalid_expansion:
    return "invalid expansion for alias '" + error.name +
           "': " + key::message(error.parse);
  }
  return "invalid alias";
}

Result<void> Name_registry::alias(std::string_view name,
                                  std::string_view expansion, bool override) {
  const std::string key(name);
  if (key.size() <= 1)
    return std::unexpected(Error{Error_code::name_too_short, key});
  if (key == "leader" || key == "_self")
    return std::unexpected(Error{Error_code::reserved_name, key});
  if (!override && aliases_.contains(key))
    return std::unexpected(Error{Error_code::duplicate, key});

  // parse NOW: forward references and syntax errors surface at definition
  // time, and the stored form is fully expanded (resolve() stays O(1))
  auto parsed = key::parse_seq(expansion, this);
  if (!parsed)
    return std::unexpected(
        Error{Error_code::invalid_expansion, key, std::move(parsed.error())});
  aliases_.insert_or_assign(key, std::move(*parsed));
  return {};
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

#include "script/config_store.h"

namespace otter::script {

void ConfigStore::set(const std::string &key, sol::object value) {
  entries_.insert_or_assign(key, std::move(value));
}

sol::object ConfigStore::get(const std::string &key,
                             sol::object fallback) const {
  if (const auto it = entries_.find(key); it != entries_.end())
    return it->second;
  return fallback;
}

bool ConfigStore::has(const std::string &key) const {
  return entries_.contains(key);
}

void ConfigStore::clear() { entries_.clear(); }

ConfigStore::Rows ConfigStore::snapshot() const { return entries_; }

void ConfigStore::restore(const Rows &rows) { entries_ = rows; }

} // namespace otter::script

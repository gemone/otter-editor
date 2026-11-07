// The otter.config table's backing store (ruling 14: one shared table).
// Values are plain sol::object handles; the store copies them out of Lua
// at set() time.

#pragma once

#include <sol/sol.hpp>

#include <string>
#include <string_view>
#include <unordered_map>

namespace otter::script {

class ConfigStore {
public:
  // Store one value; an existing key is overwritten.
  void set(const std::string &key, sol::object value);
  // The stored value, or `fallback` (default nil) when unset.
  sol::object get(const std::string &key,
                  sol::object fallback = sol::lua_nil) const;
  bool has(const std::string &key) const;
  // Forget every key (the reload path).
  void clear();

  // The entries as copies (rollback: a copied sol::object is a registry
  // reference, valid while the state lives).
  using Rows = std::unordered_map<std::string, sol::object>;
  [[nodiscard]] Rows snapshot() const;
  // Replace the whole store with `rows` (the rollback path).
  void restore(const Rows &rows);

  std::size_t size() const { return entries_.size(); }

private:
  std::unordered_map<std::string, sol::object> entries_;
};

} // namespace otter::script

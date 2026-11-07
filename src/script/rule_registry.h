// The single global rules registry (ruling 2): line/buffer rules with an
// order and a language/mode filter, driven by the batch-B render chain.

#pragma once

#include <sol/sol.hpp>

#include <algorithm>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace otter::log {
class Logger;
}

namespace otter::script {

// One rule (rulings 2/3): a read-only matcher plus an apply side that may
// only otter.properties.add. `language` filters on the major mode name
// (ruling 11); `modes` intersects the mode stack; both empty = the rule
// runs on every document.
struct RuleDef {
  std::string name;
  // "line" or "buffer": what the matcher iterates (batch B's driver).
  std::string scope;
  std::string language;
  int order = 0;
  std::vector<std::string> modes;
  sol::protected_function match;
  sol::protected_function apply;
  bool enabled = true;
};

// True when the rule applies to one document (ruling 2): enabled ∧
// (language empty ∨ == doc_language) ∧ (modes empty ∨ ∩ mode_stack).
// doc_language is the major mode name (ruling 11).
[[nodiscard]] inline bool should_run(const RuleDef &def,
                                     std::string_view doc_language,
                                     std::span<const std::string> mode_stack) {
  if (!def.enabled)
    return false;
  if (!def.language.empty() && def.language != doc_language)
    return false;
  if (def.modes.empty())
    return true;
  return std::find_if(mode_stack.begin(), mode_stack.end(),
                      [&](const std::string &mode) {
                        return std::find(def.modes.begin(), def.modes.end(),
                                         mode) != def.modes.end();
                      }) != mode_stack.end();
}

class RuleRegistry {
  static const otter::log::Logger log_;

public:
  // Register or REPLACE a rule of the same name (user config overrides
  // built-ins, as with A2's modes) — a redefinition logs one warning.
  void register_rule(RuleDef def);

  // Remove a rule; false when the name is unknown.
  bool unregister_rule(const std::string &name);

  // Flip a rule's enabled flag; false when the name is unknown.
  bool enable_rule(const std::string &name);
  bool disable_rule(const std::string &name);

  // Remove every rule (the reload path).
  void clear() { rules_.clear(); }

  // The rules as copies (rollback: a copied RuleDef holds registry
  // references for its Lua functions, valid while the state lives).
  [[nodiscard]] std::vector<RuleDef> snapshot() const;
  // Replace the whole registry with `rows` (the rollback path).
  void restore(const std::vector<RuleDef> &rows);

  // Every registered rule (iteration order unspecified — iterate
  // ordered() when order matters).
  std::vector<const RuleDef *> list_rules() const;

  // Rules sorted by (order, name): the batch-B render chain runs them in
  // this order and stops at the first match per span.
  std::vector<const RuleDef *> ordered() const;

  std::size_t size() const { return rules_.size(); }

private:
  std::unordered_map<std::string, RuleDef> rules_;
};

} // namespace otter::script

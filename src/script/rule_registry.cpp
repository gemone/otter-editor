#include "script/rule_registry.h"

#include "log/log.h"

#include <algorithm>
#include <string>

namespace otter::script {

const otter::log::Logger RuleRegistry::log_ = {};

void RuleRegistry::register_rule(RuleDef def) {
  // The map key is a copy: the stored RuleDef keeps its own name (moving
  // the name out would leave the stored def with an empty one).
  const std::string name = def.name;
  if (rules_.contains(name))
    log_.warning("rule " + name + " redefined (later registration wins)");
  rules_.insert_or_assign(name, std::move(def));
}

bool RuleRegistry::unregister_rule(const std::string &name) {
  return rules_.erase(name) > 0;
}

std::vector<RuleDef> RuleRegistry::snapshot() const {
  std::vector<RuleDef> rows;
  rows.reserve(rules_.size());
  for (const auto &entry : rules_)
    rows.push_back(entry.second);
  return rows;
}

void RuleRegistry::restore(const std::vector<RuleDef> &rows) {
  rules_.clear();
  for (const RuleDef &def : rows)
    rules_.insert_or_assign(def.name, def); // quiet: rollback, not a reload
}

bool RuleRegistry::enable_rule(const std::string &name) {
  auto it = rules_.find(name);
  if (it == rules_.end())
    return false;
  it->second.enabled = true;
  return true;
}

bool RuleRegistry::disable_rule(const std::string &name) {
  auto it = rules_.find(name);
  if (it == rules_.end())
    return false;
  it->second.enabled = false;
  return true;
}

std::vector<const RuleDef *> RuleRegistry::list_rules() const {
  std::vector<const RuleDef *> all;
  all.reserve(rules_.size());
  for (const auto &entry : rules_)
    all.push_back(&entry.second);
  return all;
}

std::vector<const RuleDef *> RuleRegistry::ordered() const {
  std::vector<const RuleDef *> all = list_rules();
  std::sort(all.begin(), all.end(), [](const RuleDef *a, const RuleDef *b) {
    if (a->order != b->order)
      return a->order < b->order;
    return a->name < b->name;
  });
  return all;
}

} // namespace otter::script

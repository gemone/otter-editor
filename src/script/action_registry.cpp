#include "script/action_registry.h"

#include "log/log.h"

#include <chrono>
#include <utility>

namespace otter::script {

const otter::log::Logger ActionRegistry::log_;

namespace {
// The ref's low half is the id; the high half is the generation.
std::uint64_t id_of(std::uint64_t ref) { return ref & 0xFFFFFFFFu; }
} // namespace

std::uint64_t ActionRegistry::add(std::string label, std::string key,
                                  sol::protected_function fn,
                                  std::string owner) {
  const std::uint64_t id = next_id_++;
  Row row;
  row.id = id;
  row.generation = generation_;
  row.label = std::move(label);
  row.key = std::move(key);
  row.run = std::move(fn);
  row.owner = std::move(owner);
  rows_.insert_or_assign(id, std::move(row));
  return (generation_ << 32) | id;
}

ActionRegistry::Outcome ActionRegistry::run(std::uint64_t ref) {
  if (generation_of(ref) != generation_)
    return Outcome::stale_generation;
  const auto found = rows_.find(id_of(ref));
  if (found == rows_.end() || found->second.generation != generation_)
    return Outcome::gone;
  try {
    // The registering owner is active for the run (phase 20).
    Plugin_scope scope(owners_, found->second.owner);
    sol::protected_function_result result = found->second.run();
    if (!result.valid()) {
      const sol::error error = result;
      warn_limited(error.what());
    }
  } catch (const std::exception &e) {
    // A Lua action shares the command-handler contract: it must not throw
    // through the App's key dispatch.
    warn_limited(e.what());
  }
  return Outcome::ran;
}

bool ActionRegistry::alive(std::uint64_t ref) const {
  // Same generation gate as run(): a row restored from a pre-reload baseline
  // must never look live to a ref the dying generation handed out.
  if (ref == 0 || generation_of(ref) != generation_)
    return false;
  const auto found = rows_.find(id_of(ref));
  return found != rows_.end() && found->second.generation == generation_;
}

void ActionRegistry::erase(std::uint64_t ref) {
  if (ref == 0 || generation_of(ref) != generation_)
    return; // stale or unknown: the reload's clear() owns those rows
  rows_.erase(id_of(ref));
}

void ActionRegistry::next_generation() { ++generation_; }

void ActionRegistry::warn_limited(std::string_view detail) {
  const auto now = std::chrono::steady_clock::now();
  if (last_warn_.time_since_epoch().count() != 0 &&
      now - last_warn_ < std::chrono::seconds(1))
    return;
  last_warn_ = now;
  log_.warning("action error: {}", detail);
}

} // namespace otter::script

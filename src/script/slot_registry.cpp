#include "script/slot_registry.h"

#include "log/log.h"

#include <string>

namespace otter::script {

const otter::log::Logger SlotRegistry::log_ = {};

void SlotRegistry::register_slot(ModeKey key, sol::protected_function fn,
                                 std::string owner) {
  slots_[std::move(key)] = Entry{std::move(fn), std::move(owner)};
}

void SlotRegistry::unregister_slot(const ModeKey &key) { slots_.erase(key); }

bool SlotRegistry::has_slot(const ModeKey &key) const {
  return slots_.contains(key);
}

bool SlotRegistry::has_named_slot(std::string_view name) const {
  for (const auto &[key, entry] : slots_) {
    (void)entry;
    if (key.name == name)
      return true;
  }
  return false;
}

std::vector<SlotRegistry::Row> SlotRegistry::snapshot() const {
  std::vector<Row> rows;
  rows.reserve(slots_.size());
  for (const auto &[key, entry] : slots_)
    rows.push_back({key, entry.fn, entry.owner});
  return rows;
}

void SlotRegistry::restore(const std::vector<Row> &rows) {
  slots_.clear();
  for (const Row &row : rows)
    slots_.insert_or_assign(row.key, Entry{row.fn, row.owner});
}

void SlotRegistry::warn_limited(const ModeKey &key, std::string_view detail) {
  const std::chrono::steady_clock::time_point now =
      std::chrono::steady_clock::now();
  auto it = last_warn_.find(key);
  if (it == last_warn_.end()) {
    last_warn_.emplace(key, now);
    log_.warning("slot " + key.name + " (" + key.mode +
                 ") failed: " + std::string(detail));
    return;
  }
  if (now - it->second < std::chrono::seconds(60))
    return;
  it->second = now;
  log_.warning("slot " + key.name + " (" + key.mode +
               ") failed: " + std::string(detail));
}

} // namespace otter::script

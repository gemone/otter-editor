#include "script/hook_dispatcher.h"

#include "log/log.h"

#include <string>
#include <vector>

namespace otter::script {

const otter::log::Logger HookDispatcher::log_ = {};

void HookDispatcher::add(ModeKey key, sol::protected_function fn,
                         std::string owner) {
  entries_.push_back(
      Entry{std::move(key), std::move(fn), std::move(owner)});
}

bool HookDispatcher::remove(const ModeKey &key,
                            const sol::protected_function &fn) {
  for (auto it = entries_.begin(); it != entries_.end(); ++it) {
    if (it->key == key && it->fn == fn) {
      entries_.erase(it);
      return true;
    }
  }
  return false;
}

void HookDispatcher::clear(std::string_view name) {
  std::erase_if(entries_,
                [name](const Entry &entry) { return entry.key.name == name; });
}

void HookDispatcher::clear() { entries_.clear(); }

std::vector<HookDispatcher::Row> HookDispatcher::snapshot() const {
  std::vector<Row> rows;
  rows.reserve(entries_.size());
  for (const Entry &entry : entries_)
    rows.push_back({entry.key, entry.fn, entry.owner});
  return rows;
}

void HookDispatcher::restore(const std::vector<Row> &rows) {
  entries_.clear();
  entries_.reserve(rows.size());
  for (const Row &row : rows)
    entries_.push_back(Entry{row.key, row.fn, row.owner});
}

void HookDispatcher::queue(std::string_view name) {
  pending_.insert(std::string(name));
}

void HookDispatcher::tick_pending() {
  if (pending_.empty())
    return;
  // Copy the names out first: a fired hook may queue again, and the new
  // queueing belongs to the NEXT tick (at-most-once per tick, ruling 4).
  const std::vector<std::string> names(pending_.begin(), pending_.end());
  pending_.clear();
  for (const std::string &name : names)
    emit(name, {});
}

void HookDispatcher::warn_limited(std::string_view name,
                                  std::string_view detail) {
  const std::chrono::steady_clock::time_point now =
      std::chrono::steady_clock::now();
  auto it = last_warn_.find(std::string(name));
  if (it == last_warn_.end()) {
    last_warn_.emplace(std::string(name), now);
    log_.warning("hook " + std::string(name) +
                 " callback failed: " + std::string(detail));
    return;
  }
  if (now - it->second < std::chrono::seconds(60))
    return;
  it->second = now;
  log_.warning("hook " + std::string(name) +
               " callback failed: " + std::string(detail));
}

} // namespace otter::script

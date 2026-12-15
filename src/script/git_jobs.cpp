#include "script/git_jobs.h"

#include "log/log.h"

#include <chrono>
#include <string>
#include <string_view>
#include <utility>

namespace otter::script {

const otter::log::Logger Git_jobs::log_ = {};

void Git_jobs::add(std::uint64_t id, sol::protected_function fn,
                   std::string owner) {
  fns_[id] = {std::move(fn), std::move(owner)};
}

bool Git_jobs::has(std::uint64_t id) const { return fns_.contains(id); }

void Git_jobs::drop(std::uint64_t id) { fns_.erase(id); }

void Git_jobs::clear() { fns_.clear(); }

void Git_jobs::complete(std::uint64_t id, sol::table args) {
  const auto it = fns_.find(id);
  if (it == fns_.end())
    return;
  // Erase before the call: the callback may add/cancel jobs of its own.
  std::pair<sol::protected_function, std::string> entry =
      std::move(it->second);
  fns_.erase(it);
  // The registering owner is active for the completion (phase 20).
  Plugin_scope scope(owners_, entry.second);
  const sol::protected_function_result result = entry.first(args);
  if (result.valid())
    return;
  const sol::error error = result;
  warn_limited(error.what());
}

void Git_jobs::warn_limited(std::string_view detail) {
  const std::chrono::steady_clock::time_point now =
      std::chrono::steady_clock::now();
  if (last_warn_ != std::chrono::steady_clock::time_point{} &&
      now - last_warn_ < std::chrono::seconds(1))
    return;
  last_warn_ = now;
  log_.warning("otter.git callback failed: {}", detail);
}

} // namespace otter::script

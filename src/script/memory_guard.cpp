#include "script/memory_guard.h"

#include <format>

namespace otter::script {

namespace {

// Read the budget pointer the guard registered in the Lua extraspace.
// Null (or a zero limit) means "nothing armed": the hook is a no-op then.
Execution_budget *budget_in_extraspace(lua_State *L) {
  return *static_cast<Execution_budget **>(lua_getextraspace(L));
}

} // namespace

MemoryGuard::MemoryGuard(lua_State *L, Bytes_provider provider)
    : L_(L), provider_(std::move(provider)),
      default_provider_(provider_ == nullptr) {
  if (L_ != nullptr)
    attach(L_);
}

MemoryGuard::~MemoryGuard() {
  if (L_ != nullptr) {
    // Inert hook from here on: the Lua state can outlive the guard
    // briefly (ScriptEngine tears the guard down before the state), and
    // a __gc handler running Lua during lua_close must not dereference
    // this object's budget.
    *static_cast<void **>(lua_getextraspace(L_)) = nullptr;
    lua_sethook(L_, nullptr, 0, 0);
  }
}

void MemoryGuard::attach(lua_State *L) {
  L_ = L;
  // The extraspace holds this object's budget ADDRESS (the Lua
  // extraspace is only sizeof(void*) wide, so the budget itself lives
  // engine-side). Null = "disarmed".
  *static_cast<void **>(lua_getextraspace(L_)) = &budget_;
  lua_sethook(L_, &MemoryGuard::on_count_hook, LUA_MASKCOUNT,
              kCountHookInterval);
  // The default provider follows the state across a reload (the A4
  // reload rebuilds the lua_State); an injected provider (tests) never
  // changes.
  if (default_provider_) {
    L_ = L;
    provider_ = [state = L] {
      return static_cast<std::size_t>(lua_gc(state, LUA_GCCOUNT)) * 1024;
    };
  }
}

void MemoryGuard::begin(long long limit_ms) {
  budget_.start = std::chrono::steady_clock::now();
  budget_.limit_ms = limit_ms;
}

void MemoryGuard::end() { budget_.limit_ms = 0; }

MemoryGuard::Verdict MemoryGuard::tick() {
  if (disabled_ || !provider_)
    return Verdict::none;
  const std::size_t bytes = provider_();
  // Hard before warn: a jump straight past the hard limit reports once,
  // as hard (ruling 10's two-stage contract keys off the REACH of each
  // limit, not the order the thresholds were crossed).
  if (bytes >= kHardLimit) {
    if (!hit_hard_) {
      hit_hard_ = true;
      return Verdict::hard;
    }
    return Verdict::none;
  }
  if (!warned_ && bytes >= kWarnLimit) {
    warned_ = true;
    return Verdict::warn;
  }
  return Verdict::none;
}

void MemoryGuard::reset_latches() {
  // Only the hard latch re-arms (one verdict per reload epoch); the
  // warn latch stays set — the 256 MiB warning fires once per session
  // (ruling 10).
  hit_hard_ = false;
}

void MemoryGuard::disable() { disabled_ = true; }

void MemoryGuard::on_count_hook(lua_State *L, lua_Debug * /*control_block*/) {
  Execution_budget *budget = budget_in_extraspace(L);
  if (budget == nullptr || budget->limit_ms <= 0)
    return;
  const auto elapsed = std::chrono::steady_clock::now() - budget->start;
  const auto elapsed_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
  if (elapsed_ms < budget->limit_ms)
    return;
  // Consume the budget before raising: a pcall inside the same call
  // would otherwise re-trip the hook immediately. end() clears it again.
  budget->limit_ms = 0;
  luaL_error(L, "Lua execution timeout");
}

} // namespace otter::script

// One lua_State with every standard library open. sol2 types never leave
// src/script (the registries hold sol functions internally; the rest of
// the tree only sees the engine).

#pragma once

#include <sol/sol.hpp>

#include <chrono>
#include <cstdint>

namespace otter::script {

// The per-call budget the instruction-count hook reads. The Lua
// extraspace can only hold a raw pointer (LUA_EXTRASPACE is sizeof(void*)),
// so this struct lives engine-side (inside MemoryGuard) and its ADDRESS
// rides in the extraspace; null means "no budget is armed".
struct Execution_budget {
  std::chrono::steady_clock::time_point start{};
  long long limit_ms = 0; // 0 = disarmed

  // Count-budget mode (tests only, see MemoryGuard::set_count_budget_mode).
  // fires_left > 0 = armed: the hook DECREMENTS it instead of reading the
  // clock, so the budget spends INSTRUCTIONS (limit_ms × kTestFiresPerMs
  // fires × kCountHookInterval instructions each), never time. limit_ms
  // stays 0 in count mode, keeping the wall-clock path inert.
  long long fires_left = 0;
  // Count mode: latched by the hook when the frame budget is spent; the
  // frame_exhausted() gate reads it (the clock answer is meaningless when
  // the budget spends instructions). Cleared by begin_frame.
  bool count_tripped = false;
};

class LuaState {
public:
  LuaState();

  LuaState(const LuaState &) = delete;
  LuaState &operator=(const LuaState &) = delete;

  sol::state &sol() { return state_; }
  lua_State *raw() { return state_.lua_state(); }

private:
  sol::state state_;
};

} // namespace otter::script

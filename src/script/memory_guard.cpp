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
  if (count_budget_mode_) {
    // Tests: arm an instruction budget — limit_ms × kTestFiresPerMs
    // count-hook fires. Inside a live frame scope the shared frame
    // counter wins (a fresh per-call counter would multiply the batch's
    // worst case — the same reason the wall-clock re-pin re-arms from the
    // frame's deadline): the counter already carries the frame's remaining
    // fires, so the re-pin only re-arms a CONSUMED counter with one fire,
    // so the ask still re-trips within one hook interval (the wall-clock
    // re-pin's "no ask can outrun the one stall" contract).
    if (frame_limit_ms_ > 0) {
      if (budget_.count_tripped)
        budget_.fires_left = 1;
      return;
    }
    budget_.fires_left = limit_ms * kTestFiresPerMs;
    return;
  }
  // Inside a live frame scope the shared deadline wins: re-arming a fresh
  // per-call budget here would multiply the batch's worst case (N asks ×
  // limit). begin() re-pins to the frame deadline — after a trip (the
  // hook consumes the budget on the way to its error), a re-pin still
  // trips immediately because start stays the frame's start, so no ask
  // can outrun the one stall.
  if (frame_limit_ms_ > 0) {
    budget_.start = frame_start_;
    budget_.limit_ms = frame_limit_ms_;
    return;
  }
  budget_.start = std::chrono::steady_clock::now();
  budget_.limit_ms = limit_ms;
}

void MemoryGuard::end() {
  if (count_budget_mode_) {
    // Tests: disarm the per-call budget. Inside a live frame scope the
    // shared frame counter stays armed — the batch's later asks re-arm
    // (no-op) and keep draining it until end_frame.
    if (frame_limit_ms_ > 0)
      return;
    budget_.fires_left = 0;
    return;
  }
  budget_.limit_ms = 0;
}

void MemoryGuard::begin_frame(long long limit_ms) {
  if (count_budget_mode_) {
    // Tests: the frame scope owns the SHARED instruction budget (the
    // batch's asks drain it), so the count-mode trip flag must reset
    // with it. frame_limit_ms_ stays the live-scope marker both modes.
    frame_limit_ms_ = limit_ms;
    budget_.count_tripped = false;
    budget_.fires_left = limit_ms * kTestFiresPerMs;
    return;
  }
  frame_start_ = std::chrono::steady_clock::now();
  frame_limit_ms_ = limit_ms;
  // The count hook reads the shared budget through the Lua extraspace, so
  // the frame deadline must live there too for the tripping ask to die.
  budget_.start = frame_start_;
  budget_.limit_ms = limit_ms;
}

bool MemoryGuard::frame_exhausted() const {
  if (frame_limit_ms_ <= 0)
    return false; // no live frame scope: nothing is spent
  if (count_budget_mode_)
    return budget_.count_tripped;
  const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - frame_start_)
                              .count();
  return elapsed_ms >= frame_limit_ms_;
}

void MemoryGuard::end_frame() {
  budget_.limit_ms = 0;
  frame_limit_ms_ = 0;
  if (count_budget_mode_)
    budget_.fires_left = 0;
}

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
  if (budget == nullptr)
    return;
  if (budget->fires_left > 0) {
    // Count-budget mode (tests): the budget spends INSTRUCTIONS, not
    // time — decrement, and trip on exhaustion through the SAME
    // consume-then-raise path with the same timeout text, so a count-mode
    // trip is indistinguishable from a wall-clock one downstream.
    if (--budget->fires_left > 0)
      return;
    budget->count_tripped = true;
    luaL_error(L, "Lua execution timeout");
    return;
  }
  if (budget->limit_ms <= 0)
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

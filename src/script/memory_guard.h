// Runaway-script insurance: a wall-clock budget per Lua call (an
// instruction-count hook reads a budget from the Lua extraspace) and a
// session-latched memory verdict every second.

#pragma once

#include "script/lua_state.h"

#include <chrono>
#include <cstddef>
#include <functional>

namespace otter::script {

class MemoryGuard {
public:
  using Bytes_provider = std::function<std::size_t()>;

  // Memory verdict thresholds (session-latched) and per-call time budgets
  // (rulings 8/9/13 + spec §2.2 constants).
  static constexpr std::size_t kWarnLimit = 256ull << 20; // 256 MiB
  static constexpr std::size_t kHardLimit = 2ull << 30;   // 2 GiB
  static constexpr long long kCommandTimeout = 100;       // ms
  static constexpr long long kRuleTimeout = 50;           // ms
  static constexpr long long kFormatTimeout = 5000;       // ms
  static constexpr long long kStatuslineTimeout = 20;     // ms
  static constexpr long long kTabBarTimeout = 20;         // ms
  static constexpr long long kFileTreeTimeout = 20;       // ms
  static constexpr long long kCountHookInterval = 10000;  // instructions

  // Count-budget mode's conversion rate: limit_ms → limit_ms × 100 count-hook
  // fires, each fire = kCountHookInterval (10k) instructions, so 20 ms maps
  // to 2000 fires = 20M instructions — the deterministic stand-in for
  // "20 ms of Lua work" in tests. Generous for real handlers (a test
  // handler does hundreds of instructions), far under any fat handler a
  // runaway test would write.
  static constexpr long long kTestFiresPerMs = 100;

  // Count-budget mode (TESTS ONLY): deterministic instruction budgets
  // replacing the wall-clock ones. A wall-clock budget is inherently
  // nondeterministic on a loaded machine — a 20 ms budget times out on a
  // descheduled test thread even when the bounded Lua did nothing wrong,
  // so ask-point tests that expect a slot to answer fail sporadically
  // under suite load. In count mode begin()/begin_frame() convert
  // limit_ms to an instruction budget (see kTestFiresPerMs) and the hook
  // DECREMENTS instead of reading the clock. Everything else — the trip
  // text ("Lua execution timeout"), the consume-then-raise contract, the
  // frame scope's shared-budget shape and its frame_exhausted() gate —
  // is unchanged. Production never sets the flag and keeps the wall-clock
  // contract (that IS the frame-stall contract: a stalled frame costs
  // time, not instructions).
  void set_count_budget_mode(bool on) { count_budget_mode_ = on; }

  // With a state: installs the count hook and the default (lua_gc) bytes
  // provider. L may be null (tests inject a fake provider); attach() is
  // the engine path when the state arrives later. `provider` overrides
  // the default either way.
  explicit MemoryGuard(lua_State *L = nullptr, Bytes_provider provider = {});
  ~MemoryGuard();

  MemoryGuard(const MemoryGuard &) = delete;
  // Move is not allowed: the extraspace points INTO this object.
  MemoryGuard(MemoryGuard &&) = delete;
  MemoryGuard &operator=(const MemoryGuard &) = delete;
  MemoryGuard &operator=(MemoryGuard &&) = delete;

  // Engine path: register with a state created after construction.
  void attach(lua_State *L);

  // Arm (begin)/disarm (end) the per-call wall-clock budget the count
  // hook enforces on the next Lua call.
  void begin(long long limit_ms);
  void end();

  // Frame-wide budget for a BATCH of small asks (tab_bar_items'
  // tabbar.render loop): one wall-clock budget covers the whole batch, so
  // the worst case is one 20 ms stall per rebuild instead of one per
  // visible tab. begin()/end() cannot express this — the count hook
  // CONSUMES the budget before raising ("so a pcall inside the same call
  // would otherwise re-trip"), so a batch that kept one armed budget
  // across its asks would leave every ask after a trip running unbounded.
  // The frame scope therefore owns its own deadline: each ask re-arms
  // against it (begin() clamps when a scope is live), and once the
  // deadline is spent the caller refuses the batch's remaining asks.
  void begin_frame(long long limit_ms);
  // True when the frame budget is spent. Checked before each ask; the
  // batch's remaining asks are skipped when true.
  bool frame_exhausted() const;
  void end_frame();

  // One evaluation: memory bytes vs the limits, latched (ruling 10: warn
  // once per session; hard once per reload epoch; the latch stays set —
  // over_hard_limit() — so the engine can decide reload vs disable).
  // Returns none after a latch fired or while disabled.
  enum class Verdict { none, warn, hard };
  Verdict tick();

  // Re-arm the hard latch after a reload (ruling 10's second-chance
  // contract: reload first, disable on the second hard verdict). The
  // warn latch stays: the 256 MiB warning fires once per session.
  void reset_latches();

  // Permanent shutdown: no further Lua runs this session. The engine's
  // tick reads disabled() and skips everything.
  void disable();
  bool disabled() const { return disabled_; }

  // True from the first hard verdict until reset_latches().
  bool over_hard_limit() const { return hit_hard_; }

  // The instruction-count hook: reads the budget pointer from the Lua
  // extraspace and raises a Lua error when the call exceeds its budget.
  static void on_count_hook(lua_State *L, lua_Debug *control_block);

private:
  Execution_budget budget_;
  lua_State *L_ = nullptr;
  Bytes_provider provider_;
  bool warned_ = false;   // warn verdict delivered this session
  bool hit_hard_ = false; // hard verdict delivered this reload epoch
  bool disabled_ = false; // Lua disabled for the rest of the session
  // The live frame scope (begin_frame..end_frame). A separate deadline
  // from budget_: an inner begin()/end() pair (a hook fired from a
  // tabbar.render handler) must not move or disarm the frame's deadline,
  // while budget_ itself is consumed (zeroed) by the count hook on a
  // trip.
  std::chrono::steady_clock::time_point frame_start_{};
  long long frame_limit_ms_ = 0;
  // True while provider_ is the default lua_gc reader: attach() then
  // rebinds it to whatever state it attaches to (reload rebuilds the
  // state; an injected test provider never changes).
  bool default_provider_ = false;
  // Count-budget mode (tests): begin/begin_frame/hook/frame_exhausted
  // branch on it. A plain member of the guard, so reload() preserves it
  // (the guard object itself persists; attach() only rebinds the new
  // state's extraspace and hook).
  bool count_budget_mode_ = false;
};

} // namespace otter::script

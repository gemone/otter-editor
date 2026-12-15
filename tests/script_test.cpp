// Script engine batch A1: the registries, dispatch contracts and guards.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "app/app.h"
#include "document/document.h"
#include "env_helper.h"
#include "git/cache.h"
#include "git/client.h"
#include "git/command.h"
#include "git/log_cache.h"
#include "history/paths.h"
#include "key_helpers.h"
#include "platform/config.h"
#include "script/action_registry.h"
#include "script/config_store.h"
#include "script/git_bindings.h"
#include "script/git_jobs.h"
#include "script/hook_dispatcher.h"
#include "script/memory_guard.h"
#include "script/mode_key.h"
#include "script/mode_manager.h"
#include "script/rule_registry.h"
#include "script/script.h"
#include "script/slot_registry.h"
#include "sdl/sdl.h"
#include "ui/editor_view.h"
#include "ui/git_view.h"
#include "ui/tab_bar.h"

#include <sol/sol.hpp>

#include <algorithm>
#include <chrono>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {

// Loader tests write into a private config dir; nothing here may touch
// the developer's real init.lua or plugins/.
const bool g_test_env = [] {
  otter::test::set_env_var(
      "OTTER_CONFIG_DIR",
      otter::test::fresh_temp_dir("otter_script_test").c_str());
  otter::test::unset_env_var("OTTER_CONFIG");
  // The opts.actions validation case constructs an App for the real
  // otter.message.post path; SDL must never need a display there.
  otter::test::set_env_var("SDL_VIDEODRIVER", "dummy");
  otter::test::set_env_var("SDL_AUDIODRIVER", "dummy");
  otter::test::set_env_var(
      "OTTER_DATA_DIR",
      otter::test::fresh_temp_dir("otter_script_test_data").c_str());
  // App-based cases need no git lanes or discovery processes.
  otter::test::set_env_var("OTTER_NO_GIT", "1");
  return true;
}();

// The App-based P4 cases load no user config or plugins. Scope the switches
// to those cases: the rest of the suite expects the developer's environment.
struct Quiet_app_env {
  Quiet_app_env() {
    otter::test::set_env_var("OTTER_NO_CONFIG", "1");
    otter::test::set_env_var("OTTER_NO_PLUGIN", "1");
  }
  ~Quiet_app_env() {
    otter::test::unset_env_var("OTTER_NO_CONFIG");
    otter::test::unset_env_var("OTTER_NO_PLUGIN");
  }
};

std::string error_text(const sol::protected_function_result &r) {
  const sol::error e = r;
  return e.what();
}

// The lifecycle-order ledger the mode tests append labels into; reading
// it back gives one comma-joined string that pins the exact sequence.
std::string ledger(sol::state &lua) {
  lua.script("result = table.concat(order, ',')");
  return lua["result"].get<std::string>();
}

// A ModeManager plus the Lua state backing its lifecycle functions.
struct Mode_fixture {
  sol::state lua;
  otter::script::HookDispatcher hooks;
  otter::script::ModeManager modes{hooks};

  Mode_fixture() {
    lua.open_libraries(sol::lib::base, sol::lib::table);
    lua.script("order = {}");
  }

  otter::script::ModeDef major(const std::string &name,
                               const std::vector<std::string> &extensions) {
    otter::script::ModeDef def;
    def.name = name;
    def.type = otter::script::ModeDef::Type::major;
    def.extensions = extensions;
    return def;
  }

  otter::script::ModeDef minor(const std::string &name) {
    otter::script::ModeDef def;
    def.name = name;
    def.type = otter::script::ModeDef::Type::minor;
    return def;
  }
};

} // namespace

TEST_CASE("mode key equality, hash and candidate order") {
  using otter::script::ModeKey;
  const ModeKey global{"on_save", ""};
  const ModeKey mode{"on_save", "org"};
  const ModeKey again{"on_save", ""};
  CHECK(global == again);
  CHECK_FALSE(global == mode);
  CHECK_FALSE(global == ModeKey{"on_text", ""});

  const otter::script::ModeKeyHash hash;
  CHECK(hash(global) == hash(again));

  std::unordered_map<ModeKey, int, otter::script::ModeKeyHash> map;
  map[global] = 1;
  map[mode] = 2;
  CHECK(map.size() == 2);
  CHECK(map.find(ModeKey{"on_save", "org"}) != map.end());
  CHECK(map.find(ModeKey{"on_save", ""})->second == 1);

  // Candidates walk the given stack in reverse (minors first, major
  // last), then the global registration.
  const std::vector<std::string> stack{"org", "markdown"};
  const auto keys = otter::script::mode_key_candidates("on_save", stack);
  REQUIRE(keys.size() == 3);
  CHECK(keys[0] == ModeKey{"on_save", "markdown"});
  CHECK(keys[1] == ModeKey{"on_save", "org"});
  CHECK(keys[2] == ModeKey{"on_save", ""});
}

TEST_CASE("slot registry three-state contract") {
  sol::state lua;
  lua.open_libraries(sol::lib::base);
  lua.script(R"(
    function value_slot(offset)
      return "answer"
    end
    function value_slot_org()
      return "org answer"
    end
    function nil_slot()
      return nil
    end
    function error_slot()
      error("boom")
    end
  )");

  otter::script::SlotRegistry slots;
  slots.register_slot({"hover", ""}, lua["value_slot"]);
  slots.register_slot({"hover", "org"}, lua["value_slot_org"]);

  // A hit returns the value path carrying the Lua result.
  otter::script::Slot_result hit =
      slots.invoke("hover", {}, static_cast<std::size_t>(7));
  REQUIRE(hit.status == otter::script::Slot_result::Status::value);
  CHECK(hit.value.get<std::string>(0) == "answer");
  CHECK(hit.error_text.empty());

  // The mode-specific slot wins when the stack names the mode.
  const std::vector<std::string> org_stack{"org"};
  hit = slots.invoke("hover", org_stack, static_cast<std::size_t>(7));
  REQUIRE(hit.status == otter::script::Slot_result::Status::value);
  CHECK(hit.value.get<std::string>(0) == "org answer");

  // An explicit nil is its own state (the caller's default chain runs).
  slots.register_slot({"pick", ""}, lua["nil_slot"]);
  hit = slots.invoke("pick", {});
  CHECK(hit.status == otter::script::Slot_result::Status::nil);

  // A raising slot is the error state, with the text carried through.
  slots.register_slot({"fold", ""}, lua["error_slot"]);
  hit = slots.invoke("fold", {});
  REQUIRE(hit.status == otter::script::Slot_result::Status::error);
  CHECK(hit.error_text.find("boom") != std::string::npos);

  // Nothing registered: nil — the default chain continues.
  hit = slots.invoke("nonesuch", {});
  CHECK(hit.status == otter::script::Slot_result::Status::nil);

  // Unregistering drops the slot; has_slot mirrors the table.
  slots.unregister_slot({"hover", ""});
  CHECK_FALSE(slots.has_slot({"hover", ""}));
  CHECK(slots.has_slot({"hover", "org"}));
  hit = slots.invoke("hover", {});
  CHECK(hit.status == otter::script::Slot_result::Status::nil);
}

TEST_CASE("hook dispatcher fires major first and stops on boolean false") {
  sol::state lua;
  lua.open_libraries(sol::lib::base, sol::lib::table);
  lua.script(R"(
    order = {}
    function major()
      table.insert(order, "major")
    end
    function minor()
      table.insert(order, "minor")
    end
    function global()
      table.insert(order, "global")
    end
    function major_stop()
      table.insert(order, "major_stop")
      return false
    end
    function minor_stop()
      table.insert(order, "minor_stop")
      return false
    end
    function boom()
      error("hook failed")
    end
  )");

  otter::script::HookDispatcher hooks;
  hooks.add({"on_save", "markdown"}, lua["major"]);
  hooks.add({"on_save", "org"}, lua["minor"]);
  hooks.add({"on_save", ""}, lua["global"]);

  // The canonical stack is [major, minors...] (ruling 5); candidates walk
  // it in reverse, so minors fire first (design 3.7), then the major
  // mode's hook, then global.
  const std::vector<std::string> stack{"markdown", "org"};
  CHECK_FALSE(hooks.emit("on_save", stack));
  lua.script("result = table.concat(order, ',')");
  CHECK(lua["result"].get<std::string>() == "minor,major,global");

  // Boolean false is the only stop signal; emit reports that it happened.
  // Here the minor mode's hook vetoes: everything after it is skipped.
  hooks.clear();
  lua.script("order = {}");
  hooks.add({"on_save", "org"}, lua["minor_stop"]);
  hooks.add({"on_save", "markdown"}, lua["major"]);
  hooks.add({"on_save", ""}, lua["global"]);
  CHECK(hooks.emit("on_save", stack));
  lua.script("result = table.concat(order, ',')");
  CHECK(lua["result"].get<std::string>() == "minor_stop");

  // A raising callback is logged and propagation CONTINUES (no veto).
  hooks.clear();
  lua.script("order = {}");
  hooks.add({"on_save", "org"}, lua["minor"]);
  hooks.add({"on_save", "markdown"}, lua["boom"]);
  hooks.add({"on_save", ""}, lua["global"]);
  CHECK_FALSE(hooks.emit("on_save", stack));
  lua.script("result = table.concat(order, ',')");
  CHECK(lua["result"].get<std::string>() == "minor,global");
}

TEST_CASE("hook dispatcher remove and clear") {
  sol::state lua;
  lua.open_libraries(sol::lib::base);
  lua.script(R"(
    fired = 0
    function count()
      fired = fired + 1
    end
    function other()
      fired = fired + 10
    end
  )");

  otter::script::HookDispatcher hooks;
  const auto key = otter::script::ModeKey{"on_text", ""};
  const sol::protected_function count = lua["count"];
  hooks.add(key, count);
  hooks.add(key, lua["other"]);

  // remove() drops exactly the entry whose key AND function match.
  CHECK(hooks.remove(key, lua["other"]));
  CHECK_FALSE(hooks.remove(key, lua["other"])); // already gone
  hooks.emit("on_text", {});
  CHECK(lua["fired"].get<int>() == 1);

  // clear(name) drops every mode of one event, leaving other events.
  hooks.add({"on_save", ""}, lua["other"]);
  hooks.clear("on_text");
  hooks.emit("on_text", {});
  CHECK(lua["fired"].get<int>() == 1); // unchanged
  CHECK_FALSE(hooks.emit("on_save", {}));
  CHECK(lua["fired"].get<int>() == 11);
}

TEST_CASE("mergeable hooks queue once per tick") {
  sol::state lua;
  lua.open_libraries(sol::lib::base);
  lua.script(R"(
    counter = 0
    function merge()
      counter = counter + 1
    end
  )");

  otter::script::HookDispatcher hooks;
  hooks.add({"tick_hook", ""}, lua["merge"]);
  hooks.queue("tick_hook");
  hooks.queue("tick_hook");
  CHECK(hooks.pending_count() == 1);
  hooks.tick_pending();
  CHECK(lua["counter"].get<int>() == 1);

  // Nothing is pending after the tick; a new queue fires on the next one.
  hooks.queue("tick_hook");
  hooks.tick_pending();
  CHECK(lua["counter"].get<int>() == 2);
  hooks.tick_pending();
  CHECK(lua["counter"].get<int>() == 2);
}

TEST_CASE("rule registry orders by (order, name) and replaces by name") {
  sol::state lua;
  lua.open_libraries(sol::lib::base);
  lua.script("function noop() end");

  otter::script::RuleRegistry reg;
  otter::script::RuleDef def;
  def.name = "z_rule";
  def.scope = "line";
  def.language = "markdown";
  def.order = 10;
  def.match = lua["noop"];
  def.apply = lua["noop"];

  otter::script::RuleDef early = def;
  early.name = "b_rule";
  early.order = 0;
  reg.register_rule(def);
  reg.register_rule(early);
  otter::script::RuleDef tie = early;
  tie.name = "a_rule";
  reg.register_rule(tie);
  REQUIRE(reg.size() == 3);

  // ordered(): (order, name) — z_rule(10) behind a_rule/b_rule (0, names
  // ascending).
  const auto sorted = reg.ordered();
  REQUIRE(sorted.size() == 3);
  CHECK(sorted[0]->name == "a_rule");
  CHECK(sorted[1]->name == "b_rule");
  CHECK(sorted[2]->name == "z_rule");

  // list_rules() returns every rule.
  CHECK(reg.list_rules().size() == 3);

  // Same-name registration replaces (later wins) and reorder shows up.
  otter::script::RuleDef moved = early;
  moved.order = 5;
  reg.register_rule(moved);
  CHECK(reg.size() == 3);
  const auto resorted = reg.ordered();
  CHECK(resorted[1]->name == "b_rule");
  CHECK(resorted[1]->order == 5);

  CHECK(reg.unregister_rule("z_rule"));
  CHECK_FALSE(reg.unregister_rule("z_rule"));
  CHECK(reg.size() == 2);

  // enable/disable flip the flag that should_run reads.
  CHECK(reg.disable_rule("a_rule"));
  CHECK_FALSE(reg.ordered()[0]->enabled);
  CHECK(reg.enable_rule("a_rule"));
  CHECK(reg.ordered()[0]->enabled);
  CHECK_FALSE(reg.enable_rule("missing"));
  CHECK_FALSE(reg.disable_rule("missing"));
}

TEST_CASE("should_run filters by enabled, language and modes") {
  sol::state lua;
  lua.open_libraries(sol::lib::base);
  lua.script("function noop() end");

  otter::script::RuleDef def;
  def.name = "r";
  def.language = "python";
  def.modes = {"org"};
  def.match = lua["noop"];
  def.apply = lua["noop"];

  // All three conditions met.
  const std::vector<std::string> stack{"org", "python"};
  CHECK(otter::script::should_run(def, "python", stack));
  // Language must equal the major mode name.
  CHECK_FALSE(otter::script::should_run(def, "rust", stack));
  // Modes must intersect the stack.
  const std::vector<std::string> only_markdown{"markdown"};
  CHECK_FALSE(otter::script::should_run(def, "python", only_markdown));
  const std::vector<std::string> only_org{"org"};
  CHECK(otter::script::should_run(def, "python", only_org));
  // Empty language = every document.
  def.language.clear();
  CHECK(otter::script::should_run(def, "rust", only_org));
  // Empty modes = every mode stack.
  def.modes.clear();
  CHECK(otter::script::should_run(def, "rust", {}));
  // Disabled beats everything.
  def.enabled = false;
  CHECK_FALSE(otter::script::should_run(def, "python", stack));
}

TEST_CASE("config store set/get/has/clear") {
  sol::state lua;
  lua.open_libraries(sol::lib::base);

  otter::script::ConfigStore cfg;
  CHECK_FALSE(cfg.has("tab"));

  cfg.set("tab", sol::make_object(lua, 4));
  CHECK(cfg.has("tab"));
  CHECK(cfg.get("tab").as<int>() == 4);
  // Overwrite.
  cfg.set("tab", sol::make_object(lua, 8));
  CHECK(cfg.get("tab").as<int>() == 8);
  // The optional default answers when the key is missing.
  const sol::object fallback = sol::make_object(lua, "auto");
  CHECK(cfg.get("missing", fallback).as<std::string>() == "auto");

  cfg.clear();
  CHECK_FALSE(cfg.has("tab"));
  // After the clear, the optional default answers again.
  CHECK(cfg.get("missing", fallback).as<std::string>() == "auto");
}

TEST_CASE("memory guard latches warn and hard once each") {
  std::size_t bytes = 0;
  otter::script::MemoryGuard guard(nullptr, [&bytes] { return bytes; });

  CHECK(guard.tick() == otter::script::MemoryGuard::Verdict::none);

  bytes = 300ull << 20; // past the 256 MiB warn limit
  CHECK(guard.tick() == otter::script::MemoryGuard::Verdict::warn);
  CHECK(guard.tick() == otter::script::MemoryGuard::Verdict::none);

  bytes = 3ull << 30; // past the 2 GiB hard limit
  CHECK(guard.tick() == otter::script::MemoryGuard::Verdict::hard);
  CHECK(guard.tick() == otter::script::MemoryGuard::Verdict::none);
  CHECK(guard.over_hard_limit());

  // reset_latches() re-arms only the hard verdict (the reload
  // contract); the warn latch stays set for the whole session.
  guard.reset_latches();
  CHECK_FALSE(guard.over_hard_limit());
  CHECK(guard.tick() == otter::script::MemoryGuard::Verdict::hard);

  // disable() wins over everything, forever.
  guard.disable();
  CHECK(guard.disabled());
  guard.reset_latches();
  CHECK(guard.tick() == otter::script::MemoryGuard::Verdict::none);
}

TEST_CASE("count hook kills an endless loop past the time budget") {
  // Deliberately count-budget-mode-OFF (its own bare sol::state + direct
  // guard.begin): this case IS the production wall-clock contract — a
  // real-time budget still kills a runaway loop. The ask-point cases run
  // count-budget mode instead (see Engine_fixture) so suite load can
  // never abort asks they expect to succeed.
  sol::state lua;
  lua.open_libraries(sol::lib::base);
  otter::script::MemoryGuard guard(lua.lua_state());

  // An endless loop trips the count hook once the budget is spent; the
  // error surfaces through the protected call carrying "timeout".
  lua.script("function loop_forever() while true do end end");
  sol::protected_function loop = lua["loop_forever"];

  guard.begin(10); // 10 ms budget
  sol::protected_function_result r = loop();
  CHECK_FALSE(r.valid());
  CHECK_MESSAGE(error_text(r).find("timeout") != std::string::npos,
                error_text(r));
  guard.end();
}

TEST_CASE("script engine skeleton initializes, ticks and reloads") {
  otter::script::ScriptEngine engine(nullptr);
  CHECK(engine.initialize());
  CHECK(engine.lua_state() != nullptr);
  CHECK(engine.bindings() != nullptr);
  CHECK(engine.mode_manager() != nullptr); // real since batch A2
  CHECK(engine.loader() != nullptr);       // real since batch A4
  CHECK_FALSE(engine.render_phase());
  engine.set_render_phase(true);
  CHECK(engine.render_phase());
  engine.set_render_phase(false);

  // A tick with no memory pressure does nothing and stays enabled.
  engine.tick();
  CHECK_FALSE(engine.memory_guard().disabled());

  // reload() is the A1 shell: registries reset, state survives.
  engine.config().set("kept_key",
                      sol::make_object(engine.lua_state()->raw(), 1));
  engine.reload();
  CHECK_FALSE(engine.config().has("kept_key"));
  CHECK(engine.lua_state() != nullptr);
  engine.tick();
}

TEST_CASE("mode registry replaces by name and re-indexes extensions") {
  Mode_fixture fx;
  otter::script::ModeDef org = fx.major("org", {".org"});
  fx.modes.register_mode(std::move(org));
  // A dot-less extension normalizes; a second major claiming the same
  // extension takes the mapping over (ruling 11: later-wins + warning).
  otter::script::ModeDef org2 = fx.major("org2", {"org"});
  fx.modes.register_mode(std::move(org2));

  otter::document::Document doc;
  fx.modes.on_document_opened(doc, "/tmp/notes.ORG");
  REQUIRE(fx.modes.state_for(doc) != nullptr);
  CHECK(fx.modes.state_for(doc)->major == "org2");
  REQUIRE(fx.modes.mode_stack(doc).size() == 1);
  CHECK(fx.modes.mode_stack(doc)[0] == "org2");

  // unregister drops the mapping; a fresh open finds nothing (empty
  // stack, no major) and state_for reports the entry as major-less.
  CHECK(fx.modes.unregister_mode("org2"));
  CHECK_FALSE(fx.modes.unregister_mode("org2"));
  fx.modes.on_document_opened(doc, "/tmp/notes.org");
  CHECK(fx.modes.state_for(doc)->major.empty());
  CHECK(fx.modes.mode_stack(doc).empty());

  // Unknown names stay unknown; a minor carries no extensions.
  CHECK(fx.modes.mode_def("org") != nullptr);
  CHECK(fx.modes.mode_def("nonesuch") == nullptr);
  otter::script::ModeDef leaf = fx.minor("leaf");
  fx.modes.register_mode(std::move(leaf));
  fx.modes.on_document_opened(doc, "/tmp/notes.org");
  CHECK(fx.modes.state_for(doc)->major.empty()); // minors never claim exts

  // Same-name registration replaces the def itself (user config
  // overrides built-ins) and re-indexes the extensions it claims.
  fx.modes.register_mode(fx.major("org", {".md"}));
  fx.modes.on_document_opened(doc, "/tmp/notes.md");
  CHECK(fx.modes.state_for(doc)->major == "org");
  fx.modes.on_document_opened(doc, "/tmp/notes.org");
  CHECK(fx.modes.state_for(doc)->major.empty()); // the old ext is gone
}

TEST_CASE("document open detects the major and runs the auto_enable pass") {
  Mode_fixture fx;
  otter::script::ModeDef org = fx.major("org", {".org"});
  otter::document::Document doc;

  fx.lua.script(R"(
    function note_setup_org() table.insert(order, "setup:org") end
    function note_enable_fly() table.insert(order, "enable:fly") end
    function note_disable_fly() table.insert(order, "disable:fly") end
    function note_teardown_org() table.insert(order, "teardown:org") end
  )");
  org.setup = fx.lua["note_setup_org"];
  org.teardown = fx.lua["note_teardown_org"];
  fx.modes.register_mode(std::move(org));

  otter::script::ModeDef fly = fx.minor("fly");
  fly.auto_enable = [](const otter::document::Document &) { return true; };
  fly.enable_fn = fx.lua["note_enable_fly"];
  fly.disable_fn = fx.lua["note_disable_fly"];
  fx.modes.register_mode(std::move(fly));

  otter::script::ModeDef shy = fx.minor("shy");
  shy.auto_enable = [](const otter::document::Document &) { return false; };
  fx.modes.register_mode(std::move(shy));

  fx.modes.on_document_opened(doc, "/x/notes.org");
  const std::vector<std::string> canonical{"org", "fly"};
  CHECK(fx.modes.mode_stack(doc) == canonical);
  CHECK(fx.modes.active_minor_modes(doc) == std::vector<std::string>{"fly"});
  CHECK(ledger(fx.lua) == "setup:org,enable:fly");

  // Unknown extension: no major, empty stack, no auto_enable pass, no
  // state beyond a major-less entry.
  otter::document::Document plain;
  fx.modes.on_document_opened(plain, "/x/notes.txt");
  CHECK(fx.modes.state_for(plain) != nullptr);
  CHECK(fx.modes.state_for(plain)->major.empty());
  CHECK(fx.modes.mode_stack(plain).empty());
  CHECK(fx.modes.active_minor_modes(plain).empty());

  // Close unwinds minors first, then the major, then the state entry.
  fx.modes.on_document_closed(doc);
  CHECK(fx.modes.state_for(doc) == nullptr);
  CHECK(ledger(fx.lua) == "setup:org,enable:fly,disable:fly,teardown:org");
}

TEST_CASE("minor enable runs the requires chain and refuses bad disables") {
  Mode_fixture fx;
  fx.lua.script(R"(
    function note_a() table.insert(order, "enable:a") end
    function note_b() table.insert(order, "enable:b") end
    function note_c() table.insert(order, "enable:c") end
    function count_enabled(mode) enabled_count = enabled_count + 1 end
    function count_disabled(mode) disabled_count = disabled_count + 1 end
  )");
  fx.modes.register_mode(fx.major("org", {".org"}));

  auto chain = [&](const std::string &name,
                   const std::vector<std::string> &requires_) {
    otter::script::ModeDef def = fx.minor(name);
    def.requires_ = requires_;
    def.enable_fn = fx.lua["note_" + name];
    fx.modes.register_mode(std::move(def));
  };
  chain("a", {});
  chain("b", {"a"});
  chain("c", {"b"});
  chain("e", {"f"});
  chain("f", {"e"});
  otter::script::ModeDef self = fx.minor("self");
  self.requires_ = {"self"};
  fx.modes.register_mode(std::move(self));

  otter::document::Document doc;
  fx.modes.on_document_opened(doc, "/x/n.org");

  // The full chain enables bottom-up, in order; every enable fires one
  // on_minor_mode_enabled along the growing canonical stack.
  fx.lua.script("enabled_count = 0; disabled_count = 0");
  fx.hooks.add({"on_minor_mode_enabled", ""}, fx.lua["count_enabled"]);
  fx.hooks.add({"on_minor_mode_disabled", ""}, fx.lua["count_disabled"]);
  CHECK(fx.modes.enable_minor_mode(doc, "c"));
  CHECK(fx.modes.active_minor_modes(doc) ==
        std::vector<std::string>{"a", "b", "c"});
  CHECK(ledger(fx.lua) == "enable:a,enable:b,enable:c");
  CHECK(fx.lua["enabled_count"].get<int>() == 3); // one per mode
  CHECK(fx.lua["disabled_count"].get<int>() == 0);

  // Idempotent: an already-enabled minor answers true and does nothing.
  CHECK(fx.modes.enable_minor_mode(doc, "b"));
  CHECK(ledger(fx.lua) == "enable:a,enable:b,enable:c");
  CHECK(fx.lua["enabled_count"].get<int>() == 3); // unchanged

  // Cycles (mutual and self) are rejected whole.
  otter::document::Document other;
  fx.modes.on_document_opened(other, "/x/n.org");
  CHECK_FALSE(fx.modes.enable_minor_mode(other, "e"));
  CHECK(fx.modes.active_minor_modes(other).empty());
  CHECK_FALSE(fx.modes.enable_minor_mode(other, "self"));
  CHECK_FALSE(fx.modes.enable_minor_mode(other, "missing"));
  CHECK(fx.modes.active_minor_modes(other).empty());

  // A minor another minor depends on cannot disable; disabling the
  // dependent first unpins it.
  CHECK_FALSE(fx.modes.disable_minor_mode(doc, "b"));
  CHECK(fx.modes.active_minor_modes(doc) ==
        std::vector<std::string>{"a", "b", "c"});
  CHECK(fx.modes.disable_minor_mode(doc, "c"));
  CHECK(fx.modes.disable_minor_mode(doc, "b"));
  CHECK(fx.modes.active_minor_modes(doc) == std::vector<std::string>{"a"});
  CHECK_FALSE(fx.modes.disable_minor_mode(doc, "b")); // no longer on
  CHECK_FALSE(fx.modes.disable_minor_mode(doc, "nonesuch"));
}

TEST_CASE("switch major runs teardown, disable, setup, then auto_enable") {
  Mode_fixture fx;
  fx.lua.script(R"(
    function n_setup_m1() table.insert(order, "setup:m1") end
    function n_teardown_m1() table.insert(order, "teardown:m1") end
    function n_setup_m2() table.insert(order, "setup:m2") end
    function n_teardown_m2() table.insert(order, "teardown:m2") end
    function n_enable_auto() table.insert(order, "enable:auto") end
    function n_disable_auto() table.insert(order, "disable:auto") end
    function count_enabled(mode) enabled_count = enabled_count + 1 end
    function count_disabled(mode) disabled_count = disabled_count + 1 end
  )");
  fx.lua.script("enabled_count = 0; disabled_count = 0");
  fx.hooks.add({"on_minor_mode_enabled", ""}, fx.lua["count_enabled"]);
  fx.hooks.add({"on_minor_mode_disabled", ""}, fx.lua["count_disabled"]);

  otter::script::ModeDef m1 = fx.major("m1", {".a"});
  m1.setup = fx.lua["n_setup_m1"];
  m1.teardown = fx.lua["n_teardown_m1"];
  fx.modes.register_mode(std::move(m1));
  otter::script::ModeDef m2 = fx.major("m2", {".b"});
  m2.setup = fx.lua["n_setup_m2"];
  m2.teardown = fx.lua["n_teardown_m2"];
  fx.modes.register_mode(std::move(m2));

  otter::script::ModeDef auto_mode = fx.minor("auto");
  auto_mode.auto_enable = [](const otter::document::Document &) {
    return true;
  };
  auto_mode.enable_fn = fx.lua["n_enable_auto"];
  auto_mode.disable_fn = fx.lua["n_disable_auto"];
  fx.modes.register_mode(std::move(auto_mode));

  otter::document::Document doc;
  fx.modes.on_document_opened(doc, "/w/file.a");
  CHECK(ledger(fx.lua) == "setup:m1,enable:auto");
  CHECK(fx.lua["enabled_count"].get<int>() == 1);

  CHECK(fx.modes.switch_major_mode(doc, "m2"));
  // teardown -> disable -> setup -> the fresh auto_enable pass; the mass
  // disable fires no per-minor hook, the new enable does.
  CHECK(ledger(fx.lua) == "setup:m1,enable:auto,teardown:m1,disable:auto,"
                          "setup:m2,enable:auto");
  CHECK(fx.lua["enabled_count"].get<int>() == 2);
  CHECK(fx.lua["disabled_count"].get<int>() == 0);
  const std::vector<std::string> after{"m2", "auto"};
  CHECK(fx.modes.mode_stack(doc) == after);

  // Refusals change nothing: unknown name, minor name.
  CHECK_FALSE(fx.modes.switch_major_mode(doc, "nonesuch"));
  CHECK_FALSE(fx.modes.switch_major_mode(doc, "auto"));
  CHECK(fx.modes.mode_stack(doc) == after);

  // Same-major switch is a no-op (no lifecycle steps run).
  CHECK(fx.modes.switch_major_mode(doc, "m2"));
  CHECK(ledger(fx.lua) == "setup:m1,enable:auto,teardown:m1,disable:auto,"
                          "setup:m2,enable:auto");
}

TEST_CASE("mode stack stays canonical and key layers come reversed") {
  Mode_fixture fx;
  // m1's layer carries one real binding to prove the layers are live.
  otter::script::ModeDef m1 = fx.minor("m1");
  const otter::key::KeySequence seq{otter::key::Key{'x', otter::key::mod_none}};
  static_cast<void>(m1.mode_keymap().bind(seq, 7));
  fx.modes.register_mode(std::move(m1));
  fx.modes.register_mode(fx.major("org", {".org"}));
  fx.modes.register_mode(fx.minor("m2"));

  otter::document::Document doc;
  fx.modes.on_document_opened(doc, "/x/n.org");
  CHECK(fx.modes.enable_minor_mode(doc, "m1"));
  CHECK(fx.modes.enable_minor_mode(doc, "m2"));
  CHECK(fx.modes.mode_stack(doc) ==
        std::vector<std::string>{"org", "m1", "m2"});

  // The key layers walk the stack in reverse: later-enabled minors
  // first, the major's layer last (batch B probes them in this order).
  const std::vector<const otter::keymap::Keymap *> layers =
      fx.modes.mode_keymaps(doc);
  REQUIRE(layers.size() == 3);
  CHECK(layers[0] == fx.modes.keymap_for_mode("m2"));
  CHECK(layers[1] == fx.modes.keymap_for_mode("m1"));
  CHECK(layers[2] == fx.modes.keymap_for_mode("org"));

  // Every ModeDef ships a live key layer; the binding made before
  // registration answers through the registered mode's layer.
  CHECK(fx.modes.keymap_for_mode("m1")->lookup(seq) == 7);
  CHECK(fx.modes.keymap_for_mode("nonesuch") == nullptr);

  // A document without a major has no stack and therefore no layers.
  otter::document::Document plain;
  fx.modes.on_document_opened(plain, "/x/n.txt");
  CHECK(fx.modes.mode_stack(plain).empty());
  CHECK(fx.modes.mode_keymaps(plain).empty());
}

TEST_CASE("mutable_mode_keymaps pairs each layer with its mode name") {
  Mode_fixture fx;
  const otter::key::KeySequence x_seq{
      otter::key::Key{'x', otter::key::mod_none}};
  otter::script::ModeDef m1 = fx.minor("m1");
  static_cast<void>(m1.mode_keymap().bind(x_seq, 7));
  fx.modes.register_mode(std::move(m1));
  fx.modes.register_mode(fx.major("org", {".org"}));
  fx.modes.register_mode(fx.minor("m2"));

  otter::document::Document doc;
  fx.modes.on_document_opened(doc, "/x/n.org");
  CHECK(fx.modes.enable_minor_mode(doc, "m1"));
  CHECK(fx.modes.enable_minor_mode(doc, "m2"));

  // The feedable layers walk the stack in reverse like mode_keymaps,
  // each carrying its mode NAME (the dispatcher records it as the
  // pending owner's identity).
  const auto layers = fx.modes.mutable_mode_keymaps(doc);
  REQUIRE(layers.size() == 3);
  CHECK(layers[0].first == "m2");
  CHECK(layers[0].second == fx.modes.keymap_for_mode("m2"));
  CHECK(layers[1].first == "m1");
  CHECK(layers[1].second == fx.modes.keymap_for_mode("m1"));
  CHECK(layers[2].first == "org");
  CHECK(layers[2].second == fx.modes.keymap_for_mode("org"));

  // The returned layers are feedable: a sequence started in one lives
  // there (this is the pending-owner mechanism the App rides on).
  otter::keymap::Keymap *layer = layers[1].second;
  const auto fed = layer->feed(otter::key::Key{'x', otter::key::mod_none});
  CHECK(fed.status == otter::keymap::Keymap::Status::matched);
  CHECK(layer->lookup(x_seq) == 7);

  // A keys-less mode still contributes (its empty layer materializes on
  // demand): the major's layer is a live, feedable object.
  otter::keymap::Keymap *major_layer = layers[2].second;
  REQUIRE(major_layer != nullptr);
  const auto miss =
      major_layer->feed(otter::key::Key{'x', otter::key::mod_none});
  CHECK(miss.status == otter::keymap::Keymap::Status::not_found);
}

TEST_CASE("script engine forwards mode events to its mode manager") {
  otter::script::ScriptEngine engine(nullptr);
  REQUIRE(engine.initialize());
  otter::script::ModeManager *modes = engine.mode_manager();
  REQUIRE(modes != nullptr);

  otter::script::ModeDef org;
  org.name = "org";
  org.type = otter::script::ModeDef::Type::major;
  org.extensions = {".org"};
  modes->register_mode(std::move(org));

  otter::document::Document doc;
  engine.on_document_opened(doc, "/x/notes.org");
  CHECK(modes->mode_stack(doc) == std::vector<std::string>{"org"});
  engine.set_focused_doc(&doc);
  CHECK(modes->focused_doc() == &doc);

  // reload() clears the mode registry and the document states too.
  engine.on_document_closed(doc);
  CHECK(modes->state_for(doc) == nullptr);
  engine.reload();
  CHECK(modes->mode_def("org") == nullptr);
  CHECK(modes->focused_doc() == nullptr);
}

// -- batch A3: doc usertype + the otter.* base bindings ----------------------

#include "script/api_bindings.h"
#include "script/buffer_bindings.h"
#include "script/editor_bindings.h"
#include "script/misc_bindings.h"
#include "script/property_bindings.h"

namespace {

// Runs one chunk expecting success and returns its first return value.
// The code parameter is a std::string so call sites can concatenate
// arguments (the tab tests' path literals); script_pass_on_error keeps
// the failure in the result, where REQUIRE_MESSAGE names the code —
// same strictness the tab tests already asked for.
template <class T>
T script_value(otter::script::ScriptEngine &engine, std::string code) {
  const sol::protected_function_result r =
      engine.lua_state()->sol().safe_script(code, sol::script_pass_on_error);
  REQUIRE_MESSAGE(r.valid(), code);
  return r.get<T>();
}

// Runs one chunk expecting failure and returns the error text.
std::string script_error(otter::script::ScriptEngine &engine,
                         const char *code) {
  const sol::protected_function_result r =
      engine.lua_state()->sol().safe_script(code, sol::script_pass_on_error);
  REQUIRE_MESSAGE(!r.valid(), code);
  return error_text(r);
}

// Runs one void statement expecting success.
void script_ok(otter::script::ScriptEngine &engine, const char *code) {
  const sol::protected_function_result r =
      engine.lua_state()->sol().safe_script(code);
  REQUIRE_MESSAGE(r.valid(), code);
}

// An engine plus a focused UTF-8 document ("héllo\nwörld\nthird", 19
// bytes, 3 lines).
struct Engine_fixture {
  otter::script::ScriptEngine engine{nullptr};
  otter::document::Document doc;

  Engine_fixture() {
    REQUIRE(engine.initialize());
    // The ask-point cases arm the memory guard's per-call budgets; on a
    // loaded machine a wall-clock 20 ms budget trips on a descheduled
    // thread even when the bounded Lua did nothing wrong. Tests run the
    // guard in count-budget mode instead: each limit_ms maps to a
    // deterministic instruction budget (see
    // MemoryGuard::set_count_budget_mode), so a suite-load stall can
    // never abort an ask the test expects to succeed — and the guard's
    // runaway bounding still holds (the fat-handler case near the
    // tabbar.render tests). Production keeps wall-clock (the frame-stall
    // contract).
    engine.memory_guard().set_count_budget_mode(true);
    doc.insert(0, "héllo\nwörld\nthird");
    engine.set_focused_doc(&doc);
  }
};

} // namespace

TEST_CASE("doc methods read the focused document") {
  Engine_fixture fx;

  // otter.buffer sugar: reads over UTF-8 content (0-based lines, byte
  // offsets). "héllo" is 6 bytes, "wörld" 6, "third" 5.
  CHECK(script_value<std::string>(fx.engine, "return otter.buffer.line(0)") ==
        "héllo");
  CHECK(script_value<std::string>(fx.engine, "return otter.buffer.line(1)") ==
        "wörld");
  CHECK(script_value<int>(fx.engine, "return otter.buffer.line_count()") == 3);
  CHECK(script_value<int>(fx.engine, "return otter.buffer.byte_length()") ==
        19);
  CHECK(script_value<int>(fx.engine,
                          "return otter.buffer.line_start_byte(1)") == 7);
  CHECK(script_value<int>(fx.engine, "return otter.buffer.line_end_byte(0)") ==
        6);
  CHECK(script_value<int>(fx.engine, "return otter.buffer.line_end_byte(2)") ==
        19);
  CHECK(script_value<std::string>(
            fx.engine, "return otter.buffer.text_in_range(0, 6)") == "héllo");
  CHECK(script_value<std::string>(fx.engine,
                                  "return otter.buffer.text_in_range(6, 13)") ==
        "\nwörld");

  // A newline belongs to its own line: offset 6 (the first '\n') is line
  // 0, offset 7 starts line 1.
  CHECK(script_value<int>(fx.engine, "return otter.buffer.line_of_offset(6)") ==
        0);
  CHECK(script_value<int>(fx.engine, "return otter.buffer.line_of_offset(7)") ==
        1);
  CHECK(script_value<int>(fx.engine,
                          "return otter.buffer.line_of_offset(14)") == 2);
  CHECK(script_value<int>(fx.engine, "return otter.buffer.offset_of_line(2)") ==
        14);

  // Focused but never opened: no path yet, no major mode.
  CHECK(script_value<std::string>(fx.engine, "return otter.buffer.path()") ==
        "");
  CHECK(script_value<std::string>(fx.engine, "return otter.buffer.grammar()") ==
        "");
  CHECK(script_value<std::string>(fx.engine,
                                  "return otter.buffer.language()") == "");

  // The doc object from otter._internal answers the same questions.
  CHECK(script_value<std::string>(
            fx.engine,
            "local d = otter._internal.focused_doc(); return d:line(1)") ==
        "wörld");
  CHECK(
      script_value<int>(
          fx.engine,
          "local d = otter._internal.focused_doc(); return d:byte_length()") ==
      19);
  CHECK(script_value<bool>(
      fx.engine,
      "local d = otter._internal.focused_doc(); return d:is_dirty()"));
}

TEST_CASE("doc writes go through the document channel") {
  Engine_fixture fx;

  // The sugar writes land in the focused document.
  script_ok(fx.engine, "otter.buffer.insert(0, 'X')");
  CHECK(fx.doc.line_at(0) == "Xhéllo");
  script_ok(fx.engine, "otter.buffer.erase(0, 1)");
  CHECK(fx.doc.line_at(0) == "héllo");

  // The doc object writes too — appending to the last line, UTF-8 safe.
  script_ok(fx.engine,
            "local d = otter._internal.focused_doc(); d:insert(19, '!')");
  CHECK(fx.doc.line_at(2) == "third!");
  script_ok(fx.engine,
            "local d = otter._internal.focused_doc(); d:erase(19, 1)");
  CHECK(fx.doc.line_at(2) == "third");

  // Revision and dirty flag follow the edits.
  const std::uint64_t before = fx.doc.revision();
  script_ok(fx.engine, "otter.buffer.insert(19, 'ä')");
  CHECK(fx.doc.revision() == before + 1);
  CHECK(script_value<int>(fx.engine, "return otter.buffer.byte_length()") ==
        21);
  script_ok(fx.engine, "otter.buffer.erase(19, 2)");
  CHECK(script_value<int>(fx.engine, "return otter.buffer.byte_length()") ==
        19);

  fx.doc.mark_clean();
  CHECK(script_value<bool>(fx.engine, "return otter.buffer.is_dirty()") ==
        false);
}

TEST_CASE("render phase guards buffer writes and admits properties") {
  Engine_fixture fx;
  fx.engine.set_render_phase(true);

  // insert/erase refuse through both surfaces and change nothing.
  CHECK(script_error(fx.engine, "otter.buffer.insert(0, 'x')")
            .find("buffer is read-only during rendering") != std::string::npos);
  CHECK(fx.doc.byte_length() == 19);
  CHECK(script_error(fx.engine, "otter.buffer.erase(0, 6)")
            .find("buffer is read-only during rendering") != std::string::npos);
  CHECK(fx.doc.byte_length() == 19);
  CHECK(
      script_error(fx.engine,
                   "local d = otter._internal.focused_doc(); d:insert(0, 'y')")
          .find("buffer is read-only during rendering") != std::string::npos);
  CHECK(script_error(fx.engine,
                     "local d = otter._internal.focused_doc(); d:erase(0, 1)")
            .find("buffer is read-only during rendering") != std::string::npos);
  CHECK(fx.doc.byte_length() == 19);

  // properties.add is legal during rendering and fills the collector.
  script_ok(fx.engine, "otter.properties.add(0, 4, 'hl')");
  REQUIRE(fx.engine.frame_properties().size() == 1);
  CHECK(fx.engine.frame_properties()[0].start == 0);
  CHECK(fx.engine.frame_properties()[0].finish == 4);
  CHECK(fx.engine.frame_properties()[0].face == "hl");
  CHECK(fx.engine.frame_properties()[0].rule_name.empty());
  fx.engine.frame_properties().clear();

  fx.engine.set_render_phase(false);
  CHECK(script_error(fx.engine, "otter.properties.add(0, 4, 'hl')")
            .find("otter.properties.add outside rendering") !=
        std::string::npos);
  CHECK(fx.engine.frame_properties().empty());
}

TEST_CASE("properties.add swaps bounds and rejects bad faces") {
  Engine_fixture fx;
  fx.engine.set_render_phase(true);

  script_ok(fx.engine, "otter.properties.add(7, 2, 'hl')");
  REQUIRE(fx.engine.frame_properties().size() == 1);
  CHECK(fx.engine.frame_properties()[0].start == 2);
  CHECK(fx.engine.frame_properties()[0].finish == 7);
  fx.engine.frame_properties().clear();

  CHECK(script_error(fx.engine, "otter.properties.add(-1, 2, 'hl')")
            .find("must be non-negative") != std::string::npos);
  CHECK(script_error(fx.engine, "otter.properties.add(0, 1, '')")
            .find("face must be a non-empty string") != std::string::npos);
  CHECK(script_error(fx.engine, "otter.properties.add(0, 1, nil)")
            .find("face must be a non-empty string") != std::string::npos);

  fx.engine.set_render_phase(false);
}

TEST_CASE("buffer sugar and editor bindings require a focused document") {
  otter::script::ScriptEngine engine(nullptr);
  REQUIRE(engine.initialize());
  otter::document::Document doc;
  doc.insert(0, "x");

  // Nothing focused: sugar reads/writes and editor helpers all refuse.
  CHECK(script_error(engine, "return otter.buffer.line(0)")
            .find("no focused document") != std::string::npos);
  CHECK(script_error(engine, "otter.buffer.insert(0, 'x')")
            .find("no focused document") != std::string::npos);
  CHECK(script_error(engine, "return otter.editor.path()")
            .find("no focused document") != std::string::npos);
  CHECK(script_error(engine, "return otter.editor.line_count()")
            .find("no focused document") != std::string::npos);
  CHECK(script_error(engine, "return otter.editor.selections()")
            .find("needs an editor session") != std::string::npos);
  CHECK(script_error(engine, "return otter.editor.cursor_count()")
            .find("needs an editor session") != std::string::npos);
  CHECK(script_error(engine, "return otter.editor.select_ranges({})")
            .find("needs an editor session") != std::string::npos);

  // The focused_doc getters are queries: they answer nil, not an error.
  CHECK(script_value<bool>(engine, "return otter.editor.focused_doc() == nil"));
  CHECK(script_value<bool>(engine,
                           "return otter._internal.focused_doc() == nil"));

  // Focusing a document turns everything on.
  engine.set_focused_doc(&doc);
  CHECK(script_value<std::string>(engine, "return otter.buffer.line(0)") ==
        "x");
}

TEST_CASE("otter.editor.selections and select_ranges round-trip a session") {
  Quiet_app_env quiet_env;
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  app.document().insert(0, "alpha\nsecond line\nthird\nfourth\n");
  sol::state_view view(app.script()->lua_state()->raw());

  const auto run = [&](const std::string &expression) -> sol::object {
    const sol::protected_function_result r =
        view.safe_script("return " + expression, sol::script_pass_on_error);
    REQUIRE_MESSAGE(r.valid(), error_text(r));
    return r.get<sol::object>(0);
  };

  // A fresh buffer: one caret, no selected text (zero-width rows skipped).
  CHECK(run("otter.editor.cursor_count()").as<int>() == 1);
  CHECK(run("#otter.editor.selections()").as<int>() == 0);

  // Programmatic block creation (0-based bytes), read back primary-first:
  // "second line" takes columns [4,6), "third"/"fourth" reach their ends.
  CHECK(run("otter.editor.select_ranges("
            "{{start=10, finish=12}, {start=22, finish=23}, "
            "{start=28, finish=30}})")
            .as<bool>());
  CHECK(run("otter.editor.cursor_count()").as<int>() == 3);
  CHECK(3 == run("#otter.editor.selections()").as<int>());
  CHECK(run("otter.editor.selections()[1].start").as<int>() == 10);
  CHECK(run("otter.editor.selections()[1].finish").as<int>() == 12);
  CHECK(run("otter.editor.selections()[1].line").as<int>() == 1);
  CHECK(run("otter.editor.selections()[1].col").as<int>() == 4);
  CHECK(run("otter.editor.selections()[2].start").as<int>() == 22);
  CHECK(run("otter.editor.selections()[3].line").as<int>() == 3);

  // An empty request replaces nothing (false); overlaps refuse (leftmost
  // wins, exactly the Editor method's rules); negatives are refused.
  CHECK_FALSE(run("otter.editor.select_ranges({})").as<bool>());
  CHECK(run("otter.editor.select_ranges("
            "{{start=0, finish=6}, {start=3, finish=9}})")
            .as<bool>());
  CHECK(run("otter.editor.cursor_count()").as<int>() == 1);
  CHECK_FALSE(run("otter.editor.select_ranges("
                  "{{start=-1, finish=3}})")
                  .as<bool>());
}

TEST_CASE("editor bindings expose the focused document and its mode") {
  Engine_fixture fx;

  // Register a major and open the document under it: grammar/language
  // answer the major mode name (batch A contract), path() the open path.
  otter::script::ModeDef org;
  org.name = "org";
  org.type = otter::script::ModeDef::Type::major;
  org.extensions = {".org"};
  fx.engine.mode_manager()->register_mode(std::move(org));
  fx.engine.on_document_opened(fx.doc, "/x/notes.org");

  CHECK(script_value<std::string>(fx.engine, "return otter.buffer.grammar()") ==
        "org");
  CHECK(script_value<std::string>(fx.engine,
                                  "return otter.buffer.language()") == "org");
  CHECK(script_value<std::string>(fx.engine, "return otter.buffer.path()") ==
        "/x/notes.org");
  CHECK(script_value<std::string>(fx.engine, "return otter.editor.path()") ==
        "/x/notes.org");
  CHECK(script_value<std::string>(
            fx.engine, "return otter.editor.focused_doc():grammar()") == "org");
  CHECK(script_value<int>(fx.engine, "return otter.editor.line_count()") == 3);
}

TEST_CASE("config, log and time bindings forward to the engine") {
  Engine_fixture fx;

  script_ok(fx.engine, "otter.config.set('tab', 4)");
  CHECK(fx.engine.config().has("tab"));
  CHECK(script_value<int>(fx.engine, "return otter.config.get('tab')") == 4);
  CHECK(script_value<std::string>(
            fx.engine, "return otter.config.get('missing', 'auto')") == "auto");
  CHECK(script_value<bool>(fx.engine, "return otter.config.has('tab')"));
  script_ok(fx.engine, "otter.config.clear()");
  CHECK_FALSE(fx.engine.config().has("tab"));

  // time: a positive steady stamp; log: all four levels accept a message.
  CHECK(script_value<long long>(fx.engine, "return otter.time.now_ms()") > 0);
  script_ok(fx.engine, "otter.log.info('from lua')");
  script_ok(fx.engine, "otter.log.warning('warned')");
  script_ok(fx.engine, "otter.log.error('erred')");
  script_ok(fx.engine, "otter.log.debug('debugged')");

  // The manifest reader mirrors the C++ vector, rows of three strings.
  CHECK(
      script_value<int>(fx.engine, "return #otter._internal.api_manifest()") ==
      static_cast<int>(fx.engine.bindings()->manifest().size()));
  CHECK(script_value<std::string>(
            fx.engine, "return otter._internal.api_manifest()[1].name") ==
        "doc:line");
  CHECK(script_value<bool>(
      fx.engine,
      "return type(otter._internal.api_manifest()[1].params) == 'string'"));
}

TEST_CASE("hook bindings register, emit and stop on boolean false") {
  Engine_fixture fx;

  // Two global callbacks appending into a config key: emit runs them in
  // registration order, and the boolean-false stop signal ends the walk.
  script_ok(fx.engine, "otter.config.set('seen', '')");
  script_ok(fx.engine, R"lua(
    otter.hook.add('on_ping', function(v)
      otter.config.set('seen', otter.config.get('seen', '') .. v)
    end)
    otter.hook.add('on_ping', function()
      otter.config.set('seen', otter.config.get('seen', '') .. '!')
      return false
    end)
    otter.hook.add('on_ping', function()
      otter.config.set('seen', otter.config.get('seen', '') .. '?')
    end)
  )lua");

  CHECK(
      script_value<bool>(fx.engine, "return otter.hook.emit('on_ping', 'a')"));
  CHECK(script_value<std::string>(
            fx.engine, "return otter.config.get('seen', '')") == "a!");

  // clear() removes every registration of the name: emit finds none.
  script_ok(fx.engine, "otter.hook.clear('on_ping')");
  CHECK_FALSE(
      script_value<bool>(fx.engine, "return otter.hook.emit('on_ping', 'b')"));

  // mode-scoped registration only fires along that mode stack: the
  // focused fixture document has no mode, so a {mode='x'} hook is silent.
  script_ok(fx.engine, R"lua(
    otter.hook.add('on_scoped', function()
      otter.config.set('scoped', true)
    end, {mode = 'nosuch'})
  )lua");
  CHECK_FALSE(
      script_value<bool>(fx.engine, "return otter.hook.emit('on_scoped')"));
  CHECK_FALSE(
      script_value<bool>(fx.engine, "return otter.config.has('scoped')"));
}

TEST_CASE("api manifest lists the batch A3 entries") {
  Engine_fixture fx;
  const std::vector<otter::script::ApiEntry> &manifest =
      fx.engine.bindings()->manifest();
  const auto has = [&](const std::string &name) {
    for (const otter::script::ApiEntry &entry : manifest)
      if (entry.name == name)
        return true;
    return false;
  };

  // The buffer sugar carries the full doc method set.
  for (const char *name :
       {"line", "line_count", "path", "byte_length", "line_start_byte",
        "line_end_byte", "text_in_range", "insert", "erase", "line_of_offset",
        "offset_of_line", "is_dirty", "revision", "grammar", "language"}) {
    CAPTURE(name);
    CHECK(has(std::string("buffer.") + name));
  }
  CHECK_FALSE(has("buffer.nonesuch"));

  CHECK(has("editor.focused_doc"));
  CHECK(has("editor.path"));
  CHECK(has("editor.line_count"));
  CHECK(has("editor.caret"));
  CHECK(has("editor.selection"));
  CHECK(has("editor.mode"));
  // The view-control surface (panel/layout/editor wrap).
  CHECK(has("panel.focus"));
  CHECK(has("panel.focused"));
  CHECK(has("panel.list"));
  CHECK(has("panel.kind"));
  CHECK(has("panel.show"));
  CHECK(has("panel.hide"));
  CHECK(has("panel.visible"));
  CHECK(has("panel.bind"));
  CHECK(has("layout.set"));
  CHECK(has("layout.toggle"));
  CHECK(has("layout.show"));
  CHECK(has("layout.hide"));
  CHECK(has("layout.resize"));
  CHECK(has("layout.panels"));
  CHECK(has("editor.set_wrap"));
  CHECK(has("editor.wrap"));
  CHECK(has("hook.add"));
  CHECK(has("hook.remove"));
  CHECK(has("hook.clear"));
  CHECK(has("hook.emit"));
  CHECK(has("properties.add"));
  CHECK(has("log.info"));
  CHECK(has("log.warning"));
  CHECK(has("log.error"));
  CHECK(has("log.debug"));
  CHECK(has("time.now_ms"));
  CHECK(has("config.set"));
  CHECK(has("config.get"));
  CHECK(has("config.has"));
  CHECK(has("config.clear"));
  CHECK(has("_internal.api_manifest"));
  CHECK(has("_internal.focused_doc"));

  // Every row carries a name.
  for (const otter::script::ApiEntry &entry : manifest)
    CHECK_FALSE(entry.name.empty());
}

TEST_CASE("api manifest carries the doc methods and the rules/slot surface") {
  Engine_fixture fx;
  const std::vector<otter::script::ApiEntry> &manifest =
      fx.engine.bindings()->manifest();
  const auto has = [&](const std::string &name) {
    for (const otter::script::ApiEntry &entry : manifest)
      if (entry.name == name)
        return true;
    return false;
  };

  // The doc usertype's 15 methods, colon-style names.
  for (const char *name :
       {"doc:line", "doc:line_count", "doc:path", "doc:byte_length",
        "doc:line_start_byte", "doc:line_end_byte", "doc:text_in_range",
        "doc:insert", "doc:erase", "doc:line_of_offset", "doc:offset_of_line",
        "doc:is_dirty", "doc:revision", "doc:grammar", "doc:language"}) {
    CAPTURE(name);
    CHECK(has(name));
  }

  // The rules and slot tables, under the unified spellings.
  CHECK(has("rules.register"));
  CHECK(has("rules.unregister"));
  CHECK(has("rules.enable"));
  CHECK(has("rules.disable"));
  CHECK(has("rules.list"));
  CHECK(has("slot.register"));
  CHECK(has("slot.unregister"));

  // The renamed B3 spelling leaves no rows behind: the manifest knows the
  // otter.slot spelling only.
  for (const otter::script::ApiEntry &entry : manifest)
    CHECK_FALSE(entry.name.rfind("slots.", 0) == 0);

  // The Lua manifest reader mirrors the C++ vector with no gaps — same
  // row count, doc: rows included.
  CHECK(
      script_value<int>(fx.engine, "return #otter._internal.api_manifest()") ==
      static_cast<int>(manifest.size()));
  CHECK(script_value<bool>(
      fx.engine,
      "for _, e in ipairs(otter._internal.api_manifest()) do "
      "if e.name == 'doc:line' then return type(e.params) == 'string' end "
      "end return false"));
  CHECK(script_value<bool>(
      fx.engine,
      "for _, e in ipairs(otter._internal.api_manifest()) do "
      "if e.name == 'rules.list' then return e.returns == 'table' end "
      "end return false"));
}

// -- batch A4: legacy migration, loader, extended rollback -------------------

#include "script/loader.h"
#include "script/rollback.h"

#include <filesystem>
#include <fstream>
#include <string>

namespace {

// A private config dir + the builtin phase off by default: loader cases
// flip what they need inside their scope. Env is read by the loader at
// load_all time, so the fixture just has to be alive (its dir must stay
// the OTTER_CONFIG_DIR) while load_all runs.
struct Loader_fixture {
  std::string dir;

  Loader_fixture() : dir(otter::test::fresh_temp_dir("otter_script_loader")) {
    otter::test::set_env_var("OTTER_CONFIG_DIR", dir.c_str());
    otter::test::unset_env_var("OTTER_CONFIG");
    otter::test::unset_env_var("OTTER_NO_CONFIG");
    // The builtin phase needs a real executable dir; loader cases pass
    // "" and keep it off (the escapes case flips this explicitly).
    otter::test::set_env_var("OTTER_NO_PLUGIN", "1");
  }
};

// Write a file with parents created on demand.
void write_file(const std::string &path, const std::string &body) {
  std::filesystem::create_directories(
      std::filesystem::path(path).parent_path());
  std::ofstream out(path, std::ios::binary);
  out << body;
}

} // namespace

TEST_CASE("legacy surface registers with manifest rows") {
  otter::script::ScriptEngine engine{nullptr};
  REQUIRE(engine.initialize());
  const auto has = [&](const std::string &name) {
    for (const otter::script::ApiEntry &entry : engine.bindings()->manifest())
      if (entry.name == name)
        return true;
    return false;
  };

  // The legacy namespaces migrated API-shape for API-shape (the old
  // otter::lua surface); mode.define and plugin.* are the A4 additions.
  for (const char *name : {"key.alias",           "key.unalias",
                           "key.aliases",         "key.set_leader",
                           "key.leader",          "key.parse",
                           "key.format",          "key.format_seq",
                           "keymap.bind",         "keymap.unbind",
                           "keymap.clear",        "keymap.lookup",
                           "keymap.bindings",     "keymap.set_which_key",
                           "state.define",        "state.switch",
                           "state.remove",        "state.current",
                           "state.list",          "state.keys",
                           "state.unbind",        "command.register",
                           "command.unregister",  "command.find_by_name",
                           "command.execute",     "command.list",
                           "mx.set_filter",       "mx.set_max_visible",
                           "lsp.register_server", "lsp.client_for",
                           "lsp.diagnostics",     "lsp.error_count",
                           "lsp.warning_count",   "event.on",
                           "event.off",           "mode.define",
                           "plugin.load",         "plugin.define"}) {
    CAPTURE(name);
    CHECK(has(name));
  }
}

TEST_CASE("otter.event.on/off forwards to the hooks registry") {
  otter::script::ScriptEngine engine{nullptr};
  REQUIRE(engine.initialize());
  script_ok(engine, R"lua(
fired = 0
otter.event.on("ev_hook", function() fired = fired + 1 end)
)lua");
  // emit_hook (the wrapper every internal emitter goes through) fires
  // the global registration; a plain hooks().emit does too.
  (void)engine.emit_hook("ev_hook", std::span<const std::string>{});
  CHECK(script_value<int>(engine, "return fired") == 1);

  script_ok(engine, "otter.event.off(\"ev_hook\")");
  (void)engine.emit_hook("ev_hook", std::span<const std::string>{});
  CHECK(script_value<int>(engine, "return fired") == 1); // unchanged
}

TEST_CASE("otter.mode.define fills a ModeDef and its key layer") {
  otter::script::ScriptEngine engine{nullptr};
  REQUIRE(engine.initialize());
  script_ok(engine, R"lua(
otter.mode.define("org", { type = "major", extensions = {".org"} })
)lua");
  REQUIRE(engine.mode_manager()->mode_def("org") != nullptr);
  CHECK(engine.mode_manager()->mode_def("org")->type ==
        otter::script::ModeDef::Type::major);

  // A minor with an auto_enable lambda: opens into every document.
  script_ok(engine, R"lua(
enabled_here = false
otter.mode.define("tags", {
  type = "minor",
  auto_enable = function(doc) enabled_here = true; return true end,
})
)lua");
  // The auto_enable pass belongs to a mode stack: the document opens
  // under the registered major first (an unknown extension would skip
  // the pass — ruling 11).
  otter::document::Document doc;
  engine.on_document_opened(doc, "/x/notes.org");
  CHECK(script_value<bool>(engine, "return enabled_here"));
  CHECK(engine.mode_manager()->mode_stack(doc) ==
        std::vector<std::string>{"org", "tags"});

  // The keys table flattens only with an editor session; without one it
  // is a script error and the mode is not registered.
  const std::string error = script_error(engine, R"lua(
otter.mode.define("broken", { type = "major", extensions = {".broken"},
  keys = { ["<f9>"] = "quit" } })
)lua");
  CHECK(error.find("editor session") != std::string::npos);
  CHECK(engine.mode_manager()->mode_def("broken") == nullptr);
}

TEST_CASE(
    "define probe: lazy plugins wait, eager plugins run through the queue") {
  Loader_fixture fx;
  otter::script::ScriptEngine engine{nullptr};
  REQUIRE(engine.initialize());
  otter::script::ScriptLoader *loader = engine.loader();
  const std::string plugins =
      (std::filesystem::path(fx.dir) / "plugins").string();

  write_file(plugins + "/lazy_org.lua", R"lua(
otter.plugin.define{ ["for"] = {".org"} }
otter.config.set('lazy_ran', (otter.config.get('lazy_ran', 0)) + 1)
)lua");
  write_file(plugins + "/eager_def.lua", R"lua(
otter.plugin.define{ priority = 90 }
otter.config.set('eager_ran', (otter.config.get('eager_ran', 0)) + 1)
)lua");
  write_file(plugins + "/plain.lua", R"lua(
otter.config.set('plain_ran', (otter.config.get('plain_ran', 0)) + 1)
)lua");

  loader->load_all("");

  // lazy: probed only — the body waits (the config key is absent).
  CHECK(loader->pending_count() == 1);
  CHECK(script_value<bool>(
      engine, "return otter.config.get('lazy_ran', false) == false"));

  // Eager entries drained during load_all. The probe is a detection
  // pass whose side effects roll back, so each body's effects come from
  // the single FULL run — the no-define file re-runs after its probe,
  // the define-header file skips its probed body entirely.
  CHECK(script_value<int>(engine, "return otter.config.get('eager_ran')") == 1);
  CHECK(script_value<int>(engine, "return otter.config.get('plain_ran')") == 1);
  CHECK(script_value<bool>(engine,
                           "return otter.config.get('eager_ran', 0) > 0"));

  // Trigger the lazy plugin: `for` matches by extension on open.
  otter::document::Document doc;
  engine.on_document_opened(doc, "/x/notes.org");
  engine.tick(); // the queue drains per tick
  CHECK(script_value<int>(engine, "return otter.config.get('lazy_ran')") == 1);
  CHECK(engine.loader()->pending_count() == 0);
}

TEST_CASE(
    "a lazy for-load attaches its major mode to the already-open document") {
  Loader_fixture fx;
  otter::script::ScriptEngine engine{nullptr};
  REQUIRE(engine.initialize());
  otter::script::ScriptLoader *loader = engine.loader();
  const std::string plugins =
      (std::filesystem::path(fx.dir) / "plugins").string();

  write_file(plugins + "/notes.lua", R"lua(
otter.plugin.define{ ["for"] = {".notes"} }
otter.mode.define("notes", {
  type = "major",
  extensions = { ".notes" },
  setup = function() otter.config.set('notes_setup', true) end,
})
)lua");
  loader->load_all("");

  otter::document::Document doc;
  engine.on_document_opened(doc, "/x/plan.notes");
  // The plugin did not exist when the document opened: no major yet.
  const auto *before = engine.mode_manager()->state_for(doc);
  REQUIRE(before != nullptr);
  CHECK(before->major.empty());
  engine.tick(); // loads the plugin, then re-evaluates the open documents
  const auto *after = engine.mode_manager()->state_for(doc);
  REQUIRE(after != nullptr);
  CHECK(after->major == "notes");
  CHECK(script_value<bool>(engine,
                           "return otter.config.get('notes_setup') == true"));
}

TEST_CASE("on trigger loads through emit_hook; loaded handlers then fire") {
  Loader_fixture fx;
  otter::script::ScriptEngine engine{nullptr};
  REQUIRE(engine.initialize());
  otter::script::ScriptLoader *loader = engine.loader();
  const std::string plugins =
      (std::filesystem::path(fx.dir) / "plugins").string();

  write_file(plugins + "/hooked.lua", R"lua(
otter.plugin.define{ on = {"on_test_save"} }
otter.config.set('hooked_ran', (otter.config.get('hooked_ran', 0)) + 1)
otter.event.on("on_test_save", function() otter.config.set('hook_fired', (otter.config.get('hook_fired', 0)) + 1) end)
)lua");

  // The scan (load_all) probes the file into the pending table.
  loader->load_all("");
  REQUIRE(loader->pending_count() == 1);

  // The emission BEFORE the plugin loads only enqueues (ruling 16: the
  // trigger point enqueues; the queue drains per tick).
  (void)engine.emit_hook("on_test_save", std::span<const std::string>{});
  CHECK(loader->queued_count() == 1);
  engine.tick();
  CHECK(script_value<int>(engine, "return otter.config.get('hooked_ran')") ==
        1);
  CHECK(engine.loader()->queued_count() == 0);

  // The plugin's own handler registered during the load now answers the
  // same event.
  (void)engine.emit_hook("on_test_save", std::span<const std::string>{});
  CHECK(script_value<int>(engine, "return otter.config.get('hook_fired')") ==
        1);
}

TEST_CASE("queue dedupes and loads by (priority, name)") {
  Loader_fixture fx;
  otter::script::ScriptEngine engine{nullptr};
  REQUIRE(engine.initialize());
  otter::script::ScriptLoader *loader = engine.loader();
  const std::string plugins =
      (std::filesystem::path(fx.dir) / "plugins").string();

  write_file(plugins + "/z_slow.lua", R"lua(
otter.plugin.define{ priority = 90 }
otter.config.set('order', (otter.config.get('order', '')) .. ',z_slow')
)lua");
  write_file(plugins + "/b_fast.lua", R"lua(
otter.plugin.define{ priority = 10 }
otter.config.set('order', (otter.config.get('order', '')) .. ',b_fast')
)lua");
  write_file(plugins + "/a_fast.lua", R"lua(
otter.plugin.define{ priority = 10 }
otter.config.set('order', (otter.config.get('order', '')) .. ',a_fast')
)lua");
  // One plugin matching TWO triggers (extension open + hook emission):
  // both enqueue, the body must run exactly once.
  write_file(plugins + "/dedup.lua", R"lua(
otter.plugin.define{ ["for"] = {".dedup"}, on = {"on_dedup"} }
otter.config.set('dedup_ran', (otter.config.get('dedup_ran', 0)) + 1)
)lua");

  loader->load_all("");

  // Eager priority order: 10-group first (name ascending), 90 after.
  CHECK(script_value<std::string>(engine, "return otter.config.get('order')") ==
        ",a_fast,b_fast,z_slow");

  // Both dedup triggers fire; the queue merges on the name.
  otter::document::Document doc;
  engine.on_document_opened(doc, "/w/file.dedup");
  (void)engine.emit_hook("on_dedup", std::span<const std::string>{});
  engine.tick();
  CHECK(script_value<int>(engine, "return otter.config.get('dedup_ran')") == 1);
  engine.tick();
  CHECK(script_value<int>(engine, "return otter.config.get('dedup_ran')") == 1);
}

TEST_CASE("a failing plugin is skipped, the rest still load") {
  Loader_fixture fx;
  otter::script::ScriptEngine engine{nullptr};
  REQUIRE(engine.initialize());
  otter::script::ScriptLoader *loader = engine.loader();
  const std::string plugins =
      (std::filesystem::path(fx.dir) / "plugins").string();

  write_file(plugins + "/aaa_broken.lua", R"lua(
otter.config.set('broken_side_effect', true)
error("boom")
)lua");
  write_file(plugins + "/zzz_fine.lua", R"lua(
otter.config.set('fine_ran', true)
)lua");

  loader->load_all("");

  // The broken one rolled its own side effect back and was skipped.
  CHECK(script_value<bool>(
            engine, "return otter.config.get('broken_side_effect', false)") ==
        false);
  CHECK(
      script_value<bool>(engine, "return otter.config.get('fine_ran', false)"));
  CHECK(loader->is_loaded("zzz_fine"));
  CHECK_FALSE(loader->is_loaded("aaa_broken"));
}

TEST_CASE("per-file rollback: a broken file leaves earlier files intact") {
  Loader_fixture fx;
  otter::script::ScriptEngine engine{nullptr};
  REQUIRE(engine.initialize());
  otter::script::ScriptLoader *loader = engine.loader();

  // File A: everything loads clean (hook + config + mode).
  const std::string a = (std::filesystem::path(fx.dir) / "a.lua").string();
  write_file(a, R"lua(
otter.event.on("rb_hook", function() otter.config.set('rb_hook_fired', true) end)
otter.config.set('rb_cfg_a', true)
otter.mode.define("mode_a", { type = "major", extensions = {".a"} })
)lua");
  const auto loaded_a = loader->load_file(a);
  REQUIRE(loaded_a);

  // File B registers its own copies, then fails; only B's changes go.
  const std::string b = (std::filesystem::path(fx.dir) / "b.lua").string();
  write_file(b, R"lua(
otter.event.on("rb_hook", function() otter.config.set('rb_hook_fired_b', true) end)
otter.config.set('rb_cfg_b', true)
otter.mode.define("mode_b", { type = "major", extensions = {".b"} })
error("intentional failure")
)lua");
  const auto loaded_b = loader->load_file(b);
  REQUIRE_FALSE(loaded_b);
  CHECK(loaded_b.error().detail.find("intentional failure") !=
        std::string::npos);

  // A's registrations survive; B's are gone.
  CHECK(script_value<bool>(engine, "return otter.config.has('rb_cfg_a')"));
  CHECK(script_value<bool>(
            engine, "return otter.config.get('rb_cfg_b', false)") == false);
  CHECK(engine.mode_manager()->mode_def("mode_a") != nullptr);
  CHECK(engine.mode_manager()->mode_def("mode_b") == nullptr);
  script_ok(engine, "otter.config.set('probe', false)");
  (void)engine.emit_hook("rb_hook", std::span<const std::string>{});
  CHECK(script_value<bool>(engine,
                           "return otter.config.get('rb_hook_fired', false)"));
  CHECK(script_value<bool>(
            engine, "return otter.config.get('rb_hook_fired_b', false)") ==
        false);
}

TEST_CASE("extended rollback restores every registry") {
  Loader_fixture fx; // env only; no files needed
  otter::script::ScriptEngine engine{nullptr};
  REQUIRE(engine.initialize());

  // The engine-side mutations a script could make.
  script_ok(engine, R"lua(
otter.event.on("rb_hook2", function() end)
otter.config.set('rb_cfg2', 1)
otter.key.alias("RBAL", "ctrl-s")
otter.key.set_leader("g")
otter.mode.define("mode_rb", { type = "major", extensions = {".rb"} })
)lua");

  // Plus the C++-side registries (slots/rules have no Lua surface in
  // A4 — batch B wires their call sites).
  script_ok(engine, "function noop() end");
  sol::state &lua = engine.lua_state()->sol();
  otter::script::SlotRegistry &slots = engine.slots();
  slots.register_slot({"hover", "mode_rb"}, lua["noop"]);

  const otter::script::Snapshot before = take_snapshot(engine);

  // A second round of mutations AFTER the snapshot: everything a
  // failing file could add or change.
  script_ok(engine, R"lua(
otter.event.on("rb_hook2", function() end)
otter.config.set('rb_cfg3', 2)
otter.key.set_leader("z")
otter.mode.define("mode_rb2", { type = "major", extensions = {".rb2"} })
)lua");
  slots.register_slot({"hover", "mode_rb2"}, lua["noop"]);
  otter::script::RuleDef rule;
  rule.name = "rule_rb";
  rule.match = lua["noop"];
  rule.apply = lua["noop"];
  engine.rules().register_rule(rule);

  const std::string rollback = restore_snapshot(engine, before);
  CHECK(rollback.empty());

  // The snapshot's state is back: A4 additions and classic fields alike.
  CHECK_FALSE(engine.config().has("rb_cfg3"));
  CHECK(engine.config().has("rb_cfg2"));
  CHECK(engine.rules().size() == 0);
  CHECK(engine.mode_manager()->mode_def("mode_rb2") == nullptr);
  CHECK(engine.mode_manager()->mode_def("mode_rb") != nullptr);
  CHECK_FALSE(slots.has_slot({"hover", "mode_rb2"}));
  CHECK(slots.has_slot({"hover", "mode_rb"}));
  CHECK(otter::key::format_key(otter::key::leader_key()) == "g");
  CHECK(engine.aliases().resolve("RBAL").has_value());
}

TEST_CASE("requires chains force-load dependencies in order") {
  Loader_fixture fx;
  otter::script::ScriptEngine engine{nullptr};
  REQUIRE(engine.initialize());
  otter::script::ScriptLoader *loader = engine.loader();
  const std::string plugins =
      (std::filesystem::path(fx.dir) / "plugins").string();

  write_file(plugins + "/req_base.lua", R"lua(
otter.config.set('order', (otter.config.get('order', '')) .. ',base')
)lua");
  write_file(plugins + "/req_child.lua", R"lua(
otter.plugin.define{ on = {"on_req"}, requires = {"req_base"} }
otter.config.set('order', (otter.config.get('order', '')) .. ',child')
)lua");

  // A cycle pair: rejected whole when triggered.
  write_file(plugins + "/cyc_a.lua", R"lua(
otter.plugin.define{ on = {"on_cyc"}, requires = {"cyc_b"} }
otter.config.set('cyc_a_ran', true)
)lua");
  write_file(plugins + "/cyc_b.lua", R"lua(
otter.plugin.define{ on = {"on_cyc"}, requires = {"cyc_a"} }
otter.config.set('cyc_b_ran', true)
)lua");

  loader->load_all("");
  (void)engine.emit_hook("on_req", std::span<const std::string>{});
  (void)engine.emit_hook("on_cyc", std::span<const std::string>{});
  engine.tick();

  // The child pulled the base in first; the cycle pair loaded nothing.
  CHECK(script_value<std::string>(engine, "return otter.config.get('order')") ==
        ",base,child");
  CHECK_FALSE(script_value<bool>(
      engine, "return otter.config.get('cyc_a_ran', false)"));
  CHECK_FALSE(script_value<bool>(
      engine, "return otter.config.get('cyc_b_ran', false)"));
}

TEST_CASE("OTTER_NO_PLUGIN / OTTER_NO_CONFIG escapes hold") {
  Loader_fixture fx;
  // A fake builtin plugin (the real modal_vim ships next to the app
  // binaries; the loader only sees a directory + file name).
  const std::string builtin =
      (std::filesystem::path(fx.dir) / "builtin" / "").string();
  write_file(builtin + "modal_vim.lua",
             "otter.config.set('builtin_ran', true)\n");
  const std::string plugins =
      (std::filesystem::path(fx.dir) / "plugins").string();
  write_file(plugins + "/user_plug.lua",
             "otter.config.set('user_ran', true)\n");

  otter::test::set_env_var("OTTER_NO_PLUGIN", "1");
  otter::test::set_env_var("OTTER_NO_CONFIG", "1");
  {
    otter::script::ScriptEngine engine{nullptr};
    REQUIRE(engine.initialize());
    engine.loader()->load_all(builtin);
    CHECK_FALSE(script_value<bool>(
        engine, "return otter.config.get('builtin_ran', false)"));
    CHECK_FALSE(script_value<bool>(
        engine, "return otter.config.get('user_ran', false)"));
  }
  {
    otter::test::unset_env_var("OTTER_NO_PLUGIN");
    otter::script::ScriptEngine engine{nullptr};
    REQUIRE(engine.initialize());
    engine.loader()->load_all(fx.dir);
    CHECK(script_value<bool>(engine,
                             "return otter.config.get('builtin_ran', false)"));
    CHECK_FALSE(script_value<bool>(
        engine, "return otter.config.get('user_ran', false)"));
  }
  {
    otter::test::unset_env_var("OTTER_NO_CONFIG");
    otter::script::ScriptEngine engine{nullptr};
    REQUIRE(engine.initialize());
    engine.loader()->load_all(fx.dir);
    CHECK(script_value<bool>(engine,
                             "return otter.config.get('builtin_ran', false)"));
    CHECK(script_value<bool>(engine,
                             "return otter.config.get('user_ran', false)"));
  }
  // Restore the fixture default so later cases stay quiet.
  otter::test::set_env_var("OTTER_NO_PLUGIN", "1");
  otter::test::set_env_var("OTTER_NO_CONFIG", "1");
}

TEST_CASE("built-in plugins load after init.lua; lazy triggers work for "
          "them") {
  Loader_fixture fx;
  otter::test::unset_env_var("OTTER_NO_PLUGIN");
  otter::test::unset_env_var("OTTER_RESOURCE_DIR");
  const std::string res = (std::filesystem::path(fx.dir) / "res").string();

  // Two built-in plugins: the eager one (no define) appends to the
  // order ledger at the drain — which runs AFTER init.lua wrote 'init'.
  write_file(res + "/plugins/eager_builtin/init.lua",
             "otter.config.set('order', "
             "otter.config.get('order', '') .. ',builtin')\n");
  // The lazy one waits in the pending table for its on trigger.
  write_file(res + "/plugins/lazy_builtin/init.lua", R"lua(
otter.plugin.define{ on = {"on_res"} }
otter.config.set('lazy_builtin_ran', true)
)lua");
  // The user's init.lua runs before any plugin scan.
  write_file(fx.dir + "/init.lua", "otter.config.set('order', 'init')\n");

  otter::script::ScriptEngine engine{nullptr};
  REQUIRE(engine.initialize());
  otter::script::ScriptLoader *loader = engine.loader();
  loader->load_all(res);
  CHECK(script_value<std::string>(engine, "return otter.config.get('order')") ==
        "init,builtin");
  REQUIRE(loader->pending_count() == 1); // the lazy one waits
  CHECK_FALSE(script_value<bool>(
      engine, "return otter.config.get('lazy_builtin_ran', false)"));

  // The lazy built-in plugin answers its trigger like any user plugin.
  (void)engine.emit_hook("on_res", std::span<const std::string>{});
  engine.tick();
  CHECK(script_value<bool>(
      engine, "return otter.config.get('lazy_builtin_ran', false)"));
  CHECK(loader->pending_count() == 0);

  // Restore the fixture default so later cases stay quiet.
  otter::test::set_env_var("OTTER_NO_PLUGIN", "1");
}

TEST_CASE("the user plugin wins over a same-named built-in") {
  Loader_fixture fx;
  otter::test::unset_env_var("OTTER_NO_PLUGIN");
  otter::test::unset_env_var("OTTER_RESOURCE_DIR");
  const std::string res = (std::filesystem::path(fx.dir) / "res").string();
  write_file(res + "/plugins/dupe/init.lua",
             "otter.config.set('from_builtin', true)\n");
  write_file(fx.dir + "/plugins/dupe/init.lua",
             "otter.config.set('from_user', true)\n");

  otter::script::ScriptEngine engine{nullptr};
  REQUIRE(engine.initialize());
  engine.loader()->load_all(res);
  CHECK(engine.loader()->is_loaded("dupe"));
  CHECK(script_value<bool>(engine,
                           "return otter.config.get('from_user', false)"));
  CHECK_FALSE(script_value<bool>(
      engine, "return otter.config.get('from_builtin', false)"));

  // Restore the fixture default so later cases stay quiet.
  otter::test::set_env_var("OTTER_NO_PLUGIN", "1");
}

TEST_CASE("OTTER_NO_CONFIG silences only the user root; built-in plugins "
          "still load") {
  Loader_fixture fx;
  otter::test::unset_env_var("OTTER_NO_PLUGIN");
  otter::test::unset_env_var("OTTER_RESOURCE_DIR");
  const std::string res = (std::filesystem::path(fx.dir) / "res").string();

  // One plugin per root. Distinct roots (res/plugins vs config plugins/)
  // so the per-root gates apply independently.
  write_file(res + "/plugins/bi_plug/init.lua",
             "otter.config.set('bi_ran', true)\n");
  write_file(fx.dir + "/plugins/usr_plug.lua",
             "otter.config.set('usr_ran', true)\n");

  // NO_CONFIG closes the user pass alone: the built-in root still scans
  // (and drains — there is no init.lua here to race the queue).
  otter::test::set_env_var("OTTER_NO_CONFIG", "1");
  {
    otter::script::ScriptEngine engine{nullptr};
    REQUIRE(engine.initialize());
    otter::script::ScriptLoader *loader = engine.loader();
    loader->load_all(res);
    CHECK(loader->is_loaded("bi_plug"));
    CHECK_FALSE(loader->is_loaded("usr_plug"));
    CHECK(script_value<bool>(engine, "return otter.config.get('bi_ran')"));
    CHECK_FALSE(script_value<bool>(
        engine, "return otter.config.get('usr_ran', false)"));
  }

  // Restore the fixture default so later cases stay quiet.
  otter::test::unset_env_var("OTTER_NO_CONFIG");
  otter::test::set_env_var("OTTER_NO_PLUGIN", "1");
  otter::test::unset_env_var("OTTER_RESOURCE_DIR");
}

TEST_CASE("OTTER_RESOURCE_DIR is the read location for built-in assets") {
  Loader_fixture fx;
  otter::test::unset_env_var("OTTER_RESOURCE_DIR");
  otter::test::unset_env_var("OTTER_NO_PLUGIN");
  const std::string res = (std::filesystem::path(fx.dir) / "res").string();
  const std::string exe = (std::filesystem::path(fx.dir) / "exe").string();

  // Hit: the env-rooted copy wins over the exe-dir copy of the same asset.
  write_file(res + "/builtin/modal_vim.lua",
             "otter.config.set('from_env', true)\n");
  write_file(exe + "/builtin/modal_vim.lua",
             "otter.config.set('from_exe', true)\n");
  otter::test::set_env_var("OTTER_RESOURCE_DIR", res.c_str());
  {
    otter::script::ScriptEngine engine{nullptr};
    REQUIRE(engine.initialize());
    engine.loader()->load_all(exe);
    CHECK(script_value<bool>(engine, "return otter.config.get('from_env')"));
    CHECK_FALSE(script_value<bool>(
        engine, "return otter.config.get('from_exe', false)"));
  }

  // Miss: env root set, the asset exists ONLY next to the exe — the
  // exe-dir copy is dead weight (the missing-asset warning names the
  // env-rooted path), defaults retained.
  const std::string res2 = (std::filesystem::path(fx.dir) / "res2").string();
  const std::string exe2 = (std::filesystem::path(fx.dir) / "exe2").string();
  write_file(exe2 + "/builtin/modal_vim.lua",
             "otter.config.set('from_exe2', true)\n");
  otter::test::set_env_var("OTTER_RESOURCE_DIR", res2.c_str());
  {
    otter::script::ScriptEngine engine{nullptr};
    REQUIRE(engine.initialize());
    engine.loader()->load_all(exe2);
    CHECK_FALSE(script_value<bool>(
        engine, "return otter.config.get('from_exe2', false)"));
  }

  // Restore the fixture default so later cases stay quiet.
  otter::test::set_env_var("OTTER_NO_PLUGIN", "1");
  otter::test::unset_env_var("OTTER_RESOURCE_DIR");
}

TEST_CASE("a lazy user override drops the eager built-in's queued request") {
  Loader_fixture fx;
  otter::test::unset_env_var("OTTER_NO_PLUGIN");
  otter::test::unset_env_var("OTTER_RESOURCE_DIR");
  const std::string res = (std::filesystem::path(fx.dir) / "res").string();

  // The built-in copy has no define: its probe queues an eager request.
  write_file(res + "/plugins/dupe/init.lua",
             "otter.config.set('bi_ran', true)\n");
  // The user override is lazy: without the queue cleanup the drain would
  // eager-load the lazy body.
  write_file(fx.dir + "/plugins/dupe/init.lua", R"lua(
otter.plugin.define{ on = {"on_dupe"} }
otter.config.set('usr_ran', true)
)lua");

  otter::script::ScriptEngine engine{nullptr};
  REQUIRE(engine.initialize());
  otter::script::ScriptLoader *loader = engine.loader();
  loader->load_all(res);

  // The override replaced the pending entry; the built-in probe's queued
  // request died with it — nothing loaded at the drain.
  CHECK_FALSE(loader->is_loaded("dupe"));
  CHECK(loader->pending_count() == 1);
  CHECK_FALSE(
      script_value<bool>(engine, "return otter.config.get('usr_ran', false)"));
  CHECK_FALSE(
      script_value<bool>(engine, "return otter.config.get('bi_ran', false)"));
  // The lazy body answers only its trigger.
  (void)engine.emit_hook("on_dupe", std::span<const std::string>{});
  engine.tick();
  CHECK(
      script_value<bool>(engine, "return otter.config.get('usr_ran', false)"));
  CHECK(loader->is_loaded("dupe"));
  CHECK(loader->pending_count() == 0);

  // Restore the fixture default so later cases stay quiet.
  otter::test::set_env_var("OTTER_NO_PLUGIN", "1");
}

TEST_CASE("OTTER_NO_PLUGIN silences only the built-in root; user plugins "
          "still load") {
  Loader_fixture fx;
  otter::test::unset_env_var("OTTER_RESOURCE_DIR");
  const std::string res = (std::filesystem::path(fx.dir) / "res").string();

  // One plugin per root. Distinct roots (res/plugins vs config plugins/)
  // so the per-root gates apply independently. NO_PLUGIN stays on (the
  // fixture default): the built-in root is closed, the user root scans.
  write_file(res + "/plugins/bi_plug/init.lua",
             "otter.config.set('bi_ran', true)\n");
  write_file(fx.dir + "/plugins/usr_plug.lua",
             "otter.config.set('usr_ran', true)\n");
  {
    otter::script::ScriptEngine engine{nullptr};
    REQUIRE(engine.initialize());
    otter::script::ScriptLoader *loader = engine.loader();
    loader->load_all(res);
    CHECK_FALSE(loader->is_loaded("bi_plug"));
    CHECK(loader->is_loaded("usr_plug"));
    CHECK_FALSE(
        script_value<bool>(engine, "return otter.config.get('bi_ran', false)"));
    CHECK(script_value<bool>(engine, "return otter.config.get('usr_ran')"));
  }

  // The fixture default (OTTER_NO_PLUGIN=1) is already in force.
}

TEST_CASE("built-in modes load through the built-in phase; OTTER_NO_PLUGIN "
          "skips them") {
  Loader_fixture fx;
  otter::script::ScriptEngine engine{nullptr};
  REQUIRE(engine.initialize());
  otter::script::ScriptLoader *loader = engine.loader();

  // A builtin dir with one mode file: a plain major mode, no keys (a
  // key-carrying spec would need the editor session this engine lacks).
  const std::string builtin =
      (std::filesystem::path(fx.dir) / "builtin" / "").string();
  write_file(builtin + "modes/testmode.lua",
             "otter.mode.define(\"testmode\", "
             "{ type = \"major\", extensions = {\".tst\"} })\n");

  otter::test::set_env_var("OTTER_NO_CONFIG", "1");
  otter::test::unset_env_var("OTTER_NO_PLUGIN");
  {
    otter::script::ScriptEngine engine{nullptr};
    REQUIRE(engine.initialize());
    engine.loader()->load_all(fx.dir);
    CHECK(engine.mode_manager()->mode_def("testmode") != nullptr);
  }
  otter::test::set_env_var("OTTER_NO_PLUGIN", "1");
  {
    otter::script::ScriptEngine engine{nullptr};
    REQUIRE(engine.initialize());
    engine.loader()->load_all(fx.dir);
    CHECK(engine.mode_manager()->mode_def("testmode") == nullptr);
  }
  // Restore the fixture default so later cases stay quiet.
  otter::test::set_env_var("OTTER_NO_CONFIG", "1");
}

#include "platform/config.h"
#include "script/lua_types_gen.h"

#include <map>
#include <set>

// The CI consistency check (batch C3, item C-1): the shipped otter.lua meta
// file must declare exactly the API the engine binds — now with SIGNATURES,
// not just names. The canonical form comes from the runtime manifest through
// lua_types_gen, the same code the gen_lua_types tool writes with, so the
// file and the engine cannot drift.
TEST_CASE("the shipped otter.lua signatures match the api manifest") {
  const auto exe_dir = otter::platform::executable_dir();
  REQUIRE_FALSE(exe_dir.empty());
  const auto meta_path = exe_dir / "types" / "otter.lua";
  REQUIRE_MESSAGE(std::filesystem::exists(meta_path),
                  "types/otter.lua was not shipped next to the binary");

  std::ifstream in(meta_path, std::ios::binary);
  REQUIRE(in);
  std::ostringstream buffer;
  buffer << in.rdbuf();
  const std::string text = buffer.str();

  const auto declarations = otter::script::parse_lua_declarations(text);
  std::map<std::string, const otter::script::Lua_declaration *> declared;
  for (const auto &decl : declarations)
    declared.emplace(decl.name, &decl);
  REQUIRE_FALSE(declared.empty());

  otter::script::ScriptEngine engine{nullptr};
  REQUIRE(engine.initialize());
  const auto &manifest = engine.bindings()->manifest();

  const auto join = [](const std::vector<std::string> &items) {
    std::string out;
    for (std::size_t i = 0; i < items.size(); ++i) {
      if (i != 0)
        out += ", ";
      out += items[i];
    }
    return out;
  };

  std::string diff;
  std::set<std::string> bound;
  for (const otter::script::ApiEntry &entry : manifest) {
    // doc: methods live on the ---@class block (---@field rows), not on the
    // dotted function surface: the old name-only check skipped them and so
    // does the signature check.
    if (entry.name.rfind("doc:", 0) == 0)
      continue;
    bound.insert(entry.name);
    const auto found = declared.find(entry.name);
    if (found == declared.end()) {
      diff += "\n  missing declaration: " + entry.name;
      continue;
    }
    const otter::script::Lua_declaration &decl = *found->second;
    const auto params = otter::script::canonical_params(entry);
    std::vector<std::string> names;
    for (const auto &param : params)
      names.push_back(param.name);
    if (decl.params != names)
      diff += "\n  " + entry.name + " params: expected (" + join(names) +
              "), got (" + join(decl.params) + ")";
    if (decl.param_types.size() != params.size()) {
      diff += "\n  " + entry.name + " param count: expected " +
              std::to_string(params.size()) + ", got " +
              std::to_string(decl.param_types.size());
    } else {
      for (std::size_t i = 0; i < params.size(); ++i)
        if (otter::script::normalize_lua_type(decl.param_types[i]) !=
            otter::script::normalize_lua_type(params[i].type))
          diff += "\n  " + entry.name + " param " + params[i].name +
                  ": expected " + params[i].type + ", got " +
                  decl.param_types[i];
    }
    const std::string want_return = otter::script::canonical_returns(entry);
    if (want_return.empty()) {
      if (!decl.return_types.empty())
        diff += "\n  " + entry.name + " return: expected none, got " +
                decl.return_types.front();
    } else if (decl.return_types.empty()) {
      diff += "\n  " + entry.name + " return: expected " + want_return +
              ", got none";
    } else if (otter::script::normalize_lua_type(decl.return_types.front()) !=
               otter::script::normalize_lua_type(want_return)) {
      diff += "\n  " + entry.name + " return: expected " + want_return +
              ", got " + decl.return_types.front();
    }
  }
  for (const auto &[name, decl] : declared)
    if (!bound.contains(name))
      diff += "\n  otter.lua-only: " + name;
  const std::string diff_text =
      "otter.lua drifted from the api manifest:" + diff;
  CHECK_MESSAGE(diff.empty(), diff_text);

  // The generator is idempotent on the checked-in file: rewriting it in
  // memory must change nothing (the tool wrote it, the test pins it).
  const std::string rewritten =
      otter::script::rewrite_lua_types(text, manifest);
  // A Windows runner's git can hand the checkout CRLF while the generator
  // emits LF; the gate pins canonical semantics, not line endings (the
  // parity parse above already drops \r), so compare \r-stripped on both
  // sides.
  const auto strip_cr = [](const std::string &s) {
    std::string out = s;
    out.erase(std::remove(out.begin(), out.end(), '\r'), out.end());
    return out;
  };
  CHECK_MESSAGE(
      strip_cr(rewritten) == strip_cr(text),
      "otter.lua is not in canonical form; run `xmake gen-lua-types`");
}

TEST_CASE(
    "reload clears and rebuilds: init.lua re-runs, lazy pending returns") {
  Loader_fixture fx;
  const std::string cfg = (std::filesystem::path(fx.dir) / "init.lua").string();
  write_file(cfg, R"lua(
otter.config.set('init_ran', (otter.config.get('init_ran', 0)) + 1)
otter.mode.define("init_mode", { type = "major", extensions = {".im"} })
)lua");
  otter::test::set_env_var("OTTER_CONFIG", cfg.c_str());
  const std::string plugins =
      (std::filesystem::path(fx.dir) / "plugins").string();
  write_file(plugins + "/relazy.lua", R"lua(
otter.plugin.define{ on = {"on_rel"} }
otter.config.set('relazy_ran', (otter.config.get('relazy_ran', 0)) + 1)
)lua");

  otter::script::ScriptEngine engine{nullptr};
  REQUIRE(engine.initialize());
  engine.loader()->load_all("");
  CHECK(script_value<int>(engine, "return otter.config.get('init_ran')") == 1);
  CHECK(engine.mode_manager()->mode_def("init_mode") != nullptr);
  REQUIRE(engine.loader()->pending_count() == 1);

  engine.reload();

  // init.lua re-ran against the rebuilt state (the store was cleared
  // first, so the counter restarts); the mode registry was cleared and
  // refilled by the re-run; the lazy plugin waits again.
  CHECK(script_value<int>(engine, "return otter.config.get('init_ran')") == 1);
  CHECK(engine.mode_manager()->mode_def("init_mode") != nullptr);
  CHECK(engine.loader()->pending_count() == 1);
  // A pending trigger still lands in the reloaded engine.
  (void)engine.emit_hook("on_rel", std::span<const std::string>{});
  engine.tick();
  CHECK(script_value<int>(engine, "return otter.config.get('relazy_ran')") ==
        1);
}

TEST_CASE("keys triggers are recorded but not evaluated in batch A") {
  Loader_fixture fx;
  otter::script::ScriptEngine engine{nullptr};
  REQUIRE(engine.initialize());
  otter::script::ScriptLoader *loader = engine.loader();
  const std::string plugins =
      (std::filesystem::path(fx.dir) / "plugins").string();

  write_file(plugins + "/keyed.lua", R"lua(
otter.plugin.define{ keys = {"<leader>ot"} }
otter.config.set('keyed_ran', true)
)lua");

  loader->load_all("");
  // Recorded in the pending table; nothing evaluates a keys trigger in
  // batch A (dispatch_key wiring lands in batch B), so the plugin keeps
  // waiting through ticks.
  CHECK(loader->pending_count() == 1);
  engine.tick();
  engine.tick();
  CHECK_FALSE(script_value<bool>(
      engine, "return otter.config.get('keyed_ran', false)"));
  CHECK(loader->pending_count() == 1);
}

TEST_CASE("mode lifecycle hooks route through emit_hook") {
  Loader_fixture fx;
  otter::script::ScriptEngine engine{nullptr};
  REQUIRE(engine.initialize());
  otter::script::ScriptLoader *loader = engine.loader();
  const std::string plugins =
      (std::filesystem::path(fx.dir) / "plugins").string();

  // The plugin loads on the FIRST on_minor_mode_enabled hook emission
  // — proof that the A2 mode lifecycle went through the engine's
  // emit_hook wrapper (the A2 direct-dispatch path is gone).
  write_file(plugins + "/modewatch.lua", R"lua(
otter.plugin.define{ on = {"on_minor_mode_enabled"} }
otter.config.set('modewatch_ran', true)
)lua");
  script_ok(engine, R"lua(
otter.mode.define("watched", {
  type = "minor",
  auto_enable = function(doc) return true end,
})
)lua");
  loader->load_all("");
  REQUIRE(loader->pending_count() == 1);

  otter::document::Document doc;
  engine.on_document_opened(doc, "/x/notes.txt");
  // The hook fired during the open (no major -> no auto_enable pass —
  // ruling 11), so open a document WITH a major to make the pass run.
  loader->load_all(""); // rescan: the same pending entry remains
  otter::script::ModeDef org;
  org.name = "org";
  org.type = otter::script::ModeDef::Type::major;
  org.extensions = {".org"};
  engine.mode_manager()->register_mode(std::move(org));
  otter::document::Document doc2;
  engine.on_document_opened(doc2, "/x/notes.org");
  // The enable hook enqueued the plugin mid-open (trigger points only
  // enqueue — ruling 16); the tick drains it.
  engine.tick();
  CHECK(script_value<bool>(engine,
                           "return otter.config.get('modewatch_ran', false)"));
}

// -- batch B1: the rule driver + doc handle lifecycle -------------------------

#include "document/property.h"

namespace {

// Registers a TODO-highlight rule built from Lua helpers: match yields
// one {start, finish, face} per "TODO" occurrence in the line (0-based,
// line-relative), apply adds the span through properties.add with the
// rule's name as the fourth argument. Returns the registry entry count.
void register_todo_rule(otter::script::ScriptEngine &engine, const char *name,
                        sol::state &lua) {
  lua.safe_script(R"(
    function todo_iter(text)
      if not text:find("TODO") then return nil end
      local pos = 0
      return function()
        local from, to = text:find("TODO", pos + 1)
        if not from then return nil end
        pos = to
        return {start = from - 1, finish = to, face = "todo_face"}
      end
    end
    function todo_apply(m, line_start, name)
      otter.properties.add(line_start + m.start, line_start + m.finish,
                           m.face, name)
    end
  )");
  otter::script::RuleDef def;
  def.name = name;
  def.match = lua["todo_iter"];
  def.apply = lua["todo_apply"];
  engine.rules().register_rule(std::move(def));
}

} // namespace

TEST_CASE("the rule driver turns rule matches into lua-rule spans") {
  Engine_fixture fx;
  sol::state &lua = fx.engine.lua_state()->sol();
  register_todo_rule(fx.engine, "todo_rule", lua);
  // Give the buffer a TODO on two lines: "TODO a\nplain\nTODO b".
  fx.doc.erase(0, fx.doc.byte_length());
  fx.doc.insert(0, "TODO a\nplain\nTODO b");

  otter::document::PropertyIntervalTree tree;
  fx.engine.run_visible_rules(fx.doc, 0, fx.doc.byte_length(), tree);

  // The pass leaves no collector residue and restores the writable phase.
  CHECK_FALSE(fx.engine.render_phase());
  CHECK(fx.engine.frame_properties().empty());
  // Both TODOs highlighted: line 0 [0,4), line 2 [13,17) — priority 10,
  // source "lua-rule", and the rule's face string rides as the "face"
  // property for App::draw to resolve against the theme.
  std::vector<otter::document::PropertySpan> spans =
      tree.query(0, fx.doc.byte_length());
  REQUIRE(spans.size() == 2);
  CHECK(spans[0].start_byte == 0);
  CHECK(spans[0].end_byte == 4);
  CHECK(spans[0].source == "lua-rule");
  CHECK(spans[0].priority == 10);
  const auto face = spans[0].props.find("face");
  REQUIRE(face != spans[0].props.end());
  CHECK(std::get<std::string>(face->second) == "todo_face");
  CHECK(spans[1].start_byte == 13);
  CHECK(spans[1].end_byte == 17);
}

TEST_CASE("the rule pass filters rules and survives rule errors") {
  Engine_fixture fx;
  sol::state &lua = fx.engine.lua_state()->sol();
  lua.safe_script(R"(
    COUNT = 0
    function broken_match(text) error("boom") end
    function quiet_match(text) return nil end
    function count_apply(m, ls, name) COUNT = COUNT + 1 end
    function counting_iter(text)
      local n = 0
      return function()
        n = n + 1
        if n > 2 then return nil end
        return {start = 0, finish = 1, face = "f"}
      end
    end
  )");

  // The working rule: its apply counts every match the loop delivers.
  otter::script::RuleDef counter;
  counter.name = "counter";
  counter.match = lua["counting_iter"];
  counter.apply = lua["count_apply"];
  fx.engine.rules().register_rule(std::move(counter));

  // A rule whose match throws must not stop the others.
  otter::script::RuleDef boom;
  boom.name = "boom";
  boom.match = lua["broken_match"];
  boom.apply = lua["count_apply"];
  fx.engine.rules().register_rule(std::move(boom));

  // match returning nil contributes nothing, cleanly.
  otter::script::RuleDef quiet;
  quiet.name = "quiet";
  quiet.match = lua["quiet_match"];
  quiet.apply = lua["count_apply"];
  fx.engine.rules().register_rule(std::move(quiet));

  // A rule for another language never enters the loop (rulings 2/11 via
  // the should_run filter in _internal.rules).
  otter::script::RuleDef foreign;
  foreign.name = "foreign";
  foreign.language = "some-other-language";
  foreign.match = lua["counting_iter"];
  fx.engine.rules().register_rule(std::move(foreign));

  // A disabled rule skips the loop too.
  otter::script::RuleDef off_rule;
  off_rule.name = "off_rule";
  off_rule.match = lua["counting_iter"];
  off_rule.apply = lua["count_apply"];
  off_rule.enabled = false;
  fx.engine.rules().register_rule(std::move(off_rule));

  otter::document::PropertyIntervalTree tree;
  fx.engine.run_visible_rules(fx.doc, 0, fx.doc.byte_length(), tree);

  // The counting rule's apply saw its matches: 2 per line, 3 lines.
  CHECK(script_value<int>(fx.engine, "return COUNT") == 6);
  // boom/quiet/foreign/off_rule contributed nothing (boom's match errors
  // were reported and the frame continued; the filters held).
  CHECK(tree.span_count() == 0);
  CHECK_FALSE(fx.engine.render_phase());
  CHECK(fx.engine.frame_properties().empty());
}

TEST_CASE("a non-string rule error payload still reports and continues") {
  Engine_fixture fx;
  sol::state &lua = fx.engine.lua_state()->sol();
  lua.safe_script(R"(
    COUNT = 0
    function numeric_error(text) error(42) end
    function table_apply(m, ls, name) error({code = 1}) end
    function count_apply(m, ls, name) COUNT = COUNT + 1 end
    function counting_iter(text)
      local n = 0
      return function()
        n = n + 1
        if n > 2 then return nil end
        return {start = 0, finish = 1, face = "f"}
      end
    end
    function single_iter(text)
      local n = 0
      return function()
        n = n + 1
        if n > 1 then return nil end
        return {start = 0, finish = 1, face = "f"}
      end
    end
  )");

  // The working rule must keep counting across the odd payloads.
  otter::script::RuleDef counter;
  counter.name = "counter";
  counter.match = lua["counting_iter"];
  counter.apply = lua["count_apply"];
  fx.engine.rules().register_rule(std::move(counter));

  // error(42): the numeric payload reaches rule_error (tostring'd by the
  // driver), not a second binding type error that aborts the frame.
  otter::script::RuleDef boom_number;
  boom_number.name = "boom_number";
  boom_number.match = lua["numeric_error"];
  fx.engine.rules().register_rule(std::move(boom_number));

  // error({code = 1}) in apply: a table payload, same contract — and the
  // sibling rule's later matches still land.
  otter::script::RuleDef boom_table;
  boom_table.name = "boom_table";
  boom_table.match = lua["single_iter"];
  boom_table.apply = lua["table_apply"];
  fx.engine.rules().register_rule(std::move(boom_table));

  otter::document::PropertyIntervalTree tree;
  fx.engine.run_visible_rules(fx.doc, 0, fx.doc.byte_length(), tree);

  // The counting rule saw all its matches (2 per line, 3 lines): the
  // non-string payloads were reported through rule_error and the frame
  // continued (ruling 3's continue contract). Neither boom rule landed a
  // span, and the render phase is restored.
  CHECK(script_value<int>(fx.engine, "return COUNT") == 6);
  CHECK(tree.span_count() == 0);
  CHECK_FALSE(fx.engine.render_phase());
  CHECK(fx.engine.frame_properties().empty());
}

TEST_CASE("properties.add names rules through the optional fourth argument") {
  Engine_fixture fx;
  fx.engine.set_render_phase(true);
  script_ok(fx.engine, "otter.properties.add(0, 1, 'f', 'my_rule')");
  REQUIRE(fx.engine.frame_properties().size() == 1);
  CHECK(fx.engine.frame_properties()[0].rule_name == "my_rule");
  // nil (or absent) keeps the empty name; the driver's apply wrapper
  // always passes a name, so spans carry it end to end.
  script_ok(fx.engine, "otter.properties.add(1, 2, 'f', nil)");
  REQUIRE(fx.engine.frame_properties().size() == 2);
  CHECK(fx.engine.frame_properties()[1].rule_name.empty());
  CHECK(script_error(fx.engine, "otter.properties.add(2, 3, 'f', 42)")
            .find("rule_name must be a string") != std::string::npos);
  fx.engine.set_render_phase(false);
}

TEST_CASE("closing a document turns its Lua doc objects inert") {
  Engine_fixture fx;
  script_ok(fx.engine, "D = otter._internal.focused_doc()");
  CHECK(script_value<std::string>(fx.engine, "return D:line(0)") == "héllo");
  fx.engine.on_document_closed(fx.doc);
  CHECK(script_error(fx.engine, "return D:line_count()")
            .find("doc object has no document") != std::string::npos);
  CHECK(script_error(fx.engine, "D:insert(0, 'x')")
            .find("doc object has no document") != std::string::npos);
  // The buffer itself stays reachable for the still-open session: a
  // FRESH handle (the sugar, a new focused_doc call) works again.
  CHECK(script_value<int>(fx.engine, "return otter.buffer.line_count()") == 3);
}

TEST_CASE("the rule pass skips quietly without focus, rules or driver") {
  otter::script::ScriptEngine engine{nullptr};
  REQUIRE(engine.initialize());
  otter::document::Document doc;
  doc.insert(0, "some text");
  otter::document::PropertyIntervalTree tree;
  // No rules registered, no focused document: a quiet no-op, no crash.
  engine.run_visible_rules(doc, 0, doc.byte_length(), tree);
  CHECK(tree.span_count() == 0);
  CHECK_FALSE(engine.render_phase());
}

TEST_CASE("the rule pass survives a driver that throws") {
  Engine_fixture fx;
  sol::state &lua = fx.engine.lua_state()->sol();
  register_todo_rule(fx.engine, "todo_rule", lua);
  // Sabotage the driver: the pass must swallow the failure (rate-limited
  // log), restore the writable phase and still keep it a no-op for the
  // frame's property tree.
  fx.engine.lua_state()->sol()["otter"]["_internal"]["run_all_rules"] =
      sol::lua_nil;
  otter::document::PropertyIntervalTree tree;
  fx.engine.run_visible_rules(fx.doc, 0, fx.doc.byte_length(), tree);
  CHECK_FALSE(fx.engine.render_phase());
  CHECK(tree.span_count() == 0);
}

TEST_CASE("otter.rules.register drives the render chain end to end") {
  Engine_fixture fx;
  sol::state &lua = fx.engine.lua_state()->sol();
  lua.safe_script(R"(
    function iter(text)
      if not text:find("TODO") then return nil end
      local pos = 0
      return function()
        local from, to = text:find("TODO", pos + 1)
        if not from then return nil end
        pos = to
        return {start = from - 1, finish = to, face = "todo_face"}
      end
    end
    function apply_fn(m, ls, name)
      otter.properties.add(ls + m.start, ls + m.finish, m.face, name)
    end
  )");
  script_ok(fx.engine, R"(
    otter.rules.register("lua_todo", {
      match = iter, apply = apply_fn, language = nil, modes = nil,
    })
  )");
  fx.doc.erase(0, fx.doc.byte_length());
  fx.doc.insert(0, "TODO a\nplain\nTODO b");

  otter::document::PropertyIntervalTree tree;
  fx.engine.run_visible_rules(fx.doc, 0, fx.doc.byte_length(), tree);
  REQUIRE(tree.span_count() == 2);
  std::vector<otter::document::PropertySpan> spans = tree.query(0, 19);
  CHECK(spans[0].start_byte == 0);
  CHECK(spans[0].end_byte == 4);
  CHECK(spans[0].source == "lua-rule");
  CHECK(spans[1].start_byte == 13);
  CHECK(spans[1].end_byte == 17);

  // list() answers the registered rules without their functions.
  CHECK(script_value<std::string>(
            fx.engine, "return otter.rules.list()[1].name") == "lua_todo");
  CHECK(script_value<bool>(fx.engine, "return otter.rules.list()[1].enabled"));
  CHECK(script_value<int>(fx.engine, "return otter.rules.list()[1].order") ==
        0);

  // disable stops the rule, enable brings it back.
  script_ok(fx.engine, "otter.rules.disable(\"lua_todo\")");
  CHECK(script_value<bool>(fx.engine, "return otter.rules.list()[1].enabled") ==
        false);
  otter::document::PropertyIntervalTree off_tree;
  fx.engine.run_visible_rules(fx.doc, 0, fx.doc.byte_length(), off_tree);
  CHECK(off_tree.span_count() == 0);

  CHECK(
      script_value<bool>(fx.engine, "return otter.rules.enable(\"lua_todo\")"));
  otter::document::PropertyIntervalTree back_tree;
  fx.engine.run_visible_rules(fx.doc, 0, fx.doc.byte_length(), back_tree);
  CHECK(back_tree.span_count() == 2);

  // unregister removes it; unknown names answer false everywhere.
  CHECK(script_value<bool>(fx.engine,
                           "return otter.rules.unregister(\"lua_todo\")"));
  otter::document::PropertyIntervalTree gone_tree;
  fx.engine.run_visible_rules(fx.doc, 0, fx.doc.byte_length(), gone_tree);
  CHECK(gone_tree.span_count() == 0);
  CHECK(script_value<int>(fx.engine, "return #otter.rules.list()") == 0);
  CHECK_FALSE(script_value<bool>(
      fx.engine, "return otter.rules.unregister(\"lua_todo\")"));
  CHECK_FALSE(
      script_value<bool>(fx.engine, "return otter.rules.enable(\"nonesuch\")"));
  CHECK_FALSE(script_value<bool>(fx.engine,
                                 "return otter.rules.disable(\"nonesuch\")"));

  // A bad spec surfaces as a script error carrying the validator's
  // message (match/apply required, scope vocabulary, filter types).
  CHECK(
      script_error(fx.engine,
                   "otter.rules.register('bad', {match = 1, apply = apply_fn})")
          .find("match = function required") != std::string::npos);
  CHECK(script_error(fx.engine, "otter.rules.register('bad', {match = iter})")
            .find("apply = function required") != std::string::npos);
  CHECK(script_error(
            fx.engine,
            "otter.rules.register('bad', {match = iter, apply = apply_fn, "
            "scope = 'char'})")
            .find("scope must be") != std::string::npos);
  CHECK(script_error(
            fx.engine,
            "otter.rules.register('bad', {match = iter, apply = apply_fn, "
            "language = 5})")
            .find("language must be a string or nil") != std::string::npos);
  CHECK(script_error(
            fx.engine,
            "otter.rules.register('bad', {match = iter, apply = apply_fn, "
            "modes = 'org'})")
            .find("modes must be a table of strings") != std::string::npos);
  CHECK(script_error(
            fx.engine,
            "otter.rules.register('bad', {match = iter, apply = apply_fn, "
            "modes = {'org', 5}})")
            .find("modes must be a table of strings") != std::string::npos);

  // The filters that DO pass reach the registry intact.
  script_ok(fx.engine, R"(
    otter.rules.register("filtered", {
      match = iter, apply = apply_fn,
      scope = "line", language = "org", modes = {"org", "markdown"}, order = 3,
    })
  )");
  CHECK(script_value<std::string>(
            fx.engine, "return otter.rules.list()[1].language") == "org");
  CHECK(script_value<std::string>(
            fx.engine, "return otter.rules.list()[1].scope") == "line");
  CHECK(script_value<std::string>(
            fx.engine, "return otter.rules.list()[1].modes[1]") == "org");
  CHECK(script_value<std::string>(
            fx.engine, "return otter.rules.list()[1].modes[2]") == "markdown");
  CHECK(script_value<int>(fx.engine, "return otter.rules.list()[1].order") ==
        3);

  // Re-registering the same name replaces (the registry's warning is the
  // C++ side's own contract, already pinned by its test).
  script_ok(fx.engine, R"(
    otter.rules.register("filtered", {
      match = iter, apply = apply_fn, order = 7,
    })
  )");
  CHECK(script_value<int>(fx.engine, "return #otter.rules.list()") == 1);
  CHECK(script_value<int>(fx.engine, "return otter.rules.list()[1].order") ==
        7);
  CHECK(script_value<std::string>(
            fx.engine, "return otter.rules.list()[1].language") == "");
}

TEST_CASE("a true match applies once and hands apply the line text") {
  Engine_fixture fx;
  sol::state &lua = fx.engine.lua_state()->sol();
  lua.safe_script(R"(
    HITS = 0
    SEEN = nil
    function any_line(text) return true end
    function record_line(m, line_start, name, text)
      HITS = HITS + 1
      SEEN = text
      otter.properties.add(line_start, line_start + 1, "hl", name)
    end
  )");
  script_ok(fx.engine, R"(
    otter.rules.register("true_match",
      {match = any_line, apply = record_line})
  )");
  fx.doc.erase(0, fx.doc.byte_length());
  fx.doc.insert(0, "aa\nbb");

  otter::document::PropertyIntervalTree tree;
  fx.engine.run_visible_rules(fx.doc, 0, fx.doc.byte_length(), tree);
  // `true` means one apply per line, and each call sees that line's text.
  CHECK(script_value<int>(fx.engine, "return HITS") == 2);
  CHECK(script_value<std::string>(fx.engine, "return SEEN") == "bb");
  CHECK(tree.span_count() == 2);
}

TEST_CASE("statusline_text answers, falls back and survives errors") {
  Engine_fixture fx;
  sol::state &lua = fx.engine.lua_state()->sol();
  otter::script::Statusline_material material;
  material.mode_badge = "NORMAL";
  material.line = 3;
  material.col = 7;
  material.line_count = 42;
  material.path = "/tmp/x.txt";
  material.dirty = true;

  // No slot: empty (the App draws its built-in status bar).
  CHECK(fx.engine.statusline_text(material).empty());

  // A value slot receives the material as the ed table.
  lua.script(R"(
    otter.slots.register("statusline.render", function(ed)
      return ed.mode_badge .. " " .. ed.line .. ":" .. ed.col .. " " ..
             ed.line_count .. " " .. tostring(ed.dirty) .. " " .. ed.path
    end)
  )");
  CHECK(fx.engine.statusline_text(material) == "NORMAL 3:7 42 true /tmp/x.txt");

  // An explicit nil falls back; a wrong-typed answer too.
  lua.script(R"(otter.slots.register("statusline.render", function(ed)
    return nil
  end))");
  CHECK(fx.engine.statusline_text(material).empty());
  lua.script(R"(otter.slots.register("statusline.render", function(ed)
    return 42
  end))");
  CHECK(fx.engine.statusline_text(material).empty());

  // An erroring slot degrades to empty (and keeps the engine alive).
  lua.script(R"(otter.slots.register("statusline.render", function(ed)
    error("boom")
  end))");
  CHECK(fx.engine.statusline_text(material).empty());
  CHECK(fx.engine.statusline_text(material).empty());

  // A mode-registered slot answers only on its own layer.
  lua.script(R"(
    otter.slots.register("statusline.render", function(ed)
      return "org line"
    end, { mode = "org" })
  )");
  CHECK(fx.engine.statusline_text(material).empty()); // no mode: global miss
}

TEST_CASE("indent_columns and hover_content walk the slot registry") {
  Engine_fixture fx;
  sol::state &lua = fx.engine.lua_state()->sol();

  // No slot: the built-in defaults apply.
  CHECK(fx.engine.indent_columns(fx.doc, 1, 0) == -1);
  CHECK_FALSE(fx.engine.hover_content(fx.doc, 4).has_value());

  lua.script(R"(
    otter.slots.register("indent.compute", function(line, prev_line, doc)
      return line * 2
    end)
    otter.slots.register("hover.content", function(doc, byte)
      return "h:" .. byte
    end)
  )");
  CHECK(fx.engine.indent_columns(fx.doc, 3, 2) == 6);
  CHECK(fx.engine.hover_content(fx.doc, 4).value() == "h:4");

  // nil / error / non-number answers drop to the defaults.
  lua.script(R"(otter.slots.register("indent.compute", function()
    return nil
  end))");
  CHECK(fx.engine.indent_columns(fx.doc, 3, 2) == -1);
  lua.script(R"(otter.slots.register("indent.compute", function()
    error("bad")
  end))");
  CHECK(fx.engine.indent_columns(fx.doc, 3, 2) == -1);

  // An unfocused document is served by the defaults alone.
  otter::document::Document other;
  CHECK(fx.engine.indent_columns(other, 1, 0) == -1);
  CHECK_FALSE(fx.engine.hover_content(other, 0).has_value());
}

// -- batch C1: the unified API names ----------------------------------------

TEST_CASE("otter.slot is the canonical name, otter.slots its alias") {
  Engine_fixture fx;
  sol::state &lua = fx.engine.lua_state()->sol();

  // The same table under both names — the compatibility alias hands out
  // the very same registration functions.
  CHECK(script_value<bool>(fx.engine, "return otter.slot == otter.slots"));
  CHECK(script_value<bool>(fx.engine,
                           "return type(otter.slot.register) == 'function'"));
  CHECK(script_value<bool>(
      fx.engine, "return type(otter.slots.unregister) == 'function'"));

  // otter.slot drives the slot registry (the indent.compute ask-point).
  script_ok(fx.engine, R"(
    otter.slot.register("indent.compute", function(line, prev_line, doc)
      return line * 2
    end)
  )");
  CHECK(fx.engine.indent_columns(fx.doc, 3, 2) == 6);

  // The alias reaches the same registration point: re-registering through
  // otter.slots REPLACES the point.
  script_ok(fx.engine, R"(
    otter.slots.register("indent.compute", function(line, prev_line, doc)
      return line * 4
    end)
  )");
  CHECK(fx.engine.indent_columns(fx.doc, 3, 2) == 12);

  // Unregister through one name; the registry loses the point.
  script_ok(fx.engine, "otter.slot.unregister(\"indent.compute\")");
  CHECK(fx.engine.indent_columns(fx.doc, 3, 2) == -1);

  // And otter.slots can re-arm it again.
  script_ok(fx.engine, R"(
    otter.slots.register("indent.compute", function()
      return 9
    end)
  )");
  CHECK(fx.engine.indent_columns(fx.doc, 3, 2) == 9);
}

// -- batch C2: runtime grammar loading ----------------------------------------

#include "platform/c_toolchain.h"
#include "script/language_bindings.h"
#include "syntax/syntax.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <thread>

namespace {

// The vendored hosts grammar, shipped next to the binary (see tests.lua's
// ship_grammar_fixture).
std::filesystem::path hosts_fixture() {
  return otter::platform::executable_dir() / "grammar_fixtures" / "hosts";
}

// True when the fixture was shipped; the C2 cases REQUIRE it up front.
bool grammar_fixture_shipped() {
  std::error_code ec;
  return std::filesystem::is_regular_file(hosts_fixture() / "src" / "parser.c",
                                          ec);
}

// Drains the engine until `until` holds or the deadline passes (the
// grammar loader completes on a background thread; the main thread only
// sees it through tick).
bool wait_until_loaded(otter::script::ScriptEngine &engine,
                       const char *lua_expr, std::chrono::milliseconds budget) {
  const auto deadline = std::chrono::steady_clock::now() + budget;
  while (std::chrono::steady_clock::now() < deadline) {
    engine.tick();
    if (script_value<bool>(engine, lua_expr))
      return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return script_value<bool>(engine, lua_expr);
}

// A minimal ABI-14 TSLanguage stand-in: enough of the struct for the
// registry's ABI gate to read `.version` (the layout's first field).
struct Fake_language_base {
  std::uint32_t version;
};

// Restores an environment variable when the case scope ends (doctest runs
// cases in declaration order in one process; the env is global).
struct Env_restore {
  const char *name;
  std::string saved;
  explicit Env_restore(const char *n)
      : name(n), saved(otter::platform::env_var(name).value_or("")) {}
  ~Env_restore() {
    if (saved.empty())
      otter::test::unset_env_var(name);
    else
      otter::test::set_env_var(name, saved.c_str());
  }
};

} // namespace

TEST_CASE("otter.language.register compiles a grammar and serves spans end "
          "to end") {
  REQUIRE_MESSAGE(grammar_fixture_shipped(),
                  "the grammar fixture was not shipped next to the binary");
  otter::test::set_env_var(
      "OTTER_CACHE_DIR",
      otter::test::fresh_temp_dir("otter_script_grammar").c_str());
  Env_restore restore_cache("OTTER_CACHE_DIR");

  Engine_fixture fx;
  otter::syntax::Syntax_engine syntax;
  fx.engine.set_syntax(&syntax);
  std::vector<std::string> notices;
  fx.engine.set_notice_channel(
      [&](const std::string &text) { notices.push_back(text); });

  script_ok(fx.engine, "LOADED = nil; "
                       "otter.event.on('on_language_loaded', function(name) "
                       "LOADED = name end)");
  // The fixture path rides in as a global; the chunk stays a plain literal.
  fx.engine.lua_state()->sol()["FIXTURE"] = hosts_fixture().string();
  script_ok(fx.engine, R"(
    otter.language.register('hosts', {
      source = FIXTURE,
      highlights = FIXTURE .. '/queries/highlights.scm',
      extensions = {'.hosts'},
    })
  )");
  const bool loaded = wait_until_loaded(fx.engine, "return LOADED == 'hosts'",
                                        std::chrono::seconds(30));
  std::string why = "on_language_loaded never fired";
  if (!notices.empty())
    why += ": " + notices.front();
  REQUIRE_MESSAGE(loaded, why);
  CHECK(notices.empty());

  // The registry knows the language and its extension (dot stripped).
  const auto *entry =
      otter::syntax::Language_registry::instance().find("hosts");
  REQUIRE(entry != nullptr);
  REQUIRE(entry->extensions.size() == 1);
  CHECK(entry->extensions[0] == "hosts");
  CHECK(otter::syntax::language_for_path("demo.hosts") == "hosts");

  // The built syntax engine parses and highlights through the registry:
  // "127.0.0.1 otter\n" = ip [0,9) + host [10,15).
  fx.doc.erase(0, fx.doc.byte_length());
  fx.doc.insert(0, "127.0.0.1 otter\n");
  REQUIRE(syntax.open("hosts", fx.doc).has_value());
  const auto spans = syntax.highlight_spans(0, fx.doc.byte_length());
  REQUIRE(spans.size() >= 2);
  CHECK(spans[0].start_byte == 0);
  CHECK(spans[0].end_byte == 9);
  CHECK(spans[0].scope == "type"); // (ip) @type

  // otter.ts.spans serves the same rows to Lua.
  script_ok(fx.engine, "SPANS = otter.ts.spans(0, otter.buffer.byte_length())");
  CHECK(script_value<int>(fx.engine, "return #SPANS") >= 2);
  CHECK(script_value<int>(fx.engine, "return SPANS[1].start") == 0);
  CHECK(script_value<int>(fx.engine, "return SPANS[1].finish") == 9);
  CHECK(script_value<std::string>(fx.engine, "return SPANS[1].scope") ==
        "type");
  CHECK(script_value<std::string>(fx.engine, "return SPANS[2].scope") ==
        "variable"); // (host) @variable

  // One compile ran; the second register hits the mtime cache (the
  // replaced registration warns through the registry, the loader compiles
  // nothing).
  const std::size_t compiled_once = fx.engine.grammar_loader()->compile_count();
  CHECK(compiled_once == 1);
  fx.engine.lua_state()->sol()["FIXTURE"] = hosts_fixture().string();
  script_ok(fx.engine, R"(
    otter.language.register('hosts', {
      source = FIXTURE,
      highlights = FIXTURE .. '/queries/highlights.scm',
      extensions = {'.hosts'},
    })
  )");
  REQUIRE(wait_until_loaded(fx.engine, "return LOADED == 'hosts'",
                            std::chrono::seconds(30)));
  CHECK(fx.engine.grammar_loader()->compile_count() == compiled_once);
  syntax.close();
}

TEST_CASE("otter.language.register validates the spec up front") {
  Engine_fixture fx;
  const std::string fixture = hosts_fixture().string();
  fx.engine.lua_state()->sol()["FIXTURE"] = fixture;
  fx.engine.lua_state()->sol()["FIXTURE_Q"] =
      (hosts_fixture() / "queries").string();

  // Unknown name shape, missing src/parser.c, wrong field types: each
  // rejection names its reason (script_error expects the failure).
  const auto check_err = [&](const std::string &code, const char *needle) {
    const std::string err = script_error(fx.engine, code.c_str());
    CHECK_MESSAGE(err.find(needle) != std::string::npos, err);
  };
  check_err("otter.language.register('bad name!', {})",
            "letters, digits or underscores");
  check_err("otter.language.register('nope', {source = '/no/such/dir', "
            "extensions = {'x'}})",
            "not a directory");
  check_err("otter.language.register('nope2', {source = FIXTURE_Q, "
            "extensions = {'x'}})",
            "src/parser.c");
  check_err("otter.language.register('nope3', {source = FIXTURE_Q .. "
            "'/highlights.scm', extensions = {'x'}})",
            "not a directory");
  // The fixture path rides in as a long-bracket string: a Windows path
  // contains backslashes, which a quoted Lua literal would eat as escapes.
  check_err(std::string("otter.language.register('nope4', {source = [[") +
                fixture + "]]})",
            "extensions");
  check_err(std::string("otter.language.register('nope5', {source = [[") +
                fixture + "]], extensions = {'ok', 42}})",
            "table of strings");
}

TEST_CASE("a missing compiler fails the load with a notice and leaves "
          "built-ins alone") {
  REQUIRE_MESSAGE(grammar_fixture_shipped(),
                  "the grammar fixture was not shipped next to the binary");
  otter::test::set_env_var(
      "OTTER_CACHE_DIR",
      otter::test::fresh_temp_dir("otter_script_grammar_nomcc").c_str());
  otter::test::set_env_var("CC", "/no/such/compiler-xyz");
  Env_restore restore_cache("OTTER_CACHE_DIR");
  Env_restore restore_cc("CC");

  Engine_fixture fx;
  std::vector<std::string> notices;
  fx.engine.set_notice_channel(
      [&](const std::string &text) { notices.push_back(text); });
  script_ok(fx.engine, "LOADED = nil; "
                       "otter.event.on('on_language_loaded', function(name) "
                       "LOADED = name end)");
  fx.engine.lua_state()->sol()["FIXTURE"] = hosts_fixture().string();
  script_ok(fx.engine, R"(
    otter.language.register('nomcc', {
      source = FIXTURE,
      extensions = {'hosts'},
    })
  )");
  // The failure is one drain away (the probe fails before any compile).
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(30);
  while (notices.empty() && std::chrono::steady_clock::now() < deadline) {
    fx.engine.tick();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  REQUIRE(notices.size() == 1);
  CHECK(notices[0].find("nomcc") != std::string::npos);
  CHECK(notices[0].find("failed to load") != std::string::npos);
  CHECK(script_value<bool>(fx.engine, "return LOADED == nil"));
  CHECK(otter::syntax::Language_registry::instance().find("nomcc") == nullptr);

  // Built-ins untouched: the manifest table still maps extensions, and a
  // previously loaded runtime language (an earlier case's) still parses.
  CHECK(otter::syntax::language_for_path("x.json") == "json");
  CHECK(otter::syntax::builtin_grammar("json") != nullptr);
}

TEST_CASE("the registry rejects an out-of-range ABI version") {
  // A TSLanguage stand-in whose .version is above the compatible range.
  Fake_language_base future{0x7fff'0000u};
  otter::platform::Dynamic_library no_library;
  auto rejected = otter::syntax::Language_registry::instance().register_runtime(
      "abi_reject", reinterpret_cast<const TSLanguage *>(&future), {"x"}, "",
      std::move(no_library));
  REQUIRE_FALSE(rejected.has_value());
  CHECK(otter::syntax::message(rejected.error()) ==
        "grammar for 'abi_reject' has an incompatible ABI: runtime language");
  CHECK(otter::syntax::Language_registry::instance().find("abi_reject") ==
        nullptr);

  // ... and below it.
  Fake_language_base ancient{1u};
  rejected = otter::syntax::Language_registry::instance().register_runtime(
      "abi_reject", reinterpret_cast<const TSLanguage *>(&ancient), {"x"}, "",
      otter::platform::Dynamic_library{});
  CHECK_FALSE(rejected.has_value());
}

// -- P4: Lua action registry + otter.message.post opts.actions --------------

TEST_CASE("action registry: generation tagging and run outcomes") {
  using Outcome = otter::script::ActionRegistry::Outcome;
  sol::state lua;
  lua.open_libraries(sol::lib::base);
  lua.script(R"lua(
    runs_a = 0
    runs_b = 0
    function action_a() runs_a = runs_a + 1 end
    function action_b() runs_b = runs_b + 1 end
    function action_error() error("boom") end
  )lua");

  otter::script::ActionRegistry registry;
  const std::uint64_t ref_a = registry.add("A", "r", lua["action_a"]);
  CHECK(ref_a != 0);
  CHECK(registry.generation_of(ref_a) == registry.generation());
  CHECK(registry.alive(ref_a));
  CHECK_FALSE(registry.alive(0));
  CHECK(registry.run(ref_a) == Outcome::ran);
  CHECK(lua["runs_a"].get<int>() == 1);

  // Rollback: rows copied into a snapshot survive, rows added later are
  // gone on the SAME generation (a rollback never bumps it).
  auto snapshot = registry.snapshot();
  const std::uint64_t ref_b = registry.add("B", "", lua["action_b"]);
  CHECK(ref_b != ref_a);
  CHECK(registry.generation_of(ref_b) == registry.generation_of(ref_a));
  CHECK(registry.size() == 2);
  registry.restore(std::move(snapshot));
  CHECK(registry.alive(ref_a));
  CHECK_FALSE(registry.alive(ref_b));
  CHECK(registry.run(ref_b) == Outcome::gone);
  CHECK(registry.run(ref_a) == Outcome::ran);
  CHECK(lua["runs_b"].get<int>() == 0);

  // Reload: the generation bump + clear makes every old ref stale.
  const std::uint64_t generation_before = registry.generation();
  registry.next_generation();
  registry.clear();
  CHECK(registry.generation() == generation_before + 1);
  CHECK_FALSE(registry.alive(ref_a));
  CHECK(registry.run(ref_a) == Outcome::stale_generation);

  // The rebuilt generation is alive; ids stay monotonic across generations.
  const std::uint64_t ref_c = registry.add("C", "", lua["action_a"]);
  CHECK(registry.generation_of(ref_c) == registry.generation());
  CHECK(ref_c != ref_a);
  CHECK(registry.run(ref_c) == Outcome::ran);
  CHECK(lua["runs_a"].get<int>() == 3);

  // A raising action still reports `ran`: the App never sees an exception.
  const std::uint64_t ref_err = registry.add("E", "", lua["action_error"]);
  CHECK(registry.run(ref_err) == Outcome::ran);

  // An unknown id in the live generation reads as gone, never dereferenced.
  CHECK(registry.run((registry.generation() << 32) | 9999) == Outcome::gone);
}

TEST_CASE("otter.message.post opts.actions validation matrix") {
  Quiet_app_env quiet_env;
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  REQUIRE(app.notifications().current() == nullptr);
  sol::state_view view(app.script()->lua_state()->raw());
  otter::script::ActionRegistry &registry = app.script()->actions();

  const auto run = [&](const std::string &expression) -> sol::object {
    const sol::protected_function_result r =
        view.safe_script("return " + expression, sol::script_pass_on_error);
    const std::string failure = r.valid() ? std::string{} : error_text(r);
    REQUIRE_MESSAGE(r.valid(), failure);
    return r.get<sol::object>(0);
  };
  const auto history_size = [&] {
    return app.notifications().history().size();
  };
  const auto rows = [&] { return registry.size(); };
  const auto rejected = [&](const std::string &expression) {
    const std::size_t before_history = history_size();
    const std::size_t before_rows = rows();
    const sol::object result = run(expression);
    CHECK(result.get_type() == sol::type::boolean);
    CHECK_FALSE(result.as<bool>());
    CHECK(history_size() == before_history);
    CHECK(rows() == before_rows);
    CHECK(app.popup_count() == 0);
  };

  // A plain post keeps the toast path: no card and no registry row.
  const sol::object plain = run(R"(otter.message.post("info", "plain"))");
  CHECK(plain.get_type() == sol::type::number);
  CHECK(rows() == 0);
  CHECK(app.popup_count() == 0);
  REQUIRE(app.notifications().current() != nullptr);
  const std::uint64_t toast_id = app.notifications().current()->id;

  // Every invalid shape is one false, with nothing recorded or opened.
  rejected(R"(otter.message.post("info", "m", { actions = "nope" }))");
  rejected(R"(otter.message.post("info", "m", { actions = {} }))");
  rejected(R"(otter.message.post("info", "m", { actions = {
    { label = "a", run = function() end },
    { label = "b", run = function() end },
    { label = "c", run = function() end },
    { label = "d", run = function() end },
    { label = "e", run = function() end },
    { label = "f", run = function() end },
    { label = "g", run = function() end },
    { label = "h", run = function() end },
    { label = "i", run = function() end },
    { label = "j", run = function() end },
  } }))");
  rejected(R"(otter.message.post("info", "m", { actions = { "row" } }))");
  rejected(R"(otter.message.post("info", "m", { actions = {
    { run = function() end },
  } }))");
  rejected(R"(otter.message.post("info", "m", { actions = {
    { label = "", run = function() end },
  } }))");
  rejected(R"(otter.message.post("info", "m", { actions = {
    { label = 1, run = function() end },
  } }))");
  rejected(R"(otter.message.post("info", "m", { actions = {
    { label = "a" },
  } }))");
  rejected(R"(otter.message.post("info", "m", { actions = {
    { label = "a", run = 1 },
  } }))");
  rejected(R"(otter.message.post("info", "m", { actions = {
    { label = "a", run = function() end, key = 1 },
  } }))");
  rejected(R"(otter.message.post("info", "m", { actions = {
    { label = "a", run = function() end, key = "ab" },
  } }))");
  rejected(R"(otter.message.post("info", "m", { actions = {
    { label = "a", run = function() end, key = "1" },
  } }))");
  rejected(R"(otter.message.post("info", "m", { actions = {
    { label = "a", run = function() end, key = " " },
  } }))");
  rejected(R"(otter.message.post("info", "m", { actions = {
    { label = "a", run = function() end, key = "R" },
  } }))");
  rejected(R"(otter.message.post("info", "m", { actions = {
    { label = "a", run = function() end, key = "y" },
  } }))");
  rejected(R"(otter.message.post("info", "m", { actions = {
    { label = "a", run = function() end, key = "r" },
    { label = "b", run = function() end, key = "r" },
  } }))");

  // A valid table records one history row and opens one modal action card;
  // the visible toast lane is untouched.
  const sol::object posted = run(R"(otter.message.post("warn", "Save failed", {
    detail = "disk full",
    source = "lua",
    actions = { { label = "Retry save", run = function() end, key = "r" } },
  }))");
  REQUIRE(posted.get_type() == sol::type::number);
  CHECK(posted.as<double>() > 0);
  CHECK(rows() == 1);
  CHECK(history_size() == 2);
  CHECK(app.popup_count() == 1);
  CHECK(app.popup_modal_active());
  CHECK(app.states().active_name() == "popup");
  CHECK(app.popup_action_count() == 1);
  CHECK(app.popup_selected_action() == 0);
  const otter::app::Message &row = app.notifications().history().front();
  CHECK(row.text == "Save failed");
  CHECK(row.detail == "disk full");
  CHECK(row.source == "lua");
  CHECK(row.severity == otter::app::Severity::warn);
  REQUIRE(app.notifications().current() != nullptr);
  CHECK(app.notifications().current()->id == toast_id);
  CHECK(app.notifications().current()->text == "plain");

  app.popup_dismiss(false); // drop the card so the case leaves clean UI state
  CHECK(app.popup_count() == 0);
  CHECK(app.states().active_name().empty());
}

TEST_CASE("otter.message.configure sets the popup anchor") {
  Quiet_app_env quiet_env;
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  sol::state_view view(app.script()->lua_state()->raw());
  const auto run = [&](const std::string &expression) -> sol::object {
    const sol::protected_function_result r =
        view.safe_script("return " + expression, sol::script_pass_on_error);
    REQUIRE(r.valid());
    return r.get<sol::object>(0);
  };

  CHECK(app.popup_anchor() == otter::app::Popup_anchor::top_right);
  const sol::object ok =
      run(R"(otter.message.configure({ popup_position = "bottom-right" }))");
  CHECK(ok.get_type() == sol::type::boolean);
  CHECK(ok.as<bool>());
  CHECK(app.popup_anchor() == otter::app::Popup_anchor::bottom_right);

  // An unknown name or a non-string keeps the last good anchor.
  const sol::object bad =
      run(R"(otter.message.configure({ popup_position = "middle" }))");
  CHECK_FALSE(bad.as<bool>());
  CHECK(app.popup_anchor() == otter::app::Popup_anchor::bottom_right);
  const sol::object wrong_type =
      run(R"(otter.message.configure({ popup_position = 1 }))");
  CHECK_FALSE(wrong_type.as<bool>());
  CHECK(app.popup_anchor() == otter::app::Popup_anchor::bottom_right);

  // No options is a harmless no-op.
  const sol::object empty = run(R"(otter.message.configure())");
  CHECK(empty.as<bool>());
  CHECK(app.popup_anchor() == otter::app::Popup_anchor::bottom_right);
}

TEST_CASE("otter.editor.configure sets the text padding") {
  Quiet_app_env quiet_env;
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  sol::state_view view(app.script()->lua_state()->raw());
  const auto run = [&](const std::string &expression) -> sol::object {
    const sol::protected_function_result r =
        view.safe_script("return " + expression, sol::script_pass_on_error);
    REQUIRE(r.valid());
    return r.get<sol::object>(0);
  };

  const auto defaults = app.editor_panel().padding();
  CHECK(defaults.top == 8.0f);
  CHECK(defaults.bottom == 4.0f);
  CHECK(defaults.left == 40.0f);
  CHECK(defaults.right == 0.0f);

  const sol::object ok = run(R"(otter.editor.configure({
    padding = { top = 12, bottom = 4, left = 16, right = 8 },
  }))");
  CHECK(ok.get_type() == sol::type::boolean);
  CHECK(ok.as<bool>());
  const auto set = app.editor_panel().padding();
  CHECK(set.top == 12.0f);
  CHECK(set.bottom == 4.0f);
  CHECK(set.left == 16.0f);
  CHECK(set.right == 8.0f);

  // Omitted fields keep their value; a bad field changes nothing.
  CHECK(
      run(R"(otter.editor.configure({ padding = { top = 20 } }))").as<bool>());
  CHECK(app.editor_panel().padding().top == 20.0f);
  CHECK(app.editor_panel().padding().left == 16.0f);
  CHECK_FALSE(run(R"(otter.editor.configure({ padding = { left = 1000 } }))")
                  .as<bool>());
  CHECK(app.editor_panel().padding().left == 16.0f);
  CHECK_FALSE(
      run(R"(otter.editor.configure({ padding = { top = "x" } }))").as<bool>());
  CHECK(app.editor_panel().padding().top == 20.0f);
  CHECK_FALSE(run(R"(otter.editor.configure({ padding = 3 }))").as<bool>());
  CHECK(run(R"(otter.editor.configure())").as<bool>());
}

TEST_CASE("otter.message.post accepts the full nine actions") {
  Quiet_app_env quiet_env;
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  sol::state_view view(app.script()->lua_state()->raw());
  const sol::protected_function_result r = view.safe_script(
      R"(return otter.message.post("info", "nine", {
        actions = (function()
          local t = {}
          for i = 1, 9 do
            t[i] = { label = "a" .. i, run = function() end }
          end
          return t
        end)(),
      }))",
      sol::script_pass_on_error);
  REQUIRE(r.valid());
  const sol::object posted = r.get<sol::object>(0);
  CHECK(posted.get_type() == sol::type::number);
  CHECK(app.script()->actions().size() == 9);
  CHECK(app.popup_count() == 1);
  CHECK(app.popup_modal_active());
  CHECK(app.popup_action_count() == 9);
  CHECK(app.popup_selected_action() == 0);
  app.popup_dismiss(false);
  CHECK(app.popup_count() == 0);
  CHECK(app.states().active_name().empty());
}

// -- F5: otter.tab / otter.session -------------------------------------------
// The expressions run through the shared script_value helper (extended
// with the std::string code overload) against the app's engine.

TEST_CASE("otter.tab getters read the tab list") {
  Quiet_app_env quiet_env;
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  sol::state_view view(app.script()->lua_state()->raw());

  // The startup seed: one clean untitled tab, empty-list fallbacks below.
  CHECK(script_value<int>(*app.script(), "return otter.tab.count()") == 1);
  CHECK(script_value<int>(*app.script(), "return otter.tab.active_index()") ==
        0);
  CHECK(script_value<int>(*app.script(), "return #otter.tab.list()") == 1);

  const std::string dir = otter::test::fresh_temp_dir("otter_tab_getters");
  const std::string a = dir + "/a.cpp";
  const std::string b = dir + "/b.lua";
  write_file(a, "one\ntwo\nthree\n");
  write_file(b, "x = 1\ny = 2\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.load_file(b));

  CHECK(script_value<int>(*app.script(), "return otter.tab.count()") == 2);
  CHECK(script_value<int>(*app.script(), "return otter.tab.active_index()") ==
        1);

  // The active row's full shape. b.lua's caret sits at byte 0.
  CHECK(script_value<std::string>(*app.script(),
                                  "return otter.tab.active().path") == b);
  CHECK(script_value<std::string>(*app.script(),
                                  "return otter.tab.active().name") == "b.lua");
  CHECK(script_value<std::string>(
            *app.script(), "return otter.tab.active().language") == "lua");
  CHECK(
      script_value<bool>(*app.script(), "return otter.tab.active().is_active"));
  CHECK_FALSE(script_value<bool>(*app.script(),
                                 "return otter.tab.active().is_untitled"));
  CHECK_FALSE(
      script_value<bool>(*app.script(), "return otter.tab.active().modified"));
  CHECK(script_value<int>(*app.script(), "return otter.tab.active().index") ==
        1);
  CHECK(script_value<int>(*app.script(),
                          "return otter.tab.active().cursor_line") == 1);
  CHECK(script_value<int>(*app.script(),
                          "return otter.tab.active().cursor_col") == 1);

  // The background row keeps its own state: move a.cpp's caret, switch to
  // it, park the caret on the third line, switch back.
  REQUIRE(app.switch_tab(0));
  REQUIRE(app.editor().select_range(10, 10)); // line 2, char 2 (0-based)
  REQUIRE(app.switch_tab(1));
  CHECK(script_value<int>(*app.script(),
                          "return otter.tab.list()[1].cursor_line") == 3);
  CHECK(script_value<int>(*app.script(),
                          "return otter.tab.list()[1].cursor_col") == 3);
  CHECK(script_value<std::string>(*app.script(),
                                  "return otter.tab.list()[1].path") == a);
  CHECK(script_value<std::string>(
            *app.script(), "return otter.tab.list()[1].language") == "cpp");
  CHECK_FALSE(script_value<bool>(*app.script(),
                                 "return otter.tab.list()[1].is_active"));
  CHECK(script_value<bool>(*app.script(),
                           "return otter.tab.list()[2].is_active"));

  // An untitled row: close both file tabs; the last close swaps in a fresh
  // untitled one ("Untitled", empty path, no language).
  REQUIRE(app.close_tab(1));
  REQUIRE(app.close_tab(0));
  CHECK(script_value<int>(*app.script(), "return otter.tab.count()") == 1);
  CHECK(script_value<std::string>(*app.script(),
                                  "return otter.tab.active().path") == "");
  CHECK(script_value<std::string>(
            *app.script(), "return otter.tab.active().name") == "Untitled");
  CHECK(script_value<std::string>(*app.script(),
                                  "return otter.tab.active().language") == "");
  CHECK(script_value<bool>(*app.script(),
                           "return otter.tab.active().is_untitled"));
}

TEST_CASE("otter.tab and otter.session degrade quietly without a session") {
  otter::script::ScriptEngine engine{nullptr};
  REQUIRE(engine.initialize());
  // The getters answer the fallback silently; the acts warn once + false.
  CHECK(script_value<int>(engine, "return otter.tab.count()") == 0);
  CHECK(script_value<int>(engine, "return otter.tab.active_index()") == 0);
  CHECK(script_value<int>(engine, "return #otter.tab.list()") == 0);
  CHECK(script_value<int>(engine, "return #otter.tab.active()") == 0);
  CHECK(script_value<std::string>(engine, "return otter.session.path()") == "");
  CHECK_FALSE(script_value<bool>(engine, "return otter.tab.switch_to(0)"));
  CHECK_FALSE(script_value<bool>(engine, "return otter.tab.close()"));
  CHECK_FALSE(script_value<bool>(engine, "return otter.tab.close_all()"));
  CHECK_FALSE(script_value<bool>(engine, "return otter.session.save()"));
  CHECK_FALSE(script_value<bool>(engine, "return otter.session.restore()"));
  CHECK_FALSE(script_value<bool>(engine, "return otter.session.clear()"));
}

TEST_CASE("otter.tab acts drive the tab list") {
  Quiet_app_env quiet_env;
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  sol::state_view view(app.script()->lua_state()->raw());

  const std::string dir = otter::test::fresh_temp_dir("otter_tab_acts");
  const std::string a = dir + "/a.cpp";
  const std::string b = dir + "/b.lua";
  const std::string c = dir + "/c.org";
  const std::string d = dir + "/d.txt";
  write_file(a, "one\n");
  write_file(b, "x = 1\n");
  write_file(c, "alpha\n");
  write_file(d, "text\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.load_file(b));
  REQUIRE(app.load_file(c));

  // Paths go through a quote pass before entering Lua string literals: a
  // raw Windows path's backslashes would act as Lua escapes ("C:\temp"
  // embeds a tab; "\x" is not even a valid Lua escape).
  const auto lua_quote = [](const std::string &s) {
    std::string out = "'";
    for (const char ch : s)
      out += ch == '\\' ? "\\\\" : std::string(1, ch);
    return out + "'";
  };

  // switch_to: valid, out-of-range, already-active.
  CHECK(script_value<bool>(*app.script(), "return otter.tab.switch_to(0)"));
  CHECK(app.active_tab_index() == 0);
  CHECK_FALSE(
      script_value<bool>(*app.script(), "return otter.tab.switch_to(3)"));
  CHECK_FALSE(
      script_value<bool>(*app.script(), "return otter.tab.switch_to(0)"));
  CHECK(app.active_tab_index() == 0);

  // next/prev cycle and wrap; a single tab is false (switch_tab(0) on one
  // tab refuses as already-active).
  CHECK(script_value<bool>(*app.script(), "return otter.tab.switch_next()"));
  CHECK(app.active_tab_index() == 1);
  CHECK(script_value<bool>(*app.script(), "return otter.tab.switch_prev()"));
  CHECK(app.active_tab_index() == 0);
  CHECK(script_value<bool>(*app.script(), "return otter.tab.switch_prev()"));
  CHECK(app.active_tab_index() == 2); // wrapped backward

  // open: a new file opens a new tab; an already-open one switches.
  CHECK(script_value<bool>(*app.script(),
                           "return otter.tab.open(" + lua_quote(d) + ")"));
  CHECK(app.tab_count() == 4);
  CHECK(app.active_tab_index() == 3);
  CHECK(script_value<bool>(*app.script(),
                           "return otter.tab.open(" + lua_quote(a) + ")"));
  CHECK(app.tab_count() == 4); // switched, not duplicated
  CHECK(app.active_tab_index() == 0);

  // new_untitled appends a fresh untitled active tab.
  CHECK(script_value<bool>(*app.script(), "return otter.tab.new_untitled()"));
  CHECK(app.tab_count() == 5);
  CHECK(app.session_path().empty());

  // close() targets the active tab (the untitled); out-of-range stays
  // false; close(index) names the tab by position.
  CHECK(script_value<bool>(*app.script(), "return otter.tab.close()"));
  CHECK(app.tab_count() == 4);
  CHECK_FALSE(script_value<bool>(*app.script(), "return otter.tab.close(99)"));
  CHECK(app.tab_count() == 4);
  CHECK(script_value<bool>(*app.script(), "return otter.tab.close(0)"));
  CHECK(app.tab_count() == 3);

  // reopen walks the recently-closed list back to a.cpp. Identity by
  // file, not string: Windows canonicalization may differ from the raw
  // temp path in case or 8.3 short-name form.
  CHECK(script_value<bool>(*app.script(), "return otter.tab.reopen()"));
  CHECK(app.tab_count() == 4);
  CHECK(std::filesystem::equivalent(app.session_path(), a));

  // close_all stops at the first refusal: dirty the ACTIVE tab (a), the
  // card opens once and the binding reports false.
  REQUIRE(app.editor().on_text_input("X"));
  CHECK_FALSE(
      script_value<bool>(*app.script(), "return otter.tab.close_all()"));
  CHECK(app.popup_count() == 1);
  CHECK(app.tab_count() == 4);
  app.popup_run_action(2); // Cancel
  CHECK(app.popup_count() == 0);
  REQUIRE(app.editor().undo());
  CHECK_FALSE(app.tab_dirty(0));

  // Clean again: close_all runs to the fresh-untitled end state.
  CHECK(script_value<bool>(*app.script(), "return otter.tab.close_all()"));
  CHECK(app.tab_count() == 1);
  CHECK(app.session_path().empty());
}

TEST_CASE("tab hooks fire across open, switch and close") {
  Quiet_app_env quiet_env;
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OPENED, SWITCHED, CLOSED = "", "", ""
    otter.event.on("on_tab_opened", function(p)
      OPENED = OPENED .. "|" .. p
    end)
    otter.event.on("on_tab_switched", function(o, n)
      SWITCHED = SWITCHED .. "|" .. o .. ">" .. n
    end)
    otter.event.on("on_tab_closed", function(p)
      CLOSED = CLOSED .. "|" .. p
    end)
  )lua");

  const std::string dir = otter::test::fresh_temp_dir("otter_tab_hooks");
  const std::string a = dir + "/a.txt";
  const std::string b = dir + "/b.txt";
  write_file(a, "alpha\n");
  write_file(b, "beta\n");

  // The startup untitled is a clean placeholder: opening a takes its
  // place, so nothing "opened".
  REQUIRE(app.load_file(a));
  CHECK(view["OPENED"].get<std::string>().empty());
  // A second file appends a NEW tab — that one opens.
  REQUIRE(app.load_file(b));
  CHECK(view["OPENED"].get<std::string>() == "|" + b);
  // The switch fires with the 0-based (old_index, new_index) — the
  // documented contract: a plugin re-switches with switch_to(new_index).
  REQUIRE(app.switch_tab(0));
  CHECK(view["SWITCHED"].get<std::string>() == "|1>0");
  // A background close is a closure, not a switch.
  REQUIRE(app.close_tab(1));
  CHECK(view["CLOSED"].get<std::string>() == "|" + b);
  CHECK(view["SWITCHED"].get<std::string>() == "|1>0"); // unchanged

  // A fresh untitled tab "opened" with the empty path.
  app.tab_new();
  CHECK(view["OPENED"].get<std::string>() == "|" + b + "|");
  // Closing the ACTIVE tab fires closed but never switched.
  REQUIRE(app.close_tab(0));
  CHECK(view["CLOSED"].get<std::string>() == "|" + b + "|" + a);
  CHECK(view["SWITCHED"].get<std::string>() == "|1>0"); // unchanged
  CHECK(app.tab_count() == 1);
  CHECK(app.session_path().empty());
}

TEST_CASE("on_before_tab_close vetoes, skips busy and preempts the card") {
  Quiet_app_env quiet_env;
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  sol::state_view view(app.script()->lua_state()->raw());

  const std::string dir = otter::test::fresh_temp_dir("otter_tab_veto");
  const std::string a = dir + "/a.txt";
  write_file(a, "alpha\n");
  REQUIRE(app.load_file(a));

  view.safe_script(R"lua(
    ASKS, ALLOW = 0, false
    otter.event.on("on_before_tab_close", function(p)
      ASKS = ASKS + 1
      if ALLOW then return true end
      return false
    end)
  )lua");

  // A veto blocks the close: the tab survives and the notice lane says so.
  CHECK_FALSE(app.close_tab(0));
  CHECK(view["ASKS"].get<int>() == 1);
  CHECK(app.tab_count() == 1);
  CHECK(app.status_notice() == "A script blocked closing this tab");

  // A busy tab refuses BEFORE the ask: the hook is not fired for a
  // mechanical refusal, and no card is involved either.
  REQUIRE(app.editor().on_text_input("X"));
  const auto *save = app.commands().find_by_name("save_file");
  REQUIRE(save != nullptr);
  REQUIRE(app.commands().execute(save->id).has_value());
  CHECK(app.tab_busy(0));
  CHECK_FALSE(app.close_tab(0));
  CHECK(view["ASKS"].get<int>() == 1); // unchanged
  CHECK(app.popup_count() == 0);

  // Drain the save through the loop so the tab is clean again.
  otter::sdl::push_ctrl_key('x');
  otter::sdl::push_ctrl_key('c');
  REQUIRE(app.run() == 0);
  CHECK_FALSE(app.tab_busy(0));
  CHECK_FALSE(app.tab_dirty(0));

  // Dirty + veto: the ask precedes the card, so the veto preempts it —
  // the card never opens and the tab keeps its bytes.
  REQUIRE(app.editor().on_text_input("Y"));
  CHECK_FALSE(app.close_tab(0));
  CHECK(view["ASKS"].get<int>() == 2);
  CHECK(app.popup_count() == 0);
  CHECK(app.tab_count() == 1);
  CHECK(app.tab_dirty(0));

  // Allowed: the card opens. Answering it does not re-fire the ask.
  view["ALLOW"] = true;
  CHECK_FALSE(app.close_tab(0)); // false: the card is up, the user answers
  CHECK(view["ASKS"].get<int>() == 3);
  REQUIRE(app.popup_count() == 1);
  app.popup_run_action(1); // Don't save
  CHECK(app.popup_count() == 0);
  CHECK(app.tab_count() == 1);
  CHECK(app.session_path().empty());
  CHECK(view["ASKS"].get<int>() == 3); // the card answer never re-asks
}

TEST_CASE("tabbar.render replaces the label text only") {
  Quiet_app_env quiet_env;
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  // Count-budget mode (see Engine_fixture): the ask budgets here must
  // spend instructions, not wall-clock, or suite load aborts asks.
  app.script()->memory_guard().set_count_budget_mode(true);
  sol::state_view view(app.script()->lua_state()->raw());
  const std::string dir = otter::test::fresh_temp_dir("otter_tabbar_slot");
  // A .lua file so the row's language field is a real syntax id (txt has
  // no grammar in the built-in table and would read as "").
  const std::string a = dir + "/alpha_tab.lua";
  write_file(a, "x = 1\n");
  REQUIRE(app.load_file(a));

  view.safe_script(R"lua(
    SEEN, SEEN_IDX = "", -1
    otter.slot.register("tabbar.render", function(info, idx)
      SEEN = SEEN .. info.index .. ":" .. info.path .. ":" .. info.name .. ":" ..
             info.language .. ":" .. tostring(info.modified) .. ":" ..
             tostring(info.is_active) .. ":" .. tostring(info.is_untitled) ..
             ":" .. info.cursor_line .. ":" .. info.cursor_col .. ";"
      SEEN_IDX = idx
      return "L:" .. info.name
    end)
  )lua");

  // The ask rides tab_bar_items(), which the frame's draw and the press
  // path share; the backend (and thus the width re-measure) only exists
  // after run() built it.
  otter::sdl::push_ctrl_key('x');
  otter::sdl::push_ctrl_key('c');
  REQUIRE(app.run() == 0);
  const std::string seen = view["SEEN"].get<std::string>();
  // The full 9-field row shape otter.tab.list() carries (§5.2/§7), and
  // the tab's index as the slot's second argument.
  CHECK(seen.find("0:" + a + ":alpha_tab.lua:lua:false:true:false:1:1;") !=
        std::string::npos);
  CHECK(view["SEEN_IDX"].get<int>() == 0);

  // A non-empty string answer replaces the built-in label; the width is
  // re-measured from the final text (a positive width keeps the bar's
  // x zone and ellipsis aligned).
  const std::vector<otter::ui::Tab_bar_item> items = app.tab_bar_items();
  REQUIRE(items.size() == 1);
  CHECK(items[0].name == "L:alpha_tab.lua");
  CHECK(items[0].width > 0.0f);
  CHECK(items[0].active);

  // nil / "" / a raising slot fall back to the built-in name (the
  // slot registry rate-limits the error line).
  view.safe_script(R"lua(otter.slot.register("tabbar.render", function()
    return nil
  end))lua");
  CHECK(app.tab_bar_items()[0].name == "alpha_tab.lua");
  view.safe_script(R"lua(otter.slot.register("tabbar.render", function()
    return ""
  end))lua");
  CHECK(app.tab_bar_items()[0].name == "alpha_tab.lua");
  view.safe_script(R"lua(otter.slot.register("tabbar.render", function()
    error("boom")
  end))lua");
  CHECK(app.tab_bar_items()[0].name == "alpha_tab.lua");
  CHECK(app.tab_bar_items()[0].width > 0.0f);
}

TEST_CASE("count-budget mode still bounds a fat tabbar.render handler") {
  // The deterministic runaway pin: in count-budget mode (this App's guard
  // is flipped below) the frame's 20 ms budget is 2000 count-hook fires =
  // 20M instructions, so the fat loop — ~300M instructions if unbounded —
  // always trips mid-loop (a wall-clock budget would only USUALLY catch
  // it, and under suite load the question flips: the ask budget would
  // abort asks that did nothing wrong). Trip proves the guard still
  // bounds runaway work; the two built-in names prove the frame gate:
  // tab 1 is never asked once the frame budget is spent.
  Quiet_app_env quiet_env;
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  app.script()->memory_guard().set_count_budget_mode(true);
  const std::string dir = otter::test::fresh_temp_dir("otter_tabbar_fat_slot");
  const std::string a = dir + "/fat_tab_a.lua";
  const std::string b = dir + "/fat_tab_b.lua";
  write_file(a, "x = 1\n");
  write_file(b, "x = 2\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.load_file(b));

  // The backend only exists after run() built it (tab_bar_items measures
  // widths); the slot registers after the quit-drained run so the frames
  // inside run() never ask it.
  otter::sdl::push_ctrl_key('x');
  otter::sdl::push_ctrl_key('c');
  REQUIRE(app.run() == 0);

  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    CALLS = 0
    otter.slot.register("tabbar.render", function()
      CALLS = CALLS + 1
      for i = 1, 100000000 do end
    end)
  )lua");

  const std::vector<otter::ui::Tab_bar_item> items = app.tab_bar_items();
  REQUIRE(items.size() == 2);
  // Trip: the handler ran out of its instruction budget mid-loop and the
  // slot registry logged the error (rate-limited), so both tabs keep the
  // built-in titles.
  CHECK(view["CALLS"].get<int>() == 1);
  CHECK(items[0].name == "fat_tab_a.lua");
  CHECK(items[1].name == "fat_tab_b.lua");
}

#include <filesystem>

#include "render/render.h"
#include "ui/file_tree_view.h"

// A deterministic stand-in for the font (output_view_test precedent):
// width == byte length, and what draw_text paints is recorded so the
// filetree.render answer can be read straight off the drawn rows.
namespace {

class Tree_text_backend final : public otter::render::Backend {
public:
  void clear(otter::render::Color) override {}
  void draw_rect(float, float, float, float, otter::render::Color) override {}
  void draw_text(float x, float y, std::string_view text,
                 otter::render::Color) override {
    texts.push_back({x, y, std::string(text)});
  }
  void present() override {}
  float line_height() const override { return 10.0f; }
  float text_ascent() const override { return 0.0f; }
  float measure_text(std::string_view text) const override {
    return static_cast<float>(text.size());
  }

  struct Text_run {
    float x;
    float y;
    std::string text;
  };
  std::vector<Text_run> texts;
};

// The drawn name run at a row's baseline (`y`): it paints at name_left,
// the rightmost x on the line (the icon glyph draws at the smaller
// indent), so the run is picked by max x — a longest-run tiebreak would
// break on a multi-byte glyph wider than the name.
const std::string &
tree_name_run(const std::vector<Tree_text_backend::Text_run> &texts, float y) {
  const Tree_text_backend::Text_run *best = nullptr;
  for (const Tree_text_backend::Text_run &run : texts)
    if (run.y == y && (best == nullptr || run.x > best->x))
      best = &run;
  static const std::string empty;
  return best == nullptr ? empty : best->text;
}

} // namespace

TEST_CASE("filetree.render replaces the row name text only") {
  Quiet_app_env quiet_env;
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  // Count-budget mode (see Engine_fixture): the ask budgets here must
  // spend instructions, not wall-clock, or suite load aborts asks.
  app.script()->memory_guard().set_count_budget_mode(true);
  const std::string dir = otter::test::fresh_temp_dir("otter_filetree_slot");
  write_file(dir + "/alpha.txt", "a\n");
  write_file(dir + "/beta.txt", "b\n");
  REQUIRE(std::filesystem::create_directories(dir + "/sub"));
  write_file(dir + "/sub/inner.txt", "i\n");
  app.set_file_tree_root(dir);
  REQUIRE(app.file_tree().select_path(dir + "/alpha.txt"));

  auto *files = app.file_tree_panel();
  REQUIRE(files != nullptr);
  const otter::ui::Rect rect{0.0f, 0.0f, 300.0f, 100.0f};
  const otter::ui::Chrome chrome;
  Tree_text_backend backend;
  auto render_pass = [&] {
    backend.texts.clear();
    // The live frame order: update_metrics runs before every render, so
    // the press window here sees exactly what the running app sees — an
    // aborted pass's shrink must survive it (update_metrics only ever
    // shrinks drawn_rows_).
    files->update_metrics(backend, rect);
    files->render(backend, rect, chrome);
  };
  // The name run at a row's baseline: shared picker, see tree_name_run.
  const auto text_at = [&](float y) { return tree_name_run(backend.texts, y); };

  // Phases (a)-(e) ride the pre-reload state inside their own scope: the
  // reload() sweep below tears the lua_State down, and a sol handle over
  // a closed state unrefs into freed memory at scope end.
  {
    sol::state_view view(app.script()->lua_state()->raw());

    // (a) No slot: the ask chain never runs (the fast path draws the
    // built-in names straight from the tree).
    view.safe_script("SEEN, SEEN_IDX = '', -1");
    render_pass();
    CHECK(view["SEEN"].get<std::string>() == "");
    CHECK(text_at(0.0f) == "sub");
    CHECK(text_at(10.0f) == "alpha.txt");
    CHECK(text_at(20.0f) == "beta.txt");

    // (b)+(c) The full 8-field row shape + the visible index as the slot's
    // second argument (the tabbar.render precedent: a handler can target a
    // row without parsing the table); the non-empty answers draw instead of
    // the built-in names.
    view.safe_script(R"lua(
    SEEN, SEEN_IDX = "", -1
    otter.slot.register("filetree.render", function(info, idx)
      SEEN = SEEN .. info.index .. ":" .. info.path .. ":" .. info.name .. ":" ..
             tostring(info.is_dir) .. ":" .. tostring(info.is_symlink) .. ":" ..
             tostring(info.expanded) .. ":" .. tostring(info.selected) .. ":" ..
             info.depth .. ";"
      SEEN_IDX = idx
      return "L:" .. info.name
    end)
  )lua");
    render_pass();
    const std::string sub = (std::filesystem::path(dir) / "sub").string();
    const std::string alpha =
        (std::filesystem::path(dir) / "alpha.txt").string();
    const std::string beta = (std::filesystem::path(dir) / "beta.txt").string();
    const std::string seen = view["SEEN"].get<std::string>();
    CHECK(seen == "0:" + sub +
                      ":sub:true:false:false:false:0;"
                      "1:" +
                      alpha +
                      ":alpha.txt:false:false:false:true:0;"
                      "2:" +
                      beta + ":beta.txt:false:false:false:false:0;");
    CHECK(view["SEEN_IDX"].get<int>() == 2);
    CHECK(text_at(0.0f) == "L:sub");
    CHECK(text_at(10.0f) == "L:alpha.txt");
    CHECK(text_at(20.0f) == "L:beta.txt");

    // (d) nil / "" / a non-string / a raising slot fall back to the built-in
    // name (the slot registry rate-limits the error line, one per 60 s —
    // already exercised over at the tabbar.render case).
    view.safe_script(R"lua(otter.slot.register("filetree.render", function()
  return nil
end))lua");
    render_pass();
    CHECK(text_at(10.0f) == "alpha.txt");
    view.safe_script(R"lua(otter.slot.register("filetree.render", function()
  return ""
end))lua");
    render_pass();
    CHECK(text_at(10.0f) == "alpha.txt");
    view.safe_script(R"lua(otter.slot.register("filetree.render", function()
  return 42
end))lua");
    render_pass();
    CHECK(text_at(10.0f) == "alpha.txt");
    view.safe_script(R"lua(otter.slot.register("filetree.render", function()
  error("boom")
end))lua");
    render_pass();
    CHECK(text_at(10.0f) == "alpha.txt");

    // (e) A long answer is re-fit from the FINAL text and gains an ellipsis:
    // the row is depth 0, so available = 300 px - icon(2 cells = 2) -
    // gap(1) = 297 px on the byte-width backend; the ellipsis costs 3 bytes,
    // leaving 294 bytes of the answer plus the marker.
    view.safe_script(R"lua(otter.slot.register("filetree.render", function()
  return string.rep("x", 400)
end))lua");
    render_pass();
    bool saw_ellipsis = false;
    std::size_t prefix_bytes = 0;
    for (const auto &run : backend.texts) {
      if (run.y != 10.0f)
        continue;
      if (run.text == "\xe2\x80\xa6")
        saw_ellipsis = true;
      else if (!run.text.empty() && run.text.front() == 'x')
        prefix_bytes = run.text.size();
    }
    CHECK(saw_ellipsis);
    CHECK(prefix_bytes == 294);
  }

  // (f) reload() sweeps the slot registry: defaults return wholesale (and
  // the dead sol closure is never invoked again), and a fresh generation's
  // registration answers again.
  app.script()->reload();
  render_pass();
  CHECK(text_at(10.0f) == "alpha.txt");
  sol::state_view fresh(app.script()->lua_state()->raw());
  fresh.safe_script(R"lua(otter.slot.register("filetree.render", function(info)
  return "R:" .. info.name
end))lua");
  render_pass();
  CHECK(text_at(10.0f) == "R:alpha.txt");
  CHECK(text_at(20.0f) == "R:beta.txt");
}

TEST_CASE("filetree.render: a mid-pass refresh aborts the pass safely") {
  Quiet_app_env quiet_env;
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  // Count-budget mode (see Engine_fixture): the ask budgets here must
  // spend instructions, not wall-clock, or suite load aborts asks.
  app.script()->memory_guard().set_count_budget_mode(true);
  const std::string dir = otter::test::fresh_temp_dir("otter_filetree_abort");
  write_file(dir + "/alpha.txt", "a\n");
  write_file(dir + "/beta.txt", "b\n");
  REQUIRE(std::filesystem::create_directories(dir + "/sub"));
  write_file(dir + "/sub/inner.txt", "i\n");
  app.set_file_tree_root(dir);

  auto *files = app.file_tree_panel();
  REQUIRE(files != nullptr);
  const otter::ui::Rect rect{0.0f, 0.0f, 300.0f, 100.0f};
  const otter::ui::Chrome chrome;
  Tree_text_backend backend;
  auto render_pass = [&] {
    backend.texts.clear();
    files->render(backend, rect, chrome);
  };
  const auto text_at = [&](float y) { return tree_name_run(backend.texts, y); };

  sol::state_view view(app.script()->lua_state()->raw());

  // The handler refreshes the tree (a rebuild: generation up, every node
  // pointer replaced) from inside its own row's ask. The pass must stop
  // reading the invalidated cache, paint only the rows it drew, shrink
  // the press window with the paint (drawn_rows_) and end the budget
  // scope balanced.
  view.safe_script(R"lua(
    ASKED = ""
    otter.slot.register("filetree.render", function(info)
      ASKED = ASKED .. info.index .. ":" .. info.name .. ";"
      if info.index == 1 then
        otter.filetree.refresh()
      end
      return nil -- every row keeps its built-in name
    end)
  )lua");
  render_pass();
  CHECK(view["ASKED"].get<std::string>() == "0:sub;1:alpha.txt;");
  // Rows after the mutation point stay unasked and unpainted; the asked
  // row keeps its name (the fallback reads the copy the row carries, the
  // freed node is never dereferenced again).
  CHECK(text_at(0.0f) == "sub");
  CHECK(text_at(10.0f) == "alpha.txt");
  CHECK(text_at(20.0f) == "");
  // The press window shrank with the paint: the undrawn row resolves to
  // no row (and does not activate the file behind it).
  CHECK_FALSE(files->on_mouse_press(5.0f, 20.0f, 1, 0));

  // The abort is per-frame: the next pass with a non-mutating handler
  // asks every row again and paints all three.
  view.safe_script(R"lua(ASKED = "")lua");
  view.safe_script(R"lua(otter.slot.register("filetree.render", function(info)
  ASKED = ASKED .. info.index .. ":" .. info.name .. ";"
  return nil
end))lua");
  render_pass();
  CHECK(view["ASKED"].get<std::string>() == "0:sub;1:alpha.txt;2:beta.txt;");
  CHECK(text_at(0.0f) == "sub");
  CHECK(text_at(10.0f) == "alpha.txt");
  CHECK(text_at(20.0f) == "beta.txt");
}

TEST_CASE("otter.filetree.action validates and replaces its registrations") {
  Quiet_app_env quiet_env;
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  sol::state_view view(app.script()->lua_state()->raw());
  otter::script::MenuRegistry &menus = app.script()->menus();
  // OTTER_NO_PLUGIN suppressed the built-in defaults: the registry starts
  // empty and every accepted registration is one the test made.
  REQUIRE(menus.size() == 0);

  // Whole-call-first validation (the message.post actions precedent): each
  // rejection leaves the registry untouched.
  CHECK_FALSE(
      script_value<bool>(*app.script(), "return otter.filetree.action('')"));
  CHECK(menus.size() == 0);
  CHECK_FALSE(script_value<bool>(*app.script(),
                                 "return otter.filetree.action('X', 42)"));
  CHECK(menus.size() == 0);
  // A bare word IS a valid extension token by design ("md" == ".md"), so
  // only a non-string, a separator, or a CASE-VARIANT of a reserved kind
  // word ("Dir" — the D4 note's cheap validation) is refused here.
  CHECK_FALSE(script_value<bool>(*app.script(),
                                 "return otter.filetree.action('X', function() "
                                 "end, {['for'] = 42})"));
  CHECK(menus.size() == 0);
  CHECK_FALSE(script_value<bool>(*app.script(),
                                 "return otter.filetree.action('X', function() "
                                 "end, {['for'] = '/nope'})"));
  CHECK(menus.size() == 0);
  CHECK_FALSE(script_value<bool>(*app.script(),
                                 "return otter.filetree.action('X', function() "
                                 "end, {['for'] = 'Dir'})"));
  CHECK(menus.size() == 0);

  // Valid registrations: the named kinds and both extension spellings; the
  // registry keeps registration order and the normalized tokens.
  CHECK(script_value<bool>(
      *app.script(), "return otter.filetree.action('Any', function() end)"));
  CHECK(script_value<bool>(*app.script(),
                           "return otter.filetree.action('File', "
                           "function() end, {['for'] = 'file'})"));
  CHECK(script_value<bool>(*app.script(),
                           "return otter.filetree.action('Dir', "
                           "function() end, {['for'] = 'dir'})"));
  CHECK(script_value<bool>(*app.script(),
                           "return otter.filetree.action('Lua', "
                           "function() end, {['for'] = '.lua'})"));
  CHECK(script_value<bool>(*app.script(),
                           "return otter.filetree.action('Bare', "
                           "function() end, {['for'] = 'md'})"));

  REQUIRE(menus.rows().size() == 5);
  CHECK(menus.rows()[0].name == "Any");
  CHECK(menus.rows()[0].for_kind == "any");
  CHECK(menus.rows()[0].ext.empty());
  CHECK(menus.rows()[1].name == "File");
  CHECK(menus.rows()[1].for_kind == "file");
  CHECK(menus.rows()[1].ext.empty());
  CHECK(menus.rows()[2].name == "Dir");
  CHECK(menus.rows()[2].for_kind == "dir");
  CHECK(menus.rows()[2].ext.empty());
  CHECK(menus.rows()[3].name == "Lua");
  CHECK(menus.rows()[3].for_kind == "file");
  CHECK(menus.rows()[3].ext == "lua");
  CHECK(menus.rows()[4].name == "Bare");
  CHECK(menus.rows()[4].for_kind == "file");
  CHECK(menus.rows()[4].ext == "md");

  // Duplicate name = replace in place: size and position kept, the fields
  // updated.
  CHECK(script_value<bool>(*app.script(),
                           "return otter.filetree.action('Any', "
                           "function() end, {['for'] = 'dir'})"));
  REQUIRE(menus.rows().size() == 5);
  CHECK(menus.rows()[0].name == "Any");
  CHECK(menus.rows()[0].for_kind == "dir");

  // The pure filter (any/file/dir/ext; ext compare is case-insensitive) on
  // dedicated rows (the replace above left "Any" as a dir row).
  CHECK(script_value<bool>(
      *app.script(), "return otter.filetree.action('QAny', function() end)"));
  CHECK(script_value<bool>(*app.script(),
                           "return otter.filetree.action('QFile', "
                           "function() end, {['for'] = 'file'})"));
  CHECK(script_value<bool>(*app.script(),
                           "return otter.filetree.action('QDir', "
                           "function() end, {['for'] = 'dir'})"));
  CHECK(script_value<bool>(*app.script(),
                           "return otter.filetree.action('QLua', "
                           "function() end, {['for'] = '.lua'})"));
  const auto find_row = [&](const char *name) {
    for (const otter::script::MenuRegistry::Row &row : menus.rows())
      if (row.name == name)
        return &row;
    return static_cast<const otter::script::MenuRegistry::Row *>(nullptr);
  };
  const auto *any = find_row("QAny");
  const auto *file = find_row("QFile");
  const auto *dir = find_row("QDir");
  const auto *lua = find_row("QLua");
  REQUIRE(any != nullptr);
  REQUIRE(file != nullptr);
  REQUIRE(dir != nullptr);
  REQUIRE(lua != nullptr);
  CHECK(
      otter::script::MenuRegistry::matches(*any, /*is_dir=*/true, /*ext=*/""));
  CHECK(otter::script::MenuRegistry::matches(*any, false, "txt"));
  CHECK_FALSE(otter::script::MenuRegistry::matches(*file, true, "txt"));
  CHECK(otter::script::MenuRegistry::matches(*file, false, "txt"));
  CHECK(otter::script::MenuRegistry::matches(*dir, true, ""));
  CHECK_FALSE(otter::script::MenuRegistry::matches(*dir, false, ""));
  CHECK_FALSE(otter::script::MenuRegistry::matches(*lua, true, "lua"));
  CHECK(otter::script::MenuRegistry::matches(*lua, false, "lua"));
  CHECK(otter::script::MenuRegistry::matches(*lua, false, "LUA"));
  CHECK_FALSE(otter::script::MenuRegistry::matches(*lua, false, "txt"));
}

TEST_CASE("filetree_menu builds the card and delivers the row info") {
  Quiet_app_env quiet_env;
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  sol::state_view view(app.script()->lua_state()->raw());
  const std::string dir = otter::test::fresh_temp_dir("otter_filetree_menu");
  write_file(dir + "/alpha.txt", "a\n");
  write_file(dir + "/beta.lua", "x=1\n");
  REQUIRE(std::filesystem::create_directories(dir + "/sub"));
  write_file(dir + "/sub/inner.txt", "i\n");
  app.set_file_tree_root(dir);
  // The sidebar starts visible by default: hide it first so the toggle is
  // a genuine show (and hands focus to the files panel).
  REQUIRE(app.set_panel_visible("files", false));
  const auto *toggle = app.commands().find_by_name("toggle_files_panel");
  REQUIRE(toggle != nullptr);
  REQUIRE(app.commands().execute(toggle->id).has_value());
  REQUIRE(app.focus_manager().focus() != nullptr);
  REQUIRE(app.focus_manager().focus()->id() == "files");

  // One run-loop pass: computes the layout rects (the command's panel hit
  // test reads them) and arms the tree's press window with the real line
  // height — the row y positions below are multiples of it.
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  const float h = app.line_height();
  REQUIRE(h > 0.0f);

  // Two probes: one captures the info table, one raises.
  view.safe_script(R"lua(
    CAPTURED = nil
    otter.filetree.action("Probe", function(info)
      CAPTURED = string.format("%s|%s|%s|%s|%s|%s", info.path, info.name,
                   tostring(info.is_dir), tostring(info.is_symlink),
                   tostring(info.expanded), info.depth)
      return true
    end, {["for"] = "any"})
    otter.filetree.action("Boom", function() error("boom") end, {["for"] = "any"})
    otter.filetree.action("LuaOnly", function() end, {["for"] = ".lua"})
  )lua");

  const auto *cmd = app.commands().find_by_name("filetree_menu");
  REQUIRE(cmd != nullptr);
  const auto run_menu = [&] {
    REQUIRE(app.commands().execute(cmd->id).has_value());
  };

  // Dir row 0 ("sub"): only the two "any" probes match; the card anchors at
  // the pointer and carries the row name.
  app.set_pointer(5.0f, h / 2.0f);
  run_menu();
  REQUIRE(app.popup_count() == 1);
  CHECK(app.popup_modal_active());
  CHECK(app.popup_front_anchor() == otter::app::Popup_anchor::pointer);
  CHECK(app.popup_front_title() == "sub");
  REQUIRE(app.popup_action_count() == 2);
  app.popup_run_action(0);
  REQUIRE(app.popup_count() == 0);
  const std::string sub = (std::filesystem::path(dir) / "sub").string();
  CHECK(view["CAPTURED"].get<std::string>() == sub + "|sub|true|false|false|0");

  // File row 1 ("alpha.txt"): same two probes; depth stays 0.
  app.set_pointer(5.0f, 1.5f * h);
  run_menu();
  REQUIRE(app.popup_count() == 1);
  CHECK(app.popup_front_title() == "alpha.txt");
  app.popup_run_action(0);
  const std::string alpha = (std::filesystem::path(dir) / "alpha.txt").string();
  CHECK(view["CAPTURED"].get<std::string>() ==
        alpha + "|alpha.txt|false|false|false|0");

  // Extension filter through the command: the .lua row also matches the
  // LuaOnly probe, the .txt rows did not.
  app.set_pointer(5.0f, 2.5f * h);
  run_menu();
  REQUIRE(app.popup_count() == 1);
  CHECK(app.popup_front_title() == "beta.lua");
  CHECK(app.popup_action_count() == 3);
  app.popup_run_action(0);
  CHECK(app.popup_count() == 0);

  // A nested row: expand sub, then probe the child — the info's depth
  // field is 1 (the depth_at/depth_of shared computation).
  REQUIRE(
      script_value<bool>(*app.script(), "return otter.filetree.expand('sub')"));
  app.set_pointer(5.0f, 1.5f * h); // expanded: row 1 is sub/inner.txt
  run_menu();
  REQUIRE(app.popup_count() == 1);
  CHECK(app.popup_front_title() == "inner.txt");
  REQUIRE(app.popup_action_count() == 2); // Probe + Boom; the .lua row skips
  app.popup_run_action(0);
  const std::string inner =
      (std::filesystem::path(dir) / "sub" / "inner.txt").string();
  CHECK(view["CAPTURED"].get<std::string>() ==
        inner + "|inner.txt|false|false|false|1");

  // A raising action: the card still closes (popup_run_action pops before
  // the callback runs) and the error is logged rate-limited by the
  // ActionRegistry — never a crash.
  app.set_pointer(5.0f, h / 2.0f);
  run_menu();
  REQUIRE(app.popup_count() == 1);
  app.popup_run_action(1); // "Boom" — slot 1
  CHECK(app.popup_count() == 0);

  // A blank strip (past the last drawn row, still inside the panel): the
  // command is a silent no-op.
  app.set_pointer(5.0f, 690.0f);
  run_menu();
  CHECK(app.popup_count() == 0);
}

TEST_CASE("reload clears the menu registry; a per-file rollback restores it") {
  Loader_fixture fx;
  otter::script::ScriptEngine engine{nullptr};
  REQUIRE(engine.initialize());
  engine.loader()->load_all("");
  otter::script::MenuRegistry &menus = engine.menus();
  REQUIRE(menus.size() == 0);

  // The pre-reload handle lives in its own scope: reload() below tears
  // the lua_State down, and a sol handle over a closed state unrefs into
  // freed memory — at scope end AND at reassignment (a sol assignment
  // derefs the old refs through their own state first). The filetree
  // sweep test below applies the same discipline.
  {
    sol::state_view view(engine.lua_state()->raw());
    view.safe_script(R"lua(
    otter.filetree.action("Keep", function() end)
  )lua");
  }
  CHECK(menus.size() == 1);

  // A file that registers a row then fails: the per-file rollback restores
  // the pre-file rows (the failing file's own row goes with it).
  const std::string bad = fx.dir + "/bad.lua";
  write_file(bad, R"lua(
    otter.filetree.action("Bad", function() end)
    error("boom")
  )lua");
  auto loaded = engine.loader()->load_file(bad);
  CHECK_FALSE(loaded.has_value());
  CHECK(menus.size() == 1);
  REQUIRE(menus.rows().size() == 1);
  CHECK(menus.rows()[0].name == "Keep");

  // A reload clears the rows; registering again against the rebuilt state
  // works.
  engine.reload();
  CHECK(menus.size() == 0);
  // A fresh handle over the REBUILT state (see the scope above): the old
  // handle's refs died with their state, so there is nothing left to
  // deref against it.
  sol::state_view view(engine.lua_state()->raw());
  view.safe_script(R"lua(
    otter.filetree.action("Fresh", function() end)
  )lua");
  CHECK(menus.size() == 1);
  CHECK(menus.rows()[0].name == "Fresh");
}

// The built-in defaults under a normal load (the config_test
// load_builtin_assets pattern): three rows with their kind filters —
// OTTER_NO_PLUGIN suppresses them, so this opts out explicitly.
TEST_CASE("the built-in filetree_menu defaults load with the builtins") {
  Loader_fixture fx;
  otter::test::unset_env_var("OTTER_NO_PLUGIN");
  const auto exe_dir = otter::platform::executable_dir();
  REQUIRE(std::filesystem::exists(exe_dir / "builtin" / "filetree_menu.lua"));
  otter::script::ScriptEngine engine{nullptr};
  REQUIRE(engine.initialize());
  engine.loader()->load_all(exe_dir.string());
  otter::test::set_env_var("OTTER_NO_PLUGIN", "1");
  otter::script::MenuRegistry &menus = engine.menus();
  REQUIRE(menus.rows().size() == 3);
  CHECK(menus.rows()[0].name == "Open");
  CHECK(menus.rows()[0].for_kind == "dir");
  CHECK(menus.rows()[1].name == "Reveal");
  CHECK(menus.rows()[1].for_kind == "file");
  CHECK(menus.rows()[2].name == "Copy path");
  CHECK(menus.rows()[2].for_kind == "any");
}

TEST_CASE("api manifest carries the tab/session surface") {
  Engine_fixture fx;
  const auto has = [&](const std::string &name) {
    for (const otter::script::ApiEntry &entry :
         fx.engine.bindings()->manifest())
      if (entry.name == name)
        return true;
    return false;
  };
  for (const char *name :
       {"tab.count", "tab.active_index", "tab.active", "tab.list",
        "tab.switch_to", "tab.switch_next", "tab.switch_prev", "tab.open",
        "tab.new_untitled", "tab.close", "tab.close_all", "tab.reopen",
        "session.save", "session.restore", "session.clear", "session.path"}) {
    CAPTURE(name);
    CHECK(has(name));
  }
}

TEST_CASE("otter.tab misuse keeps the value contract") {
  Quiet_app_env quiet_env;
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  sol::state_view view(app.script()->lua_state()->raw());
  const std::string dir = otter::test::fresh_temp_dir("otter_tab_misuse");
  const std::string a = dir + "/a.txt";
  write_file(a, "alpha\n");
  REQUIRE(app.load_file(a));

  // Numeric safety (the workspace fuzzy.search precedent): NaN, an
  // infinity and a fractional value would cast out-of-range (UB) — each
  // is one warning + false, never a Lua error or a wild close.
  CHECK_FALSE(
      script_value<bool>(*app.script(), "return otter.tab.switch_to(0/0)"));
  CHECK_FALSE(script_value<bool>(*app.script(),
                                 "return otter.tab.switch_to(math.huge)"));
  CHECK_FALSE(
      script_value<bool>(*app.script(), "return otter.tab.switch_to(1.5)"));
  CHECK(app.tab_count() == 1);
  CHECK_FALSE(
      script_value<bool>(*app.script(), "return otter.tab.switch_to(-1)"));
  CHECK(app.tab_count() == 1);
  CHECK_FALSE(
      script_value<bool>(*app.script(), "return otter.tab.close('nope')"));
  CHECK(app.tab_count() == 1);
  CHECK_FALSE(script_value<bool>(*app.script(), "return otter.tab.open(42)"));
  CHECK(app.tab_count() == 1);
  CHECK(script_value<std::string>(*app.script(),
                                  "return otter.session.path()") != "");
  CHECK(script_value<bool>(*app.script(), "return otter.tab.close(nil)"));
  CHECK(app.tab_count() == 1); // closed into a fresh untitled
}

TEST_CASE("a close inside on_before_tab_close leaves exactly one teardown") {
  Quiet_app_env quiet_env;
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  sol::state_view view(app.script()->lua_state()->raw());

  const std::string dir = otter::test::fresh_temp_dir("otter_tab_reentry");
  const std::string a = dir + "/a.txt";
  const std::string b = dir + "/b.txt";
  write_file(a, "alpha\n");
  write_file(b, "beta\n");

  view.safe_script(R"lua(
    ASKS, TEARDOWNS, TARGET = 0, 0, -1
    otter.event.on("on_before_tab_close", function()
      ASKS = ASKS + 1
      otter.tab.close(TARGET)
      return true
    end)
    otter.event.on("on_tab_closed", function()
      TEARDOWNS = TEARDOWNS + 1
    end)
  )lua");

  // Phase 1 — the handler closes the SAME tab inside the ask: the nested
  // close completes the whole teardown while the outer frame still sits
  // inside the ask. The ask flag suppresses the nested ASK, and the
  // outer's post-ask re-validation finds the target gone and returns
  // false quietly — no dangling read, no second teardown.
  REQUIRE(app.load_file(a));
  view["TARGET"] = 0;
  CHECK_FALSE(app.close_tab(0));
  CHECK(view["ASKS"].get<int>() == 1);
  CHECK(view["TEARDOWNS"].get<int>() == 1);
  CHECK(app.tab_count() == 1);
  CHECK(app.session_path().empty());  // the fresh untitled stands
  CHECK(app.status_notice().empty()); // refused quietly, no veto notice

  // Phase 2 — a LOWER-index close inside the ask shifts positions: the
  // re-validation re-locates the target by tab id and the
  // outer close proceeds on the fresh index (both tabs go, each teardown
  // counted, the nested ask still suppressed).
  REQUIRE(app.load_file(b)); // replaces the clean untitled placeholder
  app.tab_new();
  REQUIRE(app.tab_count() == 2);
  view["TARGET"] = 0;
  CHECK(app.close_tab(1)); // the untitled; b's close shifted it 1 -> 0
  CHECK(view["ASKS"].get<int>() == 2);
  CHECK(view["TEARDOWNS"].get<int>() == 3);
  CHECK(app.tab_count() == 1);
  CHECK(app.session_path().empty());
}

TEST_CASE("closing the dying tab inside on_tab_closed refuses quietly") {
  Quiet_app_env quiet_env;
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  sol::state_view view(app.script()->lua_state()->raw());
  const std::string dir =
      otter::test::fresh_temp_dir("otter_tab_closed_reentry");
  const std::string a = dir + "/a.txt";
  write_file(a, "alpha\n");
  REQUIRE(app.load_file(a));

  view.safe_script(R"lua(
    TEARDOWNS, REJECTS = 0, 0
    otter.event.on("on_tab_closed", function()
      TEARDOWNS = TEARDOWNS + 1
      if not otter.tab.close(otter.tab.active_index()) then
        REJECTS = REJECTS + 1
      end
    end)
  )lua");

  // The closed hook fires while the tab is still listed ("after the
  // confirmation, before the actual close"), so a handler CAN address the
  // dying tab — the tab_closing_ latch refuses that re-entrant close (it
  // would otherwise recurse teardown -> hook -> teardown forever), and
  // the close completes with exactly one teardown.
  CHECK(app.close_tab(0));
  CHECK(view["TEARDOWNS"].get<int>() == 1);
  CHECK(view["REJECTS"].get<int>() == 1);
  CHECK(app.tab_count() == 1);
  CHECK(app.session_path().empty());
}

TEST_CASE("a lower-index close inside on_tab_closed keeps the erase honest") {
  Quiet_app_env quiet_env;
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  sol::state_view view(app.script()->lua_state()->raw());

  const std::string dir = otter::test::fresh_temp_dir("otter_tab_closed_shift");
  const std::string a = dir + "/a.txt";
  const std::string b = dir + "/b.txt";
  write_file(a, "alpha\n");
  write_file(b, "beta\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.load_file(b));

  view.safe_script(R"lua(
    TEARDOWNS = 0
    otter.event.on("on_tab_closed", function(p)
      TEARDOWNS = TEARDOWNS + 1
      -- While b (the higher-indexed tab) is dying, close a lower-indexed
      -- one: the outer teardown's erase index would shift onto a
      -- neighbour (or past the end) without the post-hook re-location.
      if p:find("b%.txt") then
        otter.tab.close(0)
      end
    end)
  )lua");

  CHECK(app.close_tab(1));
  CHECK(view["TEARDOWNS"].get<int>() == 2);
  CHECK(app.tab_count() == 1);
  CHECK(app.session_path().empty());
}

TEST_CASE("otter.option.history_cache_bytes re-bounds running journals") {
  Quiet_app_env quiet_env;
  otter::app::App app;
  REQUIRE(app.script() != nullptr);

  // A file tab holds a persistent journal whose store opened with the
  // 32 MiB default; both payloads sit in its LRU.
  const std::string dir = otter::test::fresh_temp_dir("otter_option_cache");
  const std::string path = dir + "/a.txt";
  write_file(path, "keep\n");
  REQUIRE(app.load_file(path));
  auto &journal = *app.editor().journal_;
  const std::string a(64 * 1024, 'a');
  const std::string b(64 * 1024, 'b');
  auto ref1 = journal.append_payload(a);
  REQUIRE(ref1.has_value());
  auto ref2 = journal.append_payload(b);
  REQUIRE(ref2.has_value());
  auto read1 =
      journal.read_payload(*ref1, [](std::string_view) { return true; });
  REQUIRE(read1.has_value());
  auto read2 =
      journal.read_payload(*ref2, [](std::string_view) { return true; });
  REQUIRE(read2.has_value());
  CHECK(journal.payload_cache_used() == 2 * 64 * 1024);

  // The Lua option re-bounds the running journal mid-session; the getter
  // round-trips.
  CHECK(script_value<long long>(
            *app.script(), "return otter.option.history_cache_bytes(65536)") ==
        65536);
  CHECK(journal.payload_cache_used() == 64 * 1024);
  CHECK(script_value<long long>(*app.script(),
                                "return otter.option.history_cache_bytes()") ==
        65536);

  // Growing back lifts the cap; the evicted ref returns without eviction.
  CHECK(script_value<long long>(
            *app.script(), "return otter.option.history_cache_bytes(262144)") ==
        262144);
  auto back1 =
      journal.read_payload(*ref1, [](std::string_view) { return true; });
  REQUIRE(back1.has_value());
  auto back2 =
      journal.read_payload(*ref2, [](std::string_view) { return true; });
  REQUIRE(back2.has_value());
  CHECK(journal.payload_cache_used() == 2 * 64 * 1024);
}

TEST_CASE("a tabbar.render handler cannot close a tab mid-frame") {
  Quiet_app_env quiet_env;
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  app.script()->memory_guard().set_count_budget_mode(true);
  sol::state_view view(app.script()->lua_state()->raw());
  const std::string dir = otter::test::fresh_temp_dir("otter_tabbar_guard");
  const std::string a = dir + "/guard_a.lua";
  const std::string b = dir + "/guard_b.lua";
  write_file(a, "x = 1\n");
  write_file(b, "y = 2\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.load_file(b)); // two clean tabs in the primary pane
  view.safe_script(R"lua(
    CLOSES = 0
    otter.slot.register("tabbar.render", function()
      if CLOSES == 0 then
        CLOSES = 1
        otter.tab.close(0)
      end
    end)
  )lua");
  otter::sdl::push_quit(); // the backend lives once run() started
  REQUIRE(app.run() == 0);
  app.pump_frame_for_test(); // the strip renders; the slot fires; refused
  CHECK(app.tab_count() == 2);
  // Materialize the sol proxy first: streaming a table_proxy through the
  // CHECK macro is ambiguous under MSVC (an error_code overload enters the
  // set) and breaks the Windows compile.
  const int closes = view["CLOSES"];
  CHECK(closes == 1); // the handler did run (the close was refused)
  app.pump_frame_for_test(); // second frame: no repeat close attempt
  CHECK(app.tab_count() == 2);
}

TEST_CASE("the default font_panel command drives the picker panel") {
  // Builtins ON (the default plugin carries the command), user config OFF
  // and the suite's temp data dir keeps every path inside the test.
  struct Scoped_no_config {
    Scoped_no_config() { otter::test::set_env_var("OTTER_NO_CONFIG", "1"); }
    ~Scoped_no_config() { otter::test::unset_env_var("OTTER_NO_CONFIG"); }
  } scoped_no_config;
  otter::app::App app;
  // The builtins load inside run() (the loader's built-in phase); the quit
  // event does not route through the state, so the panel stays open and
  // observable after the loop, like the fuzzy popup cases.
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  REQUIRE(app.script() != nullptr);

  // The default plugin registered the M-x command; running it opens the
  // generic picker panel over the system font scan.
  const auto *panel = app.commands().find_by_name("font_panel");
  REQUIRE(panel != nullptr);
  REQUIRE(app.commands().execute(panel->id).has_value());
  CHECK(app.list_panel_open());
  CHECK(app.states().active_name() == "panel");
  const std::size_t all = app.list_panel_rows();
  CHECK(all > 0);

  // Typing filters the rows (the container's query line -- the same search
  // the palette has always had). A gibberish needle empties the list.
  otter::sdl::push_text_input("zzqq");
  app.pump_frame_for_test();
  CHECK(app.list_panel_query() == "zzqq");
  CHECK(app.list_panel_rows() == 0);
  otter::sdl::push_key(otter::sdl::Key::backspace);
  app.pump_frame_for_test();
  CHECK(app.list_panel_query() == "zzq"); // the editing rows run on the query

  // Clear the needle so rows exist again, then accept: the panel closes
  // and the hook runs (headless the apply lands on the failure notice --
  // the font swap needs the real backend).
  for (int i = 0; i < 3; ++i) {
    otter::sdl::push_key(otter::sdl::Key::backspace);
    app.pump_frame_for_test();
  }
  CHECK(app.list_panel_query().empty());
  REQUIRE(app.list_panel_rows() > 0);
  REQUIRE(app.commands().execute(app.commands().find_by_name("panel_accept")->id)
              .has_value());
  CHECK_FALSE(app.list_panel_open());
  CHECK(app.states().active_name() != "panel");
}

TEST_CASE("the editor view knobs reach every pane") {
  Quiet_app_env quiet_env;
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  app.script()->memory_guard().set_count_budget_mode(true);
  sol::state_view view(app.script()->lua_state()->raw());
  const std::string dir = otter::test::fresh_temp_dir("otter_view_knobs");
  const std::string a = dir + "/knobs_a.lua";
  write_file(a, "x = 1\n");
  REQUIRE(app.load_file(a));
  // Two panes: the knobs must reach the split pane, not only the primary
  // body (the toggle commands already address every pane; the Lua entry
  // used to fork and only hit the primary).
  app.split_with_tab(app.find_tab_by_path(a), otter::ui::Split_direction::row,
                     false);
  REQUIRE(app.editor_pane_count() == 2);
  view.safe_script(R"lua(
    otter.editor.set_wrap(true)
    otter.editor.set_caret("underline")
    otter.editor.set_tab_width(3)
  )lua");
  CHECK(app.editor_panel().wrap_enabled());
  CHECK(app.editor_panel_at(1).wrap_enabled());
  CHECK(app.editor_panel_at(1).caret_style() ==
        otter::ui::Editor_view::Caret_style::underline);
  CHECK(app.editor_panel_at(1).tab_width() == 3);
}

// ---------------------------------------------------------------------------
// otter.git seam (G-K9)
// ---------------------------------------------------------------------------

namespace {

std::filesystem::path make_git_repo(const std::string &name) {
  const std::filesystem::path root = otter::test::fresh_temp_dir(name);
  std::filesystem::create_directories(root);
  REQUIRE(otter::git::run(root, {"init", "-q"}, otter::git::k_local_timeout)
              .ok());
  // A repo-local identity: the plugin runs `git commit`/`git notes` without
  // -c overrides, and a developer's global config must not decide whether
  // the case passes (a bare CI or Windows box has no global identity).
  REQUIRE(otter::git::run(root, {"config", "user.name", "Otter"},
                          otter::git::k_local_timeout)
              .ok());
  REQUIRE(otter::git::run(root, {"config", "user.email", "otter@example.com"},
                          otter::git::k_local_timeout)
              .ok());
  return root;
}

void force_branch_main(const std::filesystem::path &root) {
  REQUIRE(otter::git::run(root, {"symbolic-ref", "HEAD", "refs/heads/main"},
                          otter::git::k_local_timeout)
              .ok());
}

// Compare two spellings of the same filesystem path. The plugin builds its
// prefilled default with `/`, while an expectation assembled through
// `path::operator/` may carry `\` on Windows; generic_string folds the
// separators, and the trailing separator is stripped so both sides agree.
std::string generic_path_string(const std::filesystem::path &path) {
  std::string out = path.generic_string();
  while (out.size() > 1 && out.back() == '/')
    out.pop_back();
  return out;
}

void git_write(const std::filesystem::path &path, std::string_view body) {
  std::filesystem::create_directories(path.parent_path());
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  REQUIRE(out.good());
  out.write(body.data(), static_cast<std::streamsize>(body.size()));
  REQUIRE(out.good());
}

void commit_all(const std::filesystem::path &root, const char *message) {
  REQUIRE(otter::git::run(root, {"add", "-A"}, otter::git::k_local_timeout)
              .ok());
  REQUIRE(otter::git::run(root,
                          {"-c", "user.email=otter@test", "-c",
                           "user.name=otter", "commit", "-q", "-m", message},
                          otter::git::k_local_timeout)
              .ok());
}

std::string git_head_oid(const std::filesystem::path &root) {
  const auto result =
      otter::git::run(root, {"rev-parse", "HEAD"}, otter::git::k_status_timeout);
  REQUIRE(result.ok());
  std::string oid = result.out;
  while (!oid.empty() && (oid.back() == '\n' || oid.back() == '\r'))
    oid.pop_back();
  return oid;
}

template <typename Pred>
void pump_service_until(
    otter::app::App &app, Pred pred,
    // Failure detection only: running this suite under the ASan lane or a
    // 16-way parallel Windows matrix can stretch a git round trip well past
    // 10 s; 30 s keeps the budget a real-hang detector without flaking on a
    // loaded host.
    std::chrono::milliseconds budget = std::chrono::seconds(30)) {
  const auto deadline = std::chrono::steady_clock::now() + budget;
  while (!pred()) {
    REQUIRE_MESSAGE(std::chrono::steady_clock::now() < deadline,
                    "service pump timed out");
    app.service_frame_for_test();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
}

// Wait for one status read submitted AFTER this call to settle. A settle no
// longer bumps the cache event counter (ref lists follow their own TTLs), so
// the submission counter plus an idle cache is the deterministic seam.
inline void pump_until_status_settle(otter::app::App &app) {
  const std::uint64_t submissions = app.git_cache()->submissions();
  pump_service_until(app, [&] {
    return app.git_cache()->submissions() > submissions &&
           !app.git_cache()->in_flight();
  });
}

bool cache_bound_to(const otter::app::App &app,
                    const std::filesystem::path &root) {
  if (app.git_cache() == nullptr || !app.git_cache()->root())
    return false;
  std::error_code ec;
  const auto bound =
      std::filesystem::weakly_canonical(*app.git_cache()->root(), ec);
  if (ec)
    return false;
  return bound == std::filesystem::weakly_canonical(root, ec) && !ec;
}

long long lua_integer(sol::state_view view, const char *name) {
  return view[name].get<long long>();
}

sol::type lua_type(sol::state_view view, const char *name) {
  const sol::type type = view[name].get_type();
  // An absent global reads as `none` through the proxy; the tests mean
  // "Lua nil" for both spellings.
  return type == sol::type::none ? sol::type::lua_nil : type;
}

} // namespace

TEST_CASE("git job registry stores, completes, drops and clears") {
  sol::state lua;
  lua.open_libraries(sol::lib::base, sol::lib::table);
  otter::script::Git_jobs jobs;

  lua.safe_script("function collect(r) LAST = r.code end");
  jobs.add(1, lua["collect"]);
  CHECK(jobs.has(1));
  sol::table args = lua.create_table();
  args["code"] = 7;
  jobs.complete(1, args);
  CHECK_FALSE(jobs.has(1));
  CHECK(lua["LAST"].get<int>() == 7);

  // drop: no invoke; complete of a dropped id is a no-op.
  lua.safe_script("DROPPED = false");
  lua.safe_script("function dropped(r) DROPPED = true end");
  jobs.add(2, lua["dropped"]);
  jobs.drop(2);
  jobs.complete(2, args);
  CHECK_FALSE(lua["DROPPED"].get<bool>());

  // A throwing callback is dropped and the next one still runs.
  lua.safe_script("function boom(r) error('boom') end");
  lua.safe_script("function fine(r) FINE = true end");
  jobs.add(3, lua["boom"]);
  jobs.add(4, lua["fine"]);
  jobs.complete(3, args);
  jobs.complete(4, args);
  CHECK(lua["FINE"].get<bool>());

  jobs.add(5, lua["collect"]);
  jobs.clear();
  CHECK_FALSE(jobs.has(5));
}

TEST_CASE("git context substitution covers the six tokens") {
  using otter::script::Git_context;
  using otter::script::substitute_git_context;
  Git_context context;
  context.file = "/work/a b.txt";
  context.line = "12";
  context.branch = "main";
  context.commit = "abc123";
  context.repo_root = "/work";
  context.worktree_path = "/work/sub";
  CHECK(substitute_git_context(
            "{{file}}|{{line}}|{{branch}}|{{commit}}|{{repo_root}}|"
            "{{worktree_path}}",
            context) ==
        "/work/a b.txt|12|main|abc123|/work|/work/sub");
  // Repeats substitute every occurrence; unknown tokens stay verbatim.
  CHECK(substitute_git_context("{{branch}} {{branch}} {{nope}}", context) ==
        "main main {{nope}}");
  // Empty values become empty strings (no placeholder residue).
  Git_context empty;
  CHECK(substitute_git_context("[{{file}}][{{line}}]", empty) == "[][]");
  // An unterminated opener is text.
  CHECK(substitute_git_context("x {{file", context) == "x {{file");
}

TEST_CASE("git seam: status returns the documented snapshot") {
  const auto root = make_git_repo("otter_script_git_status");
  force_branch_main(root);
  git_write(root / "alpha.txt", "one\n");
  git_write(root / "beta.txt", "two\n");
  git_write(root / "old.txt", "three\n");
  commit_all(root, "init");
  const std::string oid = git_head_oid(root);

  // One row per state: " M" (worktree), "M " (index), "A " (index) and a
  // staged rename ("R " with the old path in orig_path).
  git_write(root / "alpha.txt", "one changed\n");
  git_write(root / "beta.txt", "two changed\n");
  REQUIRE(otter::git::run(root, {"add", "beta.txt"}, otter::git::k_local_timeout)
              .ok());
  git_write(root / "added.txt", "new\n");
  REQUIRE(
      otter::git::run(root, {"add", "added.txt"}, otter::git::k_local_timeout)
          .ok());
  REQUIRE(otter::git::run(root, {"mv", "old.txt", "new.txt"},
                          otter::git::k_local_timeout)
              .ok());

  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", "1");
  const otter::test::Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");

  {
    const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                                root.string().c_str());
    otter::app::App app;
    REQUIRE(app.script() != nullptr);
    sol::state_view view(app.script()->lua_state()->raw());
    // Cold: nothing is installed before a service pump.
    view.safe_script("COLD = otter.git.status()");
    CHECK(lua_type(view, "COLD") == sol::type::lua_nil);

    pump_service_until(
        app, [&] { return app.git_cache()->get().has_value(); });
    view.safe_script("SNAPSHOT = otter.git.status()");
    REQUIRE(lua_type(view, "SNAPSHOT") == sol::type::table);
    const sol::table snapshot = view["SNAPSHOT"];
    const sol::table branch = snapshot["branch"];
    CHECK(branch["head"].get<std::string>() == "main");
    CHECK_FALSE(branch["detached"].get<bool>());
    CHECK(branch["oid"].get<std::string>() == oid);
    CHECK(branch["upstream"].get<std::string>().empty());
    CHECK_FALSE(branch["merging"].get<bool>());
    CHECK_FALSE(branch["rebasing"].get<bool>());
    CHECK_FALSE(branch["cherry_picking"].get<bool>());
    // A clean checkout has no revert in progress (EXT6 wires REVERT_HEAD).
    CHECK_FALSE(branch["reverting"].get<bool>());

    const sol::table files = snapshot["files"];
    std::map<std::string, sol::table> rows;
    for (std::size_t i = 1; i <= files.size(); ++i) {
      const sol::table row = files[i];
      rows.emplace(row["path"].get<std::string>(), row);
    }
    REQUIRE(rows.contains("alpha.txt"));
    CHECK(rows["alpha.txt"]["index"].get<std::string>() == " ");
    CHECK(rows["alpha.txt"]["worktree"].get<std::string>() == "M");
    CHECK_FALSE(rows["alpha.txt"]["unmerged"].get<bool>());
    CHECK(rows["beta.txt"]["index"].get<std::string>() == "M");
    CHECK(rows["beta.txt"]["worktree"].get<std::string>() == " ");
    CHECK(rows["added.txt"]["index"].get<std::string>() == "A");
    CHECK(rows["added.txt"]["worktree"].get<std::string>() == " ");
    REQUIRE(rows.contains("new.txt"));
    CHECK(rows["new.txt"]["index"].get<std::string>() == "R");
    CHECK(rows["new.txt"]["worktree"].get<std::string>() == " ");
    CHECK(rows["new.txt"]["orig_path"].get<std::string>() == "old.txt");
  }

  // Outside a repository the kernel installs nothing: status() is nil.
  {
    const std::string dir = otter::test::fresh_temp_dir("otter_script_git_none");
    std::filesystem::create_directories(dir);
    const otter::test::Scoped_env_var workspace("OTTER_ROOT", dir.c_str());
    otter::app::App app;
    REQUIRE(app.script() != nullptr);
    pump_service_until(app, [&] { return app.git_install_count() >= 1; });
    sol::state_view view(app.script()->lua_state()->raw());
    view.safe_script("NONE = otter.git.status()");
    CHECK(lua_type(view, "NONE") == sol::type::lua_nil);
  }
}

TEST_CASE("git seam: run_async completes only on the service pump") {
  const auto root = make_git_repo("otter_script_git_run");
  force_branch_main(root);
  git_write(root / "a.txt", "a\n");
  commit_all(root, "init");

  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", "1");
  const otter::test::Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                              root.string().c_str());
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  pump_service_until(app,
                     [&] { return app.git_cache()->root().has_value(); });

  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    JOB1 = otter.git.run_async({"rev-parse", "--is-inside-work-tree"},
                               function(r) R1 = r end)
  )lua");
  const long long first = lua_integer(view, "JOB1");
  CHECK(first > 0);
  // The callback never runs inside the registering call.
  CHECK(lua_type(view, "R1") == sol::type::lua_nil);

  pump_service_until(app, [&] { return lua_type(view, "R1") == sol::type::table; });
  const sol::table r1 = view["R1"];
  CHECK(r1["code"].get<int>() == 0);
  CHECK(r1["out"].get<std::string>().find("true") != std::string::npos);
  CHECK_FALSE(r1["cancelled"].get<bool>());
  CHECK_FALSE(r1["timed_out"].get<bool>());

  view.safe_script(R"lua(
    JOB2 = otter.git.run_async({"rev-parse", "HEAD"},
                               function(r) R2 = r end)
  )lua");
  CHECK(lua_integer(view, "JOB2") > first);
  pump_service_until(app, [&] { return lua_type(view, "R2") == sol::type::table; });
  CHECK(view["R2"]["code"].get<int>() == 0);
}

TEST_CASE("git bindings: typed stash writes drop through the kernel") {
  const auto root = make_git_repo("otter_script_git_typed_stash");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "init");
  git_write(root / "a.txt", "stashed\n");
  REQUIRE(otter::git::run(root, {"stash", "push", "-m", "typed"},
                          otter::git::k_local_timeout)
              .ok());

  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", "1");
  const otter::test::Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                              root.string().c_str());
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  pump_service_until(app,
                     [&] { return app.git_cache()->root().has_value(); });

  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    DROP_ID = otter.git.stash_drop(0, function(r) DROP = r end)
    BAD_ID = otter.git.stash_pop("x", function(r) BAD_RAN = true end)
    NEG_ID = otter.git.stash_drop(-1, function(r) NEG_RAN = true end)
  )lua");
  CHECK(lua_integer(view, "DROP_ID") > 0);
  CHECK(lua_integer(view, "BAD_ID") == 0);
  CHECK(lua_integer(view, "NEG_ID") == 0);
  pump_service_until(app,
                     [&] { return lua_type(view, "DROP") == sol::type::table; });
  const sol::table dropped = view["DROP"];
  CHECK(dropped["code"].get<int>() == 0);
  CHECK_FALSE(dropped["cancelled"].get<bool>());
  const auto listed =
      otter::git::run(root, {"stash", "list"}, otter::git::k_status_timeout);
  REQUIRE(listed.ok());
  CHECK(listed.out.empty());

  // A second drop on the now-empty stack settles non-zero with git's text.
  view.safe_script(R"lua(
    DROP2_ID = otter.git.stash_drop(0, function(r) DROP2 = r end)
  )lua");
  CHECK(lua_integer(view, "DROP2_ID") > 0);
  pump_service_until(
      app, [&] { return lua_type(view, "DROP2") == sol::type::table; });
  const sol::table second = view["DROP2"];
  CHECK(second["code"].get<int>() != 0);
  const std::string text = second["err"].get<std::string>() +
                           second["out"].get<std::string>();
  CHECK_FALSE(text.empty());

  // The rejected calls never registered a callback.
  for (int i = 0; i < 20; ++i)
    app.service_frame_for_test();
  CHECK(lua_type(view, "BAD_RAN") == sol::type::lua_nil);
  CHECK(lua_type(view, "NEG_RAN") == sol::type::lua_nil);
}

TEST_CASE("git bindings: typed worktree writes lock, unlock and remove") {
  const auto root = make_git_repo("otter_script_git_typed_worktree");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "init");
  const std::filesystem::path sibling =
      otter::test::fresh_temp_dir("otter_script_git_typed_wt");
  REQUIRE(otter::git::run(root, {"worktree", "add", sibling.string()},
                          otter::git::k_local_timeout)
              .ok());

  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", "1");
  const otter::test::Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                              root.string().c_str());
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  pump_service_until(app,
                     [&] { return app.git_cache()->root().has_value(); });

  sol::state_view view(app.script()->lua_state()->raw());
  view["WT"] = sibling.string();
  view["MAIN"] = root.string();

  view.safe_script(R"lua(
    LOCK_ID = otter.git.worktree_lock(WT, function(r) LOCK = r end)
  )lua");
  CHECK(lua_integer(view, "LOCK_ID") > 0);
  pump_service_until(app,
                     [&] { return lua_type(view, "LOCK") == sol::type::table; });
  CHECK(view["LOCK"]["code"].get<int>() == 0);
  const auto locked =
      otter::git::run(root, {"worktree", "list", "--porcelain"},
                      otter::git::k_status_timeout);
  REQUIRE(locked.ok());
  CHECK(locked.out.find("locked") != std::string::npos);

  view.safe_script(R"lua(
    UNLOCK_ID = otter.git.worktree_unlock(WT, function(r) UNLOCK = r end)
  )lua");
  pump_service_until(
      app, [&] { return lua_type(view, "UNLOCK") == sol::type::table; });
  CHECK(view["UNLOCK"]["code"].get<int>() == 0);
  const auto unlocked =
      otter::git::run(root, {"worktree", "list", "--porcelain"},
                      otter::git::k_status_timeout);
  REQUIRE(unlocked.ok());
  CHECK(unlocked.out.find("locked") == std::string::npos);

  view.safe_script(R"lua(
    REMOVE_ID = otter.git.worktree_remove(WT, function(r) REMOVE = r end)
  )lua");
  pump_service_until(
      app, [&] { return lua_type(view, "REMOVE") == sol::type::table; });
  CHECK(view["REMOVE"]["code"].get<int>() == 0);
  std::error_code ec;
  CHECK_FALSE(std::filesystem::exists(sibling, ec));

  view.safe_script(R"lua(
    MAIN_ID = otter.git.worktree_remove(MAIN, function(r) MAIN_RESULT = r end)
  )lua");
  pump_service_until(app, [&] {
    return lua_type(view, "MAIN_RESULT") == sol::type::table;
  });
  const sol::table main_result = view["MAIN_RESULT"];
  CHECK(main_result["code"].get<int>() != 0);
  CHECK(main_result["err"].get<std::string>().find(
            "cannot remove the main worktree") != std::string::npos);
}

TEST_CASE("git bindings: worktree remove treats a nil force as false") {
  const auto root = make_git_repo("otter_script_git_wt_nil_force");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "init");
  const std::filesystem::path clean =
      otter::test::fresh_temp_dir("otter_script_git_wt_nil_force_clean");
  const std::filesystem::path dirty =
      otter::test::fresh_temp_dir("otter_script_git_wt_nil_force_dirty");
  REQUIRE(otter::git::run(root, {"worktree", "add", clean.string()},
                          otter::git::k_local_timeout)
              .ok());
  REQUIRE(otter::git::run(root, {"worktree", "add", dirty.string()},
                          otter::git::k_local_timeout)
              .ok());
  git_write(dirty / "dirty.txt", "local\n");

  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", "1");
  const otter::test::Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                              root.string().c_str());
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  pump_service_until(app,
                     [&] { return app.git_cache()->root().has_value(); });

  sol::state_view view(app.script()->lua_state()->raw());
  view["CLEAN"] = clean.string();
  view["DIRTY"] = dirty.string();
  // nil (like an omitted force) removes a clean worktree without forcing.
  view.safe_script(R"lua(
    CLEAN_ID = otter.git.worktree_remove(CLEAN, nil, function(r) CLEAN_R = r end)
  )lua");
  CHECK(lua_integer(view, "CLEAN_ID") > 0);
  pump_service_until(
      app, [&] { return lua_type(view, "CLEAN_R") == sol::type::table; });
  CHECK(view["CLEAN_R"]["code"].get<int>() == 0);
  std::error_code ec;
  CHECK_FALSE(std::filesystem::exists(clean, ec));

  // nil is false, never truthy: a dirty worktree is still refused with "force
  // required" (a truthy nil would force-remove and succeed).
  view.safe_script(R"lua(
    DIRTY_ID = otter.git.worktree_remove(DIRTY, nil, function(r) DIRTY_R = r end)
  )lua");
  CHECK(lua_integer(view, "DIRTY_ID") > 0);
  pump_service_until(
      app, [&] { return lua_type(view, "DIRTY_R") == sol::type::table; });
  const sol::table dirty_result = view["DIRTY_R"];
  CHECK(dirty_result["code"].get<int>() != 0);
  CHECK(dirty_result["err"].get<std::string>().find("force required") !=
        std::string::npos);
  CHECK(std::filesystem::exists(dirty / ".git"));
}

TEST_CASE("git bindings: typed tag and remote writes go through the kernel") {
  const auto root = make_git_repo("otter_script_git_typed_refs");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "init");

  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", "1");
  const otter::test::Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                              root.string().c_str());
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  pump_service_until(app,
                     [&] { return app.git_cache()->root().has_value(); });

  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    CREATE_ID = otter.git.tag_create("v1.0", function(r) CREATE = r end)
    ADD_ID = otter.git.remote_add("origin", "https://example.com/r.git",
                                  function(r) ADD = r end)
  )lua");
  CHECK(lua_integer(view, "CREATE_ID") > 0);
  CHECK(lua_integer(view, "ADD_ID") > 0);
  pump_service_until(app,
                     [&] { return lua_type(view, "CREATE") == sol::type::table; });
  pump_service_until(app,
                     [&] { return lua_type(view, "ADD") == sol::type::table; });
  CHECK(view["CREATE"]["code"].get<int>() == 0);
  CHECK(view["ADD"]["code"].get<int>() == 0);

  // The repository really carries the tag and the remote now.
  const auto tags =
      otter::git::run(root, {"tag", "--list"}, otter::git::k_status_timeout);
  REQUIRE(tags.ok());
  CHECK(tags.out == "v1.0\n");
  const auto remotes =
      otter::git::run(root, {"remote", "-v"}, otter::git::k_status_timeout);
  REQUIRE(remotes.ok());
  CHECK(remotes.out.find("origin") != std::string::npos);

  view.safe_script(R"lua(
    DELETE_ID = otter.git.tag_delete("v1.0", function(r) DELETE = r end)
    REMOVE_ID = otter.git.remote_remove("origin", function(r) REMOVE = r end)
  )lua");
  CHECK(lua_integer(view, "DELETE_ID") > 0);
  CHECK(lua_integer(view, "REMOVE_ID") > 0);
  pump_service_until(app,
                     [&] { return lua_type(view, "DELETE") == sol::type::table; });
  pump_service_until(app,
                     [&] { return lua_type(view, "REMOVE") == sol::type::table; });
  CHECK(view["DELETE"]["code"].get<int>() == 0);
  CHECK(view["REMOVE"]["code"].get<int>() == 0);

  const auto tags_after =
      otter::git::run(root, {"tag", "--list"}, otter::git::k_status_timeout);
  REQUIRE(tags_after.ok());
  CHECK(tags_after.out.empty());
  const auto remotes_after =
      otter::git::run(root, {"remote", "-v"}, otter::git::k_status_timeout);
  REQUIRE(remotes_after.ok());
  CHECK(remotes_after.out.empty());

  // An invalid name or URL is refused by the kernel: the callback still
  // runs, with a failure and git's message, and nothing changes.
  view.safe_script(R"lua(
    BAD_ID = otter.git.tag_create("-x", function(r) BAD = r end)
    BAD_REMOTE_ID = otter.git.remote_add("origin", "-x",
                                         function(r) BAD_REMOTE = r end)
    NON_STRING_ID = otter.git.tag_delete(7, function(r) NON_STRING_RAN = true end)
  )lua");
  CHECK(lua_integer(view, "BAD_ID") > 0);
  CHECK(lua_integer(view, "BAD_REMOTE_ID") > 0);
  CHECK(lua_integer(view, "NON_STRING_ID") == 0);
  pump_service_until(app,
                     [&] { return lua_type(view, "BAD") == sol::type::table; });
  pump_service_until(app, [&] {
    return lua_type(view, "BAD_REMOTE") == sol::type::table;
  });
  CHECK(view["BAD"]["code"].get<int>() != 0);
  CHECK(view["BAD"]["err"].get<std::string>() == "invalid tag name");
  CHECK(view["BAD_REMOTE"]["code"].get<int>() != 0);
  CHECK(view["BAD_REMOTE"]["err"].get<std::string>() == "invalid url");

  // The misuse call never registered a callback, and no write happened.
  for (int i = 0; i < 20; ++i)
    app.service_frame_for_test();
  CHECK(lua_type(view, "NON_STRING_RAN") == sol::type::lua_nil);
  const auto tags_bad =
      otter::git::run(root, {"tag", "--list"}, otter::git::k_status_timeout);
  REQUIRE(tags_bad.ok());
  CHECK(tags_bad.out.empty());
  const auto remotes_bad =
      otter::git::run(root, {"remote", "-v"}, otter::git::k_status_timeout);
  REQUIRE(remotes_bad.ok());
  CHECK(remotes_bad.out.empty());
}

TEST_CASE("git bindings: branch writes parse force spellings and validate "
          "names") {
  const auto root = make_git_repo("otter_ext15_branch_bindings");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  REQUIRE(otter::git::run(root, {"branch", "feature"},
                          otter::git::k_local_timeout)
              .ok());
  REQUIRE(otter::git::run(root, {"branch", "feature2"},
                          otter::git::k_local_timeout)
              .ok());
  REQUIRE(otter::git::run(root, {"checkout", "-q", "-b", "unmerged"},
                          otter::git::k_local_timeout)
              .ok());
  git_write(root / "u.txt", "u\n");
  commit_all(root, "unmerged work");
  REQUIRE(otter::git::run(root, {"checkout", "-q", "main"},
                          otter::git::k_local_timeout)
              .ok());
  // The suite-wide helper sits in a later anonymous namespace; this test
  // needs only the trimmed stdout.
  const auto git_text = [&](const std::filesystem::path &repo,
                            std::vector<std::string> args) -> std::string {
    const auto result =
        otter::git::run(repo, std::move(args), otter::git::k_status_timeout);
    REQUIRE(result.ok());
    std::string text = result.out;
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
      text.pop_back();
    return text;
  };

  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", "1");
  const otter::test::Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                              root.string().c_str());
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  pump_service_until(app,
                     [&] { return app.git_cache()->root().has_value(); });

  sol::state_view view(app.script()->lua_state()->raw());
  // `(name, cb)` and `(name, nil, cb)` both dispatch an unforced `-d`.
  view.safe_script(R"lua(
    TWO_ID = otter.git.branch_delete("feature", function(r) TWO = r end)
    NIL_ID = otter.git.branch_delete("feature2", nil, function(r) NIL = r end)
  )lua");
  CHECK(lua_integer(view, "TWO_ID") > 0);
  CHECK(lua_integer(view, "NIL_ID") > 0);
  pump_service_until(app,
                     [&] { return lua_type(view, "TWO") == sol::type::table; });
  pump_service_until(app,
                     [&] { return lua_type(view, "NIL") == sol::type::table; });
  CHECK(view["TWO"]["code"].get<int>() == 0);
  CHECK(view["NIL"]["code"].get<int>() == 0);
  CHECK(git_text(root, {"branch", "--list", "feature"}).empty());
  CHECK(git_text(root, {"branch", "--list", "feature2"}).empty());

  // A non-boolean, non-nil force is misuse: zero and no callback.
  view.safe_script(R"lua(
    BAD_FORCE_ID = otter.git.branch_delete("unmerged", 7,
                                           function(r) BAD_FORCE_RAN = true end)
  )lua");
  CHECK(lua_integer(view, "BAD_FORCE_ID") == 0);
  for (int i = 0; i < 20; ++i)
    app.service_frame_for_test();
  CHECK(lua_type(view, "BAD_FORCE_RAN") == sol::type::lua_nil);
  CHECK(git_text(root, {"branch", "--list", "unmerged"}) == "  unmerged");

  // false refuses the unmerged branch with -d; true retries with -D.
  view.safe_script(R"lua(
    SOFT_ID = otter.git.branch_delete("unmerged", false, function(r) SOFT = r end)
  )lua");
  pump_service_until(app,
                     [&] { return lua_type(view, "SOFT") == sol::type::table; });
  CHECK(view["SOFT"]["code"].get<int>() != 0);
  CHECK(view["SOFT"]["err"].get<std::string>().find("not fully merged") !=
        std::string::npos);
  CHECK(git_text(root, {"branch", "--list", "unmerged"}) == "  unmerged");
  view.safe_script(R"lua(
    FORCED_ID = otter.git.branch_delete("unmerged", true, function(r) FORCED = r end)
  )lua");
  pump_service_until(
      app, [&] { return lua_type(view, "FORCED") == sol::type::table; });
  CHECK(view["FORCED"]["code"].get<int>() == 0);
  CHECK(git_text(root, {"branch", "--list", "unmerged"}).empty());

  // Create checks the branch out and rename moves it; invalid names still
  // reach the callback with the kernel's message.
  view.safe_script(R"lua(
    CREATE_ID = otter.git.branch_create("topic", function(r) CREATE = r end)
  )lua");
  pump_service_until(
      app, [&] { return lua_type(view, "CREATE") == sol::type::table; });
  CHECK(view["CREATE"]["code"].get<int>() == 0);
  CHECK(git_text(root, {"rev-parse", "--abbrev-ref", "HEAD"}) == "topic");
  view.safe_script(R"lua(
    RENAME_ID = otter.git.branch_rename("topic", "topic2",
                                        function(r) RENAME = r end)
  )lua");
  pump_service_until(
      app, [&] { return lua_type(view, "RENAME") == sol::type::table; });
  CHECK(view["RENAME"]["code"].get<int>() == 0);
  CHECK(git_text(root, {"branch", "--list", "topic2"}) == "* topic2");
  CHECK(git_text(root, {"branch", "--list", "topic"}).empty());
  view.safe_script(R"lua(
    BAD_CREATE_ID = otter.git.branch_create("-x", function(r) BAD_CREATE = r end)
    BAD_RENAME_ID = otter.git.branch_rename("-x", "y",
                                            function(r) BAD_RENAME = r end)
  )lua");
  pump_service_until(
      app, [&] { return lua_type(view, "BAD_CREATE") == sol::type::table; });
  pump_service_until(
      app, [&] { return lua_type(view, "BAD_RENAME") == sol::type::table; });
  CHECK(view["BAD_CREATE"]["code"].get<int>() != 0);
  CHECK(view["BAD_CREATE"]["err"].get<std::string>() == "invalid branch name");
  CHECK(view["BAD_RENAME"]["code"].get<int>() != 0);
  CHECK(view["BAD_RENAME"]["err"].get<std::string>() == "invalid branch name");

  // A non-string name is misuse at the seam: zero and no callback.
  view.safe_script(R"lua(
    NON_STRING_ID = otter.git.branch_delete(7,
                                            function(r) NON_STRING_RAN = true end)
  )lua");
  CHECK(lua_integer(view, "NON_STRING_ID") == 0);
  for (int i = 0; i < 20; ++i)
    app.service_frame_for_test();
  CHECK(lua_type(view, "NON_STRING_RAN") == sol::type::lua_nil);

  // With no repository bound all three return zero and drop the callback.
  {
    const std::string bare =
        otter::test::fresh_temp_dir("otter_ext15_branch_unbound");
    const otter::test::Scoped_env_var unbound("OTTER_ROOT", bare.c_str());
    otter::app::App bare_app;
    REQUIRE(bare_app.script() != nullptr);
    sol::state_view bare_view(bare_app.script()->lua_state()->raw());
    bare_view.safe_script(R"lua(
      U_CREATE = otter.git.branch_create("x", function() U_RAN = true end)
      U_DELETE = otter.git.branch_delete("x", function() U_RAN = true end)
      U_RENAME = otter.git.branch_rename("x", "y", function() U_RAN = true end)
    )lua");
    CHECK(lua_integer(bare_view, "U_CREATE") == 0);
    CHECK(lua_integer(bare_view, "U_DELETE") == 0);
    CHECK(lua_integer(bare_view, "U_RENAME") == 0);
    for (int i = 0; i < 20; ++i)
      bare_app.service_frame_for_test();
    CHECK(lua_type(bare_view, "U_RAN") == sol::type::lua_nil);
  }
}

TEST_CASE("git seam: malformed requests return zero and drop the callback") {
  const auto root = make_git_repo("otter_script_git_bad");
  force_branch_main(root);
  git_write(root / "a.txt", "a\n");
  commit_all(root, "init");

  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", "1");
  const otter::test::Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                              root.string().c_str());
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  pump_service_until(app,
                     [&] { return app.git_cache()->root().has_value(); });

  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    EMPTY_ID = otter.git.run_async({}, function(r) EMPTY_RAN = true end)
    EMPTY_LINE = otter.git.run_shell_async("", function(r) LINE_RAN = true end)
    NUL_ARG = otter.git.run_async({"rev-parse", "a\0b"},
                                  function(r) NUL_RAN = true end)
  )lua");
  CHECK(lua_integer(view, "EMPTY_ID") == 0);
  CHECK(lua_integer(view, "EMPTY_LINE") == 0);
  CHECK(lua_integer(view, "NUL_ARG") == 0);

  for (int i = 0; i < 20; ++i)
    app.service_frame_for_test();
  CHECK(lua_type(view, "EMPTY_RAN") == sol::type::lua_nil);
  CHECK(lua_type(view, "LINE_RAN") == sol::type::lua_nil);
  CHECK(lua_type(view, "NUL_RAN") == sol::type::lua_nil);
}

TEST_CASE("git seam: run_shell_async runs the shell and substitutes tokens") {
  const auto root = make_git_repo("otter_script_git_shell");
  force_branch_main(root);
  git_write(root / "a.txt", "a\n");
  commit_all(root, "init");

  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", "1");
  const otter::test::Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                              root.string().c_str());
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  pump_service_until(app,
                     [&] { return app.git_cache()->get().has_value(); });

  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    SHELL_ID = otter.git.run_shell_async("git --version",
                                         function(r) SHELL_RESULT = r end)
  )lua");
  CHECK(lua_integer(view, "SHELL_ID") > 0);
  pump_service_until(
      app, [&] { return lua_type(view, "SHELL_RESULT") == sol::type::table; });
  const sol::table result = view["SHELL_RESULT"];
  CHECK(result["code"].get<int>() == 0);
  CHECK(result["out"].get<std::string>().find("git version") !=
        std::string::npos);

#ifndef _WIN32
  // Substitution: branch and repo root reach the shell verbatim (values are
  // not pre-quoted; this line quotes them itself).
  const std::string canonical =
      std::filesystem::weakly_canonical(root).string();
  view.safe_script(R"lua(
    SUBST_ID = otter.git.run_shell_async(
      "printf '%s|%s' '{{branch}}' '{{repo_root}}'",
      function(r) SUBST_RESULT = r end)
  )lua");
  pump_service_until(app, [&] {
    return lua_type(view, "SUBST_RESULT") == sol::type::table;
  });
  const sol::table substituted = view["SUBST_RESULT"];
  CHECK(substituted["code"].get<int>() == 0);
  CHECK(substituted["out"].get<std::string>() == "main|" + canonical);
#endif
}

TEST_CASE("git seam: cancel drops the callback without killing the shell") {
  const auto root = make_git_repo("otter_script_git_cancel");
  force_branch_main(root);
  git_write(root / "a.txt", "a\n");
  commit_all(root, "init");

  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", "1");
  const otter::test::Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                              root.string().c_str());
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  pump_service_until(app,
                     [&] { return app.git_cache()->root().has_value(); });

  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    CANCEL_RAN = false
    CANCEL_ID = otter.git.run_shell_async("git cat-file --batch",
                                          function(r) CANCEL_RAN = true end)
    CANCEL_OK = otter.git.cancel(CANCEL_ID)
  )lua");
  const long long id = lua_integer(view, "CANCEL_ID");
  REQUIRE(id > 0);
  CHECK(view["CANCEL_OK"].get<bool>());
  CHECK_FALSE(app.script()->git_jobs()->has(static_cast<std::uint64_t>(id)));

  // The service seam erases the App entry; the callback never runs. The
  // blocked shell dies with ~App (Client::shutdown), so the case ends.
  for (int i = 0; i < 20; ++i)
    app.service_frame_for_test();
  CHECK_FALSE(view["CANCEL_RAN"].get<bool>());
}

TEST_CASE("git seam: a throwing callback does not poison the next job") {
  const auto root = make_git_repo("otter_script_git_throw");
  force_branch_main(root);
  git_write(root / "a.txt", "a\n");
  commit_all(root, "init");

  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", "1");
  const otter::test::Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                              root.string().c_str());
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  pump_service_until(app,
                     [&] { return app.git_cache()->root().has_value(); });

  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    FIRST_RAN = false
    SECOND_RAN = false
    otter.git.run_async({"rev-parse", "HEAD"}, function(r)
      FIRST_RAN = true
      error("boom")
    end)
    otter.git.run_async({"rev-parse", "HEAD"},
                        function(r) SECOND_RAN = true end)
  )lua");
  pump_service_until(app, [&] { return view["SECOND_RAN"].get<bool>(); });
  CHECK(view["FIRST_RAN"].get<bool>());
  view.safe_script("AFTER = 1 + 1");
  CHECK(view["AFTER"].get<int>() == 2);
}

TEST_CASE("git seam: reload drops pending callbacks") {
  const auto root = make_git_repo("otter_script_git_reload");
  force_branch_main(root);
  git_write(root / "a.txt", "a\n");
  commit_all(root, "init");

  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", "1");
  const otter::test::Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                              root.string().c_str());
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  pump_service_until(app,
                     [&] { return app.git_cache()->root().has_value(); });

  std::uint64_t id = 0;
  {
    sol::state_view view(app.script()->lua_state()->raw());
    view.safe_script(R"lua(
      RELOAD_RAN = false
      RELOAD_ID = otter.git.run_shell_async("git cat-file --batch",
                                            function(r) RELOAD_RAN = true end)
    )lua");
    id = static_cast<std::uint64_t>(lua_integer(view, "RELOAD_ID"));
    REQUIRE(id > 0);
  }
  app.script()->reload();
  CHECK_FALSE(app.script()->git_jobs()->has(id));

  for (int i = 0; i < 20; ++i)
    app.service_frame_for_test();
}

TEST_CASE("git seam: repo and status hooks fire once per root") {
  const std::string nonrepo = otter::test::fresh_temp_dir("otter_script_git_hooks_none");
  std::filesystem::create_directories(nonrepo);
  const auto repo_a = make_git_repo("otter_script_git_hooks_a");
  force_branch_main(repo_a);
  git_write(repo_a / "a.txt", "a\n");
  commit_all(repo_a, "init");
  const auto repo_b = make_git_repo("otter_script_git_hooks_b");
  force_branch_main(repo_b);
  git_write(repo_b / "b.txt", "b\n");
  commit_all(repo_b, "init");

  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", "1");
  const otter::test::Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const otter::test::Scoped_env_var workspace("OTTER_ROOT", nonrepo.c_str());
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    REPO_COUNT = 0
    STATUS_COUNT = 0
    otter.event.on("on_git_repo", function() REPO_COUNT = REPO_COUNT + 1 end)
    otter.event.on("on_git_status", function(s)
      STATUS_COUNT = STATUS_COUNT + 1
      LAST_STATUS = s
    end)
  )lua");

  pump_service_until(app, [&] { return app.git_install_count() >= 1; });
  CHECK(lua_integer(view, "REPO_COUNT") == 0);

  REQUIRE(app.set_workspace(repo_a));
  pump_service_until(app, [&] {
    return cache_bound_to(app, repo_a) && lua_integer(view, "REPO_COUNT") >= 1;
  });
  CHECK(lua_integer(view, "REPO_COUNT") == 1);
  pump_service_until(app, [&] { return lua_integer(view, "STATUS_COUNT") >= 1; });
  {
    const sol::table last = view["LAST_STATUS"];
    CHECK(last["branch"]["head"].get<std::string>() == "main");
    CHECK(last["files"].get_type() == sol::type::table);
  }
  // mark_dirty forces one refetch: the hook fires again with the new table.
  const long long status_before = lua_integer(view, "STATUS_COUNT");
  app.git_cache()->mark_dirty();
  pump_service_until(
      app, [&] { return lua_integer(view, "STATUS_COUNT") > status_before; });

  // Re-discovering the SAME root installs again but is not a repo change.
  const std::uint64_t installs = app.git_install_count();
  app.git_client()->discover(repo_a);
  pump_service_until(app,
                     [&] { return app.git_install_count() > installs; });
  CHECK(lua_integer(view, "REPO_COUNT") == 1);

  REQUIRE(app.set_workspace(repo_b));
  pump_service_until(app, [&] {
    return cache_bound_to(app, repo_b) && lua_integer(view, "REPO_COUNT") >= 2;
  });
  CHECK(lua_integer(view, "REPO_COUNT") == 2);
}

TEST_CASE("git seam: OTTER_NO_GIT degrades to nil and 0 but binds") {
  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", "1");
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", "1");
  const otter::test::Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const std::string dir = otter::test::fresh_temp_dir("otter_script_git_nogit");
  std::filesystem::create_directories(dir);
  const otter::test::Scoped_env_var workspace("OTTER_ROOT", dir.c_str());
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  CHECK(app.git_client() == nullptr);
  CHECK(app.git_cache() == nullptr);

  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    NOGIT_STATUS = otter.git.status()
    NOGIT_ID = otter.git.run_async({"status"}, function(r) end)
    NOGIT_SHELL = otter.git.run_shell_async("echo x", function(r) end)
    NOGIT_CANCEL = otter.git.cancel(1)
    NOGIT_TABLE = type(otter.git)
  )lua");
  CHECK(lua_type(view, "NOGIT_STATUS") == sol::type::lua_nil);
  CHECK(lua_integer(view, "NOGIT_ID") == 0);
  CHECK(lua_integer(view, "NOGIT_SHELL") == 0);
  CHECK_FALSE(view["NOGIT_CANCEL"].get<bool>());
  CHECK(view["NOGIT_TABLE"].get<std::string>() == "table");
}

// ---------------------------------------------------------------------------
// git plugin (G-L1): the lazy triggers against real repositories
// ---------------------------------------------------------------------------

TEST_CASE("git plugin: a non-repo workspace never auto-loads") {
  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  const otter::test::Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  const otter::test::Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const otter::test::Scoped_env_var no_res("OTTER_RESOURCE_DIR", nullptr);
  const otter::test::Leader_guard leader("<space>");
  const std::string nonrepo = otter::test::fresh_temp_dir("otter_l1_nonrepo");
  std::filesystem::create_directories(nonrepo);
  const otter::test::Scoped_env_var workspace("OTTER_ROOT", nonrepo.c_str());

  otter::app::App app;
  // App::run scans the assets; these cases drive the service seam directly,
  // so run the established scan explicitly (§4).
  const auto exe_dir = otter::platform::executable_dir();
  REQUIRE_FALSE(exe_dir.empty());
  app.script()->loader()->load_all(exe_dir.string());
  auto *loader = app.script()->loader();
  REQUIRE(loader != nullptr);
  REQUIRE(loader->pending_count() == 1);
  CHECK_FALSE(loader->is_loaded("git"));
  CHECK(app.commands().find_by_name("git") == nullptr);
  CHECK_FALSE(
      app.base_keymap().lookup(otter::test::seq_of("<space> g s")).has_value());

  // Discovery settles with no repository: there is no on_git_repo to fire,
  // so the body must still never run on its own.
  pump_service_until(app, [&] { return app.git_install_count() >= 1; });
  CHECK(loader->pending_count() == 1);
  CHECK_FALSE(loader->is_loaded("git"));
  CHECK(app.commands().find_by_name("git") == nullptr);
  CHECK_FALSE(
      app.base_keymap().lookup(otter::test::seq_of("<space> g s")).has_value());
}

TEST_CASE("git plugin: on_git_repo loads it and on_git_status keeps it fresh") {
  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  const otter::test::Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  const otter::test::Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const otter::test::Scoped_env_var no_res("OTTER_RESOURCE_DIR", nullptr);
  const otter::test::Leader_guard leader("<space>");
  const std::string nonrepo = otter::test::fresh_temp_dir("otter_l1_switch");
  std::filesystem::create_directories(nonrepo);
  {
    const otter::test::Scoped_env_var workspace("OTTER_ROOT", nonrepo.c_str());

    otter::app::App app;
    const auto exe_dir = otter::platform::executable_dir();
    REQUIRE_FALSE(exe_dir.empty());
    app.script()->loader()->load_all(exe_dir.string());
    auto *loader = app.script()->loader();
    REQUIRE(loader != nullptr);
    REQUIRE(loader->pending_count() == 1);
    CHECK_FALSE(loader->is_loaded("git"));
    pump_service_until(app, [&] { return app.git_install_count() >= 1; });
    CHECK(loader->pending_count() == 1);
    CHECK_FALSE(loader->is_loaded("git"));

    // -- T6a: on_git_repo is the lazy load trigger ----------------------
    const auto repo_a = make_git_repo("otter_l1_repo_a");
    force_branch_main(repo_a);
    git_write(repo_a / "a.txt", "a\n");
    commit_all(repo_a, "init");
    git_write(repo_a / "a.txt", "a changed\n"); // unstaged modification

    REQUIRE(app.set_workspace(repo_a));
    pump_service_until(app, [&] {
      return loader->is_loaded("git") && cache_bound_to(app, repo_a);
    });
    pump_service_until(app,
                       [&] { return app.git_cache()->get().has_value(); });
    CHECK(loader->pending_count() == 0);
    CHECK(app.commands().find_by_name("git") != nullptr);

    sol::state_view view(app.script()->lua_state()->raw());
    view.safe_script("assert(otter.command.execute('git') == true)");
    const auto &history = app.notifications().history();
    REQUIRE_FALSE(history.empty());
    CHECK(history.front().text ==
          "git: main | upstream - | ahead 0 behind 0 | staged 0 unstaged 1 "
          "untracked 0 conflicts 0");

    // -- T6b: on_git_status updates the hook cache (same root) ----------
    git_write(repo_a / "new.txt", "new\n");
    app.git_cache()->mark_dirty();
    pump_service_until(app, [&] {
      const auto &snapshot = app.git_cache()->get();
      return snapshot && snapshot->files.size() == 2;
    });
    view.safe_script("assert(otter.command.execute('git') == true)");
    REQUIRE_FALSE(history.empty());
    CHECK(history.front().text ==
          "git: main | upstream - | ahead 0 behind 0 | staged 0 unstaged 1 "
          "untracked 1 conflicts 0");

    // A root switch rebinds the cache; the command follows the new repo.
    const auto repo_b = make_git_repo("otter_l1_repo_b");
    REQUIRE(otter::git::run(repo_b, {"symbolic-ref", "HEAD", "refs/heads/topic"},
                            otter::git::k_local_timeout)
                .ok());
    git_write(repo_b / "b.txt", "b\n");
    commit_all(repo_b, "init");

    REQUIRE(app.set_workspace(repo_b));
    pump_service_until(app, [&] {
      return cache_bound_to(app, repo_b) &&
             app.git_cache()->get().has_value();
    });
    view.safe_script("assert(otter.command.execute('git') == true)");
    REQUIRE_FALSE(history.empty());
    CHECK(history.front().text ==
          "git: topic | upstream - | ahead 0 behind 0 | staged 0 unstaged 0 "
          "untracked 0 conflicts 0");
  }
}

// ---------------------------------------------------------------------------
// G-L2: Status panel actions
// ---------------------------------------------------------------------------

TEST_CASE("otter.prompt.ask without a session is a warned false") {
  Engine_fixture fx;
  CHECK_FALSE(script_value<bool>(
      fx.engine, "return otter.prompt.ask('Message', function() end)"));
  CHECK(script_error(fx.engine, "otter.prompt.ask(1, function() end)")
            .find("title") != std::string::npos);
  CHECK(script_error(fx.engine, "otter.prompt.ask('Message', 1)")
            .find("on_submit") != std::string::npos);
  CHECK(script_error(fx.engine, "otter.prompt.ask('Message', function() end, 1)")
            .find("opts") != std::string::npos);
  CHECK(script_error(fx.engine,
                     "otter.prompt.ask('Message', function() end, "
                     "{ initial = 1 })")
            .find("initial") != std::string::npos);
}

TEST_CASE("git bindings: panel_selection reads the selected file row") {
  const auto root = make_git_repo("otter_l2_selection");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "init");
  git_write(root / "a.txt", "one changed\n");

  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", "1");
  const otter::test::Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  const otter::test::Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                              root.string().c_str());
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  sol::state_view view(app.script()->lua_state()->raw());

  // No panel yet: nil. No repository is bound at construction, so the
  // refresh has nothing to ask for; the read-only flag is off in tests.
  view.safe_script("SEL_NONE = otter.git.panel_selection()");
  CHECK(lua_type(view, "SEL_NONE") == sol::type::lua_nil);
  CHECK_FALSE(script_value<bool>(*app.script(),
                                 "return otter.git.refresh_status()"));
  CHECK_FALSE(
      script_value<bool>(*app.script(), "return otter.git.read_only()"));

  pump_service_until(app, [&] {
    return cache_bound_to(app, root) && app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  otter::ui::Git_view *panel = app.git_panel_view();
  REQUIRE(panel != nullptr);
  pump_service_until(app, [&] { return panel->rows().size() == 2; });
  REQUIRE(panel->rows()[panel->selected()].path == "a.txt");

  view.safe_script("SEL = otter.git.panel_selection()");
  REQUIRE(lua_type(view, "SEL") == sol::type::table);
  const sol::table sel = view["SEL"];
  CHECK(sel["path"].get<std::string>() == "a.txt");
  CHECK(sel["index"].get<std::string>() == " ");
  CHECK(sel["worktree"].get<std::string>() == "M");
  CHECK_FALSE(sel["unmerged"].get<bool>());
  CHECK(sel["group"].get<std::string>() == "unstaged");

  // The group derives from the row letters: an index change is staged, an
  // unmerged row is a conflict, whatever its two letters.
  otter::ui::Git_view::Row row;
  row.text = "M  b.txt";
  row.path = "b.txt";
  row.index = 'M';
  row.worktree = ' ';
  panel->set_rows({row});
  view.safe_script("SEL_STAGED = otter.git.panel_selection()");
  REQUIRE(lua_type(view, "SEL_STAGED") == sol::type::table);
  CHECK(view["SEL_STAGED"]["group"].get<std::string>() == "staged");
  CHECK(view["SEL_STAGED"]["index"].get<std::string>() == "M");
  CHECK(view["SEL_STAGED"]["worktree"].get<std::string>() == " ");

  row.index = 'U';
  row.worktree = 'U';
  row.unmerged = true;
  panel->set_rows({row});
  view.safe_script("SEL_CONFLICT = otter.git.panel_selection()");
  REQUIRE(lua_type(view, "SEL_CONFLICT") == sol::type::table);
  CHECK(view["SEL_CONFLICT"]["group"].get<std::string>() == "conflicts");
  CHECK(view["SEL_CONFLICT"]["unmerged"].get<bool>());

  // A header row is never a selection.
  otter::ui::Git_view::Row header;
  header.header = true;
  header.text = "Staged (1)";
  panel->set_rows({header});
  view.safe_script("SEL_HEADER = otter.git.panel_selection()");
  CHECK(lua_type(view, "SEL_HEADER") == sol::type::lua_nil);

  // The toggle is the terminal-toggle shape: focused+visible hides.
  CHECK(script_value<bool>(*app.script(),
                           "return otter.git.panel_toggle()"));
  CHECK_FALSE(app.focus_manager().find("git")->visible());
  CHECK(script_value<bool>(*app.script(),
                           "return otter.git.panel_toggle()"));
  CHECK(app.focus_manager().find("git")->visible());
}

TEST_CASE("git bindings: otter.git.panel declares the defaults and sanitizes") {
  Engine_fixture fx;
  const auto view = [&] { return sol::state_view(fx.engine.lua_state()->raw()); };
  const std::vector<std::string> defaults =
      otter::script::default_git_panel_tab_order();
  using Config = otter::script::Git_panel_config;

  // The bindings create an empty table on every state build: every field
  // answers its default.
  CHECK(view().safe_script("return type(otter.git.panel)")
            .get<std::string>() == "table");
  Config config = fx.engine.git_panel_config();
  CHECK(config.position == Config::Position::left);
  CHECK(config.collapse_on_conflict);
  CHECK(config.tab_order == defaults);
  CHECK(config.default_tab == "status");
  CHECK(config.tabs_enabled.empty());

  // A valid declaration: the configured names lead in their configured
  // order, the omitted ones follow in the shipped order, and the flag is
  // taken as written. default_tab selects a known contract; tabs_enabled
  // drops the unknown/non-string/duplicate entries.
  view().safe_script(
      "otter.git.panel = { position = 'right', collapse_on_conflict = false,"
      " default_tab = 'history',"
      " tabs_enabled = { 'status', 'history', 'nope', 'history', 7 },"
      " tab_order = { 'history', 'status' } }");
  config = fx.engine.git_panel_config();
  CHECK(config.position == Config::Position::right);
  CHECK_FALSE(config.collapse_on_conflict);
  CHECK(config.default_tab == "history");
  CHECK(config.tabs_enabled == std::vector<std::string>{"status", "history"});
  CHECK(config.tab_order ==
        std::vector<std::string>{"history", "status", "branches", "tags",
                                 "remotes", "stash", "worktrees"});

  // Unknown position, a non-boolean collapse flag, duplicate names, an
  // unknown contract and a non-string entry all fall back or drop. An
  // unknown default_tab and a fully invalid tabs_enabled keep the defaults.
  view().safe_script(
      "otter.git.panel = { position = 'sidebar', collapse_on_conflict = 1,"
      " default_tab = 'nope', tabs_enabled = { 'nope', 7 },"
      " tab_order = { 'history', 'history', 'nope', 7, 'status' } }");
  config = fx.engine.git_panel_config();
  CHECK(config.position == Config::Position::left);
  CHECK(config.collapse_on_conflict);
  CHECK(config.default_tab == "status");
  CHECK(config.tabs_enabled.empty());
  CHECK(config.tab_order ==
        std::vector<std::string>{"history", "status", "branches", "tags",
                                 "remotes", "stash", "worktrees"});
  // A non-string default_tab keeps Status too.
  view().safe_script("otter.git.panel = { default_tab = 7 }");
  CHECK(fx.engine.git_panel_config().default_tab == "status");

  // A one-name list keeps its slot and appends the rest in shipped order.
  view().safe_script("otter.git.panel = { tab_order = { 'worktrees' } }");
  config = fx.engine.git_panel_config();
  CHECK(config.tab_order ==
        std::vector<std::string>{"worktrees", "status", "branches", "tags",
                                 "remotes", "history", "stash"});

  // An empty array, a non-array table and an absent table keep the shipped
  // order; the same holds for an empty or non-table tabs_enabled.
  view().safe_script(
      "otter.git.panel = { tab_order = {}, tabs_enabled = {} }");
  CHECK(fx.engine.git_panel_config().tab_order == defaults);
  CHECK(fx.engine.git_panel_config().tabs_enabled.empty());
  view().safe_script(
      "otter.git.panel = { tab_order = { status = 'x' } }");
  CHECK(fx.engine.git_panel_config().tab_order == defaults);
  view().safe_script("otter.git.panel = { tabs_enabled = 'status' }");
  CHECK(fx.engine.git_panel_config().tabs_enabled.empty());
  // Fully invalid: an unknown name twice plus a non-string entry leaves no
  // usable entry, so the shipped order wins (same as empty).
  view().safe_script(
      "otter.git.panel = { tab_order = { 'bogus', 'bogus', 7 } }");
  CHECK(fx.engine.git_panel_config().tab_order == defaults);
  view().safe_script("otter.git.panel = nil");
  CHECK(fx.engine.git_panel_config().tab_order == defaults);

  view().safe_script("otter.git.panel = { position = 'bottom' }");
  CHECK(fx.engine.git_panel_config().position == Config::Position::bottom);
}

TEST_CASE("git bindings: refresh_status refetches without retiring diff pairs") {
  const auto root = make_git_repo("otter_l2_refresh");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "init");
  git_write(root / "a.txt", "one changed\n");

  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", "1");
  const otter::test::Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  const otter::test::Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                              root.string().c_str());
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  pump_service_until(app, [&] {
    return cache_bound_to(app, root) && app.git_cache()->get().has_value();
  });

  REQUIRE(app.open_diff("a.txt", otter::git::Diff_range::worktree_vs_index));
  pump_service_until(app, [&] { return app.diff_pair_count() == 1; });
  const std::uint64_t generation = app.git_cache()->generation();
  const std::uint64_t seq = app.git_cache()->install_seq();
  const std::uint64_t submissions = app.git_cache()->submissions();

  CHECK(script_value<bool>(*app.script(),
                           "return otter.git.refresh_status()"));
  // mark_dirty + ensure_fresh only: no invalidate, so the workspace
  // generation and the live pair survive the refetch.
  CHECK(app.git_cache()->generation() == generation);
  CHECK(app.diff_pair_count() == 1);
  pump_service_until(app, [&] {
    return app.git_cache()->submissions() > submissions &&
           !app.git_cache()->in_flight();
  });
  // The refetch ran but the content was identical: the install sequence
  // stays put, so derived panels are not rebuilt by a no-op refresh.
  CHECK(app.git_cache()->install_seq() == seq);
  CHECK(app.git_cache()->generation() == generation);
  CHECK(app.diff_pair_count() == 1);
}

TEST_CASE("git actions: stage, unstage, commit and discard from the plugin") {
  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  const otter::test::Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  const otter::test::Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const otter::test::Scoped_env_var no_res("OTTER_RESOURCE_DIR", nullptr);
  const otter::test::Leader_guard leader("<space>");

  const auto root = make_git_repo("otter_l2_actions");
  force_branch_main(root);
  // The prompt commit runs WITHOUT the -c identity overrides commit_all
  // uses, so the repository carries its own identity.
  REQUIRE(otter::git::run(root, {"config", "user.email", "otter@test"},
                          otter::git::k_local_timeout)
              .ok());
  REQUIRE(otter::git::run(root, {"config", "user.name", "otter"},
                          otter::git::k_local_timeout)
              .ok());
  git_write(root / "a.txt", "one\n");
  git_write(root / "b.txt", "two\n");
  commit_all(root, "base");
  git_write(root / "a.txt", "one changed\n"); // unstaged
  git_write(root / "b.txt", "two changed\n"); // staged below
  REQUIRE(otter::git::run(root, {"add", "b.txt"}, otter::git::k_local_timeout)
              .ok());

  const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                              root.string().c_str());
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  const auto exe_dir = otter::platform::executable_dir();
  REQUIRE(std::filesystem::exists(exe_dir / "plugins" / "git.lua"));
  app.script()->loader()->load_all(exe_dir.string());
  auto *loader = app.script()->loader();
  REQUIRE(loader != nullptr);
  const auto pump_step = [&](const char *step, auto pred) {
    INFO(std::string(step));
    pump_service_until(app, pred);
  };
  pump_step("plugin load", [&] {
    return loader->is_loaded("git") && cache_bound_to(app, root);
  });
  pump_step("first snapshot",
            [&] { return app.git_cache()->get().has_value(); });

  // A backend for pump_frame_for_test (the prompt/Enter delivery path draws),
  // exactly like the render-slot cases.
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  sol::state_view view(app.script()->lua_state()->raw());

  const auto git_out = [&](std::initializer_list<const char *> args) {
    std::vector<std::string> argv;
    argv.reserve(args.size());
    for (const char *arg : args)
      argv.emplace_back(arg);
    return otter::git::run(root, argv, otter::git::k_status_timeout);
  };
  const auto trim = [](std::string text) {
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
      text.pop_back();
    return text;
  };

  REQUIRE(app.git_panel_toggle());
  otter::ui::Git_view *panel = app.git_panel_view();
  REQUIRE(panel != nullptr);
  pump_step("panel rows",
            [&] { return panel->rows().size() == 4; });
  REQUIRE(panel->rows()[0].text == "Staged (1)");
  REQUIRE(panel->rows()[3].path == "a.txt");

  // Stage: the unstaged selection runs git add -- <path>, refreshes the
  // cache, and the single Staged group then holds both files.
  panel->list_next();
  REQUIRE(panel->rows()[panel->selected()].path == "a.txt");
  view.safe_script("assert(otter.command.execute('git_stage') == true)");
  pump_step("stage status", [&] {
    const auto cached = git_out({"diff", "--cached", "--name-only"});
    const auto work = git_out({"diff", "--name-only"});
    return cached.ok() && cached.out == "a.txt\nb.txt\n" && work.ok() &&
           work.out.empty();
  });
  pump_step("stage panel", [&] {
    return panel->rows().size() == 3 && panel->rows()[0].text == "Staged (2)";
  });

  // Unstage: the selected staged row leaves the index.
  REQUIRE(panel->rows()[panel->selected()].path == "a.txt");
  view.safe_script("assert(otter.command.execute('git_unstage') == true)");
  pump_step("unstage status", [&] {
    const auto cached = git_out({"diff", "--cached", "--name-only"});
    const auto work = git_out({"diff", "--name-only"});
    return cached.ok() && cached.out == "b.txt\n" && work.ok() &&
           work.out == "a.txt\n";
  });
  pump_step("unstage panel", [&] {
    return panel->rows().size() == 4 && panel->rows()[0].text == "Staged (1)" &&
           panel->rows()[2].text == "Unstaged (1)";
  });

  // Stage All / Unstage All ignore the selection.
  view.safe_script("assert(otter.command.execute('git_stage_all') == true)");
  pump_step("stage all status", [&] {
    const auto cached = git_out({"diff", "--cached", "--name-only"});
    return cached.ok() && cached.out == "a.txt\nb.txt\n";
  });
  pump_step("stage all panel", [&] {
    return panel->rows().size() == 3 && panel->rows()[0].text == "Staged (2)";
  });
  view.safe_script("assert(otter.command.execute('git_unstage_all') == true)");
  pump_step("unstage all status", [&] {
    const auto cached = git_out({"diff", "--cached", "--name-only"});
    return cached.ok() && cached.out.empty();
  });
  pump_step("unstage all panel", [&] {
    return panel->rows().size() == 3 &&
           panel->rows()[0].text == "Unstaged (2)";
  });

  // Commit: the text prompt's message lands in the log, the refresh shows a
  // clean tree, and an empty message commits nothing. git commit records
  // the INDEX, so the changes must be staged first.
  view.safe_script("assert(otter.command.execute('git_stage_all') == true)");
  pump_step("commit prep status", [&] {
    const auto cached = git_out({"diff", "--cached", "--name-only"});
    return cached.ok() && cached.out == "a.txt\nb.txt\n";
  });
  view.safe_script("assert(otter.command.execute('git_commit') == true)");
  CHECK(app.states().active_name() == "prompt");
  CHECK(app.prompt_title() == "Commit message");
  otter::sdl::push_text_input("l2 commit");
  otter::sdl::push_key(otter::sdl::Key::enter);
  app.pump_frame_for_test();
  const std::string state_after = app.states().active_name();
  const std::string notice_after = app.status_notice();
  CHECK_MESSAGE(state_after != "prompt",
                "state=" << state_after << " notice=" << notice_after);
  pump_step("commit log", [&] {
    const auto log = git_out({"log", "-1", "--format=%s"});
    return log.ok() && trim(log.out) == "l2 commit";
  });
  pump_step("commit panel", [&] {
    return panel->rows().empty() &&
           panel->empty_text() == "Working tree clean";
  });

  git_write(root / "a.txt", "pending\n");
  app.git_cache()->mark_dirty();
  pump_step("dirty snapshot", [&] {
    const auto snapshot = app.git_cache()->get();
    return snapshot && snapshot->files.size() == 1;
  });
  pump_step("dirty panel", [&] { return panel->rows().size() == 2; });
  REQUIRE(panel->rows()[panel->selected()].path == "a.txt");
  const std::string head = trim(git_out({"rev-parse", "HEAD"}).out);
  view.safe_script("assert(otter.command.execute('git_commit') == true)");
  CHECK(app.states().active_name() == "prompt");
  otter::sdl::push_key(otter::sdl::Key::enter); // the empty line: no commit
  app.pump_frame_for_test();
  CHECK(app.states().active_name() != "prompt");
  for (int i = 0; i < 20; ++i) {
    app.service_frame_for_test();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  CHECK(trim(git_out({"rev-parse", "HEAD"}).out) == head);
  CHECK(trim(git_out({"log", "-1", "--format=%s"}).out) == "l2 commit");
  CHECK_FALSE(trim(git_out({"status", "--porcelain"}).out).empty());

  // Discard: the card names the path; its Discard row restores the worktree
  // bytes (reset, then checkout in the first callback).
  REQUIRE(panel->rows()[panel->selected()].path == "a.txt");
  view.safe_script("assert(otter.command.execute('git_discard') == true)");
  REQUIRE(app.popup_count() == 1);
  CHECK(app.popup_front_title() == "Discard changes to a.txt?");
  app.popup_run_action(0);
  pump_step("discard bytes", [&] {
    std::ifstream in(root / "a.txt", std::ios::binary);
    const std::string body((std::istreambuf_iterator<char>(in)),
                           std::istreambuf_iterator<char>());
    return body == "one changed\n";
  });
  pump_step("discard panel", [&] { return panel->rows().empty(); });

  // An untracked row refuses the destructive action: a notice, no card.
  git_write(root / "u.txt", "new\n");
  app.git_cache()->mark_dirty();
  pump_step("untracked snapshot", [&] {
    const auto snapshot = app.git_cache()->get();
    return snapshot && snapshot->files.size() == 1;
  });
  pump_step("untracked panel", [&] { return panel->rows().size() == 2; });
  REQUIRE(panel->rows()[panel->selected()].path == "u.txt");
  view.safe_script("assert(otter.command.execute('git_discard') == true)");
  CHECK(app.popup_count() == 0);
  REQUIRE_FALSE(app.notifications().history().empty());
  CHECK(app.notifications().history().front().text ==
        "Untracked file: remove it from the file tree");
  CHECK(std::filesystem::exists(root / "u.txt"));
}

// ---------------------------------------------------------------------------
// otter.git.diff (G-V3b)
// ---------------------------------------------------------------------------

TEST_CASE("git seam: diff opens the two side tabs") {
  const auto root = make_git_repo("otter_script_git_diff");
  force_branch_main(root);
  git_write(root / "a.txt", "one\ntwo\n");
  commit_all(root, "init");
  git_write(root / "a.txt", "one\nTWO\n");

  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", "1");
  const otter::test::Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                              root.string().c_str());
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  pump_service_until(app, [&] { return cache_bound_to(app, root); });

  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script("OK = otter.git.diff('worktree', 'a.txt')");
  CHECK(view["OK"].get<bool>());
  pump_service_until(app, [&] { return app.diff_pair_count() == 1; });
  CHECK(app.editor_pane_count() == 2);
  CHECK(app.tab_count() == 2);
  CHECK(app.tab_display_name(1) == "a/a.txt (index)");
}

TEST_CASE("git seam: diff rejects an unknown range and wrong types") {
  const auto root = make_git_repo("otter_script_git_diff_bad");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "init");
  git_write(root / "a.txt", "two\n");

  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", "1");
  const otter::test::Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                              root.string().c_str());
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  pump_service_until(app, [&] { return cache_bound_to(app, root); });

  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script("BAD = otter.git.diff('bogus', 'a.txt')");
  CHECK_FALSE(view["BAD"].get<bool>());
  // Wrong types raise through sol (the K9 error policy).
  const sol::protected_function_result raised = view.safe_script(
      "otter.git.diff(1, 'a.txt')", sol::script_pass_on_error);
  CHECK_FALSE(raised.valid());
  // "range" without both revisions is refused, not queued.
  view.safe_script("MISSING = otter.git.diff('range', 'a.txt', 'HEAD')");
  CHECK_FALSE(view["MISSING"].get<bool>());
  CHECK(app.editor_pane_count() == 1);
  CHECK(app.tab_count() == 1);
  CHECK(app.diff_pair_count() == 0);
}

TEST_CASE("git seam: diff returns false without the kernel") {
  const auto root = make_git_repo("otter_script_git_diff_nogit");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "init");

  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", "1");
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", "1");
  const otter::test::Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                              root.string().c_str());
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script("NOK = otter.git.diff('worktree', 'a.txt')");
  CHECK_FALSE(view["NOK"].get<bool>());
  CHECK(app.tab_count() == 1);
}

namespace {

// The tab strip commands are ordinary registry rows: driving them through
// execute() is what a key press reaches after the panel layer resolves.
void git_panel_step(otter::app::App &app, const char *name) {
  auto *cmd = app.commands().find_by_name(name);
  REQUIRE(cmd != nullptr);
  REQUIRE(app.commands().execute(cmd->id).has_value());
}

// The active tab's strip label.
std::string git_panel_tab_label(const otter::ui::Git_view *view) {
  return view->tabs()[view->active_tab()];
}

// Forward-step the git panel until the named tab is active. The strip is
// walked at most once: a name that is not in it fails the case.
void git_panel_goto(otter::app::App &app, const otter::ui::Git_view *view,
                    std::string_view name) {
  const std::size_t count = view->tabs().size();
  for (std::size_t step = 0; step < count; ++step) {
    if (git_panel_tab_label(view) == name)
      return;
    git_panel_step(app, "git_panel_next_tab");
  }
  REQUIRE(git_panel_tab_label(view) == name);
}

} // namespace

TEST_CASE("git actions: a read-only instance refuses every write") {
  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  const otter::test::Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  // The workspace writer lock only runs with persistence on.
  const otter::test::Scoped_env_var session_on("OTTER_NO_SESSION", nullptr);
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const otter::test::Scoped_env_var no_res("OTTER_RESOURCE_DIR", nullptr);
  const otter::test::Leader_guard leader("<space>");

  const auto root = make_git_repo("otter_l2_read_only");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  git_write(root / "a.txt", "one changed\n");

  const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                              root.string().c_str());
  // Another instance's writer lock, at the exact path the App derives.
  const std::string lock_path = otter::history::hashed_key_path(
      otter::platform::data_dir(), "workspaces", root.string(), ".lock");
  std::error_code ec;
  std::filesystem::create_directories(
      std::filesystem::path(lock_path).parent_path(), ec);
  otter::platform::File_lock held;
  REQUIRE(held.try_acquire(lock_path));

  otter::app::App app;
  REQUIRE(app.read_only());
  const auto exe_dir = otter::platform::executable_dir();
  app.script()->loader()->load_all(exe_dir.string());
  auto *loader = app.script()->loader();
  REQUIRE(loader != nullptr);
  pump_service_until(app, [&] {
    return loader->is_loaded("git") && cache_bound_to(app, root);
  });
  pump_service_until(app, [&] {
    return app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  auto *panel = app.git_panel_view();
  REQUIRE(panel != nullptr);
  pump_service_until(app, [&] { return panel->rows().size() == 2; });
  REQUIRE(panel->rows()[1].path == "a.txt");
  REQUIRE(panel->selected() == 1);

  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script("assert(otter.command.execute('git_stage') == true)");
  pump_service_until(app, [&] {
    const auto &history = app.notifications().history();
    return !history.empty() && history.front().text == "Read-only instance";
  });
  // Nothing reached the index.
  auto staged = otter::git::run(root, {"diff", "--cached", "--name-only"},
                                otter::git::k_status_timeout);
  CHECK(staged.out.empty());

  // The stash commands share the same read-only guard: Drop refuses before
  // its confirmation card and the entry survives. The handler runs
  // synchronously, so the check needs no wait (and cannot ride a stale
  // history entry, which the identical-text dedup would keep front-most).
  git_write(root / "a.txt", "stashed\n");
  REQUIRE(otter::git::run(root, {"stash", "push", "-m", "read-only"},
                          otter::git::k_local_timeout)
              .ok());
  // Tags joined the strip after Branches, so the tab is reached by name.
  git_panel_goto(app, panel, "Stash");
  pump_service_until(app, [&] { return panel->rows().size() == 1; });
  const auto &before_history = app.notifications().history();
  const std::uint64_t before_id =
      before_history.empty() ? 0 : before_history.front().id;
  const std::size_t before_count =
      before_history.empty() ? 0 : before_history.front().count;
  view.safe_script("assert(otter.command.execute('git_stash_drop') == true)");
  CHECK(app.popup_count() == 0); // the guard refused before the card
  const auto &history = app.notifications().history();
  REQUIRE(!history.empty());
  CHECK(history.front().text == "Read-only instance");
  // The refusal is a NEW post (new id) or was deduplicated into the visible
  // one (same id, higher count); an unchanged entry would mean it never ran.
  const bool refreshed = history.front().id != before_id ||
                         history.front().count > before_count;
  CHECK(refreshed);
  const auto stashes =
      otter::git::run(root, {"stash", "list"}, otter::git::k_status_timeout);
  REQUIRE(stashes.ok());
  CHECK_FALSE(stashes.out.empty());
}

TEST_CASE("git kernel: a read-only instance refuses writes at the transport") {
  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  const otter::test::Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  // The workspace writer lock only runs with persistence on.
  const otter::test::Scoped_env_var session_on("OTTER_NO_SESSION", nullptr);
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const otter::test::Scoped_env_var no_res("OTTER_RESOURCE_DIR", nullptr);
  const otter::test::Leader_guard leader("<space>");

  const auto root = make_git_repo("otter_ext27_kernel_read_only");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  // A worktree change, so a leaked `git add -A` would stage something.
  git_write(root / "a.txt", "one changed\n");

  const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                              root.string().c_str());
  const std::string lock_path = otter::history::hashed_key_path(
      otter::platform::data_dir(), "workspaces", root.string(), ".lock");
  std::error_code ec;
  std::filesystem::create_directories(
      std::filesystem::path(lock_path).parent_path(), ec);
  otter::platform::File_lock held;
  REQUIRE(held.try_acquire(lock_path));

  otter::app::App app;
  REQUIRE(app.read_only());
  const auto exe_dir = otter::platform::executable_dir();
  app.script()->loader()->load_all(exe_dir.string());
  auto *loader = app.script()->loader();
  REQUIRE(loader != nullptr);
  pump_service_until(app, [&] {
    return loader->is_loaded("git") && cache_bound_to(app, root);
  });
  pump_service_until(app, [&] { return app.git_cache()->get().has_value(); });

  sol::state_view view(app.script()->lua_state()->raw());

  // A raw write argv returns 0 before any request: no submission, no
  // callback, and the index is untouched.
  const std::uint64_t submissions = app.git_cache()->submissions();
  view.safe_script(R"lua(
    ADD_FIRED = false
    ADD_ID = otter.git.run_async({ "add", "-A" }, function(result)
      ADD_FIRED = true
    end)
  )lua");
  CHECK(lua_integer(view, "ADD_ID") == 0);
  CHECK(app.git_cache()->submissions() == submissions);
  app.service_frame_for_test();
  CHECK_FALSE(view["ADD_FIRED"].get<bool>());
  const auto staged = otter::git::run(root,
                                      {"diff", "--cached", "--name-only"},
                                      otter::git::k_status_timeout);
  REQUIRE(staged.ok());
  CHECK(staged.out.empty());
  REQUIRE_FALSE(app.notifications().history().empty());
  CHECK(app.notifications().history().front().text == "Read-only instance");
  // One refusal, not a deduplicated burst: the callback was dropped before a
  // request could be submitted.
  CHECK(app.notifications().history().front().count == 1);

  // A typed write is refused in the kernel too: 0, no callback, no tag.
  view.safe_script(R"lua(
    TAG_FIRED = false
    TAG_ID = otter.git.tag_create("ext27", function(result)
      TAG_FIRED = true
    end)
  )lua");
  CHECK(lua_integer(view, "TAG_ID") == 0);
  app.service_frame_for_test();
  CHECK_FALSE(view["TAG_FIRED"].get<bool>());
  const auto tags =
      otter::git::run(root, {"tag", "--list", "ext27"},
                      otter::git::k_status_timeout);
  REQUIRE(tags.ok());
  CHECK(tags.out.empty());

  // Reads still pass: the installed snapshot, a refresh, and a raw read argv.
  view.safe_script("STATUS_OK = otter.git.status() ~= nil");
  CHECK(view["STATUS_OK"].get<bool>());
  view.safe_script("REFRESH_OK = otter.git.refresh_status()");
  CHECK(view["REFRESH_OK"].get<bool>());
  view.safe_script(R"lua(
    HEAD_CODE = -1
    HEAD_ID = otter.git.run_async({ "rev-parse", "HEAD" }, function(result)
      HEAD_CODE = result.code
    end)
  )lua");
  CHECK(lua_integer(view, "HEAD_ID") > 0);
  pump_service_until(app, [&] { return lua_integer(view, "HEAD_CODE") == 0; });
  CHECK(lua_integer(view, "HEAD_CODE") == 0);

  // A typed write refused while a read is in flight: the read still settles.
  view.safe_script(R"lua(
    HEAD2_CODE = -1
    HEAD2_ID = otter.git.run_async({ "rev-parse", "HEAD" }, function(result)
      HEAD2_CODE = result.code
    end)
    TAG2_ID = otter.git.tag_create("ext27b", function(result) end)
  )lua");
  CHECK(lua_integer(view, "HEAD2_ID") > 0);
  CHECK(lua_integer(view, "TAG2_ID") == 0);
  pump_service_until(app, [&] { return lua_integer(view, "HEAD2_CODE") == 0; });
  CHECK(lua_integer(view, "HEAD2_CODE") == 0);
}

TEST_CASE("git kernel: an instance without the writer lock runs writes") {
  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  const otter::test::Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  // Persistence on, but no other instance holds the lock: writable.
  const otter::test::Scoped_env_var session_on("OTTER_NO_SESSION", nullptr);
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const otter::test::Scoped_env_var no_res("OTTER_RESOURCE_DIR", nullptr);
  const otter::test::Leader_guard leader("<space>");

  const auto root = make_git_repo("otter_ext27_kernel_writable");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  git_write(root / "a.txt", "one changed\n");

  const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                              root.string().c_str());

  otter::app::App app;
  REQUIRE_FALSE(app.read_only());
  const auto exe_dir = otter::platform::executable_dir();
  app.script()->loader()->load_all(exe_dir.string());
  auto *loader = app.script()->loader();
  REQUIRE(loader != nullptr);
  pump_service_until(app, [&] {
    return loader->is_loaded("git") && cache_bound_to(app, root);
  });
  pump_service_until(app, [&] { return app.git_cache()->get().has_value(); });

  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    ADD_CODE = -1
    ADD_OK = otter.git.run_async({ "add", "-A" }, function(result)
      ADD_CODE = result.code
    end)
  )lua");
  CHECK(lua_integer(view, "ADD_OK") > 0);
  pump_service_until(app, [&] { return lua_integer(view, "ADD_CODE") == 0; });
  CHECK(lua_integer(view, "ADD_CODE") == 0);
  const auto staged = otter::git::run(root,
                                      {"diff", "--cached", "--name-only"},
                                      otter::git::k_status_timeout);
  REQUIRE(staged.ok());
  CHECK(staged.out.find("a.txt") != std::string::npos);
}

TEST_CASE("git custom commands: a kernel refusal posts one read-only notice") {
  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  const otter::test::Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  // The workspace writer lock only runs with persistence on.
  const otter::test::Scoped_env_var session_on("OTTER_NO_SESSION", nullptr);
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const otter::test::Scoped_env_var no_res("OTTER_RESOURCE_DIR", nullptr);
  const otter::test::Leader_guard leader("<space>");
  const auto root = make_git_repo("otter_ext27_custom_read_only");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "init");

  const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                              root.string().c_str());
  const std::string lock_path = otter::history::hashed_key_path(
      otter::platform::data_dir(), "workspaces", root.string(), ".lock");
  std::error_code ec;
  std::filesystem::create_directories(
      std::filesystem::path(lock_path).parent_path(), ec);
  otter::platform::File_lock held;
  REQUIRE(held.try_acquire(lock_path));

  otter::app::App app;
  REQUIRE(app.read_only());
  REQUIRE(app.script() != nullptr);
  const auto exe_dir = otter::platform::executable_dir();
  app.script()->loader()->load_all(exe_dir.string());
  auto *loader = app.script()->loader();
  REQUIRE(loader != nullptr);
  pump_service_until(app, [&] {
    return loader->is_loaded("git") && cache_bound_to(app, root);
  });

  sol::state_view view(app.script()->lua_state()->raw());
  // Let the picker open (the plugin's front guard is the `read_only()`
  // getter), then restore the real answer before the action runs. The shell
  // transport is still the kernel's read-only instance, so the kernel must
  // post the notice and run_custom must not add "Git is unavailable".
  view.safe_script(R"lua(
    REAL_READ_ONLY = otter.git.read_only
    otter.git.read_only = function() return false end
    otter.git.custom_commands = { { name = "Noop", command = "echo should-not-run" } }
    assert(otter.command.execute('git_custom_commands') == true)
  )lua");
  REQUIRE(app.popup_count() == 1);
  view.safe_script("otter.git.read_only = REAL_READ_ONLY");
  app.notifications().clear();
  app.popup_run_action(0);
  pump_service_until(app, [&] {
    const auto &history = app.notifications().history();
    return !history.empty() && history.front().text == "Read-only instance";
  });
  int read_only_notices = 0;
  int unavailable_notices = 0;
  int repository_notices = 0;
  for (const otter::app::Message &message : app.notifications().history()) {
    if (message.text == "Read-only instance")
      ++read_only_notices;
    if (message.text == "Git is unavailable")
      ++unavailable_notices;
    if (message.text.find("no git repository") != std::string::npos)
      ++repository_notices;
  }
  CHECK(read_only_notices == 1);
  CHECK(unavailable_notices == 0);
  CHECK(repository_notices == 0);
}

TEST_CASE("git actions: a failed commit surfaces git's stderr") {
  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  const otter::test::Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  const otter::test::Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const otter::test::Scoped_env_var no_res("OTTER_RESOURCE_DIR", nullptr);
  const otter::test::Leader_guard leader("<space>");

  const auto root = make_git_repo("otter_l2_commit_fail");
  force_branch_main(root);
  REQUIRE(otter::git::run(root, {"config", "user.email", "otter@test"},
                          otter::git::k_local_timeout)
              .ok());
  REQUIRE(otter::git::run(root, {"config", "user.name", "otter"},
                          otter::git::k_local_timeout)
              .ok());
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  git_write(root / "a.txt", "one changed\n"); // unstaged only

  const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                              root.string().c_str());
  otter::app::App app;
  const auto exe_dir = otter::platform::executable_dir();
  app.script()->loader()->load_all(exe_dir.string());
  auto *loader = app.script()->loader();
  REQUIRE(loader != nullptr);
  pump_service_until(app, [&] {
    return loader->is_loaded("git") && cache_bound_to(app, root);
  });
  pump_service_until(app, [&] {
    return app.git_cache()->get().has_value();
  });
  // A backend for the prompt delivery path.
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  sol::state_view view(app.script()->lua_state()->raw());

  view.safe_script("assert(otter.command.execute('git_commit') == true)");
  CHECK(app.states().active_name() == "prompt");
  otter::sdl::push_text_input("nope");
  otter::sdl::push_key(otter::sdl::Key::enter);
  app.pump_frame_for_test();
  CHECK(app.states().active_name() != "prompt");

  // Nothing was staged: git refuses the commit and the plugin surfaces its
  // stderr instead of claiming success.
  pump_service_until(app, [&] {
    const auto &history = app.notifications().history();
    return !history.empty() &&
           history.front().text.find("no changes added to commit") !=
               std::string::npos;
  });
  auto subject =
      otter::git::run(root, {"log", "-1", "--format=%s"},
                      otter::git::k_status_timeout);
  CHECK(subject.out == "base\n");
}

// ---------------------------------------------------------------------------
// G-V2b-1: panel tabs, branches and remotes
// ---------------------------------------------------------------------------

namespace {

std::string trim_lines(std::string text) {
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
    text.pop_back();
  return text;
}

std::string checked_out_branch(const std::filesystem::path &root) {
  const auto result = otter::git::run(
      root, {"rev-parse", "--abbrev-ref", "HEAD"},
      otter::git::k_status_timeout);
  REQUIRE(result.ok());
  return trim_lines(result.out);
}

bool tab_rows(const otter::ui::Git_view *view, std::string_view tab,
              std::size_t count) {
  return git_panel_tab_label(view) == tab && view->rows().size() == count;
}

} // namespace

TEST_CASE("git bindings: panel_selection reports the active tab and name") {
  const auto root = make_git_repo("otter_l2_tab_selection");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "init");
  REQUIRE(otter::git::run(root, {"checkout", "-q", "-b", "feature"},
                          otter::git::k_local_timeout)
              .ok());
  git_write(root / "a.txt", "feature change\n");
  commit_all(root, "feature");
  git_write(root / "a.txt", "dirty\n"); // one unstaged Status row
  REQUIRE(otter::git::run(root, {"tag", "v1.0"}, otter::git::k_local_timeout)
              .ok());
  REQUIRE(otter::git::run(root,
                          {"remote", "add", "origin",
                           "https://example.com/r.git"},
                          otter::git::k_local_timeout)
              .ok());

  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", "1");
  const otter::test::Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  const otter::test::Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                              root.string().c_str());
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  sol::state_view view(app.script()->lua_state()->raw());

  pump_service_until(app, [&] {
    return cache_bound_to(app, root) && app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  otter::ui::Git_view *panel = app.git_panel_view();
  REQUIRE(panel != nullptr);
  pump_service_until(app, [&] {
    return panel->rows().size() == 2 &&
           panel->rows()[panel->selected()].path == "a.txt";
  });

  // The Status table keeps its fields and now names the tab.
  view.safe_script("SEL_STATUS = otter.git.panel_selection()");
  REQUIRE(lua_type(view, "SEL_STATUS") == sol::type::table);
  CHECK(view["SEL_STATUS"]["tab"].get<std::string>() == "status");
  CHECK(view["SEL_STATUS"]["path"].get<std::string>() == "a.txt");
  CHECK(view["SEL_STATUS"]["worktree"].get<std::string>() == "M");

  // Branches carry the tab and the bare name (no marker, no upstream).
  git_panel_goto(app, panel, "Branches");
  pump_service_until(app, [&] { return tab_rows(panel, "Branches", 2); });
  REQUIRE(panel->rows()[panel->selected()].text == "* feature");
  view.safe_script("SEL_BRANCH = otter.git.panel_selection()");
  REQUIRE(lua_type(view, "SEL_BRANCH") == sol::type::table);
  CHECK(view["SEL_BRANCH"]["tab"].get<std::string>() == "branches");
  CHECK(view["SEL_BRANCH"]["name"].get<std::string>() == "feature");
  const std::string branch_oid =
      view["SEL_BRANCH"]["oid"].get<std::string>();
  CHECK_FALSE(branch_oid.empty());
  const auto feature_ref =
      otter::git::run(root, {"rev-parse", "refs/heads/feature"},
                      otter::git::k_status_timeout);
  REQUIRE(feature_ref.ok());
  CHECK(branch_oid == trim_lines(feature_ref.out));

  // Tags carry the tab, the name and the short oid the tag points at.
  git_panel_goto(app, panel, "Tags");
  pump_service_until(app, [&] { return tab_rows(panel, "Tags", 1); });
  view.safe_script("SEL_TAG = otter.git.panel_selection()");
  REQUIRE(lua_type(view, "SEL_TAG") == sol::type::table);
  CHECK(view["SEL_TAG"]["tab"].get<std::string>() == "tags");
  CHECK(view["SEL_TAG"]["name"].get<std::string>() == "v1.0");
  const std::string tag_oid = view["SEL_TAG"]["oid"].get<std::string>();
  CHECK_FALSE(tag_oid.empty());
  // A lightweight tag names its commit, so the short oid prefixes HEAD.
  CHECK(git_head_oid(root).rfind(tag_oid, 0) == 0);

  // Remotes carry the tab and the bare name.
  git_panel_goto(app, panel, "Remotes");
  pump_service_until(app, [&] { return tab_rows(panel, "Remotes", 1); });
  view.safe_script("SEL_REMOTE = otter.git.panel_selection()");
  REQUIRE(lua_type(view, "SEL_REMOTE") == sol::type::table);
  CHECK(view["SEL_REMOTE"]["tab"].get<std::string>() == "remotes");
  CHECK(view["SEL_REMOTE"]["name"].get<std::string>() == "origin");
}

TEST_CASE("git bindings: panel_selection reports history, stash and worktree "
          "rows") {
  const auto root = make_git_repo("otter_l2_data_selection");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  const std::string oid = git_head_oid(root);
  git_write(root / "a.txt", "stashed\n");
  REQUIRE(otter::git::run(root, {"stash", "push", "-m", "my stash"},
                          otter::git::k_local_timeout)
              .ok());

  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", "1");
  const otter::test::Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  const otter::test::Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                              root.string().c_str());
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  sol::state_view view(app.script()->lua_state()->raw());

  pump_service_until(app, [&] {
    return cache_bound_to(app, root) && app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  otter::ui::Git_view *panel = app.git_panel_view();
  REQUIRE(panel != nullptr);

  // History: {tab, oid, subject}.
  git_panel_goto(app, panel, "History");
  REQUIRE(git_panel_tab_label(panel) == "History");
  pump_service_until(app, [&] { return panel->rows().size() == 1; });
  view.safe_script("SEL_HISTORY = otter.git.panel_selection()");
  REQUIRE(lua_type(view, "SEL_HISTORY") == sol::type::table);
  CHECK(view["SEL_HISTORY"]["tab"].get<std::string>() == "history");
  CHECK(view["SEL_HISTORY"]["oid"].get<std::string>() == oid);
  CHECK(view["SEL_HISTORY"]["subject"].get<std::string>() == "base");

  // Stash: {tab, ref, message}; %gs prefixes "On main: ".
  git_panel_goto(app, panel, "Stash");
  REQUIRE(git_panel_tab_label(panel) == "Stash");
  pump_service_until(app, [&] { return panel->rows().size() == 1; });
  view.safe_script("SEL_STASH = otter.git.panel_selection()");
  REQUIRE(lua_type(view, "SEL_STASH") == sol::type::table);
  CHECK(view["SEL_STASH"]["tab"].get<std::string>() == "stash");
  CHECK(view["SEL_STASH"]["ref"].get<std::string>() == "stash@{0}");
  CHECK(view["SEL_STASH"]["message"].get<std::string>().find("my stash") !=
        std::string::npos);

  // Worktrees: {tab, path, branch, current, dirty, locked}.
  git_panel_goto(app, panel, "Worktrees");
  REQUIRE(git_panel_tab_label(panel) == "Worktrees");
  pump_service_until(app, [&] { return panel->rows().size() == 1; });
  view.safe_script("SEL_WT = otter.git.panel_selection()");
  REQUIRE(lua_type(view, "SEL_WT") == sol::type::table);
  CHECK(view["SEL_WT"]["tab"].get<std::string>() == "worktrees");
  CHECK(view["SEL_WT"]["branch"].get<std::string>() == "main");
  CHECK(view["SEL_WT"]["current"].get<bool>());
  CHECK_FALSE(view["SEL_WT"]["dirty"].get<bool>());
  CHECK_FALSE(view["SEL_WT"]["locked"].get<bool>());
  const std::string path = view["SEL_WT"]["path"].get<std::string>();
  std::error_code ec;
  CHECK(std::filesystem::weakly_canonical(path, ec) ==
        std::filesystem::weakly_canonical(root, ec));
}

TEST_CASE("git actions: git_checkout_branch checks out the selected branch") {
  const auto root = make_git_repo("otter_l2_checkout");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "init");
  REQUIRE(otter::git::run(root, {"branch", "feature"},
                          otter::git::k_local_timeout)
              .ok());

  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  const otter::test::Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  const otter::test::Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const otter::test::Scoped_env_var no_res("OTTER_RESOURCE_DIR", nullptr);
  const otter::test::Leader_guard leader("<space>");
  const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                              root.string().c_str());

  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  const auto exe_dir = otter::platform::executable_dir();
  app.script()->loader()->load_all(exe_dir.string());
  auto *loader = app.script()->loader();
  REQUIRE(loader != nullptr);
  pump_service_until(app, [&] {
    return loader->is_loaded("git") && cache_bound_to(app, root);
  });
  pump_service_until(app,
                     [&] { return app.git_cache()->get().has_value(); });
  REQUIRE(app.commands().find_by_name("git_checkout_branch") != nullptr);
  sol::state_view view(app.script()->lua_state()->raw());

  REQUIRE(app.git_panel_toggle());
  otter::ui::Git_view *panel = app.git_panel_view();
  REQUIRE(panel != nullptr);
  pump_service_until(app, [&] { return panel->rows().empty(); });

  // The Status tab has no branch name: the action refuses and HEAD stays.
  view.safe_script(
      "assert(otter.command.execute('git_checkout_branch') == true)");
  pump_service_until(app, [&] {
    const auto &history = app.notifications().history();
    return !history.empty() && history.front().text == "No branch selected";
  });
  CHECK(checked_out_branch(root) == "main");

  // On the Branches tab the first row is the non-current branch: checkout
  // moves HEAD and posts the success notice.
  git_panel_step(app, "git_panel_next_tab");
  pump_service_until(app, [&] {
    return panel->rows().size() == 2 && panel->rows()[0].text == "  feature";
  });
  view.safe_script(
      "assert(otter.command.execute('git_checkout_branch') == true)");
  pump_service_until(app,
                     [&] { return checked_out_branch(root) == "feature"; });
  pump_service_until(app, [&] {
    const auto &history = app.notifications().history();
    return !history.empty() && history.front().text == "Checked out feature";
  });
}

TEST_CASE("git actions: a read-only instance refuses the checkout") {
  const auto root = make_git_repo("otter_l2_checkout_readonly");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "init");
  REQUIRE(otter::git::run(root, {"branch", "feature"},
                          otter::git::k_local_timeout)
              .ok());

  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  const otter::test::Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  // The workspace writer lock only runs with persistence on.
  const otter::test::Scoped_env_var session_on("OTTER_NO_SESSION", nullptr);
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const otter::test::Scoped_env_var no_res("OTTER_RESOURCE_DIR", nullptr);
  const otter::test::Leader_guard leader("<space>");
  const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                              root.string().c_str());
  const std::string lock_path = otter::history::hashed_key_path(
      otter::platform::data_dir(), "workspaces", root.string(), ".lock");
  std::error_code ec;
  std::filesystem::create_directories(
      std::filesystem::path(lock_path).parent_path(), ec);
  otter::platform::File_lock held;
  REQUIRE(held.try_acquire(lock_path));

  otter::app::App app;
  REQUIRE(app.read_only());
  const auto exe_dir = otter::platform::executable_dir();
  app.script()->loader()->load_all(exe_dir.string());
  auto *loader = app.script()->loader();
  REQUIRE(loader != nullptr);
  pump_service_until(app, [&] {
    return loader->is_loaded("git") && cache_bound_to(app, root);
  });
  pump_service_until(app,
                     [&] { return app.git_cache()->get().has_value(); });
  REQUIRE(app.git_panel_toggle());
  otter::ui::Git_view *panel = app.git_panel_view();
  REQUIRE(panel != nullptr);
  git_panel_step(app, "git_panel_next_tab");
  pump_service_until(app, [&] {
    return panel->rows().size() == 2 && panel->rows()[0].text == "  feature";
  });

  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(
      "assert(otter.command.execute('git_checkout_branch') == true)");
  pump_service_until(app, [&] {
    const auto &history = app.notifications().history();
    return !history.empty() && history.front().text == "Read-only instance";
  });
  CHECK(checked_out_branch(root) == "main");
}

TEST_CASE("git actions: Enter on a branches row checks out through the loop") {
  const auto root = make_git_repo("otter_l2_checkout_enter");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "init");
  REQUIRE(otter::git::run(root, {"branch", "feature"},
                          otter::git::k_local_timeout)
              .ok());

  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  const otter::test::Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  const otter::test::Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const otter::test::Scoped_env_var no_res("OTTER_RESOURCE_DIR", nullptr);
  const otter::test::Leader_guard leader("<space>");
  const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                              root.string().c_str());

  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  const auto exe_dir = otter::platform::executable_dir();
  app.script()->loader()->load_all(exe_dir.string());
  auto *loader = app.script()->loader();
  REQUIRE(loader != nullptr);
  pump_service_until(app, [&] {
    return loader->is_loaded("git") && cache_bound_to(app, root);
  });
  pump_service_until(app,
                     [&] { return app.git_cache()->get().has_value(); });
  REQUIRE(app.git_panel_toggle());
  otter::ui::Git_view *panel = app.git_panel_view();
  REQUIRE(panel != nullptr);
  git_panel_step(app, "git_panel_next_tab");
  pump_service_until(app, [&] {
    return panel->rows().size() == 2 && panel->rows()[0].text == "  feature";
  });

  // Enter runs the panel's activate callback, which dispatches the
  // branches tab to the plugin command; the checkout settles after quit.
  otter::sdl::push_key(otter::sdl::Key::enter);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  pump_service_until(app,
                     [&] { return checked_out_branch(root) == "feature"; });
  pump_service_until(app, [&] {
    const auto &history = app.notifications().history();
    return !history.empty() && history.front().text == "Checked out feature";
  });
}

TEST_CASE("git actions: a branches selection never touches the index") {
  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  const otter::test::Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  const otter::test::Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const otter::test::Scoped_env_var no_res("OTTER_RESOURCE_DIR", nullptr);
  const otter::test::Leader_guard leader("<space>");

  const auto root = make_git_repo("otter_l2_branch_guard");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  REQUIRE(otter::git::run(root, {"branch", "feature"},
                          otter::git::k_local_timeout)
              .ok());
  // A TAG with the same name: %(refname:short) prints "heads/feature" for
  // the branch, and checking that spelling out detaches HEAD.
  REQUIRE(otter::git::run(root, {"tag", "feature"},
                          otter::git::k_local_timeout)
              .ok());
  git_write(root / "a.txt", "one changed\n");
  REQUIRE(otter::git::run(root, {"add", "a.txt"}, otter::git::k_local_timeout)
              .ok());

  const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                              root.string().c_str());
  otter::app::App app;
  const auto exe_dir = otter::platform::executable_dir();
  app.script()->loader()->load_all(exe_dir.string());
  auto *loader = app.script()->loader();
  REQUIRE(loader != nullptr);
  pump_service_until(app, [&] {
    return loader->is_loaded("git") && cache_bound_to(app, root);
  });
  pump_service_until(app, [&] {
    return app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  auto *panel = app.git_panel_view();
  REQUIRE(panel != nullptr);
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script("assert(otter.command.execute('git_panel_next_tab') == true)");
  pump_service_until(app, [&] {
    for (const otter::ui::Git_view::Row &row : panel->rows())
      if (row.text == "  feature")
        return true;
    return false;
  });

  // The refname sort puts the branch first; the first row is selected.
  REQUIRE(panel->rows()[0].text == "  feature");
  REQUIRE(panel->rows()[1].text == "* main");
  REQUIRE(panel->selected() == 0);
  view.safe_script("SEL_BRANCH = otter.git.panel_selection()");
  CHECK(view["SEL_BRANCH"]["tab"].get<std::string>() == "branches");
  CHECK(view["SEL_BRANCH"]["name"].get<std::string>() == "feature");

  // A Status write with a Branches selection refuses instead of running a
  // truncated argv against the whole index.
  view.safe_script("assert(otter.command.execute('git_unstage') == true)");
  const auto &history = app.notifications().history();
  REQUIRE_FALSE(history.empty());
  CHECK(history.front().text == "Select a Status row");
  auto staged = otter::git::run(root, {"diff", "--cached", "--name-only"},
                                otter::git::k_status_timeout);
  CHECK(staged.out == "a.txt\n");

  // Checkout via Enter keeps HEAD on the BRANCH (no detach).
  view.safe_script("assert(otter.command.execute('list_activate') == true)");
  pump_service_until(app, [&] {
    auto head = otter::git::run(root, {"symbolic-ref", "-q", "HEAD"},
                                otter::git::k_status_timeout);
    return head.ok() && head.out == "refs/heads/feature\n";
  });
  pump_service_until(app, [&] {
    const auto &history_now = app.notifications().history();
    return !history_now.empty() &&
           history_now.front().text == "Checked out feature";
  });
}

// ---------------------------------------------------------------------------
// G-V2c-1: the git panel's declarative context menu
// ---------------------------------------------------------------------------

TEST_CASE("git menu: the declarative table resolves commands and skips unknowns") {
  const otter::test::Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", "1");
  const otter::test::Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    otter.command.register("menu_probe", { handler = function() end })
    otter.git.menu = {
      status = {
        { label = "Probe", command = "menu_probe" },
        { label = "Gone", command = "no_such" },
        { label = 7, command = "menu_probe" },
        { label = "NoCommand" },
        { command = "menu_probe" },
        "junk",
      },
    }
  )lua");

  const otter::script::Git_menu_build build =
      app.script()->build_git_menu("status", 9);
  REQUIRE(build.rows.size() == 1);
  CHECK(build.rows[0].label == "Probe");
  const otter::command::Command *probe =
      app.commands().find_by_name("menu_probe");
  REQUIRE(probe != nullptr);
  CHECK(build.rows[0].command == probe->id);
  REQUIRE(build.skipped.size() == 1);
  CHECK(build.skipped[0] == "no_such");
  CHECK_FALSE(build.truncated);

  // row_agnostic is honored only as boolean true: 1 and "yes" stay bound.
  view.safe_script(R"lua(
    otter.git.menu.status = {
      { label = "Agnostic", command = "menu_probe", row_agnostic = true },
      { label = "One",      command = "menu_probe", row_agnostic = 1 },
      { label = "Yes",      command = "menu_probe", row_agnostic = "yes" },
    }
  )lua");
  const otter::script::Git_menu_build flags =
      app.script()->build_git_menu("status", 9);
  REQUIRE(flags.rows.size() == 3);
  CHECK(flags.rows[0].row_agnostic);
  CHECK_FALSE(flags.rows[1].row_agnostic);
  CHECK_FALSE(flags.rows[2].row_agnostic);

  // A user replacement table without the key is entirely row-bound.
  view.safe_script(R"lua(
    otter.git.menu.status = {
      { label = "Alpha", command = "menu_probe" },
      { label = "Beta",  command = "menu_probe" },
    }
  )lua");
  const otter::script::Git_menu_build replaced =
      app.script()->build_git_menu("status", 9);
  REQUIRE(replaced.rows.size() == 2);
  CHECK_FALSE(replaced.rows[0].row_agnostic);
  CHECK_FALSE(replaced.rows[1].row_agnostic);

  // A tab with no array builds nothing; a non-table menu degrades to empty.
  CHECK(app.script()->build_git_menu("mystery", 9).rows.empty());
  view.safe_script("otter.git.menu = 'nope'");
  CHECK(app.script()->build_git_menu("status", 9).rows.empty());
}

TEST_CASE("git menu: max_rows truncates and reports it") {
  const otter::test::Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", "1");
  const otter::test::Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    otter.command.register("menu_probe", { handler = function() end })
    otter.git.menu = {
      status = {
        { label = "One", command = "menu_probe" },
        { label = "Two", command = "menu_probe" },
        { label = "Three", command = "menu_probe" },
      },
    }
  )lua");
  const otter::script::Git_menu_build build =
      app.script()->build_git_menu("status", 2);
  REQUIRE(build.rows.size() == 2);
  CHECK(build.rows[0].label == "One");
  CHECK(build.rows[1].label == "Two");
  CHECK(build.truncated);
}

TEST_CASE("git menu: the built-in plugin fills every tab table") {
  const auto root = make_git_repo("otter_v2c1_menu_plugin");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "init");

  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  const otter::test::Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  const otter::test::Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const otter::test::Scoped_env_var no_res("OTTER_RESOURCE_DIR", nullptr);
  const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                              root.string().c_str());
  const otter::test::Leader_guard leader("<space>");

  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  const auto exe_dir = otter::platform::executable_dir();
  app.script()->loader()->load_all(exe_dir.string());
  auto *loader = app.script()->loader();
  REQUIRE(loader != nullptr);
  pump_service_until(app, [&] {
    return loader->is_loaded("git") && cache_bound_to(app, root);
  });

  const auto names = [&](std::string_view tab) {
    std::vector<std::string> out;
    const otter::script::Git_menu_build build =
        app.script()->build_git_menu(tab, 9);
    for (const otter::script::Git_menu_action &row : build.rows) {
      const otter::command::Command *cmd = app.commands().get(row.command);
      REQUIRE(cmd != nullptr); // every id resolves against the registry
      out.push_back(cmd->name);
    }
    return out;
  };

  CHECK(names("status") ==
        std::vector<std::string>{"git_stage", "git_unstage", "git_discard",
                                 "git_panel_open", "git_stage_all",
                                 "git_unstage_all", "git_commit"});
  {
    // Seven rows stay under the nine-row slot cap, and only the three batch
    // rows are row-agnostic: a status install while the card is open must not
    // fail them with "Git row changed".
    const otter::script::Git_menu_build build =
        app.script()->build_git_menu("status", 9);
    CHECK_FALSE(build.truncated);
    REQUIRE(build.rows.size() == 7);
    std::vector<std::string> labels;
    std::vector<bool> agnostic;
    for (const otter::script::Git_menu_action &row : build.rows) {
      labels.push_back(row.label);
      agnostic.push_back(row.row_agnostic);
    }
    CHECK(labels == std::vector<std::string>{"Stage", "Unstage", "Discard",
                                             "Open diff", "Stage all",
                                             "Unstage all", "Commit…"});
    CHECK(agnostic == std::vector<bool>{false, false, false, false, true, true,
                                        true});
  }
  CHECK(names("branches") ==
        std::vector<std::string>{"git_checkout_branch", "git_merge_branch",
                                 "git_rebase_branch", "git_merge_abort",
                                 "git_rebase_abort", "git_branch_create",
                                 "git_branch_rename", "git_branch_delete"});
  {
    std::vector<std::string> labels;
    for (const otter::script::Git_menu_action &row :
         app.script()->build_git_menu("branches", 9).rows)
      labels.push_back(row.label);
    CHECK(labels == std::vector<std::string>{
                        "Checkout", "Merge", "Rebase onto…", "Abort merge",
                        "Abort rebase", "Create branch…", "Rename branch…",
                        "Delete branch"});
  }
  CHECK(names("tags") ==
        std::vector<std::string>{"git_tag_create", "git_tag_delete"});
  CHECK(names("remotes") ==
        std::vector<std::string>{"git_remote_add", "git_remote_remove",
                                 "git_fetch", "git_pull", "git_push"});
  CHECK(names("history") ==
        std::vector<std::string>{"git_panel_open", "git_history_checkout",
                                 "git_copy_hash", "git_revert_commit",
                                 "git_revert_abort", "git_cherry_pick_commit",
                                 "git_cherry_pick_abort"});
  CHECK(names("stash") ==
        std::vector<std::string>{"git_panel_open", "git_stash_pop",
                                 "git_stash_apply", "git_stash_drop"});
  CHECK(names("worktrees") ==
        std::vector<std::string>{"git_worktree_add", "git_worktree_remove",
                                 "git_worktree_lock", "git_worktree_unlock",
                                 "git_worktree_move", "git_worktree_repair",
                                 "git_worktree_prune"});
}

TEST_CASE("git menu: without the plugin the tables stay empty") {
  const otter::test::Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", "1");
  const otter::test::Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  sol::state_view view(app.script()->lua_state()->raw());
  CHECK(view["otter"]["git"]["menu"].get_type() == sol::type::table);
  const sol::table menu = view["otter"]["git"]["menu"];
  CHECK_FALSE(menu["status"].valid());
  CHECK(app.script()->build_git_menu("status", 9).rows.empty());
}

// ---------------------------------------------------------------------------
// G-L4: custom commands (otter.git.custom_commands)
// ---------------------------------------------------------------------------

TEST_CASE("git custom commands: the picker lists the live entries") {
  const auto root = make_git_repo("otter_g4_picker");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "init");

  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  const otter::test::Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  const otter::test::Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const otter::test::Scoped_env_var no_res("OTTER_RESOURCE_DIR", nullptr);
  const otter::test::Leader_guard leader("<space>");
  const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                              root.string().c_str());

  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  const auto exe_dir = otter::platform::executable_dir();
  app.script()->loader()->load_all(exe_dir.string());
  auto *loader = app.script()->loader();
  REQUIRE(loader != nullptr);
  pump_service_until(app, [&] {
    return loader->is_loaded("git") && cache_bound_to(app, root);
  });

  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    otter.git.custom_commands = {
      { name = "First", command = "echo one" },
      { name = "Second", command = "echo two", confirm = true },
    }
  )lua");
  view.safe_script(
      "assert(otter.command.execute('git_custom_commands') == true)");

  CHECK(app.popup_count() == 1);
  CHECK(app.popup_front_title() == "Custom git commands");
  REQUIRE(app.popup_action_count() == 2);
  const std::vector<std::string> labels = app.popup_action_labels();
  REQUIRE(labels.size() == 2);
  CHECK(labels[0] == "First");
  CHECK(labels[1] == "Second");
  app.popup_dismiss(false);
}

TEST_CASE("git custom commands: malformed entries are skipped and named") {
  const auto root = make_git_repo("otter_g4_malformed");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "init");

  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  const otter::test::Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  const otter::test::Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const otter::test::Scoped_env_var no_res("OTTER_RESOURCE_DIR", nullptr);
  const otter::test::Leader_guard leader("<space>");
  const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                              root.string().c_str());

  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  const auto exe_dir = otter::platform::executable_dir();
  app.script()->loader()->load_all(exe_dir.string());
  auto *loader = app.script()->loader();
  REQUIRE(loader != nullptr);
  pump_service_until(app, [&] {
    return loader->is_loaded("git") && cache_bound_to(app, root);
  });

  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    otter.git.custom_commands = {
      "not a table",
      { name = "", command = "echo x" },
      { name = "No command", command = "" },
      { name = "Good", command = "echo hi" },
    }
  )lua");
  view.safe_script(
      "assert(otter.command.execute('git_custom_commands') == true)");

  REQUIRE(app.popup_action_count() == 1);
  const std::vector<std::string> labels = app.popup_action_labels();
  REQUIRE(labels.size() == 1);
  CHECK(labels[0] == "Good");
  CHECK(app.popup_front_title() == "Custom git commands");

  bool named = false;
  for (const otter::app::Message &message : app.notifications().history()) {
    const bool one = message.text.find("#1") != std::string::npos;
    const bool two = message.text.find("#2") != std::string::npos;
    const bool three = message.text.find("#3") != std::string::npos;
    if (one && two && three)
      named = true;
  }
  CHECK(named);
  app.popup_dismiss(false);

  // A holey table is read by its integer keys, not truncated at the gap.
  view.safe_script(R"lua(
    otter.git.custom_commands = {
      [1] = { name = "First", command = "echo 1" },
      [3] = { name = "Third", command = "echo 3" },
    }
  )lua");
  view.safe_script(
      "assert(otter.command.execute('git_custom_commands') == true)");
  const std::vector<std::string> holey = app.popup_action_labels();
  REQUIRE(holey.size() == 2);
  CHECK(holey[0] == "First");
  CHECK(holey[1] == "Third");
  app.popup_dismiss(false);
}

TEST_CASE("git custom commands: ten valid entries keep nine and name the "
          "overflow") {
  const auto root = make_git_repo("otter_g4_cap");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "init");

  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  const otter::test::Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  const otter::test::Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const otter::test::Scoped_env_var no_res("OTTER_RESOURCE_DIR", nullptr);
  const otter::test::Leader_guard leader("<space>");
  const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                              root.string().c_str());

  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  const auto exe_dir = otter::platform::executable_dir();
  app.script()->loader()->load_all(exe_dir.string());
  auto *loader = app.script()->loader();
  REQUIRE(loader != nullptr);
  pump_service_until(app, [&] {
    return loader->is_loaded("git") && cache_bound_to(app, root);
  });

  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    local entries = {}
    for i = 1, 10 do
      entries[i] = { name = "cmd" .. i, command = "echo " .. i }
    end
    otter.git.custom_commands = entries
  )lua");
  view.safe_script(
      "assert(otter.command.execute('git_custom_commands') == true)");

  REQUIRE(app.popup_action_count() == 9);
  const std::vector<std::string> labels = app.popup_action_labels();
  REQUIRE(labels.size() == 9);
  CHECK(labels.front() == "cmd1");
  CHECK(labels.back() == "cmd9");

  bool warned = false;
  for (const otter::app::Message &message : app.notifications().history()) {
    if (message.text.find("hidden") != std::string::npos) {
      if (message.text.find("cmd10") != std::string::npos)
        warned = true;
    }
  }
  CHECK(warned);
  app.popup_dismiss(false);
}

TEST_CASE("git custom commands: confirm gates the shell and Cancel runs "
          "nothing") {
  const auto root = make_git_repo("otter_g4_confirm");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "init");

  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  const otter::test::Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  const otter::test::Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const otter::test::Scoped_env_var no_res("OTTER_RESOURCE_DIR", nullptr);
  const otter::test::Leader_guard leader("<space>");
  const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                              root.string().c_str());

  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  const auto exe_dir = otter::platform::executable_dir();
  app.script()->loader()->load_all(exe_dir.string());
  auto *loader = app.script()->loader();
  REQUIRE(loader != nullptr);
  pump_service_until(app, [&] {
    return loader->is_loaded("git") && cache_bound_to(app, root);
  });

  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    otter.git.custom_commands = {
      { name = "Toucher", command = "echo ran > otter_custom_marker.txt",
        confirm = true },
    }
  )lua");
  // A fixed service window for the negative assertions: the tick runs and the
  // wall clock passes, so a submitted shell would have had time to land.
  const auto pump_for = [&](std::chrono::milliseconds span) {
    const auto deadline = std::chrono::steady_clock::now() + span;
    while (std::chrono::steady_clock::now() < deadline) {
      app.service_frame_for_test();
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  };
  view.safe_script(
      "assert(otter.command.execute('git_custom_commands') == true)");
  REQUIRE(app.popup_action_count() == 1);

  // Picking the entry opens the nested card and runs nothing yet.
  app.popup_run_action(0);
  REQUIRE(app.popup_count() == 1);
  CHECK(app.popup_front_title() == "Run Toucher?");
  REQUIRE(app.popup_action_count() == 2);
  pump_for(std::chrono::milliseconds(120));
  CHECK_FALSE(std::filesystem::exists(root / "otter_custom_marker.txt"));

  // Cancel (slot 2) drops the card and still runs nothing. A control shell
  // command queued behind the (would-be) cancel proves the lane drained: the
  // absence check cannot be escaped by a slow spawn.
  app.popup_run_action(1);
  CHECK(app.popup_count() == 0);
  view.safe_script(
      "otter.git.run_shell_async('echo sync > otter_control_marker.txt', "
      "function() end)");
  const auto control = root / "otter_control_marker.txt";
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::seconds(10);
  while (!std::filesystem::exists(control)) {
    REQUIRE(std::chrono::steady_clock::now() < deadline);
    app.service_frame_for_test();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  CHECK_FALSE(std::filesystem::exists(root / "otter_custom_marker.txt"));
  std::filesystem::remove(control);
}

TEST_CASE("git custom commands: success posts the output line, failure the "
          "stderr") {
  const auto root = make_git_repo("otter_g4_exec");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "init");

  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  const otter::test::Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  const otter::test::Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const otter::test::Scoped_env_var no_res("OTTER_RESOURCE_DIR", nullptr);
  const otter::test::Leader_guard leader("<space>");
  const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                              root.string().c_str());

  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  const auto exe_dir = otter::platform::executable_dir();
  app.script()->loader()->load_all(exe_dir.string());
  auto *loader = app.script()->loader();
  REQUIRE(loader != nullptr);
  pump_service_until(app, [&] {
    return loader->is_loaded("git") && cache_bound_to(app, root);
  });
  pump_service_until(app,
                     [&] { return app.git_cache()->get().has_value(); });

  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    otter.git.custom_commands = {
      { name = "Greet", command = "echo hello {{branch}}" },
      { name = "Boom", command = "git nonexistent-subcommand" },
    }
  )lua");

  view.safe_script(
      "assert(otter.command.execute('git_custom_commands') == true)");
  app.popup_run_action(0);
  pump_service_until(app, [&] {
    for (const otter::app::Message &message : app.notifications().history())
      if (message.text == "hello main")
        return true;
    return false;
  });

  view.safe_script(
      "assert(otter.command.execute('git_custom_commands') == true)");
  app.popup_run_action(1);
  pump_service_until(app, [&] {
    for (const otter::app::Message &message : app.notifications().history())
      if (message.text.find("not a git command") != std::string::npos)
        return true;
    return false;
  });
}

TEST_CASE("git custom commands: tokens follow the History and Branches "
          "selection") {
  const auto root = make_git_repo("otter_g4_context");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "first");
  const std::string first_oid = git_head_oid(root);
  git_write(root / "a.txt", "two\n");
  commit_all(root, "second");
  const std::string head_oid = git_head_oid(root);
  REQUIRE(otter::git::run(root, {"branch", "feature"},
                          otter::git::k_local_timeout)
              .ok());

  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  const otter::test::Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  const otter::test::Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const otter::test::Scoped_env_var no_res("OTTER_RESOURCE_DIR", nullptr);
  const otter::test::Leader_guard leader("<space>");
  const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                              root.string().c_str());

  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  const auto exe_dir = otter::platform::executable_dir();
  app.script()->loader()->load_all(exe_dir.string());
  auto *loader = app.script()->loader();
  REQUIRE(loader != nullptr);
  pump_service_until(app, [&] {
    return loader->is_loaded("git") && cache_bound_to(app, root);
  });
  pump_service_until(app,
                     [&] { return app.git_cache()->get().has_value(); });
  REQUIRE(app.git_panel_toggle());
  otter::ui::Git_view *panel = app.git_panel_view();
  REQUIRE(panel != nullptr);

  const auto next_tab = [&] {
    const otter::command::Command *command =
        app.commands().find_by_name("git_panel_next_tab");
    REQUIRE(command != nullptr);
    REQUIRE(app.commands().execute(command->id).has_value());
  };
  const auto notice_seen = [&](const std::string &text) {
    for (const otter::app::Message &message : app.notifications().history())
      if (message.text == text)
        return true;
    return false;
  };

  sol::state_view view(app.script()->lua_state()->raw());

  // History: selecting the OLDER row makes {{commit}} that oid, not HEAD.
  git_panel_goto(app, panel, "History");
  pump_service_until(app, [&] { return panel->rows().size() == 2; });
  REQUIRE(panel->rows()[1].id == first_oid);
  REQUIRE(panel->select_row(1));
  view.safe_script(R"lua(
    otter.git.custom_commands = { { name = "Echo", command = "echo {{commit}}" } }
  )lua");
  view.safe_script(
      "assert(otter.command.execute('git_custom_commands') == true)");
  app.popup_run_action(0);
  pump_service_until(app, [&] { return notice_seen(first_oid); });

  // Back on Status the same token is HEAD again.
  while (panel->active_tab() != 0)
    next_tab();
  view.safe_script(
      "assert(otter.command.execute('git_custom_commands') == true)");
  app.popup_run_action(0);
  pump_service_until(app, [&] { return notice_seen(head_oid); });

  // Branches: the selected name wins over the installed head.
  while (panel->active_tab() != 1)
    next_tab();
  pump_service_until(app, [&] {
    for (const otter::ui::Git_view::Row &row : panel->rows())
      if (row.name == "feature")
        return true;
    return false;
  });
  std::size_t feature_row = panel->rows().size();
  for (std::size_t i = 0; i < panel->rows().size(); ++i)
    if (panel->rows()[i].name == "feature")
      feature_row = i;
  REQUIRE(feature_row < panel->rows().size());
  REQUIRE(panel->select_row(feature_row));
  view.safe_script(R"lua(
    otter.git.custom_commands = { { name = "Echo", command = "echo {{branch}}" } }
  )lua");
  view.safe_script(
      "assert(otter.command.execute('git_custom_commands') == true)");
  app.popup_run_action(0);
  pump_service_until(app, [&] { return notice_seen("feature"); });

  while (panel->active_tab() != 0)
    next_tab();
  view.safe_script(
      "assert(otter.command.execute('git_custom_commands') == true)");
  app.popup_run_action(0);
  pump_service_until(app, [&] { return notice_seen("main"); });
}

TEST_CASE("git custom commands: a read-only instance refuses the picker") {
  const auto root = make_git_repo("otter_g4_read_only");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "init");

  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  const otter::test::Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  // The workspace writer lock only runs with persistence on.
  const otter::test::Scoped_env_var session_on("OTTER_NO_SESSION", nullptr);
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const otter::test::Scoped_env_var no_res("OTTER_RESOURCE_DIR", nullptr);
  const otter::test::Leader_guard leader("<space>");
  const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                              root.string().c_str());

  const std::string lock_path = otter::history::hashed_key_path(
      otter::platform::data_dir(), "workspaces", root.string(), ".lock");
  std::error_code ec;
  std::filesystem::create_directories(
      std::filesystem::path(lock_path).parent_path(), ec);
  otter::platform::File_lock held;
  REQUIRE(held.try_acquire(lock_path));

  otter::app::App app;
  REQUIRE(app.read_only());
  REQUIRE(app.script() != nullptr);
  const auto exe_dir = otter::platform::executable_dir();
  app.script()->loader()->load_all(exe_dir.string());
  auto *loader = app.script()->loader();
  REQUIRE(loader != nullptr);
  pump_service_until(app, [&] {
    return loader->is_loaded("git") && cache_bound_to(app, root);
  });

  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    otter.git.custom_commands = { { name = "Anything", command = "echo x" } }
  )lua");
  view.safe_script(
      "assert(otter.command.execute('git_custom_commands') == true)");

  CHECK(app.popup_count() == 0);
  REQUIRE_FALSE(app.notifications().history().empty());
  CHECK(app.notifications().history().front().text == "Read-only instance");
}

TEST_CASE("git custom commands: a reload resets the table to empty") {
  const otter::test::Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", "1");
  const otter::test::Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  {
    sol::state_view view(app.script()->lua_state()->raw());
    view.safe_script("otter.git.custom_commands = { { name = 'X', "
                     "command = 'echo x' } }");
    CHECK(view["otter"]["git"]["custom_commands"].get_type() ==
          sol::type::table);
  }
  app.script()->reload();
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(
      "RESET_OK = type(otter.git.custom_commands) == 'table' and "
      "#otter.git.custom_commands == 0");
  CHECK(view["RESET_OK"].get<bool>());
}

// ---------------------------------------------------------------------------
// G-L3: the smart checkout/merge state machine
// ---------------------------------------------------------------------------

namespace {

std::string read_bytes(const std::filesystem::path &path) {
  std::ifstream in(path, std::ios::binary);
  REQUIRE(in.good());
  return std::string(std::istreambuf_iterator<char>(in),
                     std::istreambuf_iterator<char>());
}

std::string git_text(const std::filesystem::path &root,
                     std::vector<std::string> args) {
  const auto result =
      otter::git::run(root, args, otter::git::k_status_timeout);
  REQUIRE(result.ok());
  std::string text = result.out;
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
    text.pop_back();
  return text;
}

bool unmerged_present(const otter::app::App &app) {
  if (app.git_cache() == nullptr || !app.git_cache()->get())
    return false;
  for (const otter::git::File_status &file : app.git_cache()->get()->files)
    if (file.unmerged)
      return true;
  return false;
}

bool notice_contains(const otter::app::App &app, std::string_view part) {
  const auto &history = app.notifications().history();
  return !history.empty() &&
         history.front().text.find(part) != std::string::npos;
}

bool stash_empty(const std::filesystem::path &root) {
  return git_text(root, {"stash", "list", "--format=%gd"}).empty();
}

// The full plugin fixture: real client, built-in git plugin loaded, the
// cache bound and one snapshot installed before the case body runs.
struct Smart_app {
  otter::test::Scoped_env_var no_git{"OTTER_NO_GIT", nullptr};
  otter::test::Scoped_env_var no_plugin{"OTTER_NO_PLUGIN", nullptr};
  otter::test::Scoped_env_var no_config{"OTTER_NO_CONFIG", "1"};
  otter::test::Scoped_env_var no_session{"OTTER_NO_SESSION", "1"};
  otter::test::Scoped_env_var no_dashboard{"OTTER_NO_DASHBOARD", "1"};
  otter::test::Scoped_env_var no_res{"OTTER_RESOURCE_DIR", nullptr};
  otter::test::Leader_guard leader{"<space>"};
  otter::test::Scoped_env_var workspace;
  otter::app::App app;

  explicit Smart_app(const std::filesystem::path &root)
      : workspace("OTTER_ROOT", root.string().c_str()) {
    // Count-budget mode (the Engine_fixture rule): a suite-load stall must
    // never abort a deterministic callback — the plugin's job completions
    // run inside the frame's Lua budget, and a wall-clock trip there loses
    // the undo record the case is about to assert. Each limit_ms maps to a
    // deterministic instruction budget; a runaway handler still trips.
    app.script()->memory_guard().set_count_budget_mode(true);
    const auto exe_dir = otter::platform::executable_dir();
    app.script()->loader()->load_all(exe_dir.string());
    pump_service_until(app, [&] {
      return app.script()->loader()->is_loaded("git") &&
             cache_bound_to(app, root);
    });
    pump_service_until(app,
                       [&] { return app.git_cache()->get().has_value(); });
  }
};

otter::ui::Git_view *open_branches(otter::app::App &app, std::size_t rows) {
  REQUIRE(app.git_panel_toggle());
  auto *panel = app.git_panel_view();
  REQUIRE(panel != nullptr);
  git_panel_step(app, "git_panel_next_tab");
  pump_service_until(app, [&] { return panel->rows().size() == rows; });
  return panel;
}

void select_branch_row(otter::ui::Git_view *panel, const std::string &name) {
  const std::string wanted = "  " + name;
  for (std::size_t i = 0; i < panel->rows().size(); ++i) {
    if (panel->rows()[i].text != wanted)
      continue;
    REQUIRE(panel->select_row(i));
    return;
  }
  FAIL("branch row not found");
}

void execute_command(otter::app::App &app, const char *name) {
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(std::string("assert(otter.command.execute('") + name +
                   "') == true)");
}

} // namespace

// ---------------------------------------------------------------------------
// Package A: a staged rename is unstaged/discarded as one unit
// ---------------------------------------------------------------------------

namespace {

// Open the Status tab and select the row whose path matches. Returns its
// index.
std::size_t select_status_row(otter::app::App &app, const std::string &path) {
  REQUIRE(app.git_panel_toggle());
  auto *panel = app.git_panel_view();
  REQUIRE(panel != nullptr);
  git_panel_goto(app, panel, "Status");
  pump_service_until(app, [&] { return !panel->rows().empty(); });
  std::size_t row = panel->rows().size();
  for (std::size_t i = 0; i < panel->rows().size(); ++i)
    if (!panel->rows()[i].header && panel->rows()[i].path == path)
      row = i;
  REQUIRE(row < panel->rows().size());
  REQUIRE(panel->select_row(row));
  return row;
}

// A real staged rename ("R" with the destination edited afterwards, so the
// status row is "RM"). Returns the row index selected on the Status tab.
std::size_t select_staged_rename(otter::app::App &app,
                                 const std::filesystem::path &root) {
  git_write(root / "a.txt", "one\ntwo\n");
  commit_all(root, "base");
  REQUIRE(otter::git::run(root, {"mv", "a.txt", "b.txt"},
                          otter::git::k_local_timeout)
              .ok());
  git_write(root / "b.txt", "one\nchanged\n");
  return select_status_row(app, "b.txt");
}

bool error_notice_mentions(const otter::app::App &app, std::string_view text) {
  for (const otter::app::Message &message : app.notifications().history())
    if (message.severity == otter::app::Severity::error &&
        message.text.find(text) != std::string::npos)
      return true;
  return false;
}

bool any_error_notice(const otter::app::App &app) {
  for (const otter::app::Message &message : app.notifications().history())
    if (message.severity == otter::app::Severity::error)
      return true;
  return false;
}

} // namespace

TEST_CASE("otter.file.exists answers for absolute and tree-relative paths") {
  Quiet_app_env quiet_env;
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  const std::string dir = otter::test::fresh_temp_dir("otter_file_exists");
  write_file(dir + "/here.txt", "x\n");
  REQUIRE(std::filesystem::create_directories(dir + "/sub"));
  app.set_file_tree_root(dir);
  // Raw Windows backslashes would act as Lua escapes in the embedded literals.
  const auto lua_quote = [](const std::string &s) {
    std::string out = "'";
    for (const char ch : s)
      out += ch == '\\' ? "\\\\" : std::string(1, ch);
    return out + "'";
  };
  const std::string here = lua_quote(dir + "/here.txt");
  const std::string missing = lua_quote(dir + "/missing.txt");
  const std::string sub = lua_quote(dir + "/sub");

  CHECK(script_value<bool>(*app.script(),
                           "return otter.file.exists(" + here + ")"));
  CHECK_FALSE(script_value<bool>(*app.script(),
                                 "return otter.file.exists(" + missing + ")"));
  // A directory counts as present.
  CHECK(script_value<bool>(*app.script(),
                           "return otter.file.exists(" + sub + ")"));
  // Relative paths resolve against the file tree root.
  CHECK(script_value<bool>(*app.script(),
                           "return otter.file.exists('here.txt')"));
  CHECK_FALSE(script_value<bool>(*app.script(),
                                 "return otter.file.exists('gone.txt')"));
  // Misuse answers false (empty path / non-string).
  CHECK_FALSE(
      script_value<bool>(*app.script(), "return otter.file.exists('')"));
  CHECK_FALSE(
      script_value<bool>(*app.script(), "return otter.file.exists(42)"));
}

TEST_CASE("git actions: unstaging a staged rename resets both paths") {
  const auto root = make_git_repo("otter_pkg_a_rename_unstage");
  force_branch_main(root);

  Smart_app fx(root);
  const std::size_t rename_row = select_staged_rename(fx.app, root);
  auto *panel = fx.app.git_panel_view();
  REQUIRE(panel != nullptr);
  CHECK(panel->rows()[rename_row].index == 'R');

  execute_command(fx.app, "git_unstage");
  pump_service_until(fx.app, [&] {
    const auto porcelain =
        otter::git::run(root, {"status", "--porcelain", "-unormal"},
                        otter::git::k_status_timeout);
    return porcelain.ok() && porcelain.out == " D a.txt\n?? b.txt\n";
  });

  // The index matches HEAD again (no staged rename, no staged deletion) and
  // the moved bytes stay on disk as untracked.
  const auto cached =
      otter::git::run(root, {"diff", "--cached", "--name-status"},
                      otter::git::k_status_timeout);
  REQUIRE(cached.ok());
  CHECK(cached.out.empty());
  CHECK(std::filesystem::exists(root / "b.txt"));
  CHECK_FALSE(any_error_notice(fx.app));
}

TEST_CASE("git actions: discarding a staged rename restores the source") {
  const auto root = make_git_repo("otter_pkg_a_rename_discard");
  force_branch_main(root);

  Smart_app fx(root);
  const std::size_t rename_row = select_staged_rename(fx.app, root);
  auto *panel = fx.app.git_panel_view();
  REQUIRE(panel != nullptr);
  CHECK(panel->rows()[rename_row].index == 'R');

  execute_command(fx.app, "git_discard");
  REQUIRE(fx.app.popup_count() == 1);
  CHECK(fx.app.popup_front_title() == "Discard changes to b.txt?");
  const std::string dest_before = read_bytes(root / "b.txt");
  fx.app.popup_run_action(0);
  pump_service_until(fx.app, [&] {
    std::ifstream in(root / "a.txt", std::ios::binary);
    const std::string body((std::istreambuf_iterator<char>(in)),
                           std::istreambuf_iterator<char>());
    return body == "one\ntwo\n" && std::filesystem::exists(root / "b.txt");
  });
  // The panel refresh landed: the moved bytes are re-grouped as untracked.
  pump_service_until(fx.app, [&] {
    for (const auto &row : panel->rows())
      if (!row.header && row.path == "b.txt" && row.index == ' ' &&
          row.worktree == '?')
        return true;
    return false;
  });

  // The source is back at HEAD bytes, the destination is untracked but still
  // on disk with its edited bytes, and nothing was left half-discarded.
  const auto porcelain =
      otter::git::run(root, {"status", "--porcelain", "-unormal"},
                      otter::git::k_status_timeout);
  REQUIRE(porcelain.ok());
  CHECK(porcelain.out == "?? b.txt\n");
  CHECK(read_bytes(root / "b.txt") == dest_before);
  const auto cached =
      otter::git::run(root, {"diff", "--cached", "--name-status"},
                      otter::git::k_status_timeout);
  REQUIRE(cached.ok());
  CHECK(cached.out.empty());
  CHECK_FALSE(error_notice_mentions(fx.app, "git checkout failed"));
  CHECK_FALSE(any_error_notice(fx.app));
}

TEST_CASE("git actions: discarding a rename refuses a rebuilt old path") {
  const auto root = make_git_repo("otter_pkg_a_rename_old_changes");
  force_branch_main(root);
  git_write(root / "a.txt", "one\ntwo\n");
  commit_all(root, "base");
  REQUIRE(otter::git::run(root, {"mv", "a.txt", "b.txt"},
                          otter::git::k_local_timeout)
              .ok());
  git_write(root / "b.txt", "one\nchanged\n");
  git_write(root / "a.txt", "rebuilt\n"); // the old path is back, untracked

  Smart_app fx(root);
  select_status_row(fx.app, "b.txt");
  const std::string old_before = read_bytes(root / "a.txt");
  const std::string dest_before = read_bytes(root / "b.txt");

  execute_command(fx.app, "git_discard");
  CHECK(fx.app.popup_count() == 0);
  CHECK(notice_contains(fx.app, "The old path has its own changes"));
  // Neither path was touched.
  CHECK(read_bytes(root / "a.txt") == old_before);
  CHECK(read_bytes(root / "b.txt") == dest_before);
  const auto cached =
      otter::git::run(root, {"diff", "--cached", "--name-status"},
                      otter::git::k_status_timeout);
  REQUIRE(cached.ok());
  CHECK(cached.out.find("b.txt") != std::string::npos); // the rename survives
  const auto porcelain =
      otter::git::run(root, {"status", "--porcelain", "-unormal"},
                      otter::git::k_status_timeout);
  REQUIRE(porcelain.ok());
  CHECK(porcelain.out.find("?? a.txt") != std::string::npos);
  CHECK_FALSE(any_error_notice(fx.app));
}

TEST_CASE("git actions: discarding a rename rechecks the old path past a stale "
          "snapshot") {
  const auto root = make_git_repo("otter_pkg_a_rename_stale_old_path");
  force_branch_main(root);
  git_write(root / "a.txt", "one\ntwo\n");
  commit_all(root, "base");
  REQUIRE(otter::git::run(root, {"mv", "a.txt", "b.txt"},
                          otter::git::k_local_timeout)
              .ok());
  git_write(root / "b.txt", "one\nchanged\n");

  Smart_app fx(root);
  select_status_row(fx.app, "b.txt");
  // Rebuild the old path AFTER the snapshot installed. Writing a worktree file
  // never touches .git, so the watcher leaves the maintained snapshot (and the
  // panel) stale: the pre-card fast path cannot see a.txt.
  git_write(root / "a.txt", "rebuilt\n");
  REQUIRE(fx.app.git_cache()->get().has_value());
  bool snapshot_has_old = false;
  for (const otter::git::File_status &file : fx.app.git_cache()->get()->files)
    if (file.path == "a.txt")
      snapshot_has_old = true;
  REQUIRE_FALSE(snapshot_has_old);
  const std::string old_before = read_bytes(root / "a.txt");
  const std::string dest_before = read_bytes(root / "b.txt");

  execute_command(fx.app, "git_discard");
  // The stale snapshot let the card through; its action rechecks the worktree
  // directly and refuses before the reset.
  REQUIRE(fx.app.popup_count() == 1);
  fx.app.popup_run_action(0);
  CHECK(notice_contains(fx.app, "The old path has its own changes"));
  CHECK(read_bytes(root / "a.txt") == old_before);
  CHECK(read_bytes(root / "b.txt") == dest_before);
  const auto cached =
      otter::git::run(root, {"diff", "--cached", "--name-status"},
                      otter::git::k_status_timeout);
  REQUIRE(cached.ok());
  CHECK(cached.out.find("b.txt") != std::string::npos); // the rename survives
  CHECK_FALSE(any_error_notice(fx.app));
}

TEST_CASE("git actions: discarding a staged copy leaves its source alone") {
  const auto root = make_git_repo("otter_pkg_a_copy_discard");
  force_branch_main(root);
  const std::string original = "alpha beta gamma delta\n";
  git_write(root / "copy_src.txt", original);
  git_write(root / "rename_src.txt", "rename me\n");
  commit_all(root, "base");
  REQUIRE(otter::git::run(root, {"config", "status.renames", "copies"},
                          otter::git::k_local_timeout)
              .ok());
  // The source's own staged edit must survive the destination's discard.
  git_write(root / "copy_src.txt", original + "CHANGED\n");
  REQUIRE(otter::git::run(root, {"add", "copy_src.txt"},
                          otter::git::k_local_timeout)
              .ok());
  git_write(root / "dst.txt", original);
  REQUIRE(otter::git::run(root, {"add", "dst.txt"},
                          otter::git::k_local_timeout)
              .ok());
  // status only reports copies beside a rename record.
  REQUIRE(otter::git::run(root, {"mv", "rename_src.txt", "moved.txt"},
                          otter::git::k_local_timeout)
              .ok());

  Smart_app fx(root);
  const std::size_t copy_row = select_status_row(fx.app, "dst.txt");
  auto *panel = fx.app.git_panel_view();
  REQUIRE(panel != nullptr);
  // The row carries only the destination: a "C" row never gains the source
  // as a second reset path.
  REQUIRE(panel->rows()[copy_row].index == 'C');
  const std::string dest_before = read_bytes(root / "dst.txt");

  execute_command(fx.app, "git_discard");
  REQUIRE(fx.app.popup_count() == 1);
  CHECK(fx.app.popup_front_title() == "Discard changes to dst.txt?");
  fx.app.popup_run_action(0);
  pump_service_until(fx.app, [&] {
    for (const auto &row : panel->rows())
      if (!row.header && row.path == "dst.txt" && row.index == ' ' &&
          row.worktree == '?')
        return true;
    return false;
  });

  const auto porcelain =
      otter::git::run(root, {"status", "--porcelain", "-unormal"},
                      otter::git::k_status_timeout);
  REQUIRE(porcelain.ok());
  CHECK(porcelain.out.find("?? dst.txt") != std::string::npos);
  CHECK(porcelain.out.find("M  copy_src.txt") != std::string::npos);
  CHECK(porcelain.out.find("R  rename_src.txt -> moved.txt") !=
        std::string::npos);
  CHECK(porcelain.out.find("C  ") == std::string::npos);
  CHECK(read_bytes(root / "dst.txt") == dest_before);
  CHECK_FALSE(error_notice_mentions(fx.app, "git checkout failed"));
  CHECK_FALSE(any_error_notice(fx.app));
}

TEST_CASE("git actions: discarding a deleted rename omits the on-disk claim") {
  const auto root = make_git_repo("otter_pkg_a_rename_rd");
  force_branch_main(root);
  git_write(root / "a.txt", "one\ntwo\n");
  commit_all(root, "base");
  REQUIRE(otter::git::run(root, {"mv", "a.txt", "b.txt"},
                          otter::git::k_local_timeout)
              .ok());
  std::filesystem::remove(root / "b.txt"); // "RD": the destination is gone

  Smart_app fx(root);
  const std::size_t rename_row = select_status_row(fx.app, "b.txt");
  auto *panel = fx.app.git_panel_view();
  REQUIRE(panel != nullptr);
  REQUIRE(panel->rows()[rename_row].index == 'R');
  CHECK(panel->rows()[rename_row].worktree == 'D');

  execute_command(fx.app, "git_discard");
  REQUIRE(fx.app.popup_count() == 1);
  fx.app.popup_run_action(0);
  pump_service_until(fx.app,
                     [&] { return notice_contains(fx.app, "Restored a.txt"); });
  CHECK(read_bytes(root / "a.txt") == "one\ntwo\n");
  CHECK_FALSE(notice_contains(fx.app, "left on disk"));
  CHECK_FALSE(std::filesystem::exists(root / "b.txt"));
  CHECK_FALSE(any_error_notice(fx.app));
}

// ---------------------------------------------------------------------------
// G18-EXT1: the tag and remote plugin commands
// ---------------------------------------------------------------------------

TEST_CASE("git actions: tag and remote commands write and emit the hook") {
  const auto root = make_git_repo("otter_ext1_commands");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OP, TARGET = "", ""
    otter.hook.add("on_git_operation", function(v)
      OP = v.op or ""
      TARGET = v.target or ""
    end)
    ANSWERS, ANSWER_INDEX = {}, 0
    otter.prompt.ask = function(_, cb)
      ANSWER_INDEX = ANSWER_INDEX + 1
      cb(ANSWERS[ANSWER_INDEX] or "")
    end
  )lua");

  // Create tag… asks for the name, then writes through the typed binding.
  view.safe_script("ANSWERS = { 'v1.0' }; ANSWER_INDEX = 0");
  execute_command(fx.app, "git_tag_create");
  pump_service_until(
      fx.app, [&] { return view["OP"].get<std::string>() == "tag_create"; });
  CHECK(view["TARGET"].get<std::string>() == "v1.0");
  CHECK(git_text(root, {"tag", "--list"}) == "v1.0");

  // Delete tag confirms on the selected Tags row and names the tag.
  REQUIRE(fx.app.git_panel_toggle());
  otter::ui::Git_view *panel = fx.app.git_panel_view();
  REQUIRE(panel != nullptr);
  git_panel_goto(fx.app, panel, "Tags");
  pump_service_until(fx.app, [&] { return panel->rows().size() == 1; });
  execute_command(fx.app, "git_tag_delete");
  pump_service_until(fx.app, [&] { return fx.app.popup_count() == 1; });
  CHECK(fx.app.popup_front_title().find("v1.0") != std::string::npos);
  fx.app.popup_run_action(0);
  pump_service_until(
      fx.app, [&] { return view["OP"].get<std::string>() == "tag_delete"; });
  CHECK(view["TARGET"].get<std::string>() == "v1.0");
  CHECK(git_text(root, {"tag", "--list"}).empty());

  // Add remote… asks for the name, then the URL.
  view.safe_script("OP = ''; ANSWERS = { 'origin', "
                   "'https://example.com/r.git' }; ANSWER_INDEX = 0");
  execute_command(fx.app, "git_remote_add");
  pump_service_until(
      fx.app, [&] { return view["OP"].get<std::string>() == "remote_add"; });
  CHECK(view["TARGET"].get<std::string>() == "origin");
  CHECK(git_text(root, {"remote"}) == "origin");

  // Remove remote confirms on the selected Remotes row.
  git_panel_goto(fx.app, panel, "Remotes");
  pump_service_until(fx.app, [&] { return panel->rows().size() == 1; });
  execute_command(fx.app, "git_remote_remove");
  pump_service_until(fx.app, [&] { return fx.app.popup_count() == 1; });
  fx.app.popup_run_action(0);
  pump_service_until(
      fx.app,
      [&] { return view["OP"].get<std::string>() == "remote_remove"; });
  CHECK(view["TARGET"].get<std::string>() == "origin");
  CHECK(git_text(root, {"remote"}).empty());

  // With no tag row selected the delete refuses instead of guessing a ref.
  view.safe_script("OP = ''");
  execute_command(fx.app, "git_tag_delete");
  for (int i = 0; i < 20; ++i)
    fx.app.service_frame_for_test();
  CHECK(view["OP"].get<std::string>().empty());
}

TEST_CASE("git actions: branch create, rename and delete commands write and emit "
          "the hook") {
  const auto root = make_git_repo("otter_ext15_branch_commands");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  REQUIRE(otter::git::run(root, {"branch", "topic"},
                          otter::git::k_local_timeout)
              .ok());
  REQUIRE(otter::git::run(root, {"checkout", "-q", "-b", "unmerged"},
                          otter::git::k_local_timeout)
              .ok());
  git_write(root / "u.txt", "unmerged\n");
  commit_all(root, "unmerged work");
  REQUIRE(otter::git::run(root, {"checkout", "-q", "main"},
                          otter::git::k_local_timeout)
              .ok());

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OP, TARGET = "", ""
    otter.hook.add("on_git_operation", function(v)
      OP = v.op or ""
      TARGET = v.target or ""
    end)
    ANSWERS, ANSWER_INDEX = {}, 0
    PROMPT_INITIAL = nil
    otter.prompt.ask = function(_, cb, opts)
      PROMPT_INITIAL = opts and opts.initial or nil
      ANSWER_INDEX = ANSWER_INDEX + 1
      cb(ANSWERS[ANSWER_INDEX] or "")
    end
  )lua");

  otter::ui::Git_view *panel = open_branches(fx.app, 3);

  // Rename an unselected local branch: the prompt starts from the current
  // name and the hook target is the new name.
  select_branch_row(panel, "topic");
  view.safe_script("OP = ''; ANSWERS = { 'topic2' }; ANSWER_INDEX = 0");
  execute_command(fx.app, "git_branch_rename");
  CHECK(view["PROMPT_INITIAL"].get<std::string>() == "topic");
  pump_service_until(
      fx.app, [&] { return view["OP"].get<std::string>() == "branch_rename"; });
  CHECK(view["TARGET"].get<std::string>() == "topic2");
  pump_service_until(fx.app, [&] {
    for (const otter::ui::Git_view::Row &row : panel->rows())
      if (row.text == "  topic2")
        return true;
    return false;
  });
  CHECK(git_text(root, {"branch", "--list", "topic2"}) == "  topic2");
  CHECK(git_text(root, {"branch", "--list", "topic"}).empty());

  // An empty or unchanged name stops before any write.
  select_branch_row(panel, "topic2");
  view.safe_script("OP = ''; ANSWERS = { '' }; ANSWER_INDEX = 0");
  execute_command(fx.app, "git_branch_rename");
  for (int i = 0; i < 20; ++i)
    fx.app.service_frame_for_test();
  CHECK(view["OP"].get<std::string>().empty());
  CHECK(git_text(root, {"branch", "--list", "topic2"}) == "  topic2");
  view.safe_script("OP = ''; ANSWERS = { 'topic2' }; ANSWER_INDEX = 0");
  execute_command(fx.app, "git_branch_rename");
  pump_service_until(
      fx.app, [&] { return notice_contains(fx.app, "already has that name"); });
  CHECK(view["OP"].get<std::string>().empty());

  // Delete the merged branch: one confirmation card, then the branch is gone.
  select_branch_row(panel, "topic2");
  view.safe_script("OP = ''");
  execute_command(fx.app, "git_branch_delete");
  pump_service_until(fx.app, [&] { return fx.app.popup_count() == 1; });
  CHECK(fx.app.popup_front_title().find("topic2") != std::string::npos);
  fx.app.popup_run_action(0);
  pump_service_until(
      fx.app, [&] { return view["OP"].get<std::string>() == "branch_delete"; });
  CHECK(view["TARGET"].get<std::string>() == "topic2");
  CHECK(git_text(root, {"branch", "--list", "topic2"}).empty());

  // An unmerged branch is refused with -d; the second card's force retry is
  // what deletes it.
  select_branch_row(panel, "unmerged");
  view.safe_script("OP = ''");
  execute_command(fx.app, "git_branch_delete");
  pump_service_until(fx.app, [&] { return fx.app.popup_count() == 1; });
  fx.app.popup_run_action(0);
  pump_service_until(fx.app, [&] {
    return fx.app.popup_count() == 1 &&
           fx.app.popup_front_title().find("anyway") != std::string::npos;
  });
  CHECK(view["OP"].get<std::string>().empty());

  // The force action rechecks read-only: the card can sit while the mode
  // changes, so a latched check at startup is not enough.
  view.safe_script(
      "REAL_READ_ONLY = otter.git.read_only; READ_ONLY_CALLS = 0; "
      "otter.git.read_only = function() "
      "READ_ONLY_CALLS = READ_ONLY_CALLS + 1; return true end");
  fx.app.popup_run_action(0);
  for (int i = 0; i < 40; ++i)
    fx.app.service_frame_for_test();
  CHECK(lua_integer(view, "READ_ONLY_CALLS") >= 1);
  CHECK(fx.app.popup_count() == 0);
  CHECK(view["OP"].get<std::string>().empty());
  CHECK(notice_contains(fx.app, "Read-only instance"));
  CHECK(git_text(root, {"branch", "--list", "unmerged"}) == "  unmerged");
  view.safe_script("otter.git.read_only = REAL_READ_ONLY");

  // Reopen the two-card flow and force it for real.
  view.safe_script("OP = ''");
  execute_command(fx.app, "git_branch_delete");
  pump_service_until(fx.app, [&] { return fx.app.popup_count() == 1; });
  fx.app.popup_run_action(0);
  pump_service_until(fx.app, [&] {
    return fx.app.popup_count() == 1 &&
           fx.app.popup_front_title().find("anyway") != std::string::npos;
  });
  fx.app.popup_run_action(0);
  pump_service_until(
      fx.app, [&] { return view["OP"].get<std::string>() == "branch_delete"; });
  CHECK(git_text(root, {"branch", "--list", "unmerged"}).empty());

  // The current branch is refused with one card and no second one; the exact
  // wording ("checked out at" / "used by worktree") depends on the git
  // version, so the branch name is the stable part.
  view.safe_script("OP = ''");
  {
    bool selected = false;
    for (std::size_t i = 0; i < panel->rows().size(); ++i) {
      if (panel->rows()[i].text.rfind("* ", 0) == 0) {
        REQUIRE(panel->select_row(i));
        selected = true;
        break;
      }
    }
    REQUIRE(selected);
  }
  // The burst budget is five posts per window; the rapid card and prompt
  // posts above can swallow git's refusal. Roll the window so it is observed.
  auto clock_now = otter::app::Notifications::Clock::now();
  clock_now += std::chrono::seconds(2);
  fx.app.notifications().tick(clock_now, false);
  execute_command(fx.app, "git_branch_delete");
  pump_service_until(fx.app, [&] { return fx.app.popup_count() == 1; });
  fx.app.popup_run_action(0);
  pump_service_until(fx.app, [&] {
    return notice_contains(fx.app, "delete branch 'main'");
  });
  CHECK(fx.app.popup_count() == 0);
  CHECK(view["OP"].get<std::string>().empty());

  // Create asks for a name and checks the new branch out.
  view.safe_script("OP = ''; ANSWERS = { 'created' }; ANSWER_INDEX = 0");
  execute_command(fx.app, "git_branch_create");
  pump_service_until(
      fx.app, [&] { return view["OP"].get<std::string>() == "branch_create"; });
  CHECK(view["TARGET"].get<std::string>() == "created");
  CHECK(git_text(root, {"rev-parse", "--abbrev-ref", "HEAD"}) == "created");
  CHECK(git_text(root, {"branch", "--list", "created"}) == "* created");

  // An empty name stops before any write.
  const std::string branches = git_text(root, {"branch", "--list"});
  view.safe_script("OP = ''; ANSWERS = { '' }; ANSWER_INDEX = 0");
  execute_command(fx.app, "git_branch_create");
  for (int i = 0; i < 20; ++i)
    fx.app.service_frame_for_test();
  CHECK(view["OP"].get<std::string>().empty());
  CHECK(git_text(root, {"branch", "--list"}) == branches);
}

// ---------------------------------------------------------------------------
// G18-EXT20: the network actions (fetch / pull / push)
// ---------------------------------------------------------------------------

namespace {

struct Network_script_repo {
  std::filesystem::path base;
  std::filesystem::path bare;
  std::filesystem::path first;
  std::filesystem::path second;
};

// A bare origin plus two working clones that both track origin/main. `first`
// seeds the branch and pushes it; `second` starts from the same tip.
Network_script_repo make_network_script_repo(const std::string &name) {
  Network_script_repo repo;
  repo.base = otter::test::fresh_temp_dir(name);
  std::filesystem::create_directories(repo.base);
  repo.bare = repo.base / "remote.git";
  repo.first = repo.base / "first";
  repo.second = repo.base / "second";
  REQUIRE(otter::git::run(repo.base,
                          {"init", "--bare", "-q", "-b", "main",
                           repo.bare.string()},
                          otter::git::k_local_timeout)
              .ok());
  REQUIRE(otter::git::run(repo.base,
                          {"clone", "-q", repo.bare.string(),
                           repo.first.string()},
                          otter::git::k_local_timeout)
              .ok());
  git_write(repo.first / "a.txt", "base\n");
  commit_all(repo.first, "base");
  REQUIRE(otter::git::run(repo.first, {"push", "-q", "-u", "origin", "main"},
                          otter::git::k_local_timeout)
              .ok());
  REQUIRE(otter::git::run(repo.base,
                          {"clone", "-q", repo.bare.string(),
                           repo.second.string()},
                          otter::git::k_local_timeout)
              .ok());
  // A kernel pull that merges needs a repo-local identity (CI has no global
  // gitconfig); pin autocrlf so merge checkouts are byte-stable.
  for (const auto &work : {repo.first, repo.second}) {
    for (const auto &args :
         std::vector<std::vector<std::string>>{{"config", "user.name", "otter"},
                                               {"config", "user.email", "otter@test"},
                                               {"config", "core.autocrlf", "false"}}) {
      REQUIRE(otter::git::run(work, args, otter::git::k_local_timeout).ok());
    }
  }
  return repo;
}

std::string repo_rev(const std::filesystem::path &root,
                     const std::string &ref) {
  return git_text(root, {"rev-parse", ref});
}

} // namespace

TEST_CASE("git actions: fetch runs on the network lane and emits the hook") {
  const auto repo = make_network_script_repo("otter_ext20_fetch");
  Smart_app fx(repo.first);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OP, TARGET = "", ""
    otter.hook.add("on_git_operation", function(v)
      OP = v.op or ""
      TARGET = v.target or ""
    end)
  )lua");

  const std::string before = repo_rev(repo.first, "refs/remotes/origin/main");
  git_write(repo.second / "b.txt", "second\n");
  commit_all(repo.second, "second");
  REQUIRE(otter::git::run(repo.second, {"push", "-q", "origin", "main"},
                          otter::git::k_local_timeout)
              .ok());
  const std::string tip = git_head_oid(repo.second);
  REQUIRE(tip != before);

  execute_command(fx.app, "git_fetch");
  pump_service_until(
      fx.app, [&] { return view["OP"].get<std::string>() == "fetch"; });
  CHECK(view["TARGET"].get<std::string>().empty());
  CHECK(repo_rev(repo.first, "refs/remotes/origin/main") == tip);
  CHECK(notice_contains(fx.app, "Fetched"));

  // From the Remotes card the selected row names the remote, so the hook
  // target is that remote and the fetch still uses it.
  REQUIRE(fx.app.git_panel_toggle());
  auto *panel = fx.app.git_panel_view();
  REQUIRE(panel != nullptr);
  git_panel_goto(fx.app, panel, "Remotes");
  pump_service_until(fx.app, [&] { return panel->rows().size() == 1; });
  REQUIRE(panel->rows()[0].name == "origin");
  REQUIRE(panel->select_row(0));
  git_write(repo.second / "c.txt", "second again\n");
  commit_all(repo.second, "second again");
  REQUIRE(otter::git::run(repo.second, {"push", "-q", "origin", "main"},
                          otter::git::k_local_timeout)
              .ok());
  const std::string tip2 = git_head_oid(repo.second);
  view.safe_script("OP, TARGET = '', ''");
  execute_command(fx.app, "git_fetch");
  pump_service_until(
      fx.app, [&] { return view["OP"].get<std::string>() == "fetch"; });
  CHECK(view["TARGET"].get<std::string>() == "origin");
  CHECK(repo_rev(repo.first, "refs/remotes/origin/main") == tip2);

  // Hiding the panel keeps the row selection but not the rule: a key press
  // from the editor must use the default remote.
  REQUIRE(fx.app.git_panel_toggle()); // hide (the git panel was focused)
  git_write(repo.second / "d.txt", "third\n");
  commit_all(repo.second, "third");
  REQUIRE(otter::git::run(repo.second, {"push", "-q", "origin", "main"},
                          otter::git::k_local_timeout)
              .ok());
  const std::string tip3 = git_head_oid(repo.second);
  view.safe_script("OP, TARGET = '', ''");
  execute_command(fx.app, "git_fetch");
  pump_service_until(
      fx.app, [&] { return view["OP"].get<std::string>() == "fetch"; });
  CHECK(view["TARGET"].get<std::string>().empty());
  CHECK(repo_rev(repo.first, "refs/remotes/origin/main") == tip3);
}

TEST_CASE("git actions: pull fast-forwards and emits the pull op") {
  const auto repo = make_network_script_repo("otter_ext20_pull");
  Smart_app fx(repo.first);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OP, TARGET = "", ""
    otter.hook.add("on_git_operation", function(v)
      OP = v.op or ""
      TARGET = v.target or ""
    end)
  )lua");

  git_write(repo.second / "a.txt", "pulled\n");
  commit_all(repo.second, "from second");
  REQUIRE(otter::git::run(repo.second, {"push", "-q", "origin", "main"},
                          otter::git::k_local_timeout)
              .ok());
  const std::string tip = git_head_oid(repo.second);

  execute_command(fx.app, "git_pull");
  pump_service_until(
      fx.app, [&] { return view["OP"].get<std::string>() == "pull"; });
  CHECK(view["TARGET"].get<std::string>().empty());
  CHECK(git_head_oid(repo.first) == tip);
  // Compare after folding CRLF: Git for Windows may default to autocrlf=true.
  std::string text = read_bytes(repo.first / "a.txt");
  text.erase(std::remove(text.begin(), text.end(), '\r'), text.end());
  CHECK(text == "pulled\n");
  CHECK(notice_contains(fx.app, "Pulled"));
}

TEST_CASE("git actions: push confirms then updates the bare branch") {
  const auto repo = make_network_script_repo("otter_ext20_push");
  Smart_app fx(repo.first);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OP, TARGET = "", ""
    otter.hook.add("on_git_operation", function(v)
      OP = v.op or ""
      TARGET = v.target or ""
    end)
  )lua");

  git_write(repo.first / "c.txt", "pushed\n");
  commit_all(repo.first, "local");
  const std::string tip = git_head_oid(repo.first);

  execute_command(fx.app, "git_push");
  pump_service_until(fx.app, [&] { return fx.app.popup_count() == 1; });
  CHECK(fx.app.popup_front_title() == "Push the current branch?");
  CHECK(fx.app.popup_action_count() == 2);
  const std::string bare_before =
      repo_rev(repo.bare, "refs/heads/main");

  // The card can sit while the mode changes: the action re-checks read-only
  // and must refuse without spawning.
  view.safe_script(
      "REAL_READ_ONLY = otter.git.read_only; "
      "otter.git.read_only = function() return true end");
  fx.app.popup_run_action(0);
  pump_service_until(
      fx.app, [&] { return notice_contains(fx.app, "Read-only instance"); });
  CHECK(repo_rev(repo.bare, "refs/heads/main") == bare_before);
  CHECK(view["OP"].get<std::string>().empty());
  view.safe_script("otter.git.read_only = REAL_READ_ONLY");

  // Reopen and push for real.
  view.safe_script("OP = ''");
  execute_command(fx.app, "git_push");
  pump_service_until(fx.app, [&] { return fx.app.popup_count() == 1; });
  fx.app.popup_run_action(0);
  pump_service_until(
      fx.app, [&] { return view["OP"].get<std::string>() == "push"; });
  CHECK(view["TARGET"].get<std::string>().empty());
  CHECK(repo_rev(repo.bare, "refs/heads/main") == tip);
  CHECK(notice_contains(fx.app, "Pushed"));

  // A Remotes card pushes to the selected remote: the title and hook target
  // name it, and the bare branch advances again.
  REQUIRE(fx.app.git_panel_toggle());
  auto *panel = fx.app.git_panel_view();
  REQUIRE(panel != nullptr);
  git_panel_goto(fx.app, panel, "Remotes");
  pump_service_until(fx.app, [&] { return panel->rows().size() == 1; });
  REQUIRE(panel->rows()[0].name == "origin");
  REQUIRE(panel->select_row(0));
  git_write(repo.first / "d.txt", "pushed again\n");
  commit_all(repo.first, "local again");
  const std::string tip2 = git_head_oid(repo.first);
  view.safe_script("OP, TARGET = '', ''");
  execute_command(fx.app, "git_push");
  pump_service_until(fx.app, [&] { return fx.app.popup_count() == 1; });
  CHECK(fx.app.popup_front_title() == "Push to origin?");
  fx.app.popup_run_action(0);
  pump_service_until(
      fx.app, [&] { return view["OP"].get<std::string>() == "push"; });
  CHECK(view["TARGET"].get<std::string>() == "origin");
  CHECK(repo_rev(repo.bare, "refs/heads/main") == tip2);
}

TEST_CASE("git actions: a conflicting pull emits the merge conflict hook") {
  const auto repo = make_network_script_repo("otter_ext20_pull_conflict");
  // Diverge: first pushes one edit, second commits a conflicting one.
  git_write(repo.first / "a.txt", "ours\n");
  commit_all(repo.first, "ours");
  REQUIRE(otter::git::run(repo.first, {"push", "-q", "origin", "main"},
                          otter::git::k_local_timeout)
              .ok());
  git_write(repo.second / "a.txt", "theirs\n");
  commit_all(repo.second, "theirs");

  Smart_app fx(repo.second);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    COP, CTARGET, COUT = "", "", ""
    otter.hook.add("on_git_conflict", function(v)
      COP = v.op or ""
      CTARGET = v.target or ""
      COUT = v.out or ""
    end)
  )lua");

  execute_command(fx.app, "git_pull");
  // A pull spawns git and resolves a conflict; under a sanitizer the whole
  // round trip can outlast the default pump budget.
  pump_service_until(
      fx.app, [&] { return view["COP"].get<std::string>() == "pull"; },
      std::chrono::seconds(60));
  CHECK(view["CTARGET"].get<std::string>().empty());
  CHECK(view["COUT"].get<std::string>().find("CONFLICT") != std::string::npos);
  pump_service_until(fx.app, [&] { return unmerged_present(fx.app); },
                     std::chrono::seconds(60));
  pump_service_until(
      fx.app, [&] { return notice_contains(fx.app, "Pull left conflicts"); },
      std::chrono::seconds(60));
  CHECK(notice_contains(fx.app, "Pull left conflicts"));
}

TEST_CASE("git actions: a rebase pull conflict also emits the pull op") {
  const auto repo = make_network_script_repo("otter_ext20_pull_rebase");
  git_write(repo.first / "a.txt", "ours\n");
  commit_all(repo.first, "ours");
  REQUIRE(otter::git::run(repo.first, {"push", "-q", "origin", "main"},
                          otter::git::k_local_timeout)
              .ok());
  git_write(repo.second / "a.txt", "theirs\n");
  commit_all(repo.second, "theirs");
  // Make the integration a rebase: the pull must still report op="pull"
  // (not guess merge) and leave the conflicts visible.
  REQUIRE(otter::git::run(repo.second, {"config", "pull.rebase", "true"},
                          otter::git::k_local_timeout)
              .ok());

  Smart_app fx(repo.second);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    COP, CTARGET, COUT = "", "", ""
    otter.hook.add("on_git_conflict", function(v)
      COP = v.op or ""
      CTARGET = v.target or ""
      COUT = v.out or ""
    end)
  )lua");

  execute_command(fx.app, "git_pull");
  // A pull spawns git and resolves a conflict; under a sanitizer the whole
  // round trip can outlast the default pump budget.
  pump_service_until(
      fx.app, [&] { return view["COP"].get<std::string>() == "pull"; },
      std::chrono::seconds(60));
  CHECK(view["CTARGET"].get<std::string>().empty());
  CHECK(view["COUT"].get<std::string>().find("CONFLICT") != std::string::npos);
  pump_service_until(fx.app, [&] { return unmerged_present(fx.app); },
                     std::chrono::seconds(60));
  pump_service_until(
      fx.app, [&] { return notice_contains(fx.app, "Pull left conflicts"); },
      std::chrono::seconds(60));
}

TEST_CASE("git bindings: network writes forward an explicit remote and drop "
          "misuse") {
  const auto repo = make_network_script_repo("otter_ext20_bindings");
  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", "1");
  const otter::test::Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                              repo.first.string().c_str());
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  pump_service_until(app,
                     [&] { return app.git_cache()->root().has_value(); });
  sol::state_view view(app.script()->lua_state()->raw());

  // Advance the remote, then fetch through the binding's default spelling.
  git_write(repo.second / "b.txt", "second\n");
  commit_all(repo.second, "second");
  REQUIRE(otter::git::run(repo.second, {"push", "-q", "origin", "main"},
                          otter::git::k_local_timeout)
              .ok());
  const std::string remote_tip = git_head_oid(repo.second);
  view.safe_script(
      "F_ID = otter.git.fetch('', function(r) FETCH = r end)");
  CHECK(lua_integer(view, "F_ID") > 0);
  pump_service_until(app,
                     [&] { return lua_type(view, "FETCH") == sol::type::table; });
  CHECK(view["FETCH"]["code"].get<int>() == 0);
  CHECK(repo_rev(repo.first, "refs/remotes/origin/main") == remote_tip);

  // An explicit remote reaches git: only 'origin' can push to the bare. Move
  // the local branch onto the fetched tip first, or the push is a legitimate
  // non-fast-forward rejection.
  REQUIRE(otter::git::run(repo.first,
                          {"merge", "-q", "--ff-only", "origin/main"},
                          otter::git::k_local_timeout)
              .ok());
  git_write(repo.first / "c.txt", "pushed\n");
  commit_all(repo.first, "local");
  const std::string local_tip = git_head_oid(repo.first);
  view.safe_script(
      "P_ID = otter.git.push('origin', function(r) PUSH = r end)");
  CHECK(lua_integer(view, "P_ID") > 0);
  pump_service_until(app,
                     [&] { return lua_type(view, "PUSH") == sol::type::table; });
  CHECK(view["PUSH"]["code"].get<int>() == 0);
  CHECK(repo_rev(repo.bare, "refs/heads/main") == local_tip);

  // Misuse is a warning and 0, with no callback; the repository is untouched.
  view.safe_script(R"lua(
    BAD_REMOTE = otter.git.fetch(7, function() BAD_RAN = true end)
    MISSING_CB = otter.git.fetch("origin")
    NO_ARGS = otter.git.fetch()
    BAD_PUSH = otter.git.push(7, function() BAD_RAN = true end)
    PULL_NO_CB = otter.git.pull()
    PULL_BAD_ARG = otter.git.pull(7)
    PULL_REMOTE = otter.git.pull("origin", function() BAD_RAN = true end)
  )lua");
  CHECK(lua_integer(view, "BAD_REMOTE") == 0);
  CHECK(lua_integer(view, "MISSING_CB") == 0);
  CHECK(lua_integer(view, "NO_ARGS") == 0);
  CHECK(lua_integer(view, "BAD_PUSH") == 0);
  CHECK(lua_integer(view, "PULL_NO_CB") == 0);
  CHECK(lua_integer(view, "PULL_BAD_ARG") == 0);
  CHECK(lua_integer(view, "PULL_REMOTE") == 0);
  for (int i = 0; i < 20; ++i)
    app.service_frame_for_test();
  CHECK(lua_type(view, "BAD_RAN") == sol::type::lua_nil);
  CHECK(repo_rev(repo.bare, "refs/heads/main") == local_tip);

  // With no repository bound the three return 0 and drop the callback.
  {
    const std::string bare_root =
        otter::test::fresh_temp_dir("otter_ext20_no_repo");
    std::error_code ec;
    std::filesystem::create_directories(bare_root, ec);
    REQUIRE_FALSE(ec);
    const otter::test::Scoped_env_var root("OTTER_ROOT", bare_root.c_str());
    otter::app::App none;
    REQUIRE(none.script() != nullptr);
    sol::state_view none_view(none.script()->lua_state()->raw());
    none_view.safe_script(R"lua(
      U_FETCH = otter.git.fetch(function() U_RAN = true end)
      U_PULL = otter.git.pull(function() U_RAN = true end)
      U_PUSH = otter.git.push(function() U_RAN = true end)
    )lua");
    CHECK(lua_integer(none_view, "U_FETCH") == 0);
    CHECK(lua_integer(none_view, "U_PULL") == 0);
    CHECK(lua_integer(none_view, "U_PUSH") == 0);
    for (int i = 0; i < 20; ++i)
      none.service_frame_for_test();
    CHECK(lua_type(none_view, "U_RAN") == sol::type::lua_nil);
  }
}

TEST_CASE("git actions: a read-only instance refuses the tag and remote writes") {
  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  const otter::test::Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  // The workspace writer lock only runs with persistence on.
  const otter::test::Scoped_env_var session_on("OTTER_NO_SESSION", nullptr);
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const otter::test::Scoped_env_var no_res("OTTER_RESOURCE_DIR", nullptr);
  const otter::test::Leader_guard leader("<space>");

  const auto root = make_git_repo("otter_ext1_read_only");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  REQUIRE(otter::git::run(root, {"tag", "v1.0"}, otter::git::k_local_timeout)
              .ok());
  REQUIRE(otter::git::run(root,
                          {"remote", "add", "origin",
                           "https://example.com/r.git"},
                          otter::git::k_local_timeout)
              .ok());

  const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                              root.string().c_str());
  // Another instance's writer lock, at the exact path the App derives.
  const std::string lock_path = otter::history::hashed_key_path(
      otter::platform::data_dir(), "workspaces", root.string(), ".lock");
  std::error_code ec;
  std::filesystem::create_directories(
      std::filesystem::path(lock_path).parent_path(), ec);
  otter::platform::File_lock held;
  REQUIRE(held.try_acquire(lock_path));

  otter::app::App app;
  REQUIRE(app.read_only());
  const auto exe_dir = otter::platform::executable_dir();
  app.script()->loader()->load_all(exe_dir.string());
  auto *loader = app.script()->loader();
  REQUIRE(loader != nullptr);
  pump_service_until(app, [&] {
    return loader->is_loaded("git") && cache_bound_to(app, root);
  });
  pump_service_until(app, [&] {
    return app.git_cache()->get().has_value();
  });

  const std::string tags_before = git_text(root, {"tag", "--list"});
  const std::string remotes_before = git_text(root, {"remote"});
  const std::string branches_before = git_text(root, {"branch", "--list"});
  const std::string head_before = git_head_oid(root);
  REQUIRE(tags_before == "v1.0");
  REQUIRE(remotes_before == "origin");

  // Every write refuses before its prompt or its card, and the repository
  // keeps both lists. The handlers run synchronously, so no wait is needed;
  // the identical-text dedup would otherwise keep a stale entry front-most.
  // The burst budget is five posts per window, so roll the window with the
  // public test seam rather than sleeping when a group would overflow it.
  const auto refused = [&](const char *name) {
    const auto &before = app.notifications().history();
    const std::uint64_t before_id = before.empty() ? 0 : before.front().id;
    const std::size_t before_count = before.empty() ? 0 : before.front().count;
    execute_command(app, name);
    CHECK(app.popup_count() == 0);
    CHECK(app.states().active_name() != "prompt");
    const auto &history = app.notifications().history();
    REQUIRE(!history.empty());
    CHECK(history.front().text == "Read-only instance");
    const bool refreshed = history.front().id != before_id ||
                           history.front().count > before_count;
    CHECK(refreshed);
  };
  // Roll the synthetic clock forward past the one-second burst window; two
  // rolls in a row must not share the same start time.
  auto clock_now = otter::app::Notifications::Clock::now();
  const auto roll_window = [&] {
    clock_now += std::chrono::seconds(2);
    app.notifications().tick(clock_now, false);
  };
  const char *const names[] = {"git_tag_create", "git_tag_delete",
                               "git_remote_add", "git_remote_remove",
                               "git_worktree_add"};
  for (const char *name : names)
    refused(name);

  // The window is full after five refusals; roll it so the branch writes are
  // observed on their own.
  roll_window();
  const char *const branch_writes[] = {"git_branch_create", "git_branch_delete",
                                       "git_branch_rename"};
  for (const char *name : branch_writes)
    refused(name);

  // The window is full after five refusals; roll it so the worktree writes
  // are observed on their own.
  roll_window();
  const char *const worktree_writes[] = {"git_worktree_remove",
                                         "git_worktree_prune",
                                         "git_worktree_move",
                                         "git_worktree_repair"};
  for (const char *name : worktree_writes)
    refused(name);

  // Four posts used; the History writes need a fresh window.
  roll_window();
  const char *const history_writes[] = {"git_revert_commit", "git_revert_abort",
                                        "git_cherry_pick_commit",
                                        "git_cherry_pick_abort",
                                        "git_history_checkout"};
  for (const char *name : history_writes)
    refused(name);

  // The branch abort is one more write; a fresh window keeps it inside the
  // five-post burst budget. The rebase pair shares that window.
  roll_window();
  refused("git_merge_abort");
  refused("git_rebase_branch");
  refused("git_rebase_abort");

  // The network actions refuse before any spawn too (push never reaches its
  // confirmation card because writable() runs first).
  roll_window();
  refused("git_fetch");
  refused("git_pull");
  refused("git_push");

  CHECK(git_text(root, {"tag", "--list"}) == tags_before);
  CHECK(git_text(root, {"remote"}) == remotes_before);
  CHECK(git_text(root, {"branch", "--list"}) == branches_before);
  // No write reached git: HEAD and the worktree stay where they were.
  CHECK(git_head_oid(root) == head_before);
  CHECK(git_text(root, {"status", "--porcelain"}).empty());
}

TEST_CASE("git actions: a rejected tag create reports the failure and emits "
          "no hook") {
  const auto root = make_git_repo("otter_ext1_tag_rejected");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OP = ""
    otter.hook.add("on_git_operation", function(v) OP = v.op or "" end)
    otter.prompt.ask = function(_, cb) cb("-x") end
  )lua");

  // "-x" clears the plugin's empty-name check and dies in the kernel's name
  // validation: the write never runs and the failure surfaces as a notice.
  execute_command(fx.app, "git_tag_create");
  pump_service_until(fx.app, [&] {
    const bool fallback = notice_contains(fx.app, "git tag failed");
    const bool kernel = notice_contains(fx.app, "invalid tag name");
    return fallback || kernel;
  });
  CHECK(view["OP"].get<std::string>().empty());
  const std::string tags = git_text(root, {"tag", "--list"});
  CHECK(tags.find("-x") == std::string::npos);
  CHECK(tags.empty());
}

TEST_CASE("git actions: the remote add prompt cancels cleanly and adds on "
          "submit") {
  const auto root = make_git_repo("otter_ext1_remote_prompt");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");

  Smart_app fx(root);
  // A backend for pump_frame_for_test (the prompt/Enter delivery path draws).
  otter::sdl::push_quit();
  REQUIRE(fx.app.run() == 0);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OP = ""
    otter.hook.add("on_git_operation", function(v) OP = v.op or "" end)
  )lua");

  // Escape on the name prompt: no remote, no hook, the prompt is left.
  execute_command(fx.app, "git_remote_add");
  CHECK(fx.app.states().active_name() == "prompt");
  CHECK(fx.app.prompt_title() == "Remote name");
  otter::sdl::push_key(otter::sdl::Key::escape);
  fx.app.pump_frame_for_test();
  CHECK(fx.app.states().active_name() != "prompt");
  CHECK(git_text(root, {"remote"}).empty());
  CHECK(view["OP"].get<std::string>().empty());

  // Escape on the URL prompt: the second stage leaves no half-built remote.
  execute_command(fx.app, "git_remote_add");
  REQUIRE(fx.app.states().active_name() == "prompt");
  REQUIRE(fx.app.prompt_title() == "Remote name");
  otter::sdl::push_text_input("origin");
  otter::sdl::push_key(otter::sdl::Key::enter);
  fx.app.pump_frame_for_test();
  CHECK(fx.app.prompt_title() == "Remote URL");
  otter::sdl::push_key(otter::sdl::Key::escape);
  fx.app.pump_frame_for_test();
  CHECK(fx.app.states().active_name() != "prompt");
  CHECK(git_text(root, {"remote"}).empty());
  CHECK(view["OP"].get<std::string>().empty());

  // The real two-stage submit adds the remote and emits the hook.
  execute_command(fx.app, "git_remote_add");
  REQUIRE(fx.app.states().active_name() == "prompt");
  REQUIRE(fx.app.prompt_title() == "Remote name");
  otter::sdl::push_text_input("origin");
  otter::sdl::push_key(otter::sdl::Key::enter);
  fx.app.pump_frame_for_test();
  REQUIRE(fx.app.prompt_title() == "Remote URL");
  otter::sdl::push_text_input("https://example.com/r.git");
  otter::sdl::push_key(otter::sdl::Key::enter);
  fx.app.pump_frame_for_test();
  pump_service_until(
      fx.app, [&] { return view["OP"].get<std::string>() == "remote_add"; });
  CHECK(git_text(root, {"remote"}) == "origin");
}

TEST_CASE("git actions: worktree add resolves a relative path beside the repo") {
  const auto root = make_git_repo("otter_ext3_wt_add_rel");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OP, TARGET, INITIAL = "", "", ""
    otter.hook.add("on_git_operation", function(v)
      OP = v.op or ""
      TARGET = v.target or ""
    end)
    ANSWERS, ANSWER_INDEX = {}, 0
    otter.prompt.ask = function(_, cb, opts)
      if opts ~= nil and opts.initial ~= nil then INITIAL = opts.initial end
      ANSWER_INDEX = ANSWER_INDEX + 1
      cb(ANSWERS[ANSWER_INDEX] or "")
    end
  )lua");

  const std::string leaf = "otter_ext3_add_rel_leaf";
  const auto target = root.parent_path() / leaf;
  std::error_code ec;
  std::filesystem::remove_all(target, ec);
  view["LEAF"] = leaf;
  // Path relative, then an empty branch (detached at HEAD).
  view.safe_script("ANSWERS = { LEAF, '' }; ANSWER_INDEX = 0");

  execute_command(fx.app, "git_worktree_add");
  pump_service_until(fx.app, [&] {
    return view["OP"].get<std::string>() == "worktree_add";
  });
  CHECK(view["TARGET"].get<std::string>() == leaf);
  const std::filesystem::path default_leaf =
      root.parent_path() / (root.filename().string() + "-worktrees") /
      root.filename().string();
  CHECK(generic_path_string(
            std::filesystem::path(view["INITIAL"].get<std::string>())) ==
        generic_path_string(default_leaf));
  CHECK(std::filesystem::exists(target / ".git"));
  CHECK(std::filesystem::exists(target / "a.txt"));
  CHECK(git_text(root, {"worktree", "list", "--porcelain"})
            .find(leaf) != std::string::npos);

  // The panel's Worktrees tab lists the main worktree and the new one.
  REQUIRE(fx.app.git_panel_toggle());
  auto *panel = fx.app.git_panel_view();
  REQUIRE(panel != nullptr);
  git_panel_goto(fx.app, panel, "Worktrees");
  pump_service_until(fx.app, [&] { return panel->rows().size() == 2; });
}

TEST_CASE("git actions: accepting the default worktree prefill creates the "
          "leaf and a sibling leaf follows") {
  const auto root = make_git_repo("otter_ext3_wt_add_default");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OP, INITIAL = "", ""
    otter.hook.add("on_git_operation", function(v) OP = v.op or "" end)
    ANSWER_INDEX, ACCEPT_DEFAULT, NEXT_PATH = 0, true, ""
    otter.prompt.ask = function(_, cb, opts)
      if opts ~= nil and opts.initial ~= nil then INITIAL = opts.initial end
      ANSWER_INDEX = ANSWER_INDEX + 1
      if ANSWER_INDEX == 1 then
        cb(ACCEPT_DEFAULT and INITIAL or NEXT_PATH)
      else
        cb("") -- empty branch: detached at HEAD
      end
    end
  )lua");

  const std::filesystem::path container =
      root.parent_path() / (root.filename().string() + "-worktrees");
  const std::filesystem::path default_leaf = container / root.filename();
  std::error_code ec;
  std::filesystem::remove_all(container, ec);

  // Enter on the prefilled leaf: the worktree lands there, and the container
  // itself stays a plain directory rather than becoming a checkout.
  execute_command(fx.app, "git_worktree_add");
  pump_service_until(fx.app, [&] {
    return view["OP"].get<std::string>() == "worktree_add";
  });
  CHECK(std::filesystem::exists(default_leaf / ".git"));
  CHECK_FALSE(std::filesystem::exists(container / ".git"));

  // A second leaf under the same container is accepted: the pre-flight only
  // refuses a path inside an existing worktree, never a sibling.
  const std::filesystem::path second = container / "second-leaf";
  view["SECOND"] = second.generic_string();
  view.safe_script("OP = ''; ACCEPT_DEFAULT = false; NEXT_PATH = SECOND; "
                   "ANSWER_INDEX = 0");
  execute_command(fx.app, "git_worktree_add");
  pump_service_until(fx.app, [&] {
    return view["OP"].get<std::string>() == "worktree_add";
  });
  CHECK(std::filesystem::exists(second / ".git"));
}

TEST_CASE("git actions: worktree add creates a new branch and refuses a "
          "duplicate") {
  const auto root = make_git_repo("otter_ext3_wt_add_branch");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());

  const auto first = root.parent_path() / "otter_ext3_branch_first";
  const auto second = root.parent_path() / "otter_ext3_branch_second";
  std::error_code ec;
  std::filesystem::remove_all(first, ec);
  std::filesystem::remove_all(second, ec);
  view["FIRST"] = first.string();
  view["SECOND"] = second.string();

  view.safe_script(R"lua(
    ADD_ID = otter.git.worktree_add(FIRST, "ext3-topic", function(r) ADD = r end)
  )lua");
  CHECK(lua_integer(view, "ADD_ID") > 0);
  pump_service_until(
      fx.app, [&] { return lua_type(view, "ADD") == sol::type::table; });
  CHECK(view["ADD"]["code"].get<int>() == 0);
  CHECK(std::filesystem::exists(first / ".git"));
  CHECK(git_text(root, {"branch", "--list", "ext3-topic"})
            .find("ext3-topic") != std::string::npos);

  view.safe_script(R"lua(
    DUP_ID = otter.git.worktree_add(SECOND, "ext3-topic", function(r) DUP = r end)
  )lua");
  CHECK(lua_integer(view, "DUP_ID") > 0); // accepted; the pre-flight refuses
  pump_service_until(
      fx.app, [&] { return lua_type(view, "DUP") == sol::type::table; });
  CHECK(view["DUP"]["code"].get<int>() != 0);
  CHECK(view["DUP"]["err"].get<std::string>().find("already checked out") !=
        std::string::npos);
  CHECK_FALSE(std::filesystem::exists(second));
}

TEST_CASE("git actions: worktree add checks out an existing branch and "
          "creates a new one") {
  const auto root = make_git_repo("otter_ext3_wt_add_modes");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  REQUIRE(otter::git::run(root, {"branch", "topic"},
                          otter::git::k_local_timeout)
              .ok());

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OP = ""
    otter.hook.add("on_git_operation", function(v) OP = v.op or "" end)
    ANSWERS, ANSWER_INDEX = {}, 0
    otter.prompt.ask = function(_, cb)
      ANSWER_INDEX = ANSWER_INDEX + 1
      cb(ANSWERS[ANSWER_INDEX] or "")
    end
  )lua");

  const auto existing_target = root.parent_path() / "otter_ext3_existing_leaf";
  const auto new_target = root.parent_path() / "otter_ext3_new_leaf";
  std::error_code ec;
  std::filesystem::remove_all(existing_target, ec);
  std::filesystem::remove_all(new_target, ec);
  view["EXISTING_TARGET"] = existing_target.generic_string();
  view["NEW_TARGET"] = new_target.generic_string();

  // An existing branch is checked out, not re-created.
  view.safe_script(
      "ANSWERS = { EXISTING_TARGET, 'topic' }; ANSWER_INDEX = 0");
  execute_command(fx.app, "git_worktree_add");
  pump_service_until(fx.app, [&] {
    return view["OP"].get<std::string>() == "worktree_add";
  });
  CHECK(std::filesystem::exists(existing_target / ".git"));
  CHECK(git_text(existing_target, {"rev-parse", "--abbrev-ref", "HEAD"}) ==
        "topic");

  // A branch name that does not exist yet is created at HEAD.
  view.safe_script("OP = ''; ANSWERS = { NEW_TARGET, 'wt-fresh' }; "
                   "ANSWER_INDEX = 0");
  execute_command(fx.app, "git_worktree_add");
  pump_service_until(fx.app, [&] {
    return view["OP"].get<std::string>() == "worktree_add";
  });
  CHECK(std::filesystem::exists(new_target / ".git"));
  CHECK(git_text(new_target, {"rev-parse", "--abbrev-ref", "HEAD"}) ==
        "wt-fresh");
  CHECK(git_text(root, {"branch", "--list", "wt-fresh"})
            .find("wt-fresh") != std::string::npos);

  // The panel's Worktrees tab carries the checked-out branch on each row.
  REQUIRE(fx.app.git_panel_toggle());
  auto *panel = fx.app.git_panel_view();
  REQUIRE(panel != nullptr);
  git_panel_goto(fx.app, panel, "Worktrees");
  pump_service_until(fx.app, [&] { return panel->rows().size() == 3; });
  std::size_t topic_row = panel->rows().size();
  std::size_t fresh_row = panel->rows().size();
  for (std::size_t i = 0; i < panel->rows().size(); ++i) {
    if (generic_path_string(std::filesystem::path(panel->rows()[i].id)) ==
        generic_path_string(existing_target))
      topic_row = i;
    if (generic_path_string(std::filesystem::path(panel->rows()[i].id)) ==
        generic_path_string(new_target))
      fresh_row = i;
  }
  REQUIRE(topic_row < panel->rows().size());
  REQUIRE(fresh_row < panel->rows().size());
  CHECK(panel->rows()[topic_row].branch == "topic");
  CHECK(panel->rows()[fresh_row].branch == "wt-fresh");
}

TEST_CASE("git actions: worktree add of a branch checked out elsewhere fails") {
  const auto root = make_git_repo("otter_ext3_wt_add_taken");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  REQUIRE(otter::git::run(root, {"branch", "topic"},
                          otter::git::k_local_timeout)
              .ok());
  const std::filesystem::path linked =
      otter::test::fresh_temp_dir("otter_ext3_add_taken_linked");
  REQUIRE(otter::git::run(root, {"worktree", "add", linked.string(), "topic"},
                          otter::git::k_local_timeout)
              .ok());

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OP = ""
    otter.hook.add("on_git_operation", function(v) OP = v.op or "" end)
    ANSWERS, ANSWER_INDEX = {}, 0
    otter.prompt.ask = function(_, cb)
      ANSWER_INDEX = ANSWER_INDEX + 1
      cb(ANSWERS[ANSWER_INDEX] or "")
    end
  )lua");

  const auto target = root.parent_path() / "otter_ext3_taken_leaf";
  std::error_code ec;
  std::filesystem::remove_all(target, ec);
  view["TARGET"] = target.generic_string();
  // The probe finds the branch, so the kernel's existing-branch pre-flight
  // refuses the duplicate checkout.
  view.safe_script("ANSWERS = { TARGET, 'topic' }; ANSWER_INDEX = 0");
  execute_command(fx.app, "git_worktree_add");
  pump_service_until(
      fx.app, [&] { return error_notice_mentions(fx.app, "already checked out"); });
  CHECK(view["OP"].get<std::string>().empty());
  CHECK_FALSE(std::filesystem::exists(target));
  CHECK(git_text(root, {"worktree", "list", "--porcelain"}).find(
            "otter_ext3_taken_leaf") == std::string::npos);
}

TEST_CASE("git actions: worktree add and remove reject a bad mode and a "
          "non-boolean force") {
  const auto root = make_git_repo("otter_ext3_wt_add_bad_mode");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());

  const auto target = root.parent_path() / "otter_ext3_bad_mode_leaf";
  const auto legacy = root.parent_path() / "otter_ext3_legacy_leaf";
  std::error_code ec;
  std::filesystem::remove_all(target, ec);
  std::filesystem::remove_all(legacy, ec);
  view["TARGET"] = target.generic_string();
  view["LEGACY"] = legacy.generic_string();

  view.safe_script(R"lua(
    BAD_ID = otter.git.worktree_add(TARGET, "topic", "bogus",
                                    function(r) BAD = r end)
    BAD_FORCE = otter.git.worktree_remove(TARGET, "yes",
                                          function(r) BF = r end)
    -- The two-argument spelling stays a detached worktree.
    LEGACY_ID = otter.git.worktree_add(LEGACY, function(r) LEGACY_R = r end)
  )lua");
  CHECK(lua_integer(view, "BAD_ID") == 0);
  CHECK(lua_integer(view, "BAD_FORCE") == 0);
  CHECK(lua_integer(view, "LEGACY_ID") > 0);
  pump_service_until(fx.app, [&] {
    return lua_type(view, "LEGACY_R") == sol::type::table;
  });
  CHECK(view["LEGACY_R"]["code"].get<int>() == 0);
  CHECK(std::filesystem::exists(legacy / ".git"));
  CHECK(git_text(legacy, {"rev-parse", "--abbrev-ref", "HEAD"}) == "HEAD");

  // The rejected calls never registered a callback and never created the
  // target.
  for (int i = 0; i < 20; ++i)
    fx.app.service_frame_for_test();
  CHECK(lua_type(view, "BAD") == sol::type::lua_nil);
  CHECK(lua_type(view, "BF") == sol::type::lua_nil);
  CHECK_FALSE(std::filesystem::exists(target));
}

TEST_CASE("git actions: a dirty worktree remove asks for a second force card") {
  const auto root = make_git_repo("otter_ext3_wt_remove_dirty");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  const std::filesystem::path linked =
      otter::test::fresh_temp_dir("otter_ext3_remove_dirty_linked");
  REQUIRE(otter::git::run(root, {"worktree", "add", linked.string()},
                          otter::git::k_local_timeout)
              .ok());
  git_write(linked / "dirty.txt", "local\n");

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OP, TARGET, HOOKS = "", "", 0
    otter.hook.add("on_git_operation", function(v)
      HOOKS = HOOKS + 1
      OP = v.op or ""
      TARGET = v.target or ""
    end)
  )lua");

  REQUIRE(fx.app.git_panel_toggle());
  auto *panel = fx.app.git_panel_view();
  REQUIRE(panel != nullptr);
  git_panel_goto(fx.app, panel, "Worktrees");
  pump_service_until(fx.app, [&] { return panel->rows().size() == 2; });
  std::size_t index = panel->rows().size();
  for (std::size_t i = 0; i < panel->rows().size(); ++i)
    if (generic_path_string(std::filesystem::path(panel->rows()[i].id)) ==
        generic_path_string(linked))
      index = i;
  REQUIRE(index < panel->rows().size());
  REQUIRE(panel->select_row(index));
  const std::string path_text = panel->rows()[index].id;

  execute_command(fx.app, "git_worktree_remove");
  REQUIRE(fx.app.popup_count() == 1);
  CHECK(fx.app.popup_front_title() == "Remove worktree " + path_text + "?");
  fx.app.popup_run_action(0); // Remove with force = false

  // Only the dirty refusal grows a second card.
  pump_service_until(fx.app, [&] { return fx.app.popup_count() == 1; });
  CHECK(fx.app.popup_front_title() ==
        "Remove worktree " + path_text + " anyway?");
  CHECK(fx.app.popup_action_count() == 2);
  // The force=false refusal produced the card, not an additional error post.
  CHECK_FALSE(any_error_notice(fx.app));
  CHECK(view["HOOKS"].get<int>() == 0);
  fx.app.popup_run_action(0); // Force

  pump_service_until(fx.app, [&] {
    return view["OP"].get<std::string>() == "worktree_remove";
  });
  CHECK(generic_path_string(
            std::filesystem::path(view["TARGET"].get<std::string>())) ==
        generic_path_string(linked));
  // One operation hook and one success notice, no extra error.
  CHECK(view["HOOKS"].get<int>() == 1);
  std::size_t removed_notices = 0;
  for (const auto &message : fx.app.notifications().history())
    if (message.text == "Worktree removed")
      removed_notices += message.count;
  CHECK(removed_notices == 1);
  CHECK_FALSE(any_error_notice(fx.app));
  std::error_code ec;
  CHECK_FALSE(std::filesystem::exists(linked, ec));
}

TEST_CASE("git actions: an unpushed-commit worktree remove forces from the "
          "second card") {
  const auto root = make_git_repo("otter_ext3_wt_remove_unpushed");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  const std::string base_oid = git_head_oid(root);

  const std::filesystem::path linked =
      otter::test::fresh_temp_dir("otter_ext3_remove_unpushed_linked");
  REQUIRE(otter::git::run(root, {"worktree", "add", "-b", "wt-unpushed",
                                 linked.string()},
                          otter::git::k_local_timeout)
              .ok());
  git_write(linked / "local.txt", "work\n");
  commit_all(linked, "local work");
  // A remote-tracking ref one commit behind makes the branch's upstream range
  // non-empty; the clean status keeps the dirty check out of the way. The
  // remote must be configured for git to accept the tracking ref.
  REQUIRE(otter::git::run(root,
                          {"remote", "add", "origin", root.generic_string()},
                          otter::git::k_local_timeout)
              .ok());
  REQUIRE(otter::git::run(root, {"update-ref", "refs/remotes/origin/wt-unpushed",
                                 base_oid},
                          otter::git::k_local_timeout)
              .ok());
  REQUIRE(otter::git::run(linked,
                          {"branch", "--set-upstream-to=origin/wt-unpushed",
                           "wt-unpushed"},
                          otter::git::k_local_timeout)
              .ok());
  CHECK(git_text(linked, {"status", "--porcelain"}).empty());

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OP = ""
    otter.hook.add("on_git_operation", function(v) OP = v.op or "" end)
  )lua");

  REQUIRE(fx.app.git_panel_toggle());
  auto *panel = fx.app.git_panel_view();
  REQUIRE(panel != nullptr);
  git_panel_goto(fx.app, panel, "Worktrees");
  pump_service_until(fx.app, [&] { return panel->rows().size() == 2; });
  std::size_t index = panel->rows().size();
  for (std::size_t i = 0; i < panel->rows().size(); ++i)
    if (generic_path_string(std::filesystem::path(panel->rows()[i].id)) ==
        generic_path_string(linked))
      index = i;
  REQUIRE(index < panel->rows().size());
  REQUIRE(panel->select_row(index));
  const std::string path_text = panel->rows()[index].id;

  execute_command(fx.app, "git_worktree_remove");
  REQUIRE(fx.app.popup_count() == 1);
  fx.app.popup_run_action(0); // Remove with force = false
  pump_service_until(fx.app, [&] { return fx.app.popup_count() == 1; });
  CHECK(fx.app.popup_front_title() ==
        "Remove worktree " + path_text + " anyway?");
  fx.app.popup_run_action(0); // Force
  pump_service_until(
      fx.app, [&] { return view["OP"].get<std::string>() == "worktree_remove"; });
  std::error_code ec;
  CHECK_FALSE(std::filesystem::exists(linked, ec));
}

TEST_CASE("git actions: a locked worktree remove fails without a force card") {
  const auto root = make_git_repo("otter_ext3_wt_remove_locked");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  const std::filesystem::path linked =
      otter::test::fresh_temp_dir("otter_ext3_remove_locked_linked");
  REQUIRE(otter::git::run(root, {"worktree", "add", linked.string()},
                          otter::git::k_local_timeout)
              .ok());
  REQUIRE(otter::git::run(root, {"worktree", "lock", linked.string()},
                          otter::git::k_local_timeout)
              .ok());

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OP = ""
    otter.hook.add("on_git_operation", function(v) OP = v.op or "" end)
  )lua");

  REQUIRE(fx.app.git_panel_toggle());
  auto *panel = fx.app.git_panel_view();
  REQUIRE(panel != nullptr);
  git_panel_goto(fx.app, panel, "Worktrees");
  pump_service_until(fx.app, [&] { return panel->rows().size() == 2; });
  std::size_t index = panel->rows().size();
  for (std::size_t i = 0; i < panel->rows().size(); ++i)
    if (generic_path_string(std::filesystem::path(panel->rows()[i].id)) ==
        generic_path_string(linked))
      index = i;
  REQUIRE(index < panel->rows().size());
  REQUIRE(panel->select_row(index));

  execute_command(fx.app, "git_worktree_remove");
  REQUIRE(fx.app.popup_count() == 1);
  fx.app.popup_run_action(0); // Remove with force = false
  pump_service_until(
      fx.app, [&] { return error_notice_mentions(fx.app, "locked"); });
  // No second card: locked is not a force-required refusal.
  CHECK(fx.app.popup_count() == 0);
  CHECK(view["OP"].get<std::string>().empty());
  CHECK(std::filesystem::exists(linked / ".git"));
}

TEST_CASE("git actions: a prunable worktree remove fails without a force card") {
  const auto root = make_git_repo("otter_ext3_wt_remove_prunable");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  const std::filesystem::path linked =
      otter::test::fresh_temp_dir("otter_ext3_remove_prunable_linked");
  REQUIRE(otter::git::run(root, {"worktree", "add", linked.string()},
                          otter::git::k_local_timeout)
              .ok());
  // Deleting the checkout leaves the admin record (prunable) behind.
  std::error_code ec;
  std::filesystem::remove_all(linked, ec);
  REQUIRE_FALSE(std::filesystem::exists(linked));

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OP = ""
    otter.hook.add("on_git_operation", function(v) OP = v.op or "" end)
  )lua");

  REQUIRE(fx.app.git_panel_toggle());
  auto *panel = fx.app.git_panel_view();
  REQUIRE(panel != nullptr);
  git_panel_goto(fx.app, panel, "Worktrees");
  pump_service_until(fx.app, [&] { return panel->rows().size() == 2; });
  std::size_t index = panel->rows().size();
  for (std::size_t i = 0; i < panel->rows().size(); ++i)
    if (generic_path_string(std::filesystem::path(panel->rows()[i].id)) ==
        generic_path_string(linked))
      index = i;
  REQUIRE(index < panel->rows().size());
  REQUIRE(panel->select_row(index));
  const std::string path_text = panel->rows()[index].id;

  execute_command(fx.app, "git_worktree_remove");
  REQUIRE(fx.app.popup_count() == 1);
  CHECK(fx.app.popup_front_title() == "Remove worktree " + path_text + "?");
  fx.app.popup_run_action(0); // Remove with force = false

  pump_service_until(fx.app,
                     [&] { return error_notice_mentions(fx.app, "prunable"); });
  // No second card: a prunable record is not a force-required refusal.
  CHECK(fx.app.popup_count() == 0);
  CHECK(view["OP"].get<std::string>().empty());
}

TEST_CASE("git actions: worktree add rejects an empty path and a non-string "
          "branch") {
  const auto root = make_git_repo("otter_ext3_wt_add_bad");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    EMPTY_ID = otter.git.worktree_add("", "", function(r) EMPTY = r end)
    NIL_ID = otter.git.worktree_add(nil, "", function(r) NILP = r end)
    NUM_ID = otter.git.worktree_add(42, "", function(r) NUM = r end)
  )lua");
  CHECK(lua_integer(view, "EMPTY_ID") == 0);
  CHECK(lua_integer(view, "NIL_ID") == 0);
  CHECK(lua_integer(view, "NUM_ID") == 0);

  const auto target = root.parent_path() / "otter_ext3_bad_branch";
  std::error_code ec;
  std::filesystem::remove_all(target, ec);
  view["TARGET"] = target.string();
  view.safe_script(R"lua(
    BADBRANCH_ID = otter.git.worktree_add(TARGET, 42, function(r) BB = r end)
  )lua");
  CHECK(lua_integer(view, "BADBRANCH_ID") == 0);

  // Every misuse answered 0 without registering a callback.
  for (int i = 0; i < 20; ++i)
    fx.app.service_frame_for_test();
  CHECK(lua_type(view, "EMPTY") == sol::type::lua_nil);
  CHECK(lua_type(view, "NILP") == sol::type::lua_nil);
  CHECK(lua_type(view, "NUM") == sol::type::lua_nil);
  CHECK(lua_type(view, "BB") == sol::type::lua_nil);
  CHECK_FALSE(std::filesystem::exists(target));
}

TEST_CASE("git actions: worktree add with an empty branch is detached") {
  const auto root = make_git_repo("otter_ext3_wt_detached");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());

  const auto explicit_nil = root.parent_path() / "otter_ext3_detached_nil";
  const auto omitted = root.parent_path() / "otter_ext3_detached_omit";
  std::error_code ec;
  std::filesystem::remove_all(explicit_nil, ec);
  std::filesystem::remove_all(omitted, ec);
  view["NIL_TARGET"] = explicit_nil.string();
  view["OMIT_TARGET"] = omitted.string();

  // nil branch and the two-argument (branch omitted) spelling both detach.
  view.safe_script(R"lua(
    NIL_ID = otter.git.worktree_add(NIL_TARGET, nil, function(r) NILB = r end)
  )lua");
  pump_service_until(
      fx.app, [&] { return lua_type(view, "NILB") == sol::type::table; });
  CHECK(view["NILB"]["code"].get<int>() == 0);
  CHECK(std::filesystem::exists(explicit_nil / ".git"));
  CHECK(git_text(explicit_nil, {"rev-parse", "--abbrev-ref", "HEAD"}) ==
        "HEAD");

  view.safe_script(R"lua(
    OMIT_ID = otter.git.worktree_add(OMIT_TARGET, function(r) OMIT = r end)
  )lua");
  pump_service_until(
      fx.app, [&] { return lua_type(view, "OMIT") == sol::type::table; });
  CHECK(view["OMIT"]["code"].get<int>() == 0);
  CHECK(std::filesystem::exists(omitted / ".git"));
  CHECK(git_text(omitted, {"rev-parse", "--abbrev-ref", "HEAD"}) == "HEAD");
}

TEST_CASE("git actions: worktree add probes the branch and passes the mode") {
  const auto root = make_git_repo("otter_ext3_wt_add_probe_mode");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  REQUIRE(otter::git::run(root, {"branch", "topic"},
                          otter::git::k_local_timeout)
              .ok());

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    ANSWERS, ANSWER_INDEX = {}, 0
    otter.prompt.ask = function(_, cb)
      ANSWER_INDEX = ANSWER_INDEX + 1
      cb(ANSWERS[ANSWER_INDEX] or "")
    end
    -- Capture the mode the plugin passes, without spawning a real add.
    REAL_ADD = otter.git.worktree_add
    SEEN_MODE, SEEN_BRANCH = nil, nil
    otter.git.worktree_add = function(path, branch, mode, cb)
      SEEN_MODE, SEEN_BRANCH = mode, branch
      return 1
    end
  )lua");

  const auto target = root.parent_path() / "otter_ext3_probe_leaf";
  std::error_code ec;
  std::filesystem::remove_all(target, ec);
  view["TARGET"] = target.generic_string();

  // An existing branch: the probe succeeds and "existing" is requested.
  view.safe_script(
      "ANSWERS = { TARGET, 'topic' }; ANSWER_INDEX = 0; SEEN_MODE = nil");
  execute_command(fx.app, "git_worktree_add");
  pump_service_until(fx.app, [&] {
    return lua_type(view, "SEEN_MODE") == sol::type::string;
  });
  CHECK(view["SEEN_MODE"].get<std::string>() == "existing");

  // An unknown branch: the probe fails and "new" is requested.
  view.safe_script("ANSWERS = { TARGET, 'wt-probe-fresh' }; ANSWER_INDEX = 0; "
                   "SEEN_MODE = nil");
  execute_command(fx.app, "git_worktree_add");
  pump_service_until(fx.app, [&] {
    return lua_type(view, "SEEN_MODE") == sol::type::string;
  });
  CHECK(view["SEEN_MODE"].get<std::string>() == "new");

  // An empty branch: no probe, "detached" is requested directly.
  view.safe_script(
      "ANSWERS = { TARGET, '' }; ANSWER_INDEX = 0; SEEN_MODE = nil");
  execute_command(fx.app, "git_worktree_add");
  CHECK(lua_type(view, "SEEN_MODE") == sol::type::string);
  CHECK(view["SEEN_MODE"].get<std::string>() == "detached");
  CHECK(view["SEEN_BRANCH"].get<std::string>().empty());

  // Restore the real binding for the rest of the test.
  view.safe_script("otter.git.worktree_add = REAL_ADD");
}

TEST_CASE("git actions: worktree add retries existing once when -b races") {
  const auto root = make_git_repo("otter_ext3_wt_add_race");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  // The branch exists but is not checked out anywhere, so the kernel's
  // pre-flight passes and git itself refuses `-b` with "already exists".
  REQUIRE(otter::git::run(root, {"branch", "topic"},
                          otter::git::k_local_timeout)
              .ok());

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OP = ""
    otter.hook.add("on_git_operation", function(v) OP = v.op or "" end)
    ANSWERS, ANSWER_INDEX = {}, 0
    otter.prompt.ask = function(_, cb)
      ANSWER_INDEX = ANSWER_INDEX + 1
      cb(ANSWERS[ANSWER_INDEX] or "")
    end
    -- The probe reports the branch absent, so the plugin asks for -b; the
    -- real git then refuses with "already exists" and the plugin must fall
    -- back to an existing-branch checkout exactly once.
    local real_run = otter.git.run_async
    otter.git.run_async = function(args, cb)
      if args[1] == "rev-parse" then
        cb({ code = 1, out = "", err = "", timed_out = false,
             cancelled = false })
        return 1
      end
      return real_run(args, cb)
    end
    local real_add = otter.git.worktree_add
    ADD_CALLS = 0
    otter.git.worktree_add = function(path, branch, mode, cb)
      ADD_CALLS = ADD_CALLS + 1
      return real_add(path, branch, mode, cb)
    end
  )lua");

  const auto target = root.parent_path() / "otter_ext3_race_leaf";
  std::error_code ec;
  std::filesystem::remove_all(target, ec);
  view["TARGET"] = target.generic_string();
  view.safe_script("ANSWERS = { TARGET, 'topic' }; ANSWER_INDEX = 0");
  execute_command(fx.app, "git_worktree_add");
  pump_service_until(fx.app, [&] {
    return view["OP"].get<std::string>() == "worktree_add";
  });
  // Exactly two jobs: the failed -b attempt and the one existing retry.
  CHECK(view["ADD_CALLS"].get<int>() == 2);
  CHECK(std::filesystem::exists(target / ".git"));
  CHECK(git_text(target, {"rev-parse", "--abbrev-ref", "HEAD"}) == "topic");
}

TEST_CASE("git actions: prune drops a stale record and emits the hook") {
  const auto root = make_git_repo("otter_ext3_wt_prune");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OP, TARGET = "", ""
    otter.hook.add("on_git_operation", function(v)
      OP = v.op or ""
      TARGET = v.target or ""
    end)
  )lua");

  const auto linked = root.parent_path() / "otter_ext3_prune_linked";
  std::error_code ec;
  std::filesystem::remove_all(linked, ec);
  REQUIRE(otter::git::run(root, {"worktree", "add", linked.string()},
                          otter::git::k_local_timeout)
              .ok());
  // Deleting the checkout leaves an admin record with a missing directory.
  std::filesystem::remove_all(linked, ec);
  CHECK_FALSE(std::filesystem::exists(linked));

  execute_command(fx.app, "git_worktree_prune");
  pump_service_until(fx.app, [&] { return fx.app.popup_count() == 1; });
  CHECK(fx.app.popup_front_title() == "Prune stale worktree records?");
  fx.app.popup_run_action(0);
  pump_service_until(fx.app, [&] {
    return view["OP"].get<std::string>() == "worktree_prune";
  });
  CHECK(view["TARGET"].get<std::string>().empty());
  CHECK(notice_contains(fx.app, "Prune complete"));

  // The stale record is gone; only the main worktree remains.
  const std::string listed =
      git_text(root, {"worktree", "list", "--porcelain"});
  CHECK(listed.find("otter_ext3_prune_linked") == std::string::npos);
  std::size_t records = 0;
  for (std::size_t at = listed.find("worktree "); at != std::string::npos;
       at = listed.find("worktree ", at + 1))
    ++records;
  CHECK(records == 1);
}

TEST_CASE("git actions: a failed worktree add emits no operation hook") {
  const auto root = make_git_repo("otter_ext3_wt_add_fail");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  // The branch already exists, so `worktree add -b <name>` fails in git
  // rather than in the pre-flight.
  REQUIRE(otter::git::run(root, {"branch", "ext3-taken"},
                          otter::git::k_local_timeout)
              .ok());

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OP, HOOKS = "", 0
    otter.hook.add("on_git_operation", function(v)
      HOOKS = HOOKS + 1
      OP = v.op or ""
    end)
  )lua");

  const auto target = root.parent_path() / "otter_ext3_fail_leaf";
  std::error_code ec;
  std::filesystem::remove_all(target, ec);
  view["TARGET"] = target.generic_string();

  view.safe_script(R"lua(
    FAIL_ID = otter.git.worktree_add(TARGET, "ext3-taken",
                                     function(r) FAILED = r end)
  )lua");
  CHECK(lua_integer(view, "FAIL_ID") > 0);
  pump_service_until(fx.app, [&] {
    return lua_type(view, "FAILED") == sol::type::table;
  });
  CHECK(view["FAILED"]["code"].get<int>() != 0);
  CHECK(view["HOOKS"].get<int>() == 0);
  CHECK(view["OP"].get<std::string>().empty());
  CHECK_FALSE(std::filesystem::exists(target));
}

TEST_CASE("git actions: cancelling worktree prune leaves the records and "
          "emits no hook") {
  const auto root = make_git_repo("otter_ext3_wt_prune_cancel");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OP = ""
    otter.hook.add("on_git_operation", function(v) OP = v.op or "" end)
  )lua");

  const auto linked = root.parent_path() / "otter_ext3_prune_cancel_linked";
  std::error_code ec;
  std::filesystem::remove_all(linked, ec);
  REQUIRE(otter::git::run(root, {"worktree", "add", linked.string()},
                          otter::git::k_local_timeout)
              .ok());
  // Deleting the checkout leaves the admin record for prune to find.
  std::filesystem::remove_all(linked, ec);
  const std::string before = git_text(root, {"worktree", "list", "--porcelain"});

  execute_command(fx.app, "git_worktree_prune");
  pump_service_until(fx.app, [&] { return fx.app.popup_count() == 1; });
  REQUIRE(fx.app.popup_front_title() == "Prune stale worktree records?");
  fx.app.popup_run_action(1); // Cancel: no job runs.
  fx.app.service_frame_for_test();

  CHECK(view["OP"].get<std::string>().empty());
  CHECK_FALSE(notice_contains(fx.app, "Prune complete"));
  CHECK(git_text(root, {"worktree", "list", "--porcelain"}) == before);
}

TEST_CASE("git actions: a '~' worktree path is refused, not expanded") {
  const auto root = make_git_repo("otter_ext3_wt_tilde");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OP = ""
    otter.hook.add("on_git_operation", function(v) OP = v.op or "" end)
    ANSWERS, ANSWER_INDEX = {}, 0
    otter.prompt.ask = function(_, cb)
      ANSWER_INDEX = ANSWER_INDEX + 1
      cb(ANSWERS[ANSWER_INDEX] or "")
    end
  )lua");

  // A literal "~" directory under the repository's parent: the bent path
  // would land there if it were resolved instead of refused.
  const std::filesystem::path literal = root.parent_path() / "~";
  std::error_code ec;
  std::filesystem::remove_all(literal, ec);

  view.safe_script("ANSWERS = { '~/otter_ext3_tilde_leaf' }; ANSWER_INDEX = 0");
  execute_command(fx.app, "git_worktree_add");
  CHECK(view["OP"].get<std::string>().empty());
  CHECK(notice_contains(fx.app, "not expanded"));
  CHECK_FALSE(std::filesystem::exists(literal));

  // The binding refuses a direct call too: id 0, no callback.
  view.safe_script(R"lua(
    TILDE_ID = otter.git.worktree_add("~/otter_ext3_tilde_direct", "",
                                      function(r) TILDE = r end)
  )lua");
  CHECK(lua_integer(view, "TILDE_ID") == 0);
  for (int i = 0; i < 20; ++i)
    fx.app.service_frame_for_test();
  CHECK(lua_type(view, "TILDE") == sol::type::lua_nil);
  CHECK_FALSE(std::filesystem::exists(literal));
}

TEST_CASE("git actions: cancelled worktree add prompts leave no directory") {
  const auto root = make_git_repo("otter_ext3_wt_cancel");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OP = ""
    otter.hook.add("on_git_operation", function(v) OP = v.op or "" end)
    ANSWERS, ANSWER_INDEX, CANCEL_AT = {}, 0, 0
    otter.prompt.ask = function(_, cb)
      ANSWER_INDEX = ANSWER_INDEX + 1
      if ANSWER_INDEX == CANCEL_AT then return end -- Esc: no on_submit
      cb(ANSWERS[ANSWER_INDEX] or "")
    end
  )lua");

  const std::string leaf = "otter_ext3_cancel_leaf";
  const auto target = root.parent_path() / leaf;
  std::error_code ec;
  std::filesystem::remove_all(target, ec);
  view["LEAF"] = leaf;

  // Esc on the path prompt: no job, no directory.
  view.safe_script("ANSWERS = { LEAF }; ANSWER_INDEX = 0; CANCEL_AT = 1");
  execute_command(fx.app, "git_worktree_add");
  for (int i = 0; i < 20; ++i)
    fx.app.service_frame_for_test();
  CHECK(view["OP"].get<std::string>().empty());
  CHECK_FALSE(std::filesystem::exists(target));

  // An empty path is refused with a notice, before the branch prompt.
  view.safe_script("ANSWERS = { '' }; ANSWER_INDEX = 0; CANCEL_AT = 0");
  execute_command(fx.app, "git_worktree_add");
  CHECK(notice_contains(fx.app, "A worktree path is required"));
  CHECK_FALSE(std::filesystem::exists(target));

  // Esc on the branch prompt: the path was typed but nothing runs.
  view.safe_script("ANSWERS = { LEAF }; ANSWER_INDEX = 0; CANCEL_AT = 2");
  execute_command(fx.app, "git_worktree_add");
  for (int i = 0; i < 20; ++i)
    fx.app.service_frame_for_test();
  CHECK(view["OP"].get<std::string>().empty());
  CHECK_FALSE(std::filesystem::exists(target));
}

TEST_CASE("git actions: worktree move and repair rewrite the record") {
  const auto root = make_git_repo("otter_ext9_wt_move_repair");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  REQUIRE(otter::git::run(root, {"branch", "topic"},
                          otter::git::k_local_timeout)
              .ok());

  const std::filesystem::path linked =
      otter::test::fresh_temp_dir("otter_ext9_wt_linked");
  std::error_code ec;
  const std::filesystem::path moved_path{linked.string() + "-moved"};
  const std::filesystem::path renamed_path{linked.string() + "-renamed"};
  std::filesystem::remove_all(moved_path, ec);
  std::filesystem::remove_all(renamed_path, ec);
  REQUIRE(otter::git::run(root, {"worktree", "add", linked.string(), "topic"},
                          otter::git::k_local_timeout)
              .ok());
  REQUIRE(std::filesystem::exists(linked / ".git"));

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OP, TARGET, INITIAL = "", "", ""
    otter.hook.add("on_git_operation", function(v)
      OP = v.op or ""
      TARGET = v.target or ""
    end)
    ANSWERS, ANSWER_INDEX, CANCEL_AT = {}, 0, 0
    otter.prompt.ask = function(_, cb, opts)
      if opts ~= nil and opts.initial ~= nil then INITIAL = opts.initial end
      ANSWER_INDEX = ANSWER_INDEX + 1
      if ANSWER_INDEX == CANCEL_AT then return end -- Esc: no on_submit
      cb(ANSWERS[ANSWER_INDEX] or "")
    end
  )lua");

  REQUIRE(fx.app.git_panel_toggle());
  auto *panel = fx.app.git_panel_view();
  REQUIRE(panel != nullptr);
  git_panel_goto(fx.app, panel, "Worktrees");
  pump_service_until(fx.app, [&] { return panel->rows().size() == 2; });

  const auto select_row = [&](const std::filesystem::path &path) {
    for (std::size_t i = 0; i < panel->rows().size(); ++i)
      if (generic_path_string(panel->rows()[i].id) ==
          generic_path_string(path)) {
        REQUIRE(panel->select_row(i));
        return true;
      }
    return false;
  };
  const auto row_present = [&](const std::filesystem::path &path) {
    for (const auto &row : panel->rows())
      if (generic_path_string(row.id) == generic_path_string(path))
        return true;
    return false;
  };

  REQUIRE(select_row(linked));

  // Move: the prompt prefills "<from>-moved", the answer accepts it, and the
  // panel's list follows the directory.
  view.safe_script(R"lua(
    SEL = otter.git.panel_selection()
    MOVE_TO = SEL.path .. "-moved"
    ANSWERS = { MOVE_TO }; ANSWER_INDEX = 0; CANCEL_AT = 0
  )lua");
  execute_command(fx.app, "git_worktree_move");
  pump_service_until(fx.app, [&] {
    return view["OP"].get<std::string>() == "worktree_move";
  });
  CHECK(generic_path_string(
            std::filesystem::path(view["INITIAL"].get<std::string>())) ==
        generic_path_string(moved_path));
  CHECK(generic_path_string(
            std::filesystem::path(view["TARGET"].get<std::string>())) ==
        generic_path_string(moved_path));
  CHECK(notice_contains(fx.app, "Worktree moved"));
  CHECK(std::filesystem::exists(moved_path / ".git"));
  CHECK_FALSE(std::filesystem::exists(linked));
  pump_service_until(fx.app, [&] { return row_present(moved_path); });
  CHECK_FALSE(row_present(linked));

  // The current worktree is refused before the prompt.
  std::size_t current_index = panel->rows().size();
  for (std::size_t i = 0; i < panel->rows().size(); ++i)
    if (panel->rows()[i].current)
      current_index = i;
  REQUIRE(current_index < panel->rows().size());
  REQUIRE(panel->select_row(current_index));
  view.safe_script("OP, TARGET = '', ''");
  execute_command(fx.app, "git_worktree_move");
  CHECK(fx.app.states().active_name() != "prompt");
  CHECK(notice_contains(fx.app, "Cannot move the current worktree"));
  CHECK(view["OP"].get<std::string>().empty());

  // A manual rename leaves the admin record pointing at the old path. The
  // unchanged default, an empty path and Esc change nothing; the new path
  // repairs the record.
  std::filesystem::rename(moved_path, renamed_path);
  REQUIRE(select_row(moved_path)); // the record still names the old path

  view.safe_script(R"lua(
    SEL = otter.git.panel_selection()
    ANSWERS = { SEL.path }; ANSWER_INDEX = 0; CANCEL_AT = 0
  )lua");
  view.safe_script("OP, TARGET = '', ''");

  // A trailing separator is the same path after normalization. Checked
  // before the plain default so the refusal is the only new notice.
  view.safe_script(R"lua(
    SLASH_ANSWER = SEL.path .. "/"
    ANSWERS = { SLASH_ANSWER }; ANSWER_INDEX = 0; CANCEL_AT = 0
  )lua");
  REQUIRE(lua_type(view, "SLASH_ANSWER") == sol::type::string);
  execute_command(fx.app, "git_worktree_repair");
  CHECK(notice_contains(fx.app, "Enter the new path after the manual move"));
  CHECK(view["OP"].get<std::string>().empty());

  view.safe_script("ANSWERS = { SEL.path }; ANSWER_INDEX = 0; CANCEL_AT = 0");
  execute_command(fx.app, "git_worktree_repair");
  CHECK(notice_contains(fx.app, "Enter the new path after the manual move"));
  CHECK(view["OP"].get<std::string>().empty());
  CHECK(fx.app.states().active_name() != "prompt");

  view.safe_script("ANSWERS = { '' }; ANSWER_INDEX = 0; CANCEL_AT = 0");
  execute_command(fx.app, "git_worktree_repair");
  CHECK(notice_contains(fx.app, "A worktree path is required"));
  CHECK(view["OP"].get<std::string>().empty());

  view.safe_script("ANSWER_INDEX = 0; CANCEL_AT = 1");
  execute_command(fx.app, "git_worktree_repair");
  for (int i = 0; i < 20; ++i)
    fx.app.service_frame_for_test();
  CHECK(view["OP"].get<std::string>().empty());

  // The centre's burst limiter keeps five posts per second; the extra
  // refusal above reaches that budget, so advance the window or the success
  // line would be collapsed out of history.
  fx.app.notifications().tick(std::chrono::steady_clock::now() +
                                  std::chrono::seconds(2),
                              false);

  // None of the refused runs reconnected the record: it still names the old
  // path (prunable) rather than the renamed directory.
  CHECK(git_text(root, {"worktree", "list", "--porcelain"})
            .find(generic_path_string(moved_path)) != std::string::npos);
  CHECK_FALSE(row_present(renamed_path));

  view["RENAMED"] = renamed_path.string();
  view.safe_script("ANSWERS = { RENAMED }; ANSWER_INDEX = 0; CANCEL_AT = 0");
  execute_command(fx.app, "git_worktree_repair");
  pump_service_until(fx.app, [&] {
    return view["OP"].get<std::string>() == "worktree_repair";
  });
  CHECK(generic_path_string(
            std::filesystem::path(view["TARGET"].get<std::string>())) ==
        generic_path_string(renamed_path));
  CHECK(notice_contains(fx.app, "Worktree repaired"));
  pump_service_until(fx.app, [&] { return row_present(renamed_path); });
  CHECK_FALSE(row_present(moved_path));
}

TEST_CASE("git actions: worktree move and repair reject misuse at the typed "
          "seam") {
  const auto root = make_git_repo("otter_ext9_wt_move_bad");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  REQUIRE(otter::git::run(root, {"branch", "topic"},
                          otter::git::k_local_timeout)
              .ok());

  const std::filesystem::path linked =
      otter::test::fresh_temp_dir("otter_ext9_wt_bad_linked");
  const std::filesystem::path moved{linked.string() + "-moved"};
  std::error_code ec;
  std::filesystem::remove_all(moved, ec);
  REQUIRE(otter::git::run(root, {"worktree", "add", linked.string(), "topic"},
                          otter::git::k_local_timeout)
              .ok());

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view["LINKED"] = linked.string();
  view["MOVED"] = moved.string();
  view["WS"] = fx.app.workspace_root_string();
  view.safe_script(R"lua(
    NIL_FROM = otter.git.worktree_move(nil, MOVED, function(r) M1 = r end)
    EMPTY_FROM = otter.git.worktree_move("", MOVED, function(r) M2 = r end)
    NUM_FROM = otter.git.worktree_move(42, MOVED, function(r) M3 = r end)
    TILDE_FROM = otter.git.worktree_move("~/x", MOVED, function(r) M4 = r end)
    EMPTY_REP = otter.git.worktree_repair("", function(r) R1 = r end)
    NUM_REP = otter.git.worktree_repair(42, function(r) R2 = r end)
    ROOT_MOVE = otter.git.worktree_move(WS, MOVED, function(r) M5 = r end)
  )lua");
  CHECK(lua_integer(view, "NIL_FROM") == 0);
  CHECK(lua_integer(view, "EMPTY_FROM") == 0);
  CHECK(lua_integer(view, "NUM_FROM") == 0);
  CHECK(lua_integer(view, "TILDE_FROM") == 0);
  CHECK(lua_integer(view, "EMPTY_REP") == 0);
  CHECK(lua_integer(view, "NUM_REP") == 0);
  // The current workspace is refused by the binding (git allows a clean
  // linked worktree move but not the current one).
  CHECK(lua_integer(view, "ROOT_MOVE") == 0);

  // Every misuse answered 0 without registering a callback and without
  // touching the worktrees.
  for (int i = 0; i < 20; ++i)
    fx.app.service_frame_for_test();
  CHECK(lua_type(view, "M1") == sol::type::lua_nil);
  CHECK(lua_type(view, "M2") == sol::type::lua_nil);
  CHECK(lua_type(view, "M3") == sol::type::lua_nil);
  CHECK(lua_type(view, "M4") == sol::type::lua_nil);
  CHECK(lua_type(view, "M5") == sol::type::lua_nil);
  CHECK(lua_type(view, "R1") == sol::type::lua_nil);
  CHECK(lua_type(view, "R2") == sol::type::lua_nil);
  CHECK_FALSE(std::filesystem::exists(moved));
  CHECK(std::filesystem::exists(root / ".git"));
  CHECK(std::filesystem::exists(linked / ".git"));

  // A relative destination resolves against the repository root's parent.
  const auto relative_target = root.parent_path() / "otter_ext9_wt_rel_to";
  std::filesystem::remove_all(relative_target, ec);
  view.safe_script(R"lua(
    REL_ID = otter.git.worktree_move(LINKED, "otter_ext9_wt_rel_to",
                                     function(r) REL = r end)
  )lua");
  CHECK(lua_integer(view, "REL_ID") > 0);
  pump_service_until(fx.app,
                     [&] { return lua_type(view, "REL") == sol::type::table; });
  CHECK(view["REL"]["code"].get<int>() == 0);
  CHECK(std::filesystem::exists(relative_target / ".git"));
  CHECK_FALSE(std::filesystem::exists(linked));
}

TEST_CASE("git actions: worktree move and repair reject a relative path "
          "without a bound root") {
  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", "1");
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", "1");
  const otter::test::Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const std::string dir = otter::test::fresh_temp_dir("otter_ext9_wt_unbound");
  std::filesystem::create_directories(dir);
  const otter::test::Scoped_env_var workspace("OTTER_ROOT", dir.c_str());
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  REQUIRE(app.git_cache() == nullptr);

  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    REL_ID = otter.git.worktree_move("relative-leaf", "relative-moved",
                                     function(r) REL = r end)
    REP_ID = otter.git.worktree_repair("relative-renamed",
                                       function(r) REP = r end)
  )lua");
  CHECK(lua_integer(view, "REL_ID") == 0);
  CHECK(lua_integer(view, "REP_ID") == 0);
  for (int i = 0; i < 20; ++i)
    app.service_frame_for_test();
  CHECK(lua_type(view, "REL") == sol::type::lua_nil);
  CHECK(lua_type(view, "REP") == sol::type::lua_nil);
}

TEST_CASE("git smart: a clean merge merges the selected branch") {
  const auto root = make_git_repo("otter_l3_merge_clean");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  REQUIRE(otter::git::run(root, {"checkout", "-q", "-b", "feature"},
                          otter::git::k_local_timeout)
              .ok());
  git_write(root / "b.txt", "feature\n");
  commit_all(root, "feature work");
  const std::string feature_oid =
      git_text(root, {"rev-parse", "refs/heads/feature"});
  REQUIRE(otter::git::run(root, {"checkout", "-q", "main"},
                          otter::git::k_local_timeout)
              .ok());

  Smart_app fx(root);
  auto *panel = open_branches(fx.app, 2);
  select_branch_row(panel, "feature");
  execute_command(fx.app, "git_merge_branch");
  pump_service_until(fx.app,
                     [&] { return notice_contains(fx.app, "Merged feature"); });
  CHECK(git_text(root, {"rev-parse", "HEAD"}) == feature_oid);
  CHECK(read_bytes(root / "b.txt") == "feature\n");
  CHECK(stash_empty(root));
}

TEST_CASE("git smart: a plain merge conflict is noticed without a stash") {
  const auto root = make_git_repo("otter_l3_merge_conflict");
  force_branch_main(root);
  git_write(root / "a.txt", "one\ntwo\n");
  commit_all(root, "base");
  REQUIRE(otter::git::run(root, {"checkout", "-q", "-b", "feature"},
                          otter::git::k_local_timeout)
              .ok());
  git_write(root / "a.txt", "one\nfeature\n");
  commit_all(root, "feature edit");
  REQUIRE(otter::git::run(root, {"checkout", "-q", "main"},
                          otter::git::k_local_timeout)
              .ok());
  git_write(root / "a.txt", "one\nmain\n");
  commit_all(root, "main edit");

  Smart_app fx(root);
  auto *panel = open_branches(fx.app, 2);
  select_branch_row(panel, "feature");
  execute_command(fx.app, "git_merge_branch");
  // The PLAIN conflict text: the stashed branch appends the
  // "your local changes stay stashed" clause, so an exact match pins which
  // branch of the state machine ran.
  pump_service_until(fx.app, [&] {
    const auto &history = fx.app.notifications().history();
    return !history.empty() &&
           history.front().text == "Merge conflicts — resolve them, then "
                                   "Commit to finish; or use Branches → "
                                   "Abort merge to discard the merge.";
  });
  pump_service_until(fx.app, [&] { return unmerged_present(fx.app); });
  CHECK(stash_empty(root));
  CHECK_FALSE(fx.app.editor().read_only());
}

TEST_CASE("git smart: an overlap confirms, stashes, checks out and restores") {
  const auto root = make_git_repo("otter_l3_checkout_stash");
  force_branch_main(root);
  git_write(root / "a.txt", "l1\nl2\nl3\nl4\nl5\nl6\nl7\n");
  commit_all(root, "base");
  REQUIRE(otter::git::run(root, {"checkout", "-q", "-b", "feature"},
                          otter::git::k_local_timeout)
              .ok());
  git_write(root / "a.txt", "l1\nl2\nl3\nl4\nl5\nl6\nfeature\n");
  commit_all(root, "feature edit");
  REQUIRE(otter::git::run(root, {"checkout", "-q", "main"},
                          otter::git::k_local_timeout)
              .ok());
  // A local edit on line 1 overlaps the target's touched path but not its
  // hunk (line 7), so the pop applies cleanly after the checkout.
  git_write(root / "a.txt", "local\nl2\nl3\nl4\nl5\nl6\nl7\n");

  Smart_app fx(root);
  REQUIRE(fx.app.load_file((root / "a.txt").string()));
  REQUIRE(fx.app.editor().on_text_input("X"));
  auto *panel = open_branches(fx.app, 2);
  select_branch_row(panel, "feature");
  execute_command(fx.app, "git_checkout_branch");

  pump_service_until(fx.app, [&] { return !fx.app.popup_action_labels().empty(); });
  const std::vector<std::string> labels = fx.app.popup_action_labels();
  REQUIRE(labels.size() == 2);
  CHECK(labels[0] == "Stash & check out");
  CHECK(labels[1] == "Cancel");
  fx.app.popup_run_action(0);

  pump_service_until(fx.app,
                     [&] { return checked_out_branch(root) == "feature"; });
  pump_service_until(
      fx.app,
      [&] { return notice_contains(fx.app, "(local changes restored)"); });
  CHECK(read_bytes(root / "a.txt") == "Xlocal\nl2\nl3\nl4\nl5\nl6\nfeature\n");
  CHECK(stash_empty(root));
  CHECK_FALSE(fx.app.editor().read_only());
  CHECK_FALSE(fx.app.document_read_only(fx.app.document()));
}

TEST_CASE("git smart: a pre-existing stash survives the smart flow") {
  const auto root = make_git_repo("otter_l3_checkout_user_stash");
  force_branch_main(root);
  git_write(root / "a.txt", "l1\nl2\nl3\nl4\nl5\nl6\nl7\n");
  commit_all(root, "base");
  REQUIRE(otter::git::run(root, {"checkout", "-q", "-b", "feature"},
                          otter::git::k_local_timeout)
              .ok());
  git_write(root / "a.txt", "l1\nl2\nl3\nl4\nl5\nl6\nfeature\n");
  commit_all(root, "feature edit");
  REQUIRE(otter::git::run(root, {"checkout", "-q", "main"},
                          otter::git::k_local_timeout)
              .ok());
  // The user's own stash (an unrelated file) is the only entry beforehand.
  git_write(root / "b.txt", "user\n");
  REQUIRE(otter::git::run(root, {"stash", "push", "-u", "-m", "keep me"},
                          otter::git::k_local_timeout)
              .ok());
  // A fresh, non-overlapping local change trips the probe.
  git_write(root / "a.txt", "local\nl2\nl3\nl4\nl5\nl6\nl7\n");

  Smart_app fx(root);
  auto *panel = open_branches(fx.app, 2);
  select_branch_row(panel, "feature");
  execute_command(fx.app, "git_checkout_branch");
  pump_service_until(fx.app, [&] { return fx.app.popup_action_count() == 2; });
  fx.app.popup_run_action(0);

  pump_service_until(fx.app,
                     [&] { return checked_out_branch(root) == "feature"; });
  pump_service_until(
      fx.app,
      [&] { return notice_contains(fx.app, "(local changes restored)"); });
  CHECK(read_bytes(root / "a.txt") == "local\nl2\nl3\nl4\nl5\nl6\nfeature\n");
  // Only the flow's own entry was popped: the user's stash is untouched.
  const std::string list = git_text(root, {"stash", "list", "--format=%gs"});
  CHECK(list.find("keep me") != std::string::npos);
  CHECK(list.find("otter-smart-checkout") == std::string::npos);
}

TEST_CASE("git smart: an overlapping hunk leaves the stash and conflicts") {
  const auto root = make_git_repo("otter_l3_checkout_pop_conflict");
  force_branch_main(root);
  git_write(root / "a.txt", "one\ntwo\n");
  commit_all(root, "base");
  REQUIRE(otter::git::run(root, {"checkout", "-q", "-b", "feature"},
                          otter::git::k_local_timeout)
              .ok());
  git_write(root / "a.txt", "one\nfeature\n");
  commit_all(root, "feature edit");
  REQUIRE(otter::git::run(root, {"checkout", "-q", "main"},
                          otter::git::k_local_timeout)
              .ok());
  // The same line the target changes: the pop cannot merge it.
  git_write(root / "a.txt", "one\nlocal\n");

  Smart_app fx(root);
  auto *panel = open_branches(fx.app, 2);
  select_branch_row(panel, "feature");
  execute_command(fx.app, "git_checkout_branch");
  pump_service_until(fx.app, [&] { return fx.app.popup_action_count() == 2; });
  fx.app.popup_run_action(0);

  pump_service_until(
      fx.app,
      [&] { return notice_contains(fx.app, "local changes left conflicts"); });
  pump_service_until(fx.app, [&] { return unmerged_present(fx.app); });
  CHECK_FALSE(stash_empty(root));
  CHECK_FALSE(fx.app.editor().read_only());
}

TEST_CASE("git smart: a failing checkout pops the stash back") {
  const auto root = make_git_repo("otter_l3_checkout_fails");
  force_branch_main(root);
  git_write(root / "a.txt", "one\ntwo\n");
  commit_all(root, "base");
  REQUIRE(otter::git::run(root, {"checkout", "-q", "-b", "feature"},
                          otter::git::k_local_timeout)
              .ok());
  git_write(root / "a.txt", "one\nfeature\n");
  commit_all(root, "feature edit");
  REQUIRE(otter::git::run(root, {"checkout", "-q", "main"},
                          otter::git::k_local_timeout)
              .ok());
  git_write(root / "a.txt", "local\ntwo\n");

  Smart_app fx(root);
  REQUIRE(fx.app.load_file((root / "a.txt").string()));
  REQUIRE(fx.app.editor().on_text_input("X"));
  auto *panel = open_branches(fx.app, 2);
  select_branch_row(panel, "feature");
  execute_command(fx.app, "git_checkout_branch");
  pump_service_until(fx.app, [&] { return fx.app.popup_action_count() == 2; });

  // The branch vanishes between the probe and the confirmation.
  REQUIRE(otter::git::run(root, {"branch", "-D", "feature"},
                          otter::git::k_local_timeout)
              .ok());
  fx.app.popup_run_action(0);

  pump_service_until(fx.app,
                     [&] { return notice_contains(fx.app, "did not match"); });
  CHECK(checked_out_branch(root) == "main");
  CHECK(read_bytes(root / "a.txt") == "Xlocal\ntwo\n");
  CHECK(stash_empty(root));
  CHECK_FALSE(fx.app.editor().read_only());
}

TEST_CASE("git smart: a branch checked out elsewhere offers a workspace "
          "switch") {
  const auto root = make_git_repo("otter_l3_worktree_elsewhere");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  REQUIRE(otter::git::run(root, {"branch", "feature"},
                          otter::git::k_local_timeout)
              .ok());
  const std::filesystem::path linked =
      otter::test::fresh_temp_dir("otter_l3_worktree_linked");
  std::error_code ec;
  std::filesystem::remove_all(linked, ec);
  REQUIRE(otter::git::run(root, {"worktree", "add", linked.string(), "feature"},
                          otter::git::k_local_timeout)
              .ok());

  Smart_app fx(root);
  auto *panel = open_branches(fx.app, 2);
  select_branch_row(panel, "feature");
  execute_command(fx.app, "git_checkout_branch");

  pump_service_until(fx.app, [&] { return fx.app.popup_action_count() == 2; });
  const std::vector<std::string> labels = fx.app.popup_action_labels();
  REQUIRE(labels.size() == 2);
  CHECK(labels[0] == "Switch workspace");
  CHECK(labels[1] == "Cancel");
  CHECK(checked_out_branch(root) == "main"); // never force-checked out here

  fx.app.popup_run_action(0);
  pump_service_until(fx.app, [&] {
    return otter::git::canonical_worktree_path(fx.app.workspace_root()) ==
           otter::git::canonical_worktree_path(linked);
  });
  CHECK(notice_contains(fx.app, "Workspace: "));
}

TEST_CASE("git smart: a read-only instance refuses the merge before any card") {
  const auto root = make_git_repo("otter_l3_merge_readonly");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  REQUIRE(otter::git::run(root, {"branch", "feature"},
                          otter::git::k_local_timeout)
              .ok());

  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  const otter::test::Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  const otter::test::Scoped_env_var session_on("OTTER_NO_SESSION", nullptr);
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const otter::test::Scoped_env_var no_res("OTTER_RESOURCE_DIR", nullptr);
  const otter::test::Leader_guard leader("<space>");
  const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                              root.string().c_str());
  const std::string lock_path = otter::history::hashed_key_path(
      otter::platform::data_dir(), "workspaces", root.string(), ".lock");
  std::error_code ec;
  std::filesystem::create_directories(
      std::filesystem::path(lock_path).parent_path(), ec);
  otter::platform::File_lock held;
  REQUIRE(held.try_acquire(lock_path));

  otter::app::App app;
  REQUIRE(app.read_only());
  const auto exe_dir = otter::platform::executable_dir();
  app.script()->loader()->load_all(exe_dir.string());
  auto *loader = app.script()->loader();
  REQUIRE(loader != nullptr);
  pump_service_until(app, [&] {
    return loader->is_loaded("git") && cache_bound_to(app, root);
  });
  pump_service_until(app,
                     [&] { return app.git_cache()->get().has_value(); });
  auto *panel = open_branches(app, 2);
  select_branch_row(panel, "feature");
  execute_command(app, "git_merge_branch");
  pump_service_until(
      app, [&] { return notice_contains(app, "Read-only instance"); });
  CHECK(app.popup_count() == 0);
  CHECK(checked_out_branch(root) == "main");
}

TEST_CASE("git smart: save_all_dirty saves file tabs, skips untitled, reports "
          "a failure") {
  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", "1");
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", "1");
  const otter::test::Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  const otter::test::Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const std::filesystem::path root =
      otter::test::fresh_temp_dir("otter_l3_save_all");
  std::filesystem::create_directories(root / "sub");
  {
    std::ofstream out(root / "one.txt", std::ios::binary);
    out << "one\n";
    std::ofstream second(root / "two.txt", std::ios::binary);
    second << "two\n";
    std::ofstream third(root / "sub" / "three.txt", std::ios::binary);
    third << "three\n";
  }
  const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                              root.string().c_str());
  otter::app::App app;
  REQUIRE(app.script() != nullptr);

  REQUIRE(app.load_file((root / "one.txt").string()));
  // A real input edit marks the buffer unsaved (the doc-level insert does
  // not move the editor's journal anchor).
  REQUIRE(app.editor().on_text_input("A"));
  REQUIRE(app.load_file((root / "two.txt").string()));
  REQUIRE(app.editor().on_text_input("B"));
  REQUIRE(app.tab_new());
  REQUIRE(app.editor().on_text_input("untitled"));

  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(
      "SA_DONE, SA_CODE, SA_ERR = false, -1, ''\n"
      "otter.git.save_all_dirty(function(r)\n"
      "  SA_DONE, SA_CODE, SA_ERR = true, r.code, r.err or ''\n"
      "end)");
  pump_service_until(app, [&] { return view["SA_DONE"].get<bool>(); });
  CHECK(view["SA_CODE"].get<int>() == 0);
  CHECK(read_bytes(root / "one.txt") == "Aone\n");
  CHECK(read_bytes(root / "two.txt") == "Btwo\n");
  // The untitled tab was skipped: its bytes never reached a path.
  CHECK_FALSE(std::filesystem::exists(root / "untitled"));

  // A save whose parent directory vanished fails the batch with its path.
  REQUIRE(app.load_file((root / "sub" / "three.txt").string()));
  REQUIRE(app.editor().on_text_input("C"));
  std::error_code ec;
  std::filesystem::remove_all(root / "sub", ec);
  REQUIRE_FALSE(ec);
  view.safe_script(
      "SA_DONE, SA_CODE, SA_ERR = false, -1, ''\n"
      "otter.git.save_all_dirty(function(r)\n"
      "  SA_DONE, SA_CODE, SA_ERR = true, r.code, r.err or ''\n"
      "end)");
  pump_service_until(app, [&] { return view["SA_DONE"].get<bool>(); });
  CHECK(view["SA_CODE"].get<int>() == 1);
  CHECK(view["SA_ERR"].get<std::string>().find("three.txt") !=
        std::string::npos);
}

TEST_CASE("git smart: edit_lock refuses writes and restores the prior state") {
  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", "1");
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", "1");
  const otter::test::Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  const otter::test::Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const std::filesystem::path root =
      otter::test::fresh_temp_dir("otter_l3_edit_lock");
  std::filesystem::create_directories(root);
  {
    std::ofstream out(root / "a.txt", std::ios::binary);
    out << "one\n";
    std::ofstream other(root / "b.txt", std::ios::binary);
    other << "two\n";
  }
  const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                              root.string().c_str());
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  REQUIRE(app.load_file((root / "a.txt").string()));
  CHECK_FALSE(app.editor().read_only());

  CHECK(script_value<bool>(*app.script(), "return otter.git.edit_lock(true)"));
  CHECK(app.editor().read_only());
  CHECK_FALSE(script_error(*app.script(), "otter.buffer.insert(0, 'x')").empty());
  CHECK(script_value<bool>(*app.script(),
                           "return otter.git.edit_lock(false)"));
  CHECK_FALSE(app.editor().read_only());
  script_ok(*app.script(), "otter.buffer.insert(0, 'x')");

  // A generated read-only buffer stays read-only across a lock round trip;
  // a file opened WHILE locked becomes editable on release.
  REQUIRE(app.open_buffer_text("generated", "diff\n", /*read_only=*/true));
  const std::size_t generated = app.active_tab_index();
  CHECK(script_value<bool>(*app.script(), "return otter.git.edit_lock(true)"));
  REQUIRE(app.load_file((root / "b.txt").string()));
  CHECK(app.editor().read_only()); // a file adopted under the lock
  CHECK(script_value<bool>(*app.script(),
                           "return otter.git.edit_lock(false)"));
  CHECK(app.tab_count() >= 2);
  CHECK_FALSE(app.editor().read_only()); // the file tab is editable again
  // The generated tab (pathless, read-only) kept its latch.
  REQUIRE(app.switch_tab(generated));
  CHECK(app.editor().read_only());
  CHECK(script_value<bool>(*app.script(), "return otter.git.edit_lock(false)"));
}

// ---------------------------------------------------------------------------
// G-L5: reflog-based undo / redo
// ---------------------------------------------------------------------------

namespace {

// The newest message, exactly / by prefix.
bool notice_is(const otter::app::App &app, std::string_view text) {
  const auto &history = app.notifications().history();
  return !history.empty() && history.front().text == text;
}

bool notice_prefix(const otter::app::App &app, std::string_view prefix) {
  const auto &history = app.notifications().history();
  return !history.empty() && history.front().text.rfind(prefix, 0) == 0;
}

// A message anywhere in the centre. The dedup rule refreshes a live message
// instead of pushing a new history row, so the newer post of an identical
// warning is invisible in the history order; both spellings mean it landed.
bool message_exists(const otter::app::App &app, std::string_view text) {
  if (const otter::app::Message *current = app.notifications().current();
      current != nullptr && current->text == text)
    return true;
  for (const otter::app::Message &message : app.notifications().history())
    if (message.text == text)
      return true;
  return false;
}

void pump_for(otter::app::App &app, std::chrono::milliseconds span) {
  const auto deadline = std::chrono::steady_clock::now() + span;
  while (std::chrono::steady_clock::now() < deadline) {
    app.service_frame_for_test();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
}

// rev-parse HEAD without REQUIRE: the first depth-test commit starts on an
// unborn branch, where HEAD does not resolve yet.
std::string try_head_oid(const std::filesystem::path &root) {
  const auto result =
      otter::git::run(root, {"rev-parse", "HEAD"}, otter::git::k_status_timeout);
  if (!result.ok())
    return "";
  std::string oid = result.out;
  while (!oid.empty() && (oid.back() == '\n' || oid.back() == '\r'))
    oid.pop_back();
  return oid;
}

// Replace the commit prompt so the command runs without the dialog.
void patch_commit_prompt(otter::app::App &app, const std::string &message) {
  sol::state_view view(app.script()->lua_state()->raw());
  view["_otter_test_commit_message"] = message;
  view.safe_script("otter.prompt.ask = function(_, cb)"
                   " cb(_otter_test_commit_message) end");
}

// The worker moves HEAD when git exits; its Lua callback (pop/push/post)
// runs when the main thread services the settled slot. `settle` gives that
// completion time to dispatch.
void settle(otter::app::App &app, std::chrono::milliseconds span) {
  pump_for(app, span);
}

// Trigger one command and wait until HEAD reaches `expected` AND the
// plugin's chained completion callbacks settled (no async git job left: a
// commit's after-state capture and undo record run as follow-up job
// callbacks, so the external HEAD move alone is not the contract).
void command_until_head(otter::app::App &app,
                        const std::filesystem::path &root,
                        const char *command, const std::string &expected) {
  execute_command(app, command);
  pump_service_until(app, [&] {
    return try_head_oid(root) == expected &&
           app.git_pending_jobs_for_test() == 0;
  });
}

// One commit through the patched prompt, then the after-head record read.
// `before` is "" for the first (unborn) commit.
void commit_and_wait(otter::app::App &app,
                     const std::filesystem::path &root,
                     const std::string &before) {
  execute_command(app, "git_commit");
  pump_service_until(app, [&] {
    return try_head_oid(root) != before &&
           app.git_pending_jobs_for_test() == 0;
  });
}

// An empty stack only warns, so re-running the command is harmless; retrying
// also outlives the message centre's burst window.
bool wait_nothing_to_undo(otter::app::App &app) {
  for (int attempt = 0; attempt < 40; ++attempt) {
    execute_command(app, "git_undo");
    for (int frame = 0; frame < 10; ++frame) {
      if (message_exists(app, "Nothing to undo"))
        return true;
      app.service_frame_for_test();
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  }
  return false;
}

bool wait_nothing_to_redo(otter::app::App &app) {
  for (int attempt = 0; attempt < 40; ++attempt) {
    execute_command(app, "git_redo");
    for (int frame = 0; frame < 10; ++frame) {
      if (message_exists(app, "Nothing to redo"))
        return true;
      app.service_frame_for_test();
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  }
  return false;
}

std::string git_text_at(const std::filesystem::path &root,
                        std::vector<std::string> args) {
  const auto result =
      otter::git::run(root, std::move(args), otter::git::k_status_timeout);
  REQUIRE(result.ok());
  std::string text = result.out;
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
    text.pop_back();
  return text;
}

} // namespace

TEST_CASE("git undo: a commit records and soft undo restores the pre-commit "
          "head") {
  const auto root = make_git_repo("otter_l5_undo_commit");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  const std::string base_oid = git_head_oid(root);
  git_write(root / "b.txt", "two\n");
  REQUIRE(otter::git::run(root, {"add", "-A"}, otter::git::k_local_timeout)
              .ok());

  Smart_app fx(root);
  patch_commit_prompt(fx.app, "l5 commit");
  commit_and_wait(fx.app, root, base_oid);
  CHECK(git_head_oid(root) != base_oid);

  command_until_head(fx.app, root, "git_undo", base_oid);
  CHECK(notice_prefix(fx.app, "Undid commit"));
  CHECK(git_head_oid(root) == base_oid);
  // Soft: every worktree byte survives the reset.
  CHECK(read_bytes(root / "b.txt") == "two\n");
  CHECK(read_bytes(root / "a.txt") == "one\n");

  REQUIRE(wait_nothing_to_undo(fx.app));
  CHECK(git_head_oid(root) == base_oid);
}

TEST_CASE("git undo: redo restores the post-commit head and drains the "
          "stack") {
  const auto root = make_git_repo("otter_l5_redo_commit");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  const std::string base_oid = git_head_oid(root);
  git_write(root / "b.txt", "two\n");
  REQUIRE(otter::git::run(root, {"add", "-A"}, otter::git::k_local_timeout)
              .ok());

  Smart_app fx(root);
  patch_commit_prompt(fx.app, "redo me");
  commit_and_wait(fx.app, root, base_oid);
  const std::string post_oid = git_head_oid(root);
  REQUIRE(post_oid != base_oid);

  command_until_head(fx.app, root, "git_undo", base_oid);
  command_until_head(fx.app, root, "git_redo", post_oid);
  CHECK(notice_prefix(fx.app, "Redid commit"));
  CHECK(git_head_oid(root) == post_oid);

  REQUIRE(wait_nothing_to_redo(fx.app));
  CHECK(git_head_oid(root) == post_oid);
}

TEST_CASE("git undo: a smart checkout records and undo returns to the "
          "source branch") {
  const auto root = make_git_repo("otter_l5_undo_checkout");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  const std::string main_oid = git_head_oid(root);
  REQUIRE(otter::git::run(root, {"checkout", "-q", "-b", "feature"},
                          otter::git::k_local_timeout)
              .ok());
  git_write(root / "b.txt", "feature\n");
  commit_all(root, "feature work");
  const std::string feature_oid =
      git_text_at(root, {"rev-parse", "refs/heads/feature"});
  REQUIRE(otter::git::run(root, {"checkout", "-q", "main"},
                          otter::git::k_local_timeout)
              .ok());

  Smart_app fx(root);
  auto *panel = open_branches(fx.app, 2);
  select_branch_row(panel, "feature");
  command_until_head(fx.app, root, "git_checkout_branch", feature_oid);
  settle(fx.app, std::chrono::milliseconds(150)); // the after-head record

  command_until_head(fx.app, root, "git_undo", main_oid);
  CHECK(notice_prefix(fx.app, "Undid check out feature"));
  CHECK(git_head_oid(root) == main_oid);
  // The undo checks the source branch out again: the feature-only file is
  // gone (a reset --soft would have moved the WRONG branch's ref).
  CHECK(git_text(root, {"symbolic-ref", "--short", "HEAD"}).find("main") == 0);
  CHECK_FALSE(std::filesystem::exists(root / "b.txt"));

  // Redo returns to the feature branch with its bytes.
  command_until_head(fx.app, root, "git_redo", feature_oid);
  CHECK(git_text(root, {"symbolic-ref", "--short", "HEAD"}).find("feature") ==
        0);
  CHECK(read_bytes(root / "b.txt") == "feature\n");
}

TEST_CASE("git actions: history checkout detaches and undo returns to the "
          "branch") {
  const auto root = make_git_repo("otter_ext16_history_checkout");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  const std::string older = git_head_oid(root);
  git_write(root / "a.txt", "two\n");
  commit_all(root, "second");
  const std::string main_head = git_head_oid(root);
  REQUIRE(main_head != older);

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OP, TARGET = "", ""
    otter.hook.add("on_git_operation", function(v)
      OP = v.op or ""
      TARGET = v.target or ""
    end)
  )lua");

  REQUIRE(fx.app.git_panel_toggle());
  auto *panel = fx.app.git_panel_view();
  REQUIRE(panel != nullptr);
  git_panel_goto(fx.app, panel, "History");
  pump_service_until(fx.app, [&] { return panel->rows().size() == 2; });
  // Rows are newest first: the older commit is the second row.
  REQUIRE(panel->rows()[1].id == older);
  REQUIRE(panel->select_row(1));

  const std::string short_older = older.substr(0, 7);
  execute_command(fx.app, "git_history_checkout");
  pump_service_until(fx.app, [&] {
    return view["OP"].get<std::string>() == "checkout" &&
           view["TARGET"].get<std::string>() == short_older;
  });
  // The hook fires after the undo entry is recorded, so undo is ready here.
  CHECK(git_head_oid(root) == older);
  // A detached checkout reports the literal branch name "HEAD".
  CHECK(checked_out_branch(root) == "HEAD");

  // Undo restores the before state: the main branch at its original head.
  execute_command(fx.app, "git_undo");
  pump_service_until(fx.app,
                     [&] { return view["OP"].get<std::string>() == "undo"; });
  CHECK(git_head_oid(root) == main_head);
  CHECK(checked_out_branch(root) == "main");

  // Redo returns to the detached older commit.
  view.safe_script("OP = ''");
  execute_command(fx.app, "git_redo");
  pump_service_until(fx.app,
                     [&] { return view["OP"].get<std::string>() == "redo"; });
  CHECK(git_head_oid(root) == older);
  CHECK(checked_out_branch(root) == "HEAD");
}

TEST_CASE("git undo: adding a worktree is undone by removing it and redone by "
          "adding it") {
  const auto root = make_git_repo("otter_ext18_wt_undo_add");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OP, TARGET = "", ""
    otter.hook.add("on_git_operation", function(v)
      OP = v.op or ""
      TARGET = v.target or ""
    end)
    ANSWERS, ANSWER_INDEX = {}, 0
    otter.prompt.ask = function(_, cb)
      ANSWER_INDEX = ANSWER_INDEX + 1
      cb(ANSWERS[ANSWER_INDEX] or "")
    end
  )lua");

  const auto linked = root.parent_path() / "otter_ext18_add_undo_leaf";
  std::error_code ec;
  std::filesystem::remove_all(linked, ec);
  view["LINKED"] = linked.generic_string();
  view.safe_script("ANSWERS = { LINKED, 'wt-undo' }; ANSWER_INDEX = 0");

  execute_command(fx.app, "git_worktree_add");
  pump_service_until(fx.app, [&] {
    return view["OP"].get<std::string>() == "worktree_add";
  });
  REQUIRE(std::filesystem::exists(linked / ".git"));
  CHECK(view["TARGET"].get<std::string>() == linked.generic_string());
  CHECK(git_text(root, {"branch", "--list", "wt-undo"}).find("wt-undo") !=
        std::string::npos);

  // Undo removes the worktree; the branch created by the add survives.
  view.safe_script("OP, TARGET = '', ''");
  execute_command(fx.app, "git_undo");
  pump_service_until(fx.app,
                     [&] { return view["OP"].get<std::string>() == "undo"; });
  CHECK_FALSE(std::filesystem::exists(linked));
  CHECK(git_text(root, {"branch", "--list", "wt-undo"}).find("wt-undo") !=
        std::string::npos);
  CHECK(generic_path_string(
            std::filesystem::path(view["TARGET"].get<std::string>())) ==
        generic_path_string(linked));

  // Redo re-adds it, checking the surviving branch out again.
  view.safe_script("OP = ''");
  execute_command(fx.app, "git_redo");
  pump_service_until(fx.app,
                     [&] { return view["OP"].get<std::string>() == "redo"; });
  CHECK(std::filesystem::exists(linked / ".git"));
  CHECK(checked_out_branch(linked) == "wt-undo");
  CHECK(generic_path_string(
            std::filesystem::path(view["TARGET"].get<std::string>())) ==
        generic_path_string(linked));
}

TEST_CASE("git undo: removing a clean worktree is undone by re-adding it") {
  const auto root = make_git_repo("otter_ext18_wt_undo_remove");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  const auto linked = root.parent_path() / "otter_ext18_remove_undo_leaf";
  std::error_code ec;
  std::filesystem::remove_all(linked, ec);
  REQUIRE(otter::git::run(root, {"worktree", "add", "-b", "wt-rm",
                                 linked.string()},
                          otter::git::k_local_timeout)
              .ok());

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OP, TARGET = "", ""
    otter.hook.add("on_git_operation", function(v)
      OP = v.op or ""
      TARGET = v.target or ""
    end)
  )lua");

  REQUIRE(fx.app.git_panel_toggle());
  auto *panel = fx.app.git_panel_view();
  REQUIRE(panel != nullptr);
  git_panel_goto(fx.app, panel, "Worktrees");
  pump_service_until(fx.app, [&] { return panel->rows().size() == 2; });
  std::size_t index = panel->rows().size();
  for (std::size_t i = 0; i < panel->rows().size(); ++i)
    if (generic_path_string(std::filesystem::path(panel->rows()[i].id)) ==
        generic_path_string(linked))
      index = i;
  REQUIRE(index < panel->rows().size());
  REQUIRE(panel->select_row(index));

  execute_command(fx.app, "git_worktree_remove");
  REQUIRE(fx.app.popup_count() == 1);
  fx.app.popup_run_action(0); // Remove (force = false)
  view.safe_script("OP, TARGET = '', ''");
  pump_service_until(fx.app, [&] {
    return view["OP"].get<std::string>() == "worktree_remove";
  });
  CHECK_FALSE(std::filesystem::exists(linked));

  // Undo re-adds at the same path with the branch still checked out there.
  execute_command(fx.app, "git_undo");
  pump_service_until(fx.app,
                     [&] { return view["OP"].get<std::string>() == "undo"; });
  CHECK(std::filesystem::exists(linked / ".git"));
  CHECK(checked_out_branch(linked) == "wt-rm");
  CHECK(generic_path_string(
            std::filesystem::path(view["TARGET"].get<std::string>())) ==
        generic_path_string(linked));

  // Redo removes it again.
  view.safe_script("OP = ''");
  execute_command(fx.app, "git_redo");
  pump_service_until(fx.app,
                     [&] { return view["OP"].get<std::string>() == "redo"; });
  CHECK_FALSE(std::filesystem::exists(linked));
}

TEST_CASE("git undo: undoing an add with local changes asks before forcing") {
  const auto root = make_git_repo("otter_ext18_wt_undo_force");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OP, TARGET = "", ""
    otter.hook.add("on_git_operation", function(v)
      OP = v.op or ""
      TARGET = v.target or ""
    end)
    ANSWERS, ANSWER_INDEX = {}, 0
    otter.prompt.ask = function(_, cb)
      ANSWER_INDEX = ANSWER_INDEX + 1
      cb(ANSWERS[ANSWER_INDEX] or "")
    end
  )lua");

  const auto linked = root.parent_path() / "otter_ext18_force_undo_leaf";
  std::error_code ec;
  std::filesystem::remove_all(linked, ec);
  view["LINKED"] = linked.generic_string();
  // An empty branch detaches at HEAD.
  view.safe_script("ANSWERS = { LINKED, '' }; ANSWER_INDEX = 0");
  execute_command(fx.app, "git_worktree_add");
  pump_service_until(fx.app, [&] {
    return view["OP"].get<std::string>() == "worktree_add";
  });
  REQUIRE(std::filesystem::exists(linked / ".git"));
  git_write(linked / "dirty.txt", "local\n");

  // The first remove is refused; the force card names the path.
  view.safe_script("OP = ''");
  execute_command(fx.app, "git_undo");
  pump_service_until(fx.app, [&] { return fx.app.popup_count() == 1; });
  CHECK(fx.app.popup_front_title() ==
        "Remove worktree " + linked.generic_string() + " anyway?");
  CHECK(fx.app.popup_action_count() == 2);

  // Cancel leaves both the worktree and the record in place: the card returns
  // on the next undo rather than reporting an empty stack.
  fx.app.popup_run_action(1); // Cancel
  pump_service_until(fx.app, [&] { return fx.app.popup_count() == 0; });
  CHECK(std::filesystem::exists(linked));

  // Dismissing the card (Esc) must release the busy latch too: otherwise the
  // next undo would refuse with "An undo is already running" and never card.
  execute_command(fx.app, "git_undo");
  pump_service_until(fx.app, [&] { return fx.app.popup_count() == 1; });
  fx.app.popup_dismiss(false);
  pump_service_until(fx.app, [&] { return fx.app.popup_count() == 0; });
  CHECK(std::filesystem::exists(linked));
  execute_command(fx.app, "git_undo");
  pump_service_until(fx.app, [&] { return fx.app.popup_count() == 1; });
  CHECK(fx.app.popup_front_title() ==
        "Remove worktree " + linked.generic_string() + " anyway?");

  // Force removes the dirty worktree and completes the undo.
  fx.app.popup_run_action(0); // Force
  pump_service_until(fx.app,
                     [&] { return view["OP"].get<std::string>() == "undo"; });
  CHECK_FALSE(std::filesystem::exists(linked));
}

TEST_CASE("git worktrees: the add hook can undo the just-added worktree") {
  const auto root = make_git_repo("otter_ext18_wt_hook_undo");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OP = ""
    otter.hook.add("on_git_operation", function(v) OP = v.op or "" end)
    -- The record must already be on the stack when this hook runs, or the
    -- undo would consume an older record (or report an empty stack).
    otter.hook.add("on_git_operation", function(v)
      if v.op == "worktree_add" then
        otter.command.execute("git_undo")
      end
    end)
    ANSWERS, ANSWER_INDEX = {}, 0
    otter.prompt.ask = function(_, cb)
      ANSWER_INDEX = ANSWER_INDEX + 1
      cb(ANSWERS[ANSWER_INDEX] or "")
    end
  )lua");

  const auto leaf = root.parent_path() / "otter_ext18_hook_leaf";
  std::error_code ec;
  std::filesystem::remove_all(leaf, ec);
  view["LEAF"] = leaf.generic_string();
  view.safe_script("ANSWERS = { LEAF, 'wt-hook' }; ANSWER_INDEX = 0");
  execute_command(fx.app, "git_worktree_add");
  pump_service_until(fx.app,
                     [&] { return view["OP"].get<std::string>() == "undo"; });
  CHECK_FALSE(std::filesystem::exists(leaf));
}

TEST_CASE("git undo: a relative add path is resolved when the undo removes it") {
  const auto root = make_git_repo("otter_ext18_wt_undo_relative");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OP, TARGET = "", ""
    otter.hook.add("on_git_operation", function(v)
      OP = v.op or ""
      TARGET = v.target or ""
    end)
    ANSWERS, ANSWER_INDEX = {}, 0
    otter.prompt.ask = function(_, cb)
      ANSWER_INDEX = ANSWER_INDEX + 1
      cb(ANSWERS[ANSWER_INDEX] or "")
    end
  )lua");

  const auto leaf = root.parent_path() / "otter_ext18_rel_leaf";
  std::error_code ec;
  std::filesystem::remove_all(leaf, ec);
  // A relative path resolves beside the repository root, exactly like the
  // typed add binding.
  view.safe_script("ANSWERS = { 'otter_ext18_rel_leaf', 'wt-rel' }");
  view.safe_script("ANSWER_INDEX = 0");
  execute_command(fx.app, "git_worktree_add");
  pump_service_until(fx.app, [&] {
    return view["OP"].get<std::string>() == "worktree_add";
  });
  CHECK(std::filesystem::exists(leaf / ".git"));
  CHECK(view["TARGET"].get<std::string>() == "otter_ext18_rel_leaf");

  // The undo resolves the recorded spelling the same way before removing.
  view.safe_script("OP, TARGET = '', ''");
  execute_command(fx.app, "git_undo");
  pump_service_until(fx.app,
                     [&] { return view["OP"].get<std::string>() == "undo"; });
  CHECK_FALSE(std::filesystem::exists(leaf));
  CHECK(view["TARGET"].get<std::string>() == "otter_ext18_rel_leaf");
  CHECK(notice_contains(fx.app, "Undid add worktree"));

  // Redo re-adds the same relative spelling with the branch checked out.
  view.safe_script("OP = ''");
  execute_command(fx.app, "git_redo");
  pump_service_until(fx.app,
                     [&] { return view["OP"].get<std::string>() == "redo"; });
  CHECK(std::filesystem::exists(leaf / ".git"));
  CHECK(checked_out_branch(leaf) == "wt-rel");
  CHECK(notice_contains(fx.app, "Redid add worktree"));
}

TEST_CASE("git undo: a detached worktree is re-added detached") {
  const auto root = make_git_repo("otter_ext18_wt_undo_detached");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  const auto linked = root.parent_path() / "otter_ext18_detached_leaf";
  std::error_code ec;
  std::filesystem::remove_all(linked, ec);
  REQUIRE(otter::git::run(root, {"worktree", "add", "--detach",
                                 linked.string()},
                          otter::git::k_local_timeout)
              .ok());

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OP, TARGET = "", ""
    otter.hook.add("on_git_operation", function(v)
      OP = v.op or ""
      TARGET = v.target or ""
    end)
  )lua");
  REQUIRE(fx.app.git_panel_toggle());
  auto *panel = fx.app.git_panel_view();
  REQUIRE(panel != nullptr);
  git_panel_goto(fx.app, panel, "Worktrees");
  pump_service_until(fx.app, [&] { return panel->rows().size() == 2; });
  std::size_t index = panel->rows().size();
  for (std::size_t i = 0; i < panel->rows().size(); ++i)
    if (generic_path_string(std::filesystem::path(panel->rows()[i].id)) ==
        generic_path_string(linked))
      index = i;
  REQUIRE(index < panel->rows().size());
  REQUIRE(panel->select_row(index));

  // The row spells it "(detached)": removal records an empty branch.
  execute_command(fx.app, "git_worktree_remove");
  REQUIRE(fx.app.popup_count() == 1);
  fx.app.popup_run_action(0);
  pump_service_until(fx.app, [&] {
    return view["OP"].get<std::string>() == "worktree_remove";
  });
  CHECK_FALSE(std::filesystem::exists(linked));

  // Undo re-adds at the same path, detached (the branch stayed empty).
  execute_command(fx.app, "git_undo");
  pump_service_until(fx.app,
                     [&] { return view["OP"].get<std::string>() == "undo"; });
  REQUIRE(std::filesystem::exists(linked / ".git"));
  CHECK(checked_out_branch(linked) == "HEAD");
}

TEST_CASE("git undo: a failed worktree re-add keeps the record") {
  const auto root = make_git_repo("otter_ext18_wt_undo_failure");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  const auto linked = root.parent_path() / "otter_ext18_failure_leaf";
  std::error_code ec;
  std::filesystem::remove_all(linked, ec);
  REQUIRE(otter::git::run(root, {"worktree", "add", "-b", "wt-fail",
                                 linked.string()},
                          otter::git::k_local_timeout)
              .ok());

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OP = ""
    otter.hook.add("on_git_operation", function(v) OP = v.op or "" end)
  )lua");
  REQUIRE(fx.app.git_panel_toggle());
  auto *panel = fx.app.git_panel_view();
  REQUIRE(panel != nullptr);
  git_panel_goto(fx.app, panel, "Worktrees");
  pump_service_until(fx.app, [&] { return panel->rows().size() == 2; });
  std::size_t index = panel->rows().size();
  for (std::size_t i = 0; i < panel->rows().size(); ++i)
    if (generic_path_string(std::filesystem::path(panel->rows()[i].id)) ==
        generic_path_string(linked))
      index = i;
  REQUIRE(index < panel->rows().size());
  REQUIRE(panel->select_row(index));

  execute_command(fx.app, "git_worktree_remove");
  REQUIRE(fx.app.popup_count() == 1);
  fx.app.popup_run_action(0);
  pump_service_until(fx.app, [&] {
    return view["OP"].get<std::string>() == "worktree_remove";
  });
  CHECK_FALSE(std::filesystem::exists(linked));

  // The removal record names the branch; deleting it makes the re-add fail.
  REQUIRE(otter::git::run(root, {"branch", "-D", "wt-fail"},
                          otter::git::k_local_timeout)
              .ok());
  view.safe_script("OP = ''");
  execute_command(fx.app, "git_undo");
  pump_service_until(fx.app,
                     [&] { return notice_contains(fx.app, "wt-fail"); });
  CHECK_FALSE(std::filesystem::exists(linked));
  CHECK(view["OP"].get<std::string>().empty());

  // The record stays on the stack: a second undo retries the same failure
  // instead of reporting an empty stack or a leaked busy latch. The retry is
  // submitted synchronously before any service tick, so the negative checks
  // below discriminate a pop/latch leak from a correct retry.
  execute_command(fx.app, "git_undo");
  const auto &latest = fx.app.notifications().history();
  REQUIRE(!latest.empty());
  CHECK(latest.front().text.find("wt-fail") != std::string::npos);
  CHECK_FALSE(notice_contains(fx.app, "Nothing to undo"));
  CHECK_FALSE(notice_contains(fx.app, "An undo is already running"));
  CHECK_FALSE(std::filesystem::exists(linked));
  CHECK(view["OP"].get<std::string>().empty());
}

TEST_CASE("git actions: history checkout refuses without a History row") {
  const auto root = make_git_repo("otter_ext16_history_checkout_refuse");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  const std::string head = git_head_oid(root);

  Smart_app fx(root);
  // No panel at all: panel_selection() is nil, so the command refuses.
  execute_command(fx.app, "git_history_checkout");
  pump_service_until(
      fx.app, [&] { return notice_contains(fx.app, "Select a History row"); });
  CHECK(checked_out_branch(root) == "main");
  CHECK(git_head_oid(root) == head);

  // A non-History tab carries no History row: the same refusal, no write.
  REQUIRE(fx.app.git_panel_toggle());
  auto *panel = fx.app.git_panel_view();
  REQUIRE(panel != nullptr);
  git_panel_goto(fx.app, panel, "Status");
  execute_command(fx.app, "git_history_checkout");
  pump_service_until(
      fx.app, [&] { return notice_contains(fx.app, "Select a History row"); });
  CHECK(checked_out_branch(root) == "main");
  CHECK(git_head_oid(root) == head);
}

TEST_CASE("git actions: history checkout passes an explicit --detach") {
  const auto root = make_git_repo("otter_ext16_history_checkout_detach");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  const std::string older = git_head_oid(root);
  git_write(root / "a.txt", "two\n");
  commit_all(root, "second");
  REQUIRE(git_head_oid(root) != older);

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OP, TARGET = "", ""
    otter.hook.add("on_git_operation", function(v)
      OP = v.op or ""
      TARGET = v.target or ""
    end)
    -- Spy on the runner: the command must keep --detach explicit (a plain
    -- `git checkout <oid>` detaches too, so the end state cannot pin it).
    REAL_RUN_ASYNC = otter.git.run_async
    CHECKOUT_ARGV = nil
    otter.git.run_async = function(args, cb)
      if args[1] == "checkout" then CHECKOUT_ARGV = args end
      return REAL_RUN_ASYNC(args, cb)
    end
  )lua");
  REQUIRE(fx.app.git_panel_toggle());
  auto *panel = fx.app.git_panel_view();
  REQUIRE(panel != nullptr);
  git_panel_goto(fx.app, panel, "History");
  pump_service_until(fx.app, [&] { return panel->rows().size() == 2; });
  REQUIRE(panel->rows()[1].id == older);
  REQUIRE(panel->select_row(1));

  execute_command(fx.app, "git_history_checkout");
  pump_service_until(fx.app, [&] {
    return view["OP"].get<std::string>() == "checkout" &&
           view["TARGET"].get<std::string>() == older.substr(0, 7);
  });
  REQUIRE(lua_type(view, "CHECKOUT_ARGV") == sol::type::table);
  const sol::table argv = view["CHECKOUT_ARGV"];
  CHECK(argv[1].get<std::string>() == "checkout");
  CHECK(argv[2].get<std::string>() == "--detach");
  CHECK(argv[3].get<std::string>() == older);
  CHECK(git_head_oid(root) == older);
  CHECK(checked_out_branch(root) == "HEAD");
}

TEST_CASE("git actions: history checkout rejects invalid and missing commits") {
  const auto root = make_git_repo("otter_ext16_history_checkout_bad");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  const std::string head = git_head_oid(root);

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OP = ""
    otter.hook.add("on_git_operation", function(v) OP = v.op or "" end)
  )lua");

  // A non-hex oid is refused before any process starts.
  view.safe_script(
      "otter.git.panel_selection = function() "
      "return { tab = 'history', oid = 'not-hex' } end");
  execute_command(fx.app, "git_history_checkout");
  pump_service_until(
      fx.app, [&] { return notice_contains(fx.app, "Invalid commit id"); });
  CHECK(view["OP"].get<std::string>().empty());
  CHECK(git_head_oid(root) == head);
  CHECK(checked_out_branch(root) == "main");

  // A well-formed oid that names no commit fails through git, emits no hook
  // and records no undo entry.
  const std::string missing(40, 'd');
  view.safe_script("otter.git.panel_selection = function() "
                   "return { tab = 'history', oid = '" +
                   missing + "' } end");
  execute_command(fx.app, "git_history_checkout");
  pump_service_until(fx.app,
                     [&] { return notice_contains(fx.app, missing); });
  CHECK(view["OP"].get<std::string>().empty());
  CHECK(git_head_oid(root) == head);
  execute_command(fx.app, "git_undo");
  pump_service_until(fx.app,
                     [&] { return notice_contains(fx.app, "Nothing to undo"); });
  CHECK(git_head_oid(root) == head);
}

TEST_CASE("git undo: hard mode confirms the card and discards worktree "
          "changes") {
  const auto root = make_git_repo("otter_l5_undo_hard");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  const std::string base_oid = git_head_oid(root);
  git_write(root / "b.txt", "two\n");
  REQUIRE(otter::git::run(root, {"add", "-A"}, otter::git::k_local_timeout)
              .ok());

  Smart_app fx(root);
  patch_commit_prompt(fx.app, "hard target");
  commit_and_wait(fx.app, root, base_oid);
  command_until_head(fx.app, root, "git_undo", base_oid); // soft
  execute_command(fx.app, "git_redo");
  pump_service_until(fx.app, [&] {
    return try_head_oid(root) != base_oid &&
           fx.app.git_pending_jobs_for_test() == 0;
  });
  const std::string post_oid = git_head_oid(root);
  REQUIRE(post_oid != base_oid);

  // A dirty tracked file the hard reset must discard.
  git_write(root / "a.txt", "dirty\n");
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script("otter.git.undo_mode = 'hard'");
  const std::string title =
      "Reset --hard to " + base_oid.substr(0, 7) +
      "? Uncommitted changes will be lost.";

  execute_command(fx.app, "git_undo");
  pump_service_until(fx.app,
                     [&] { return fx.app.popup_action_count() == 2; });
  CHECK(fx.app.popup_front_title() == title);
  const std::vector<std::string> labels = fx.app.popup_action_labels();
  REQUIRE(labels.size() == 2);
  CHECK(labels[0] == "Reset");
  CHECK(labels[1] == "Cancel");

  // Cancel: HEAD and the dirty byte survive; the record stays on the stack.
  fx.app.popup_run_action(1);
  CHECK(git_head_oid(root) == post_oid);
  CHECK(read_bytes(root / "a.txt") == "dirty\n");

  execute_command(fx.app, "git_undo");
  pump_service_until(fx.app,
                     [&] { return fx.app.popup_action_count() == 2; });
  fx.app.popup_run_action(0); // Reset
  pump_service_until(fx.app,
                     [&] { return try_head_oid(root) == base_oid; });
  settle(fx.app, std::chrono::milliseconds(30));
  // The "Undid commit" notice may dedup against the soft undo's identical
  // post; the reset's effect is the contract.
  CHECK(read_bytes(root / "a.txt") == "one\n");
  CHECK_FALSE(std::filesystem::exists(root / "b.txt"));
}

TEST_CASE("git undo: the stack keeps the newest 100 records") {
  const auto root = make_git_repo("otter_l5_undo_depth");
  force_branch_main(root);

  Smart_app fx(root);
  patch_commit_prompt(fx.app, "depth");
  std::vector<std::string> oids;
  oids.reserve(105);
  for (int i = 0; i < 105; ++i) {
    git_write(root / "n.txt", std::to_string(i) + "\n");
    REQUIRE(otter::git::run(root, {"add", "-A"}, otter::git::k_local_timeout)
                .ok());
    const std::string before = try_head_oid(root);
    execute_command(fx.app, "git_commit");
    // 105 real commits: the ASan lane needs a wider wall-clock budget.
    pump_service_until(fx.app,
                       [&] { return try_head_oid(root) != before; },
                       std::chrono::seconds(60));
    settle(fx.app, std::chrono::milliseconds(300)); // after-head record
    oids.push_back(try_head_oid(root));
  }

  // The after-head record is queued right after the commit lands, but under
  // load it can arrive a moment later: a single undo may then be a no-op.
  // Retry a bounded number of times; a genuinely missing record still fails
  // the head assertion below.
  auto wait_for_head = [&](const std::string &target,
                           std::chrono::milliseconds budget) {
    const auto deadline = std::chrono::steady_clock::now() + budget;
    while (try_head_oid(root) != target) {
      if (std::chrono::steady_clock::now() >= deadline)
        return false;
      fx.app.service_frame_for_test();
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return true;
  };

  for (int undo = 0; undo < 100; ++undo) {
    const std::string target = oids[103 - undo];
    bool moved = false;
    for (int attempt = 0; attempt < 3 && !moved; ++attempt) {
      execute_command(fx.app, "git_undo");
      moved = wait_for_head(target, std::chrono::seconds(20));
      if (moved)
        break;
      // The undo may still be in flight: let it land before deciding to
      // issue another one, otherwise two undos could overshoot the target.
      settle(fx.app, std::chrono::milliseconds(200));
      moved = try_head_oid(root) == target;
    }
    REQUIRE(moved);
    settle(fx.app, std::chrono::milliseconds(30));
  }
  CHECK(git_head_oid(root) == oids[4]); // commit 5: the oldest 5 fell off

  // The stack is empty: one more undo moves nothing (a surviving record
  // would). Head stability is the assertion, not a burst-limited notice.
  const std::string capped = git_head_oid(root);
  execute_command(fx.app, "git_undo");
  settle(fx.app, std::chrono::milliseconds(300));
  CHECK(git_head_oid(root) == capped);
}

TEST_CASE("git undo: external git writes are never recorded") {
  const auto root = make_git_repo("otter_l5_undo_external");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");

  Smart_app fx(root);
  // A plain command-line commit, not an Otter flow.
  git_write(root / "b.txt", "two\n");
  REQUIRE(otter::git::run(root, {"add", "-A"}, otter::git::k_local_timeout)
              .ok());
  commit_all(root, "external");
  const std::string post_oid = git_head_oid(root);

  REQUIRE(wait_nothing_to_undo(fx.app));
  CHECK(git_head_oid(root) == post_oid);
}

TEST_CASE("git undo: a read-only instance refuses before touching the stack") {
  const auto root = make_git_repo("otter_l5_undo_readonly");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  const std::string base_oid = git_head_oid(root);

  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  const otter::test::Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  const otter::test::Scoped_env_var session_on("OTTER_NO_SESSION", nullptr);
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const otter::test::Scoped_env_var no_res("OTTER_RESOURCE_DIR", nullptr);
  const otter::test::Leader_guard leader("<space>");
  const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                              root.string().c_str());
  const std::string lock_path = otter::history::hashed_key_path(
      otter::platform::data_dir(), "workspaces", root.string(), ".lock");
  std::error_code ec;
  std::filesystem::create_directories(
      std::filesystem::path(lock_path).parent_path(), ec);
  otter::platform::File_lock held;
  REQUIRE(held.try_acquire(lock_path));

  otter::app::App app;
  REQUIRE(app.read_only());
  const auto exe_dir = otter::platform::executable_dir();
  app.script()->loader()->load_all(exe_dir.string());
  auto *loader = app.script()->loader();
  REQUIRE(loader != nullptr);
  pump_service_until(app, [&] {
    return loader->is_loaded("git") && cache_bound_to(app, root);
  });

  execute_command(app, "git_undo");
  pump_service_until(app,
                     [&] { return notice_contains(app, "Read-only instance"); });
  execute_command(app, "git_redo");
  pump_service_until(app,
                     [&] { return notice_contains(app, "Read-only instance"); });
  CHECK(git_head_oid(root) == base_oid);
}

// ---------------------------------------------------------------------------
// G-L6: configuration table, hook emissions and the status TTL binding
// ---------------------------------------------------------------------------

TEST_CASE("git config: smart.stash_prefix names the smart flow's stash entry") {
  const auto root = make_git_repo("otter_l6_stash_prefix");
  force_branch_main(root);
  git_write(root / "a.txt", "one\ntwo\n");
  commit_all(root, "base");
  REQUIRE(otter::git::run(root, {"checkout", "-q", "-b", "feature"},
                          otter::git::k_local_timeout)
              .ok());
  git_write(root / "a.txt", "one\nfeature\n");
  commit_all(root, "feature edit");
  REQUIRE(otter::git::run(root, {"checkout", "-q", "main"},
                          otter::git::k_local_timeout)
              .ok());
  // The same line the target changes: the pop cannot merge it, so the flow's
  // stash entry survives for the assertion.
  git_write(root / "a.txt", "one\nlocal\n");

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(
      "otter.git.config.smart = { stash_prefix = 'custom-prefix' }");
  auto *panel = open_branches(fx.app, 2);
  select_branch_row(panel, "feature");
  execute_command(fx.app, "git_checkout_branch");
  pump_service_until(fx.app, [&] { return fx.app.popup_action_count() == 2; });
  fx.app.popup_run_action(0);

  pump_service_until(
      fx.app,
      [&] { return notice_contains(fx.app, "local changes left conflicts"); });
  const std::string list = git_text(root, {"stash", "list", "--format=%gs"});
  CHECK(list.find("custom-prefix") != std::string::npos);
  CHECK(list.find("otter-smart-checkout") == std::string::npos);
}

TEST_CASE("git config: status.ttl_ms is applied to the status cache") {
  const auto root = make_git_repo("otter_l6_ttl");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script("otter.git.config.status = { ttl_ms = 1500 }");
  // The install emission is the apply point: an install happens on the next
  // service frame, and the plugin's on_git_status hook reads the config.
  fx.app.git_cache()->mark_dirty();
  pump_service_until(fx.app, [&] {
    return fx.app.git_cache()->ttl() == std::chrono::milliseconds(1500);
  });
  CHECK(fx.app.git_cache()->ttl() == std::chrono::milliseconds(1500));
}

TEST_CASE("git config: status.untracked = all lists nested files") {
  const auto root = make_git_repo("otter_l6_untracked");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  git_write(root / "nest" / "a.txt", "a\n");
  git_write(root / "nest" / "b" / "c.txt", "c\n");

  Smart_app fx(root);
  const auto untracked_paths = [&fx] {
    std::vector<std::string> paths;
    const auto &snapshot = fx.app.git_cache()->get();
    if (!snapshot)
      return paths;
    for (const auto &file : snapshot->files)
      if (file.index == otter::git::Change::untracked ||
          file.worktree == otter::git::Change::untracked)
        paths.push_back(file.path);
    return paths;
  };
  // The fixture installed the default -unormal shape: one aggregated row.
  REQUIRE(untracked_paths().size() == 1);
  CHECK(untracked_paths()[0] == "nest/");

  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script("otter.git.config.status = { untracked = 'all' }");
  // The install emission applies the changed value; the setter marks the
  // cache dirty, so a following frame installs the -uall shape.
  fx.app.git_cache()->mark_dirty();
  pump_service_until(fx.app, [&] { return untracked_paths().size() == 2; });
  const auto paths = untracked_paths();
  CHECK(std::find(paths.begin(), paths.end(), "nest/a.txt") != paths.end());
  CHECK(std::find(paths.begin(), paths.end(), "nest/b/c.txt") != paths.end());

  // Removing the value (nil) keeps the applied mode: the same latch rule the
  // TTL setting follows. invalidate_status drops the snapshot and forces a
  // fresh install, so the on_git_status emission really runs with the missing
  // section.
  view.safe_script("otter.git.config.status = {}");
  fx.app.git_cache()->invalidate_status();
  pump_service_until(fx.app, [&] {
    return fx.app.git_cache()->get().has_value() &&
           untracked_paths().size() == 2;
  });
  CHECK(fx.app.git_client()->untracked_mode() ==
        otter::git::Untracked_mode::all);
  CHECK(untracked_paths().size() == 2);

  // A live switch back to normal aggregates the directory again.
  view.safe_script("assert(otter.git.set_untracked_mode('normal'))");
  pump_service_until(fx.app, [&] { return untracked_paths().size() == 1; });
  REQUIRE(untracked_paths().size() == 1);
  CHECK(untracked_paths()[0] == "nest/");
}

TEST_CASE("git config: an invalid status.untracked keeps the normal shape") {
  const auto root = make_git_repo("otter_l6_untracked_invalid");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  git_write(root / "nest" / "a.txt", "a\n");

  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  const otter::test::Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  const otter::test::Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                              root.string().c_str());
  otter::app::App app;
  // The bindings exist before any plugin loads, so the invalid value is
  // already there when the first on_git_status emission runs.
  {
    sol::state_view view(app.script()->lua_state()->raw());
    view.safe_script("otter.git.config.status = { untracked = 'bogus' }");
  }
  const auto exe_dir = otter::platform::executable_dir();
  app.script()->loader()->load_all(exe_dir.string());
  pump_service_until(app, [&] {
    return app.script()->loader()->is_loaded("git") &&
           cache_bound_to(app, root);
  });
  pump_service_until(app, [&] { return app.git_cache()->get().has_value(); });

  std::vector<std::string> paths;
  for (const auto &file : app.git_cache()->get()->files)
    if (file.index == otter::git::Change::untracked ||
        file.worktree == otter::git::Change::untracked)
      paths.push_back(file.path);
  REQUIRE(paths.size() == 1);
  CHECK(paths[0] == "nest/");
}

TEST_CASE("git bindings: bad or missing config never overrides an explicit "
          "untracked mode") {
  const auto root = make_git_repo("otter_l6_untracked_explicit");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  git_write(root / "nest" / "a.txt", "a\n");
  git_write(root / "nest" / "b" / "c.txt", "c\n");

  Smart_app fx(root);
  const auto shape = [&fx] {
    std::size_t count = 0;
    const auto &snapshot = fx.app.git_cache()->get();
    if (!snapshot)
      return count;
    for (const auto &file : snapshot->files)
      if (file.index == otter::git::Change::untracked ||
          file.worktree == otter::git::Change::untracked)
        ++count;
    return count;
  };
  // The explicit choice runs first, while the config section is still empty:
  // the plugin's latch must not fight it afterwards.
  REQUIRE(script_value<bool>(
      *fx.app.script(), "return otter.git.set_untracked_mode('all')"));
  pump_service_until(fx.app, [&] { return shape() == 2; });
  CHECK(fx.app.git_client()->untracked_mode() ==
        otter::git::Untracked_mode::all);

  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script("otter.git.config.status = { untracked = 'bogus' }");
  fx.app.git_cache()->invalidate_status();
  pump_service_until(
      fx.app, [&] { return fx.app.git_cache()->get().has_value(); });
  CHECK(fx.app.git_client()->untracked_mode() ==
        otter::git::Untracked_mode::all);
  CHECK(shape() == 2);

  // A missing section (nil) likewise leaves the explicit mode alone.
  view.safe_script("otter.git.config.status = {}");
  fx.app.git_cache()->invalidate_status();
  pump_service_until(
      fx.app, [&] { return fx.app.git_cache()->get().has_value(); });
  CHECK(fx.app.git_client()->untracked_mode() ==
        otter::git::Untracked_mode::all);
  CHECK(shape() == 2);
}

TEST_CASE("git config: undo.mode = hard drives the confirmation card") {
  const auto root = make_git_repo("otter_l6_undo_mode");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  const std::string base_oid = git_head_oid(root);
  git_write(root / "b.txt", "two\n");
  REQUIRE(otter::git::run(root, {"add", "-A"}, otter::git::k_local_timeout)
              .ok());

  Smart_app fx(root);
  patch_commit_prompt(fx.app, "config hard");
  commit_and_wait(fx.app, root, base_oid);
  const std::string post_oid = git_head_oid(root);
  REQUIRE(post_oid != base_oid);

  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script("otter.git.config.undo = { mode = 'hard' }");
  execute_command(fx.app, "git_undo");
  pump_service_until(fx.app, [&] { return fx.app.popup_action_count() == 2; });
  CHECK(fx.app.popup_front_title().rfind("Reset --hard to ", 0) == 0);
  const std::vector<std::string> labels = fx.app.popup_action_labels();
  REQUIRE(labels.size() == 2);
  CHECK(labels[0] == "Reset");
  CHECK(labels[1] == "Cancel");
  // Cancel leaves HEAD where the commit put it.
  fx.app.popup_run_action(1);
  CHECK(git_head_oid(root) == post_oid);
}

TEST_CASE("git hooks: on_git_operation reports stage and commit") {
  const auto root = make_git_repo("otter_l6_operation_hook");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  git_write(root / "a.txt", "changed\n");

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OPS = ""
    otter.hook.add("on_git_operation", function(v)
      OPS = OPS .. v.op .. "|" .. (v.target or "") .. ";"
    end)
  )lua");
  REQUIRE(fx.app.git_panel_toggle());
  auto *panel = fx.app.git_panel_view();
  REQUIRE(panel != nullptr);
  pump_service_until(fx.app, [&] {
    return panel->rows().size() == 2 && panel->rows()[1].path == "a.txt";
  });
  REQUIRE(panel->select_row(1));

  execute_command(fx.app, "git_stage");
  pump_service_until(fx.app, [&] {
    return view["OPS"].get<std::string>().find("stage|a.txt;") !=
           std::string::npos;
  });

  patch_commit_prompt(fx.app, "hooked");
  execute_command(fx.app, "git_commit");
  pump_service_until(fx.app, [&] {
    return view["OPS"].get<std::string>().find("commit|;") != std::string::npos;
  });
  CHECK(view["OPS"].get<std::string>() == "stage|a.txt;commit|;");
}

TEST_CASE("git hooks: a conflicting stash pop emits on_git_conflict") {
  const auto root = make_git_repo("otter_l6_conflict_hook");
  force_branch_main(root);
  git_write(root / "a.txt", "one\ntwo\n");
  commit_all(root, "base");
  // A user stash whose hunk overlaps the commit that follows it.
  git_write(root / "a.txt", "one\nlocal\n");
  REQUIRE(otter::git::run(root, {"stash", "push", "-u", "-m", "conflict"},
                          otter::git::k_local_timeout)
              .ok());
  git_write(root / "a.txt", "one\ncommitted\n");
  commit_all(root, "move the line");

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    CONFLICT_OP, CONFLICT_TARGET, CONFLICT_OUT = "", "", ""
    otter.hook.add("on_git_conflict", function(v)
      CONFLICT_OP = v.op or ""
      CONFLICT_TARGET = v.target or ""
      CONFLICT_OUT = v.out or ""
    end)
  )lua");
  REQUIRE(fx.app.git_panel_toggle());
  auto *panel = fx.app.git_panel_view();
  REQUIRE(panel != nullptr);
  git_panel_goto(fx.app, panel, "Stash");
  pump_service_until(fx.app, [&] { return !panel->rows().empty(); });
  std::size_t stash_row = panel->rows().size();
  for (std::size_t i = 0; i < panel->rows().size(); ++i)
    if (panel->rows()[i].id == "stash@{0}")
      stash_row = i;
  REQUIRE(stash_row < panel->rows().size());
  REQUIRE(panel->select_row(stash_row));

  execute_command(fx.app, "git_stash_pop");
  pump_service_until(fx.app,
                     [&] { return view["CONFLICT_OP"].get<std::string>() ==
                                   "stash_pop"; });
  CHECK(view["CONFLICT_TARGET"].get<std::string>() == "stash@{0}");
  CHECK_FALSE(view["CONFLICT_OUT"].get<std::string>().empty());
  CHECK_FALSE(stash_empty(root)); // the conflicted entry is kept
}

TEST_CASE("git bindings: set_status_ttl validates its argument") {
  const auto root = make_git_repo("otter_l6_ttl_binding");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");

  Smart_app fx(root);
  CHECK_FALSE(script_value<bool>(*fx.app.script(),
                                 "return otter.git.set_status_ttl('1500')"));
  CHECK_FALSE(script_value<bool>(*fx.app.script(),
                                 "return otter.git.set_status_ttl(99)"));
  CHECK_FALSE(script_value<bool>(*fx.app.script(),
                                 "return otter.git.set_status_ttl(60001)"));
  CHECK(script_value<bool>(*fx.app.script(),
                           "return otter.git.set_status_ttl(1500)"));
  CHECK(fx.app.git_cache()->ttl() == std::chrono::milliseconds(1500));
}

TEST_CASE("git bindings: set_untracked_mode validates its argument") {
  const auto root = make_git_repo("otter_l6_untracked_binding");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");

  Smart_app fx(root);
  CHECK_FALSE(
      script_value<bool>(*fx.app.script(),
                         "return otter.git.set_untracked_mode('bogus')"));
  CHECK_FALSE(script_value<bool>(*fx.app.script(),
                                 "return otter.git.set_untracked_mode(1)"));
  CHECK(script_value<bool>(*fx.app.script(),
                           "return otter.git.set_untracked_mode('all')"));
  CHECK(fx.app.git_client()->untracked_mode() ==
        otter::git::Untracked_mode::all);

  // Repeating the current mode is a no-op: no dirty bump and no refetch.
  const std::uint64_t same_events = fx.app.git_cache()->events();
  CHECK(script_value<bool>(*fx.app.script(),
                           "return otter.git.set_untracked_mode('all')"));
  CHECK(fx.app.git_cache()->events() == same_events);

  const std::uint64_t events = fx.app.git_cache()->events();
  CHECK(script_value<bool>(*fx.app.script(),
                           "return otter.git.set_untracked_mode('normal')"));
  CHECK(fx.app.git_client()->untracked_mode() ==
        otter::git::Untracked_mode::normal);
  CHECK(fx.app.git_cache()->events() > events);
}

TEST_CASE("git config: history.all applies through a status emission") {
  const auto root = make_git_repo("otter_ext8_history_all_config");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  REQUIRE(otter::git::run(root, {"checkout", "-q", "-b", "side"},
                          otter::git::k_local_timeout)
              .ok());
  git_write(root / "side.txt", "side\n");
  commit_all(root, "side only");
  REQUIRE(otter::git::run(root, {"checkout", "-q", "main"},
                          otter::git::k_local_timeout)
              .ok());

  Smart_app fx(root);
  REQUIRE_FALSE(fx.app.git_client()->history_all());

  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script("otter.git.config.history = { all = true }");
  // mark_dirty() only bumps events(); the status job, its settle and the
  // resulting on_git_status emission are what apply the changed value. A
  // settle no longer bumps events (ref lists have their own TTLs), so wait
  // for the submitted read itself.
  fx.app.git_cache()->mark_dirty();
  pump_until_status_settle(fx.app);
  CHECK(fx.app.git_client()->history_all());

  // The same hook applies a changed false back through the setter.
  view.safe_script("otter.git.config.history = { all = false }");
  fx.app.git_cache()->mark_dirty();
  pump_until_status_settle(fx.app);
  CHECK_FALSE(fx.app.git_client()->history_all());
}

TEST_CASE("git config: an invalid history.all keeps an explicit setter") {
  const auto root = make_git_repo("otter_ext8_history_all_explicit");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");

  Smart_app fx(root);
  // The explicit choice runs first, while the config section is still empty:
  // the plugin's latch must not fight it afterwards.
  REQUIRE(script_value<bool>(*fx.app.script(),
                             "return otter.git.set_history_all(true)"));
  CHECK(fx.app.git_client()->history_all());

  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script("otter.git.config.history = { all = 'yes' }");
  // Wait for a real status settle (not just the synchronous mark_dirty event
  // bump): the on_git_status emission must actually run the plugin hook.
  fx.app.git_cache()->mark_dirty();
  pump_until_status_settle(fx.app);
  CHECK(fx.app.git_client()->history_all());

  // A missing section likewise leaves the explicit mode alone.
  view.safe_script("otter.git.config.history = {}");
  fx.app.git_cache()->mark_dirty();
  pump_until_status_settle(fx.app);
  CHECK(fx.app.git_client()->history_all());
}

TEST_CASE("git config: history.all latches an applied value against emissions") {
  const auto root = make_git_repo("otter_ext8_history_all_latch");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  // The plugin applies the config once; the latch remembers that value.
  view.safe_script("otter.git.config.history = { all = true }");
  fx.app.git_cache()->mark_dirty();
  pump_until_status_settle(fx.app);
  REQUIRE(fx.app.git_client()->history_all());

  // The user overrides the config explicitly. A later install sees the same
  // config value and the latch must skip the setter: the kernel stays false
  // (an unlatched hook would re-apply true during the next emission).
  REQUIRE(script_value<bool>(*fx.app.script(),
                             "return otter.git.set_history_all(false)"));
  CHECK_FALSE(fx.app.git_client()->history_all());

  // The status bytes are unchanged, so the install does not move install_seq;
  // an unlatched re-apply would still bump the log-cache generation.
  const std::uint64_t generation = fx.app.git_log_cache()->generation();
  fx.app.git_cache()->mark_dirty();
  pump_until_status_settle(fx.app);
  CHECK_FALSE(fx.app.git_client()->history_all());
  CHECK(fx.app.git_log_cache()->generation() == generation);
}

TEST_CASE("git bindings: set_history_all validates and same-value is a no-op") {
  const auto root = make_git_repo("otter_ext8_history_all_binding");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");

  Smart_app fx(root);
  REQUIRE(fx.app.git_log_cache() != nullptr);
  CHECK_FALSE(script_value<bool>(
      *fx.app.script(), "return otter.git.set_history_all('yes')"));
  CHECK_FALSE(fx.app.git_client()->history_all());
  CHECK(script_value<bool>(*fx.app.script(),
                           "return otter.git.set_history_all(true)"));
  CHECK(fx.app.git_client()->history_all());

  // Repeating the current scope is a no-op: no invalidation, no refetch.
  const std::uint64_t generation = fx.app.git_log_cache()->generation();
  const std::uint64_t submissions = fx.app.git_log_cache()->submissions();
  CHECK(script_value<bool>(*fx.app.script(),
                           "return otter.git.set_history_all(true)"));
  CHECK(fx.app.git_log_cache()->generation() == generation);
  CHECK(fx.app.git_log_cache()->submissions() == submissions);

  CHECK(script_value<bool>(*fx.app.script(),
                           "return otter.git.set_history_all(false)"));
  CHECK_FALSE(fx.app.git_client()->history_all());
  CHECK(fx.app.git_log_cache()->generation() > generation);
}

// ---------------------------------------------------------------------------
// G18-EXT2: a conflict event opens the first conflicted file
// ---------------------------------------------------------------------------

namespace {

// The UTF-8 spelling of a path, the way the bindings hand it to Lua.
std::string utf8_path(const std::filesystem::path &path) {
  const std::u8string text = path.u8string();
  return std::string(reinterpret_cast<const char *>(text.data()), text.size());
}

// The body of a Lua single-quoted string literal from arbitrary UTF-8 text:
// a Windows path's backslashes would otherwise read as escape sequences.
std::string lua_escape(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (const char c : text) {
    if (c == '\\' || c == '\'')
      out.push_back('\\');
    out.push_back(c);
  }
  return out;
}

// The absolute path the policy builds for one repo-relative status row. The
// product joins the UTF-8 root and the relative path, then normalizes in the
// App; normalize here the same way so the two compare equal on every host.
std::string repo_path(const otter::app::App &app, const char *relative) {
  REQUIRE(app.git_cache() != nullptr);
  REQUIRE(app.git_cache()->root().has_value());
  // Normalize like the App does (git reports the root with forward slashes;
  // the tab path is the native spelling), so the two compare equal on
  // Windows as well as POSIX.
  return utf8_path((*app.git_cache()->root() / relative).lexically_normal());
}

std::string active_tab_path(otter::app::App &app) {
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script("ACTIVE_PATH = otter.tab.active().path");
  return view["ACTIVE_PATH"].get<std::string>();
}

long long tab_count(otter::app::App &app) {
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script("TAB_COUNT = otter.tab.count()");
  return lua_integer(view, "TAB_COUNT");
}

// A `feature` branch that conflicts with `main` on every named file: both
// sides rewrite the same line, so a merge leaves each one unmerged.
void make_merge_conflict(const std::filesystem::path &root,
                         const std::vector<std::string> &files) {
  for (const std::string &file : files)
    git_write(root / file, "one\ntwo\n");
  commit_all(root, "base");
  REQUIRE(otter::git::run(root, {"checkout", "-q", "-b", "feature"},
                          otter::git::k_local_timeout)
              .ok());
  for (const std::string &file : files)
    git_write(root / file, "one\nfeature\n");
  commit_all(root, "feature edit");
  REQUIRE(otter::git::run(root, {"checkout", "-q", "main"},
                          otter::git::k_local_timeout)
              .ok());
  for (const std::string &file : files)
    git_write(root / file, "one\nmain\n");
  commit_all(root, "main edit");
}

// The PLAIN merge conflict text (the stashed branch appends a clause), so
// an exact match pins which branch of the state machine ran.
bool merge_conflict_notice(const otter::app::App &app) {
  const auto &history = app.notifications().history();
  return !history.empty() &&
         history.front().text ==
             "Merge conflicts — resolve them, then Commit to finish; or use "
             "Branches → Abort merge to discard the merge.";
}

// Merge `feature` through the panel and wait for the conflict notice: the
// latch is armed inside that callback.
void merge_feature(otter::app::App &app) {
  auto *panel = open_branches(app, 2);
  select_branch_row(panel, "feature");
  execute_command(app, "git_merge_branch");
  pump_service_until(app, [&] { return merge_conflict_notice(app); });
}

// Pump until one status read that carries the conflict rows settled after
// the call: the negative cases need a snapshot the policy could have acted
// on. A settle no longer bumps the event sequence, so wait on the submitted
// read itself.
void pump_until_conflict_install(otter::app::App &app) {
  for (int round = 0; round < 20; ++round) {
    app.git_refresh_status();
    pump_until_status_settle(app);
    if (unmerged_present(app))
      return;
  }
  FAIL("no conflict snapshot installed");
}

// Arm the policy and hand it one crafted snapshot. The real merge/pop flows
// are covered above; these cases pin the guards around the open.
void emit_git_conflict(otter::app::App &app) {
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script("otter.hook.emit('on_git_conflict', { op = 'merge', "
                   "target = 'feature', out = 'CONFLICT' })");
}

void emit_git_status_rows(otter::app::App &app, const std::string &rows) {
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script("otter.hook.emit('on_git_status', { files = " + rows +
                   " })");
}

void fire_conflict_with_rows(otter::app::App &app, const std::string &rows) {
  emit_git_conflict(app);
  emit_git_status_rows(app, rows);
}

// One openable unmerged row: both sides modified a.txt.
constexpr const char *kModifiedUnmergedRow =
    "{ { path = 'a.txt', index = 'U', worktree = 'U', unmerged = true } }";

// The whole history, not just the front: a later notice may have buried an
// "Open failed".
bool any_notice_contains(const otter::app::App &app, std::string_view part) {
  for (const auto &notice : app.notifications().history())
    if (notice.text.find(part) != std::string::npos)
      return true;
  return false;
}

} // namespace

TEST_CASE("git conflict: a merge conflict opens the first conflicted file") {
  const auto root = make_git_repo("otter_ext2_merge_first");
  force_branch_main(root);
  make_merge_conflict(root, {"a.txt"});

  Smart_app fx(root);
  const long long before = tab_count(fx.app);
  merge_feature(fx.app);
  pump_service_until(fx.app, [&] {
    return active_tab_path(fx.app) == repo_path(fx.app, "a.txt");
  });
  CHECK(active_tab_path(fx.app) == repo_path(fx.app, "a.txt"));
  CHECK(tab_count(fx.app) == before);
}

TEST_CASE("git conflict: only the first of two conflicted files opens") {
  const auto root = make_git_repo("otter_ext2_merge_two");
  force_branch_main(root);
  make_merge_conflict(root, {"a_first.txt", "b_second.txt"});

  Smart_app fx(root);
  const long long before = tab_count(fx.app);
  merge_feature(fx.app);
  pump_service_until(fx.app, [&] {
    return active_tab_path(fx.app) == repo_path(fx.app, "a_first.txt");
  });
  CHECK(tab_count(fx.app) == before);

  // Both rows are unmerged, and a further refetch carries them again: one
  // conflict event opens one file.
  REQUIRE(fx.app.git_cache()->get().has_value());
  std::size_t unmerged = 0;
  for (const otter::git::File_status &file :
       fx.app.git_cache()->get()->files)
    if (file.unmerged)
      ++unmerged;
  CHECK(unmerged == 2);

  pump_until_conflict_install(fx.app);
  CHECK(active_tab_path(fx.app) == repo_path(fx.app, "a_first.txt"));
  CHECK(tab_count(fx.app) == before);
}

TEST_CASE("git conflict: an open clean conflicted file is switched to") {
  const auto root = make_git_repo("otter_ext2_open_clean");
  force_branch_main(root);
  git_write(root / "other.txt", "other\n");
  make_merge_conflict(root, {"a.txt"});

  Smart_app fx(root);
  REQUIRE(fx.app.load_file(repo_path(fx.app, "a.txt")));
  REQUIRE(fx.app.load_file(repo_path(fx.app, "other.txt")));
  const long long before = tab_count(fx.app);
  REQUIRE(active_tab_path(fx.app) == repo_path(fx.app, "other.txt"));

  merge_feature(fx.app);
  pump_service_until(fx.app, [&] {
    return active_tab_path(fx.app) == repo_path(fx.app, "a.txt");
  });
  CHECK(active_tab_path(fx.app) == repo_path(fx.app, "a.txt"));
  CHECK(tab_count(fx.app) == before);
}

TEST_CASE("git conflict: an open modified conflicted file is left alone") {
  const auto root = make_git_repo("otter_ext2_open_modified");
  force_branch_main(root);
  git_write(root / "other.txt", "other\n");
  make_merge_conflict(root, {"a.txt"});

  Smart_app fx(root);
  REQUIRE(fx.app.load_file(repo_path(fx.app, "a.txt")));
  REQUIRE(fx.app.editor().on_text_input("X"));
  REQUIRE(fx.app.load_file(repo_path(fx.app, "other.txt")));
  const long long before = tab_count(fx.app);
  REQUIRE(active_tab_path(fx.app) == repo_path(fx.app, "other.txt"));

  merge_feature(fx.app);
  pump_until_conflict_install(fx.app);
  CHECK(active_tab_path(fx.app) == repo_path(fx.app, "other.txt"));
  CHECK(tab_count(fx.app) == before);
}

TEST_CASE("git conflict: a stash pop conflict opens the conflicted file") {
  const auto root = make_git_repo("otter_ext2_stash_pop");
  force_branch_main(root);
  git_write(root / "a.txt", "one\ntwo\n");
  commit_all(root, "base");
  // A user stash whose hunk overlaps the commit that follows it.
  git_write(root / "a.txt", "one\nlocal\n");
  REQUIRE(otter::git::run(root, {"stash", "push", "-u", "-m", "conflict"},
                          otter::git::k_local_timeout)
              .ok());
  git_write(root / "a.txt", "one\ncommitted\n");
  commit_all(root, "move the line");

  Smart_app fx(root);
  const long long before = tab_count(fx.app);
  REQUIRE(fx.app.git_panel_toggle());
  auto *panel = fx.app.git_panel_view();
  REQUIRE(panel != nullptr);
  git_panel_goto(fx.app, panel, "Stash");
  pump_service_until(fx.app, [&] { return !panel->rows().empty(); });
  std::size_t stash_row = panel->rows().size();
  for (std::size_t i = 0; i < panel->rows().size(); ++i)
    if (panel->rows()[i].id == "stash@{0}")
      stash_row = i;
  REQUIRE(stash_row < panel->rows().size());
  REQUIRE(panel->select_row(stash_row));

  execute_command(fx.app, "git_stash_pop");
  pump_service_until(fx.app, [&] {
    return active_tab_path(fx.app) == repo_path(fx.app, "a.txt");
  });
  CHECK(active_tab_path(fx.app) == repo_path(fx.app, "a.txt"));
  CHECK(tab_count(fx.app) == before);
}

namespace {

// A stash whose hunk overlaps the commit that follows it: applying or popping
// it leaves a.txt unmerged.
void make_stash_conflict(const std::filesystem::path &root) {
  force_branch_main(root);
  git_write(root / "a.txt", "one\ntwo\n");
  commit_all(root, "base");
  git_write(root / "a.txt", "one\nlocal\n");
  REQUIRE(otter::git::run(root, {"stash", "push", "-u", "-m", "conflict"},
                          otter::git::k_local_timeout)
              .ok());
  git_write(root / "a.txt", "one\ncommitted\n");
  commit_all(root, "move the line");
}

// A stash whose tracked hunk lands but whose untracked file collides with a
// file created after the stash: pop/apply exit 128 with no CONFLICT marker, so
// this exercises the ordinary-failure refresh path, not the conflict one.
void make_stash_untracked_collision(const std::filesystem::path &root) {
  force_branch_main(root);
  git_write(root / "c.txt", "one\n");
  commit_all(root, "base");
  git_write(root / "c.txt", "one\nlocal\n");
  git_write(root / "u.txt", "stashed\n");
  REQUIRE(otter::git::run(root, {"stash", "push", "-u", "-m", "untracked"},
                          otter::git::k_local_timeout)
              .ok());
  // A different untracked file now occupies the path the stash restores.
  git_write(root / "u.txt", "occupied\n");
}

// Open the Stash tab and select stash@{0}.
void select_stash_entry(otter::app::App &app) {
  REQUIRE(app.git_panel_toggle());
  auto *panel = app.git_panel_view();
  REQUIRE(panel != nullptr);
  git_panel_goto(app, panel, "Stash");
  pump_service_until(app, [&] { return !panel->rows().empty(); });
  std::size_t stash_row = panel->rows().size();
  for (std::size_t i = 0; i < panel->rows().size(); ++i)
    if (panel->rows()[i].id == "stash@{0}")
      stash_row = i;
  REQUIRE(stash_row < panel->rows().size());
  REQUIRE(panel->select_row(stash_row));
}

} // namespace

TEST_CASE("git conflict: a stash pop conflict reports unmerged rows") {
  const auto root = make_git_repo("otter_pkg_a_stash_pop_conflict");
  make_stash_conflict(root);

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    CONFLICT_OP, CONFLICT_TARGET, CONFLICT_OUT = "", "", ""
    otter.hook.add("on_git_conflict", function(v)
      CONFLICT_OP = v.op or ""
      CONFLICT_TARGET = v.target or ""
      CONFLICT_OUT = v.out or ""
    end)
  )lua");
  const long long before = tab_count(fx.app);
  select_stash_entry(fx.app);

  execute_command(fx.app, "git_stash_pop");
  pump_service_until(fx.app, [&] {
    return view["CONFLICT_OP"].get<std::string>() == "stash_pop";
  });
  CHECK(view["CONFLICT_TARGET"].get<std::string>() == "stash@{0}");
  CHECK_FALSE(view["CONFLICT_OUT"].get<std::string>().empty());
  // The refresh landed: the snapshot carries the unmerged row and the policy
  // opened the first conflicted file.
  pump_service_until(fx.app, [&] { return unmerged_present(fx.app); });
  pump_service_until(fx.app, [&] {
    return active_tab_path(fx.app) == repo_path(fx.app, "a.txt");
  });
  CHECK(active_tab_path(fx.app) == repo_path(fx.app, "a.txt"));
  CHECK(tab_count(fx.app) == before);
  CHECK_FALSE(stash_empty(root)); // the conflicted entry is kept
}

TEST_CASE("git conflict: a stash apply conflict reports unmerged rows") {
  const auto root = make_git_repo("otter_pkg_a_stash_apply_conflict");
  make_stash_conflict(root);

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    CONFLICT_OP, CONFLICT_TARGET, CONFLICT_OUT = "", "", ""
    otter.hook.add("on_git_conflict", function(v)
      CONFLICT_OP = v.op or ""
      CONFLICT_TARGET = v.target or ""
      CONFLICT_OUT = v.out or ""
    end)
  )lua");
  const long long before = tab_count(fx.app);
  select_stash_entry(fx.app);

  execute_command(fx.app, "git_stash_apply");
  pump_service_until(fx.app, [&] {
    return view["CONFLICT_OP"].get<std::string>() == "stash_apply";
  });
  CHECK(view["CONFLICT_TARGET"].get<std::string>() == "stash@{0}");
  CHECK_FALSE(view["CONFLICT_OUT"].get<std::string>().empty());
  pump_service_until(fx.app, [&] { return unmerged_present(fx.app); });
  pump_service_until(fx.app, [&] {
    return active_tab_path(fx.app) == repo_path(fx.app, "a.txt");
  });
  CHECK(active_tab_path(fx.app) == repo_path(fx.app, "a.txt"));
  CHECK(tab_count(fx.app) == before);
  CHECK_FALSE(stash_empty(root)); // apply never drops the entry
}

TEST_CASE("git stash pop: an untracked collision refreshes the status") {
  const auto root = make_git_repo("otter_pkg_a_stash_pop_untracked");
  make_stash_untracked_collision(root);

  Smart_app fx(root);
  // Prove the plugin's explicit refresh is what advances the snapshot. A high
  // TTL removes the periodic tick, and clearing the .git watches removes the
  // watcher route (the pop rewrites the index, which would otherwise mark the
  // snapshot dirty on its own); only refresh_status() can submit now.
  REQUIRE(script_value<bool>(*fx.app.script(),
                             "return otter.git.set_status_ttl(60000)"));
  select_stash_entry(fx.app);
  auto *panel = fx.app.git_panel_view();
  REQUIRE(panel != nullptr);
  pump_service_until(fx.app, [&] { return !fx.app.git_cache()->in_flight(); });
  fx.app.git_clear_watches_for_test();
  const std::uint64_t installs = fx.app.git_cache()->install_seq();

  execute_command(fx.app, "git_stash_pop");
  // The tracked hunk landed even though the pop failed on the untracked
  // collision (exit 128, no CONFLICT marker): the snapshot and the panel must
  // follow.
  pump_service_until(fx.app, [&] {
    const auto snapshot = fx.app.git_cache()->get();
    if (!snapshot)
      return false;
    for (const otter::git::File_status &file : snapshot->files)
      if (file.path == "c.txt" &&
          file.worktree == otter::git::Change::modified)
        return true;
    return false;
  });
  CHECK(fx.app.git_cache()->install_seq() > installs);
  git_panel_goto(fx.app, panel, "Status");
  pump_service_until(fx.app, [&] {
    for (const auto &row : panel->rows())
      if (!row.header && row.path == "c.txt" && row.worktree == 'M')
        return true;
    return false;
  });
  CHECK(error_notice_mentions(fx.app, "could not restore untracked files"));
  CHECK_FALSE(stash_empty(root)); // the failed pop keeps the entry
}

TEST_CASE("git stash apply: an untracked collision refreshes the status") {
  const auto root = make_git_repo("otter_pkg_a_stash_apply_untracked");
  make_stash_untracked_collision(root);

  Smart_app fx(root);
  // Same causality as the pop case: no TTL tick and no .git watcher may
  // advance the snapshot, so only the plugin's refresh_status() can.
  REQUIRE(script_value<bool>(*fx.app.script(),
                             "return otter.git.set_status_ttl(60000)"));
  select_stash_entry(fx.app);
  auto *panel = fx.app.git_panel_view();
  REQUIRE(panel != nullptr);
  pump_service_until(fx.app, [&] { return !fx.app.git_cache()->in_flight(); });
  fx.app.git_clear_watches_for_test();
  const std::uint64_t installs = fx.app.git_cache()->install_seq();

  execute_command(fx.app, "git_stash_apply");
  pump_service_until(fx.app, [&] {
    const auto snapshot = fx.app.git_cache()->get();
    if (!snapshot)
      return false;
    for (const otter::git::File_status &file : snapshot->files)
      if (file.path == "c.txt" &&
          file.worktree == otter::git::Change::modified)
        return true;
    return false;
  });
  CHECK(fx.app.git_cache()->install_seq() > installs);
  git_panel_goto(fx.app, panel, "Status");
  pump_service_until(fx.app, [&] {
    for (const auto &row : panel->rows())
      if (!row.header && row.path == "c.txt" && row.worktree == 'M')
        return true;
    return false;
  });
  CHECK(error_notice_mentions(fx.app, "could not restore untracked files"));
  CHECK_FALSE(stash_empty(root)); // apply never drops the entry
}

TEST_CASE("git conflict: conflict.auto_open = false opens nothing") {
  const auto root = make_git_repo("otter_ext2_disabled");
  force_branch_main(root);
  make_merge_conflict(root, {"a.txt"});

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script("otter.git.config.conflict = { auto_open = false }");
  const long long before = tab_count(fx.app);
  merge_feature(fx.app);
  pump_until_conflict_install(fx.app);
  CHECK(active_tab_path(fx.app).empty());
  CHECK(tab_count(fx.app) == before);
}

TEST_CASE("git conflict: two unmerged-free snapshots still open the file") {
  const auto root = make_git_repo("otter_ext2_late_rows");
  force_branch_main(root);
  make_merge_conflict(root, {"a.txt"});

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    otter.hook.add("on_git_conflict", function()
      -- Two installs without unmerged rows land before the real one.
      otter.hook.emit("on_git_status", { files = {} })
      otter.hook.emit("on_git_status", { files = {} })
    end)
  )lua");
  merge_feature(fx.app);
  pump_service_until(fx.app, [&] {
    return active_tab_path(fx.app) == repo_path(fx.app, "a.txt");
  });
  CHECK(active_tab_path(fx.app) == repo_path(fx.app, "a.txt"));
}

TEST_CASE("git conflict: three unmerged-free snapshots drop the latch") {
  const auto root = make_git_repo("otter_ext2_dropped");
  force_branch_main(root);
  make_merge_conflict(root, {"a.txt"});

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    otter.hook.add("on_git_conflict", function()
      for _ = 1, 3 do
        otter.hook.emit("on_git_status", { files = {} })
      end
    end)
  )lua");
  const long long before = tab_count(fx.app);
  merge_feature(fx.app);
  pump_until_conflict_install(fx.app);
  CHECK(active_tab_path(fx.app).empty());
  CHECK(tab_count(fx.app) == before);
}

TEST_CASE("git conflict: a missing auto_open falls back to true") {
  const auto root = make_git_repo("otter_ext2_default_nil");
  force_branch_main(root);
  make_merge_conflict(root, {"a.txt"});

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script("otter.git.config.conflict = { auto_open = nil }");
  const long long before = tab_count(fx.app);
  merge_feature(fx.app);
  pump_service_until(fx.app, [&] {
    return active_tab_path(fx.app) == repo_path(fx.app, "a.txt");
  });
  CHECK(active_tab_path(fx.app) == repo_path(fx.app, "a.txt"));
  CHECK(tab_count(fx.app) == before);
}

TEST_CASE("git conflict: a non-boolean auto_open falls back to true") {
  const auto root = make_git_repo("otter_ext2_default_type");
  force_branch_main(root);
  make_merge_conflict(root, {"a.txt"});

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script("otter.git.config.conflict = { auto_open = 'no' }");
  const long long before = tab_count(fx.app);
  merge_feature(fx.app);
  pump_service_until(fx.app, [&] {
    return active_tab_path(fx.app) == repo_path(fx.app, "a.txt");
  });
  CHECK(active_tab_path(fx.app) == repo_path(fx.app, "a.txt"));
  CHECK(tab_count(fx.app) == before);
}

TEST_CASE("git conflict: an open prompt keeps the keyboard") {
  const auto root = make_git_repo("otter_ext2_prompt_busy");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script("otter.prompt.ask('Q', function() end)");
  view.safe_script("STATE_NOW = otter.state.current()");
  REQUIRE(view["STATE_NOW"].get<std::string>() == "prompt");
  const long long before = tab_count(fx.app);
  fire_conflict_with_rows(fx.app, kModifiedUnmergedRow);
  CHECK(active_tab_path(fx.app).empty());
  CHECK(tab_count(fx.app) == before);
}

TEST_CASE("git conflict: a focused terminal keeps the keyboard") {
  const auto root = make_git_repo("otter_ext2_terminal_busy");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    assert(otter.panel.show("terminal"))
    assert(otter.panel.focus("terminal"))
    TERM_KIND = otter.panel.kind(otter.panel.focused())
    TERM_STATE = otter.state.current()
  )lua");
  REQUIRE(view["TERM_KIND"].get<std::string>() == "terminal");
  // The focused terminal holds the keyboard through its panel kind, not a
  // redirect state: the active state is normal mode, which the state list
  // does not enumerate.
  CHECK(view["TERM_STATE"].get<std::string>() == "normal");
  const long long before = tab_count(fx.app);
  fire_conflict_with_rows(fx.app, kModifiedUnmergedRow);
  CHECK(active_tab_path(fx.app).empty());
  CHECK(tab_count(fx.app) == before);
}

TEST_CASE("git conflict: an open redirect list panel keeps the keyboard") {
  const auto root = make_git_repo("otter_ext2_panel_busy");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    assert(otter.font.open_picker())
    PANEL_STATE = otter.state.current()
  )lua");
  REQUIRE(view["PANEL_STATE"].get<std::string>() == "panel");
  const long long before = tab_count(fx.app);
  fire_conflict_with_rows(fx.app, kModifiedUnmergedRow);
  CHECK(active_tab_path(fx.app).empty());
  CHECK(tab_count(fx.app) == before);
}

TEST_CASE("git conflict: a workspace switch drops the latched event") {
  const auto root = make_git_repo("otter_ext2_switch_a");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  const auto other = make_git_repo("otter_ext2_switch_b");
  force_branch_main(other);
  git_write(other / "b.txt", "two\n");
  commit_all(other, "base");

  Smart_app fx(root);
  const std::string target = repo_path(fx.app, "a.txt");
  const long long before = tab_count(fx.app);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  // Arm on repository A, then move the workspace away BEFORE the snapshot
  // naming A's conflicted row arrives. The plugin clears the latch lazily,
  // when the next install compares its root with the current workspace.
  emit_git_conflict(fx.app);
  view.safe_script("assert(otter.workspace.set_root('" +
                   lua_escape(utf8_path(other)) + "'))");
  emit_git_status_rows(fx.app, kModifiedUnmergedRow);
  CHECK(active_tab_path(fx.app) != target);
  CHECK(tab_count(fx.app) == before);
  CHECK_FALSE(any_notice_contains(fx.app, "Open failed"));
}

TEST_CASE("git conflict: a UD row opens because the file still exists") {
  const auto root = make_git_repo("otter_ext2_ud_open");
  force_branch_main(root);
  git_write(root / "a_deleted.txt", "one\ntwo\n");
  commit_all(root, "base");
  REQUIRE(otter::git::run(root, {"checkout", "-q", "-b", "feature"},
                          otter::git::k_local_timeout)
              .ok());
  REQUIRE(otter::git::run(root, {"rm", "-q", "a_deleted.txt"},
                          otter::git::k_local_timeout)
              .ok());
  commit_all(root, "feature deletes");
  REQUIRE(otter::git::run(root, {"checkout", "-q", "main"},
                          otter::git::k_local_timeout)
              .ok());
  git_write(root / "a_deleted.txt", "one\nmain\n");
  commit_all(root, "main edits");

  // feature deleted the file while main modified it, so the merge leaves a
  // UD row: index "U", worktree "D". Only the worktree letter says the
  // incoming side deleted; main's version is still on disk, so the row is
  // openable and must not be skipped.
  Smart_app fx(root);
  const long long before = tab_count(fx.app);
  merge_feature(fx.app);
  pump_service_until(fx.app, [&] {
    return active_tab_path(fx.app) == repo_path(fx.app, "a_deleted.txt");
  });
  CHECK(active_tab_path(fx.app) == repo_path(fx.app, "a_deleted.txt"));
  CHECK(tab_count(fx.app) == before);
  CHECK_FALSE(any_notice_contains(fx.app, "Open failed"));
}

TEST_CASE("git conflict: a DD-only conflict drops the latch") {
  const auto root = make_git_repo("otter_ext2_dd_latch");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  // A real DD row names a path that is gone from the worktree, so drop the
  // file to keep the crafted snapshot faithful: an unfiltered open would hit
  // "Open failed".
  std::filesystem::remove(root / "a.txt");

  // Only a both-deleted row (index "D", worktree "D") has no worktree file.
  // Git's plain both-delete merge is clean, and the rename/rename merge that
  // does carry a DD row adds openable AU/UA rows beside it, so the snapshot
  // here is crafted to isolate the DD filter (like the sibling crafted-row
  // cases).
  Smart_app fx(root);
  const long long before = tab_count(fx.app);
  fire_conflict_with_rows(
      fx.app,
      "{ { path = 'a.txt', index = 'D', worktree = 'D', unmerged = true } }");
  CHECK(active_tab_path(fx.app).empty());
  CHECK(tab_count(fx.app) == before);
  CHECK_FALSE(any_notice_contains(fx.app, "Open failed"));

  // The latch is already gone: a later snapshot carrying a normal openable
  // unmerged row must not open it either.
  emit_git_status_rows(
      fx.app,
      "{ { path = 'a.txt', index = 'U', worktree = 'U', unmerged = true } }");
  CHECK(active_tab_path(fx.app).empty());
  CHECK(tab_count(fx.app) == before);
  CHECK_FALSE(any_notice_contains(fx.app, "Open failed"));
}

// ---------------------------------------------------------------------------
// G18-EXT11: rebase onto the selected Branches row
// ---------------------------------------------------------------------------

namespace {

std::string branch_ref(const std::filesystem::path &root,
                       const std::string &name) {
  return git_text(root, {"rev-parse", "refs/heads/" + name});
}

// `feature` one commit ahead of base and `main` one commit ahead on another
// file, with `feature` checked out: rebasing feature onto main replays its
// commit and moves the feature ref.
void make_rebase_divergence(const std::filesystem::path &root) {
  git_write(root / "base.txt", "base\n");
  commit_all(root, "base");
  REQUIRE(otter::git::run(root, {"checkout", "-q", "-b", "feature"},
                          otter::git::k_local_timeout)
              .ok());
  git_write(root / "feature.txt", "feature\n");
  commit_all(root, "feature work");
  REQUIRE(otter::git::run(root, {"checkout", "-q", "main"},
                          otter::git::k_local_timeout)
              .ok());
  git_write(root / "main.txt", "main\n");
  commit_all(root, "main work");
  REQUIRE(otter::git::run(root, {"checkout", "-q", "feature"},
                          otter::git::k_local_timeout)
              .ok());
}

// `feature` sits directly on `main` (main is its parent), with `feature`
// checked out: rebasing it onto main is the "already up to date" no-op.
void make_rebase_up_to_date(const std::filesystem::path &root) {
  git_write(root / "base.txt", "base\n");
  commit_all(root, "base");
  REQUIRE(otter::git::run(root, {"checkout", "-q", "-b", "feature"},
                          otter::git::k_local_timeout)
              .ok());
  git_write(root / "feature.txt", "feature\n");
  commit_all(root, "feature work");
}

// Both sides rewrite the same line, with `feature` checked out: rebasing it
// onto main leaves a.txt unmerged.
void make_rebase_conflict(const std::filesystem::path &root) {
  git_write(root / "a.txt", "one\ntwo\n");
  commit_all(root, "base");
  REQUIRE(otter::git::run(root, {"checkout", "-q", "-b", "feature"},
                          otter::git::k_local_timeout)
              .ok());
  git_write(root / "a.txt", "one\nfeature\n");
  commit_all(root, "feature edit");
  REQUIRE(otter::git::run(root, {"checkout", "-q", "main"},
                          otter::git::k_local_timeout)
              .ok());
  git_write(root / "a.txt", "one\nmain\n");
  commit_all(root, "main edit");
  REQUIRE(otter::git::run(root, {"checkout", "-q", "feature"},
                          otter::git::k_local_timeout)
              .ok());
}

// The cache's raw snapshot never carries the in-progress flags (a porcelain
// header has no operation field); only otter.git.status() fills them with a
// live probe of the git dir. Ask Lua for the same answer the plugin sees:
// rebase-merge and rebase-apply spellings both count.
bool git_rebasing(otter::app::App &app) {
  sol::state_view view(app.script()->lua_state()->raw());
  return view.safe_script(
                 "local s = otter.git.status()\n"
                 "return s ~= nil and s.branch ~= nil and "
                 "s.branch.rebasing == true")
      .get<bool>();
}

// The current branch's row carries the "* " prefix, so the shared helper
// cannot reach it; select by the row's NAME instead.
void select_branch_row_by_name(otter::ui::Git_view *panel,
                               const std::string &name) {
  for (std::size_t i = 0; i < panel->rows().size(); ++i) {
    if (panel->rows()[i].name != name)
      continue;
    REQUIRE(panel->select_row(i));
    return;
  }
  FAIL("branch row not found");
}

// The confirmation card: exact title and labels, then Rebase.
void confirm_rebase(otter::app::App &app, const std::string &target) {
  pump_service_until(app, [&] { return app.popup_action_count() == 2; });
  CHECK(app.popup_front_title() == "Rebase onto " + target + "?");
  const std::vector<std::string> labels = app.popup_action_labels();
  REQUIRE(labels.size() == 2);
  CHECK(labels[0] == "Rebase");
  CHECK(labels[1] == "Cancel");
  app.popup_run_action(0);
}

} // namespace

TEST_CASE("git rebase: a clean rebase replays the current branch and records "
          "one undo") {
  const auto root = make_git_repo("otter_ext11_rebase_clean");
  force_branch_main(root);
  make_rebase_divergence(root);
  const std::string old_feature = branch_ref(root, "feature");

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OP, OTARGET = "", ""
    otter.hook.add("on_git_operation", function(v)
      OP = v.op or ""
      OTARGET = v.target or ""
    end)
  )lua");
  auto *panel = open_branches(fx.app, 2);
  select_branch_row(panel, "main");
  execute_command(fx.app, "git_rebase_branch");
  confirm_rebase(fx.app, "main");
  pump_service_until(fx.app,
                     [&] { return notice_contains(fx.app, "Rebased feature"); });

  const std::string new_feature = branch_ref(root, "feature");
  CHECK(new_feature != old_feature);
  CHECK(git_head_oid(root) == new_feature);
  CHECK(read_bytes(root / "feature.txt") == "feature\n");
  CHECK(read_bytes(root / "main.txt") == "main\n");
  CHECK(view["OP"].get<std::string>() == "rebase");
  CHECK(view["OTARGET"].get<std::string>() == "main");
  pump_service_until(fx.app, [&] {
    const auto &status = fx.app.git_cache()->get();
    return status.has_value() && status->branch.head == "feature";
  });
  CHECK_FALSE(git_rebasing(fx.app));

  // The history move is recorded after two async capture_state probes
  // (branch and HEAD), so poll with the undo itself instead of a fixed
  // clock: an empty stack only warns, and once the record lands the soft
  // reset returns the feature ref to its pre-rebase commit.
  pump_service_until(fx.app, [&] {
    execute_command(fx.app, "git_undo");
    return branch_ref(root, "feature") == old_feature;
  });
  CHECK(git_head_oid(root) == old_feature);
}

TEST_CASE("git rebase: a target the branch already contains is a no-op") {
  const auto root = make_git_repo("otter_ext11_rebase_up_to_date");
  force_branch_main(root);
  make_rebase_up_to_date(root);
  const std::string feature_oid = git_head_oid(root);

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OPS = 0
    otter.hook.add("on_git_operation", function() OPS = OPS + 1 end)
  )lua");
  auto *panel = open_branches(fx.app, 2);
  select_branch_row(panel, "main");
  execute_command(fx.app, "git_rebase_branch");
  confirm_rebase(fx.app, "main");
  pump_service_until(fx.app, [&] {
    return notice_contains(fx.app, "Already up to date");
  });

  // No history move: the ref and HEAD stay, no undo record, no hook.
  CHECK(git_head_oid(root) == feature_oid);
  CHECK(branch_ref(root, "feature") == feature_oid);
  CHECK(view["OPS"].get<int>() == 0);
  CHECK(wait_nothing_to_undo(fx.app));
  CHECK_FALSE(git_rebasing(fx.app));
}

TEST_CASE("git rebase: a conflict leaves the rebase in progress and abort "
          "restores the branch") {
  const auto root = make_git_repo("otter_ext11_rebase_conflict");
  force_branch_main(root);
  make_rebase_conflict(root);
  const std::string feature_oid = git_head_oid(root);

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    COP, CTARGET, OPS = "", "", 0
    otter.hook.add("on_git_conflict", function(v)
      COP = v.op or ""
      CTARGET = v.target or ""
    end)
    otter.hook.add("on_git_operation", function() OPS = OPS + 1 end)
  )lua");
  auto *panel = open_branches(fx.app, 2);
  select_branch_row(panel, "main");
  execute_command(fx.app, "git_rebase_branch");
  confirm_rebase(fx.app, "main");
  pump_service_until(fx.app,
                     [&] { return notice_contains(fx.app, "Rebase conflicts"); });

  pump_service_until(fx.app, [&] { return git_rebasing(fx.app); });
  CHECK(git_rebasing(fx.app)); // rebase-merge or rebase-apply, both report
  CHECK(view["COP"].get<std::string>() == "rebase");
  CHECK(view["CTARGET"].get<std::string>() == "main");
  CHECK(view["OPS"].get<int>() == 0); // no operation hook on a conflict
  pump_service_until(fx.app, [&] { return unmerged_present(fx.app); });
  pump_service_until(fx.app, [&] {
    return active_tab_path(fx.app) == repo_path(fx.app, "a.txt");
  });
  CHECK(active_tab_path(fx.app) == repo_path(fx.app, "a.txt"));
  CHECK(wait_nothing_to_undo(fx.app)); // a conflict records no undo

  // Abort through the card: HEAD and the index return to pre-rebase, the
  // rebase operation flag clears and no operation hook fires.
  execute_command(fx.app, "git_rebase_abort");
  pump_service_until(fx.app, [&] { return fx.app.popup_action_count() == 2; });
  CHECK(fx.app.popup_front_title() == "Abort rebase?");
  CHECK(fx.app.popup_front_body() ==
        "Uncommitted conflict resolutions will be lost.");
  const std::vector<std::string> labels = fx.app.popup_action_labels();
  REQUIRE(labels.size() == 2);
  CHECK(labels[0] == "Abort");
  CHECK(labels[1] == "Cancel");
  fx.app.popup_run_action(0);
  pump_service_until(fx.app,
                     [&] { return notice_contains(fx.app, "Rebase aborted"); });
  CHECK(git_head_oid(root) == feature_oid);
  pump_service_until(fx.app, [&] { return !unmerged_present(fx.app); });
  pump_service_until(fx.app, [&] { return !git_rebasing(fx.app); });
  CHECK_FALSE(git_rebasing(fx.app));
  CHECK(view["OPS"].get<int>() == 0);
}

TEST_CASE("git rebase: a dirty tree passes git's refusal through untouched "
          "even with rebase.autoStash on") {
  const auto root = make_git_repo("otter_ext11_rebase_dirty");
  force_branch_main(root);
  make_rebase_divergence(root);
  // A user's global default must not turn the refusal into an autostash:
  // the command passes --no-autostash, so git still refuses a dirty tree.
  REQUIRE(otter::git::run(root, {"config", "rebase.autoStash", "true"},
                          otter::git::k_local_timeout)
              .ok());
  const std::string old_feature = branch_ref(root, "feature");
  git_write(root / "base.txt", "dirty\n");

  Smart_app fx(root);
  auto *panel = open_branches(fx.app, 2);
  select_branch_row(panel, "main");
  execute_command(fx.app, "git_rebase_branch");
  confirm_rebase(fx.app, "main");
  pump_service_until(fx.app,
                     [&] { return notice_contains(fx.app, "cannot rebase"); });

  CHECK(branch_ref(root, "feature") == old_feature);
  CHECK(git_head_oid(root) == old_feature);
  CHECK(read_bytes(root / "base.txt") == "dirty\n");
  CHECK(wait_nothing_to_undo(fx.app));
}

TEST_CASE("git rebase: cancelling the card writes nothing") {
  const auto root = make_git_repo("otter_ext11_rebase_cancel");
  force_branch_main(root);
  make_rebase_divergence(root);
  const std::string old_feature = branch_ref(root, "feature");

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OPS = 0
    otter.hook.add("on_git_operation", function() OPS = OPS + 1 end)
  )lua");
  auto *panel = open_branches(fx.app, 2);
  select_branch_row(panel, "main");
  execute_command(fx.app, "git_rebase_branch");
  pump_service_until(fx.app, [&] { return fx.app.popup_action_count() == 2; });
  CHECK(fx.app.popup_front_title() == "Rebase onto main?");
  fx.app.popup_run_action(1); // Cancel

  CHECK(fx.app.popup_count() == 0);
  CHECK(branch_ref(root, "feature") == old_feature);
  CHECK(git_head_oid(root) == old_feature);
  CHECK(view["OPS"].get<int>() == 0);
  CHECK(wait_nothing_to_undo(fx.app));
}

TEST_CASE("git rebase: selecting the current branch warns without a card") {
  const auto root = make_git_repo("otter_ext11_rebase_self");
  force_branch_main(root);
  make_rebase_divergence(root);

  Smart_app fx(root);
  auto *panel = open_branches(fx.app, 2);
  select_branch_row_by_name(panel, "feature");
  execute_command(fx.app, "git_rebase_branch");
  pump_service_until(fx.app, [&] {
    return notice_contains(fx.app, "Cannot rebase feature onto itself");
  });
  CHECK(fx.app.popup_count() == 0);
}

TEST_CASE("git rebase: abort without a rebase passes git's text through") {
  const auto root = make_git_repo("otter_ext11_rebase_abort_none");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  const std::string head_before = git_head_oid(root);

  Smart_app fx(root);

  // Same client environment as the command (LC_ALL=C is injected by the
  // runner): take the exact 128 text, compared whole rather than by a
  // substring any truncated message could still satisfy. Notifications
  // flattens every newline into a space before storing the message, so the
  // probe is flattened with the same rule — a two-line refusal (a "hint:"
  // line, say) would otherwise never compare equal.
  const auto probe = otter::git::run(root, {"rebase", "--abort"},
                                     otter::git::k_local_timeout);
  REQUIRE_FALSE(probe.ok());
  REQUIRE(probe.exit_code == 128);
  std::string refusal = probe.err;
  for (char &c : refusal)
    if (c == '\n' || c == '\r')
      c = ' ';
  REQUIRE_FALSE(refusal.empty());

  execute_command(fx.app, "git_rebase_abort");
  pump_service_until(fx.app, [&] { return fx.app.popup_action_count() == 2; });
  CHECK(fx.app.popup_front_title() == "Abort rebase?");
  // The card itself is already in the history; the refusal lands later as a
  // NEW message, so wait for a newer entry rather than for "not empty".
  const std::uint64_t card_id = fx.app.notifications().history().front().id;
  fx.app.popup_run_action(0);
  pump_service_until(fx.app, [&] {
    const auto &history = fx.app.notifications().history();
    return !history.empty() && history.front().id != card_id;
  });
  // The newest posted message carries git's own text, whole. The history
  // front is the authoritative answer: the visible notice can be shadowed by
  // a sticky higher-priority message, and waiting on it would turn that into
  // a timeout instead of a readable failure.
  CHECK(fx.app.notifications().history().front().text == refusal);
  // No assertion on the visible lane on purpose: which message the status
  // bar shows follows the promotion rule, so a pre-existing sticky error of
  // a higher priority would shadow the refusal. The visible notice is not
  // the authority here and asserting on it would only make this case
  // fragile.
  CHECK(git_head_oid(root) == head_before);
}

TEST_CASE("git rebase: rebasing while a rebase is in progress stops with the "
          "recovery guidance") {
  const auto root = make_git_repo("otter_ext11_rebase_again");
  force_branch_main(root);
  make_rebase_conflict(root);

  Smart_app fx(root);
  auto *panel = open_branches(fx.app, 2);
  select_branch_row(panel, "main");
  execute_command(fx.app, "git_rebase_branch");
  confirm_rebase(fx.app, "main");
  pump_service_until(fx.app,
                     [&] { return notice_contains(fx.app, "Rebase conflicts"); });
  REQUIRE(git_rebasing(fx.app));
  const std::string stopped_head = git_head_oid(root);

  // A second rebase starts no work: git refuses (128, "already a rebase"
  // names either backend's directory) and the plugin adds the resolve /
  // Abort rebase exits on top of the original text.
  select_branch_row(panel, "main");
  execute_command(fx.app, "git_rebase_branch");
  confirm_rebase(fx.app, "main");
  pump_service_until(fx.app, [&] {
    return notice_contains(fx.app, "already a rebase");
  });
  CHECK(notice_contains(fx.app, "Abort rebase"));
  CHECK(git_head_oid(root) == stopped_head);
  CHECK(git_rebasing(fx.app));
}

TEST_CASE("git rebase: a rebase in flight refuses rebase, smart and undo") {
  const auto root = make_git_repo("otter_ext11_rebase_in_flight");
  force_branch_main(root);
  make_rebase_divergence(root);
  const std::string old_feature = branch_ref(root, "feature");

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  // Hold the rebase submission so it stays in flight: the completion is
  // delivered by the test, not by git. The capture_state probes still
  // delegate to the real runner.
  view.safe_script(R"lua(
    local real_run = otter.git.run_async
    HELD = nil
    REBASE_ARGV = ""
    otter.git.run_async = function(args, cb)
      if args[1] == "rebase" and args[2] ~= "--abort" then
        HELD = cb
        REBASE_ARGV = table.concat(args, " ")
        return 1
      end
      return real_run(args, cb)
    end
  )lua");
  auto *panel = open_branches(fx.app, 2);
  select_branch_row(panel, "main");
  execute_command(fx.app, "git_rebase_branch");
  confirm_rebase(fx.app, "main");
  pump_service_until(
      fx.app, [&] { return lua_type(view, "HELD") == sol::type::function; });
  // --no-autostash rides the argv, so a global autoStash cannot change it.
  CHECK(view["REBASE_ARGV"].get<std::string>() == "rebase --no-autostash main");

  // A second rebase refuses at the entry gate without opening a card.
  select_branch_row(panel, "main");
  execute_command(fx.app, "git_rebase_branch");
  CHECK(fx.app.popup_count() == 0);
  CHECK(notice_contains(fx.app, "Another git operation is in progress"));

  // The smart checkout refuses at begin_smart, before its probe or a stash.
  select_branch_row(panel, "main");
  execute_command(fx.app, "git_checkout_branch");
  CHECK(fx.app.popup_count() == 0);
  CHECK(notice_contains(fx.app, "Another git operation is in progress"));
  CHECK(stash_empty(root));

  // Undo refuses at run_history; the stack was never touched.
  execute_command(fx.app, "git_undo");
  CHECK(notice_contains(fx.app, "Another git operation is in progress"));

  // No write escaped while the latch was held.
  CHECK(branch_ref(root, "feature") == old_feature);
  CHECK(git_head_oid(root) == old_feature);
  CHECK(git_text(root, {"status", "--porcelain"}).empty());

  // A timed-out completion clears the latch (the warning names the recovery),
  // and a fresh rebase is accepted again.
  sol::table result = view.create_table();
  result["code"] = -1;
  result["out"] = "";
  result["err"] = "";
  result["cancelled"] = false;
  result["timed_out"] = true;
  view["HELD"].get<sol::function>()(result);
  pump_service_until(
      fx.app, [&] { return notice_contains(fx.app, "Rebase timed out"); });
  CHECK(notice_contains(fx.app, "Abort rebase"));
  select_branch_row(panel, "main");
  execute_command(fx.app, "git_rebase_branch");
  pump_service_until(fx.app, [&] { return fx.app.popup_action_count() == 2; });
  CHECK(fx.app.popup_front_title() == "Rebase onto main?");
  fx.app.popup_run_action(1); // Cancel: the real rebase never runs
}

TEST_CASE("git bindings: repo_root answers the bound root or an empty "
          "string") {
  const auto root = make_git_repo("otter_ext2_repo_root");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");

  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", "1");
  const otter::test::Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");

  {
    const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                                root.string().c_str());
    otter::app::App app;
    REQUIRE(app.script() != nullptr);
    pump_service_until(app,
                       [&] { return app.git_cache()->root().has_value(); });
    sol::state_view view(app.script()->lua_state()->raw());
    view.safe_script("ROOT_NOW = otter.git.repo_root()");
    CHECK(view["ROOT_NOW"].get<std::string>() ==
          utf8_path(*app.git_cache()->root()));
  }

  // Outside a repository the kernel binds nothing: the getter is a silent "".
  {
    const std::string dir =
        otter::test::fresh_temp_dir("otter_ext2_repo_root_none");
    std::filesystem::create_directories(dir);
    const otter::test::Scoped_env_var workspace("OTTER_ROOT", dir.c_str());
    otter::app::App app;
    REQUIRE(app.script() != nullptr);
    pump_service_until(app, [&] { return app.git_install_count() >= 1; });
    sol::state_view view(app.script()->lua_state()->raw());
    view.safe_script("ROOT_NONE = otter.git.repo_root()");
    CHECK(view["ROOT_NONE"].get<std::string>().empty());
  }
}

// ---------------------------------------------------------------------------
// G18-EXT6: single-commit revert from the History tab
// ---------------------------------------------------------------------------

TEST_CASE("git revert: a History row adds a revert commit") {
  const auto root = make_git_repo("otter_ext6_revert_clean");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  git_write(root / "a.txt", "two\n");
  commit_all(root, "first");
  const std::string first_oid = git_head_oid(root);
  // A later commit on another file: reverting `first` stays a clean patch.
  git_write(root / "other.txt", "other\n");
  commit_all(root, "second");
  const std::string before_oid = git_head_oid(root);

  Smart_app fx(root);
  REQUIRE(fx.app.git_panel_toggle());
  auto *panel = fx.app.git_panel_view();
  REQUIRE(panel != nullptr);
  git_panel_goto(fx.app, panel, "History");
  pump_service_until(fx.app, [&] { return panel->rows().size() == 3; });
  REQUIRE(panel->rows()[1].id == first_oid);
  REQUIRE(panel->select_row(1));

  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OP, TARGET = "", ""
    otter.hook.add("on_git_operation", function(v)
      OP = v.op or ""
      TARGET = v.target or ""
    end)
  )lua");

  execute_command(fx.app, "git_revert_commit");
  pump_service_until(fx.app,
                     [&] { return try_head_oid(root) != before_oid; });
  pump_service_until(fx.app,
                     [&] { return view["OP"].get<std::string>() == "revert"; });
  settle(fx.app, std::chrono::milliseconds(150));

  // A new commit on top of the old head, not a rewrite.
  CHECK(git_head_oid(root) != before_oid);
  CHECK(git_text(root, {"log", "-1", "--format=%s"}).rfind("Revert", 0) == 0);
  CHECK(read_bytes(root / "a.txt") == "one\n");
  CHECK(view["TARGET"].get<std::string>() == first_oid.substr(0, 7));
  CHECK(any_notice_contains(fx.app, "Reverted "));
}

TEST_CASE("git revert: undo returns the pre-revert head with staged changes") {
  const auto root = make_git_repo("otter_ext6_revert_undo");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  git_write(root / "a.txt", "two\n");
  commit_all(root, "first");
  const std::string first_oid = git_head_oid(root);
  git_write(root / "other.txt", "other\n");
  commit_all(root, "second");
  const std::string before_oid = git_head_oid(root);

  Smart_app fx(root);
  REQUIRE(fx.app.git_panel_toggle());
  auto *panel = fx.app.git_panel_view();
  REQUIRE(panel != nullptr);
  git_panel_goto(fx.app, panel, "History");
  pump_service_until(fx.app, [&] { return panel->rows().size() == 3; });
  REQUIRE(panel->rows()[1].id == first_oid);
  REQUIRE(panel->select_row(1));

  execute_command(fx.app, "git_revert_commit");
  pump_service_until(fx.app,
                     [&] { return try_head_oid(root) != before_oid; });
  REQUIRE(git_head_oid(root) != before_oid);

  // with_undo records the move only after the revert callback captures the
  // "after" state (two more async git jobs), so a fixed settle can race it.
  // Retry the undo until the record lands: an empty stack and an in-flight
  // undo both only warn, so the early attempts are harmless.
  for (int attempt = 0;
       attempt < 60 && try_head_oid(root) != before_oid; ++attempt) {
    execute_command(fx.app, "git_undo");
    pump_for(fx.app, std::chrono::milliseconds(30));
  }
  REQUIRE(git_head_oid(root) == before_oid);
  // Soft reset: the revert commit's bytes stay staged, worktree untouched.
  CHECK(git_text(root, {"diff", "--cached", "--name-only"}) == "a.txt");
  CHECK(read_bytes(root / "a.txt") == "one\n");
}

TEST_CASE("git revert: a conflict keeps HEAD and emits on_git_conflict") {
  const auto root = make_git_repo("otter_ext6_revert_conflict");
  force_branch_main(root);
  git_write(root / "a.txt", "one\ntwo\n");
  commit_all(root, "base");
  git_write(root / "a.txt", "one\nA\n");
  commit_all(root, "edit A");
  const std::string a_oid = git_head_oid(root);
  // A later commit rewrites the same line: the inverse of `edit A` conflicts.
  git_write(root / "a.txt", "one\nB\n");
  commit_all(root, "edit B");
  const std::string before_oid = git_head_oid(root);

  Smart_app fx(root);
  REQUIRE(fx.app.git_panel_toggle());
  auto *panel = fx.app.git_panel_view();
  REQUIRE(panel != nullptr);
  git_panel_goto(fx.app, panel, "History");
  pump_service_until(fx.app, [&] { return panel->rows().size() == 3; });
  REQUIRE(panel->rows()[1].id == a_oid);
  REQUIRE(panel->select_row(1));

  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    COP, CTARGET, COUT = "", "", ""
    OPS = 0
    otter.hook.add("on_git_conflict", function(v)
      COP = v.op or ""
      CTARGET = v.target or ""
      COUT = v.out or ""
    end)
    otter.hook.add("on_git_operation", function() OPS = OPS + 1 end)
  )lua");

  execute_command(fx.app, "git_revert_commit");
  pump_service_until(fx.app,
                     [&] { return any_notice_contains(fx.app, "Revert conflicts"); });

  // The revert did not move HEAD and reported the conflict through the hook.
  CHECK(try_head_oid(root) == before_oid);
  CHECK(view["COP"].get<std::string>() == "revert");
  // Both revert hooks name the same 7-char target.
  CHECK(view["CTARGET"].get<std::string>() == a_oid.substr(0, 7));
  CHECK(view["COUT"].get<std::string>().find("CONFLICT") != std::string::npos);
  CHECK(view["OPS"].get<long long>() == 0);
  pump_service_until(fx.app, [&] { return unmerged_present(fx.app); });

  // The conflict event opened the first (only) conflicted file: a.txt.
  pump_service_until(fx.app, [&] {
    return active_tab_path(fx.app) == repo_path(fx.app, "a.txt");
  });
  CHECK(active_tab_path(fx.app) == repo_path(fx.app, "a.txt"));

  // A conflict leaves no undo record: HEAD never moved.
  REQUIRE(wait_nothing_to_undo(fx.app));
  CHECK(try_head_oid(root) == before_oid);
}

TEST_CASE("git revert: abort clears REVERT_HEAD and the unmerged rows") {
  const auto root = make_git_repo("otter_ext6_revert_abort");
  force_branch_main(root);
  git_write(root / "a.txt", "one\ntwo\n");
  commit_all(root, "base");
  git_write(root / "a.txt", "one\nA\n");
  commit_all(root, "edit A");
  const std::string a_oid = git_head_oid(root);
  // A later commit rewrites the same line: the inverse of `edit A` conflicts.
  git_write(root / "a.txt", "one\nB\n");
  commit_all(root, "edit B");
  const std::string before_oid = git_head_oid(root);

  Smart_app fx(root);
  REQUIRE(fx.app.git_panel_toggle());
  auto *panel = fx.app.git_panel_view();
  REQUIRE(panel != nullptr);
  git_panel_goto(fx.app, panel, "History");
  pump_service_until(fx.app, [&] { return panel->rows().size() == 3; });
  REQUIRE(panel->rows()[1].id == a_oid);
  REQUIRE(panel->select_row(1));

  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OPS = 0
    otter.hook.add("on_git_operation", function() OPS = OPS + 1 end)
  )lua");

  execute_command(fx.app, "git_revert_commit");
  pump_service_until(fx.app,
                     [&] { return any_notice_contains(fx.app, "Revert conflicts"); });
  pump_service_until(fx.app, [&] { return unmerged_present(fx.app); });

  // The conflict left a revert in progress; otter.git.status() reads
  // REVERT_HEAD live, so the flag is true before the abort.
  view.safe_script("REVERTING = otter.git.status().branch.reverting");
  CHECK(view["REVERTING"].get<bool>());
  const std::filesystem::path revert_head = root / ".git" / "REVERT_HEAD";
  CHECK(std::filesystem::exists(revert_head));
  REQUIRE(wait_nothing_to_undo(fx.app));

  execute_command(fx.app, "git_revert_abort");
  REQUIRE(fx.app.popup_count() == 1);
  CHECK(fx.app.popup_front_title() == "Abort revert?");
  CHECK(fx.app.popup_front_body() ==
        "Uncommitted conflict resolutions will be lost.");
  const std::vector<std::string> labels = fx.app.popup_action_labels();
  REQUIRE(labels.size() == 2);
  CHECK(labels[0] == "Abort");
  CHECK(labels[1] == "Cancel");
  fx.app.popup_run_action(0); // Abort
  pump_service_until(fx.app,
                     [&] { return any_notice_contains(fx.app, "Revert aborted"); });
  // Wait for the refresh to install a snapshot (status() would be nil while
  // the cache is empty) that no longer carries unmerged rows.
  pump_service_until(fx.app, [&] {
    view.safe_script("ABORT_STATUS = otter.git.status()");
    return lua_type(view, "ABORT_STATUS") == sol::type::table &&
           !unmerged_present(fx.app);
  });

  // Abort restored the pre-revert state without recording an undo or
  // emitting an operation hook.
  CHECK_FALSE(std::filesystem::exists(revert_head));
  view.safe_script("REVERTING = ABORT_STATUS.branch.reverting");
  CHECK_FALSE(view["REVERTING"].get<bool>());
  CHECK(view["OPS"].get<long long>() == 0);
  CHECK(try_head_oid(root) == before_oid);
  CHECK_FALSE(unmerged_present(fx.app));
  // The abort is still not an undo record after the card's Abort action.
  REQUIRE(wait_nothing_to_undo(fx.app));
}

TEST_CASE("git revert: staged changes make git refuse without writing") {
  const auto root = make_git_repo("otter_ext6_revert_staged");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  git_write(root / "a.txt", "two\n");
  commit_all(root, "first");
  const std::string first_oid = git_head_oid(root);
  git_write(root / "other.txt", "other\n");
  commit_all(root, "second");
  const std::string before_oid = git_head_oid(root);
  // A staged change blocks the revert: git exits 128 and leaves HEAD alone.
  git_write(root / "staged.txt", "staged\n");
  REQUIRE(otter::git::run(root, {"add", "--", "staged.txt"},
                          otter::git::k_local_timeout)
              .ok());

  Smart_app fx(root);
  REQUIRE(fx.app.git_panel_toggle());
  auto *panel = fx.app.git_panel_view();
  REQUIRE(panel != nullptr);
  git_panel_goto(fx.app, panel, "History");
  pump_service_until(fx.app, [&] { return panel->rows().size() == 3; });
  REQUIRE(panel->rows()[1].id == first_oid);
  REQUIRE(panel->select_row(1));

  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OPS = 0
    otter.hook.add("on_git_operation", function() OPS = OPS + 1 end)
  )lua");

  execute_command(fx.app, "git_revert_commit");
  pump_service_until(fx.app, [&] {
    return any_notice_contains(fx.app, "local changes would be overwritten");
  });
  // Not the conflict path: HEAD stays, no hook, the notice is git's text.
  CHECK(try_head_oid(root) == before_oid);
  CHECK(view["OPS"].get<long long>() == 0);
}

TEST_CASE("git revert: a merge commit is refused without -m") {
  const auto root = make_git_repo("otter_ext6_revert_merge");
  force_branch_main(root);
  git_write(root / "a.txt", "base\n");
  commit_all(root, "base");
  REQUIRE(otter::git::run(root, {"checkout", "-q", "-b", "feature"},
                          otter::git::k_local_timeout)
              .ok());
  git_write(root / "f.txt", "feature\n");
  commit_all(root, "feature");
  REQUIRE(otter::git::run(root, {"checkout", "-q", "main"},
                          otter::git::k_local_timeout)
              .ok());
  // A non-fast-forward merge creates the merge commit we try to revert.
  REQUIRE(otter::git::run(root,
                          {"merge", "-q", "--no-ff", "feature", "-m",
                           "merge feature"},
                          otter::git::k_local_timeout)
              .ok());
  const std::string merge_oid = git_head_oid(root);

  Smart_app fx(root);
  REQUIRE(fx.app.git_panel_toggle());
  auto *panel = fx.app.git_panel_view();
  REQUIRE(panel != nullptr);
  git_panel_goto(fx.app, panel, "History");
  pump_service_until(fx.app, [&] { return panel->rows().size() == 3; });
  REQUIRE(panel->rows()[0].id == merge_oid);
  REQUIRE(panel->select_row(0)); // the merge commit sits at HEAD

  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OPS = 0
    otter.hook.add("on_git_operation", function() OPS = OPS + 1 end)
  )lua");

  execute_command(fx.app, "git_revert_commit");
  pump_service_until(fx.app,
                     [&] { return any_notice_contains(fx.app, "no -m"); });
  // git picks no side on its own: HEAD unchanged, no hook.
  CHECK(try_head_oid(root) == merge_oid);
  CHECK(view["OPS"].get<long long>() == 0);
}

TEST_CASE("git revert: a non-History selection refuses without writing") {
  const auto root = make_git_repo("otter_ext6_revert_selection");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  git_write(root / "a.txt", "one changed\n");
  const std::string before_oid = git_head_oid(root);

  Smart_app fx(root);
  REQUIRE(fx.app.git_panel_toggle());
  auto *panel = fx.app.git_panel_view();
  REQUIRE(panel != nullptr);
  // A Status group header and the one modified file.
  pump_service_until(fx.app, [&] { return panel->rows().size() == 2; });
  REQUIRE(panel->rows()[1].path == "a.txt");
  REQUIRE(panel->select_row(1)); // a Status row, not a commit

  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OPS = 0
    otter.hook.add("on_git_operation", function() OPS = OPS + 1 end)
  )lua");

  execute_command(fx.app, "git_revert_commit");
  pump_for(fx.app, std::chrono::milliseconds(150));
  CHECK(try_head_oid(root) == before_oid);
  CHECK(view["OPS"].get<long long>() == 0);
  CHECK(any_notice_contains(fx.app, "Select a History row"));
}

// ---------------------------------------------------------------------------
// G18-EXT7: single-commit cherry-pick from the History tab
// ---------------------------------------------------------------------------

TEST_CASE("git cherry-pick: a History row adds the picked commit") {
  const auto root = make_git_repo("otter_ext7_pick_clean");
  force_branch_main(root);
  git_write(root / "a.txt", "base\n");
  commit_all(root, "base");
  git_write(root / "a.txt", "picked\n");
  commit_all(root, "pick me");
  const std::string first_oid = git_head_oid(root);
  // A later commit resets the same line: re-applying `first` stays a clean
  // patch (picking an ancestor verbatim would be an empty commit).
  git_write(root / "a.txt", "base\n");
  commit_all(root, "reset");
  const std::string before_oid = git_head_oid(root);

  Smart_app fx(root);
  REQUIRE(fx.app.git_panel_toggle());
  auto *panel = fx.app.git_panel_view();
  REQUIRE(panel != nullptr);
  git_panel_goto(fx.app, panel, "History");
  pump_service_until(fx.app, [&] { return panel->rows().size() == 3; });
  REQUIRE(panel->rows()[1].id == first_oid);
  REQUIRE(panel->select_row(1));

  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OP, TARGET = "", ""
    otter.hook.add("on_git_operation", function(v)
      OP = v.op or ""
      TARGET = v.target or ""
    end)
  )lua");

  execute_command(fx.app, "git_cherry_pick_commit");
  pump_service_until(fx.app,
                     [&] { return try_head_oid(root) != before_oid; });
  pump_service_until(fx.app,
                     [&] { return view["OP"].get<std::string>() == "cherry_pick"; });
  settle(fx.app, std::chrono::milliseconds(150));

  // A new commit on top of the old head, carrying the picked message.
  CHECK(git_head_oid(root) != before_oid);
  CHECK(git_text(root, {"rev-parse", "HEAD^"}) == before_oid);
  CHECK(git_text(root, {"log", "-1", "--format=%s"}) == "pick me");
  CHECK(read_bytes(root / "a.txt") == "picked\n");
  CHECK(view["TARGET"].get<std::string>() == first_oid.substr(0, 7));
  CHECK(any_notice_contains(fx.app, "Cherry-picked "));
}

TEST_CASE("git cherry-pick: undo returns the pre-pick head with staged changes") {
  const auto root = make_git_repo("otter_ext7_pick_undo");
  force_branch_main(root);
  git_write(root / "a.txt", "base\n");
  commit_all(root, "base");
  git_write(root / "a.txt", "picked\n");
  commit_all(root, "pick me");
  const std::string first_oid = git_head_oid(root);
  git_write(root / "a.txt", "base\n");
  commit_all(root, "reset");
  const std::string before_oid = git_head_oid(root);

  Smart_app fx(root);
  REQUIRE(fx.app.git_panel_toggle());
  auto *panel = fx.app.git_panel_view();
  REQUIRE(panel != nullptr);
  git_panel_goto(fx.app, panel, "History");
  pump_service_until(fx.app, [&] { return panel->rows().size() == 3; });
  REQUIRE(panel->rows()[1].id == first_oid);
  REQUIRE(panel->select_row(1));

  execute_command(fx.app, "git_cherry_pick_commit");
  pump_service_until(fx.app,
                     [&] { return try_head_oid(root) != before_oid; });
  REQUIRE(git_head_oid(root) != before_oid);

  // The undo record lands only after the pick callback captures the "after"
  // state (two more async git jobs), so retry until the move reverses.
  for (int attempt = 0;
       attempt < 60 && try_head_oid(root) != before_oid; ++attempt) {
    execute_command(fx.app, "git_undo");
    pump_for(fx.app, std::chrono::milliseconds(30));
  }
  REQUIRE(git_head_oid(root) == before_oid);
  // Soft reset: the picked bytes stay staged, worktree untouched.
  CHECK(git_text(root, {"diff", "--cached", "--name-only"}) == "a.txt");
  CHECK(read_bytes(root / "a.txt") == "picked\n");
}

TEST_CASE("git cherry-pick: a conflict keeps HEAD and emits on_git_conflict") {
  const auto root = make_git_repo("otter_ext7_pick_conflict");
  force_branch_main(root);
  git_write(root / "a.txt", "one\ntwo\n");
  commit_all(root, "base");
  git_write(root / "a.txt", "one\nA\n");
  commit_all(root, "edit A");
  const std::string a_oid = git_head_oid(root);
  // A later commit rewrites the same line: re-applying `edit A` conflicts.
  git_write(root / "a.txt", "one\nB\n");
  commit_all(root, "edit B");
  const std::string before_oid = git_head_oid(root);

  Smart_app fx(root);
  REQUIRE(fx.app.git_panel_toggle());
  auto *panel = fx.app.git_panel_view();
  REQUIRE(panel != nullptr);
  git_panel_goto(fx.app, panel, "History");
  pump_service_until(fx.app, [&] { return panel->rows().size() == 3; });
  REQUIRE(panel->rows()[1].id == a_oid);
  REQUIRE(panel->select_row(1));

  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    COP, CTARGET, COUT = "", "", ""
    OPS = 0
    otter.hook.add("on_git_conflict", function(v)
      COP = v.op or ""
      CTARGET = v.target or ""
      COUT = v.out or ""
    end)
    otter.hook.add("on_git_operation", function() OPS = OPS + 1 end)
  )lua");

  execute_command(fx.app, "git_cherry_pick_commit");
  pump_service_until(
      fx.app, [&] { return any_notice_contains(fx.app, "Cherry-pick conflicts"); });

  // The pick did not move HEAD and reported the conflict through the hook.
  CHECK(try_head_oid(root) == before_oid);
  CHECK(view["COP"].get<std::string>() == "cherry_pick");
  // Both cherry-pick hooks name the same 7-char target.
  CHECK(view["CTARGET"].get<std::string>() == a_oid.substr(0, 7));
  CHECK(view["COUT"].get<std::string>().find("CONFLICT") != std::string::npos);
  CHECK(view["OPS"].get<long long>() == 0);
  pump_service_until(fx.app, [&] { return unmerged_present(fx.app); });

  // The conflict event opened the first (only) conflicted file: a.txt.
  pump_service_until(fx.app, [&] {
    return active_tab_path(fx.app) == repo_path(fx.app, "a.txt");
  });
  CHECK(active_tab_path(fx.app) == repo_path(fx.app, "a.txt"));

  // A conflict leaves no undo record: HEAD never moved.
  REQUIRE(wait_nothing_to_undo(fx.app));
  CHECK(try_head_oid(root) == before_oid);
}

TEST_CASE("git cherry-pick: abort clears CHERRY_PICK_HEAD and the unmerged rows") {
  const auto root = make_git_repo("otter_ext7_pick_abort");
  force_branch_main(root);
  git_write(root / "a.txt", "one\ntwo\n");
  commit_all(root, "base");
  git_write(root / "a.txt", "one\nA\n");
  commit_all(root, "edit A");
  const std::string a_oid = git_head_oid(root);
  // A later commit rewrites the same line: re-applying `edit A` conflicts.
  git_write(root / "a.txt", "one\nB\n");
  commit_all(root, "edit B");
  const std::string before_oid = git_head_oid(root);

  Smart_app fx(root);
  REQUIRE(fx.app.git_panel_toggle());
  auto *panel = fx.app.git_panel_view();
  REQUIRE(panel != nullptr);
  git_panel_goto(fx.app, panel, "History");
  pump_service_until(fx.app, [&] { return panel->rows().size() == 3; });
  REQUIRE(panel->rows()[1].id == a_oid);
  REQUIRE(panel->select_row(1));

  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OPS = 0
    otter.hook.add("on_git_operation", function() OPS = OPS + 1 end)
  )lua");

  execute_command(fx.app, "git_cherry_pick_commit");
  pump_service_until(
      fx.app, [&] { return any_notice_contains(fx.app, "Cherry-pick conflicts"); });
  pump_service_until(fx.app, [&] { return unmerged_present(fx.app); });

  // The conflict left a cherry-pick in progress; otter.git.status() reads
  // CHERRY_PICK_HEAD live, so the flag is true before the abort.
  view.safe_script("CHERRYING = otter.git.status().branch.cherry_picking");
  CHECK(view["CHERRYING"].get<bool>());
  const std::filesystem::path cherry_pick_head = root / ".git" / "CHERRY_PICK_HEAD";
  CHECK(std::filesystem::exists(cherry_pick_head));
  REQUIRE(wait_nothing_to_undo(fx.app));

  execute_command(fx.app, "git_cherry_pick_abort");
  REQUIRE(fx.app.popup_count() == 1);
  CHECK(fx.app.popup_front_title() == "Abort cherry-pick?");
  CHECK(fx.app.popup_front_body() ==
        "Uncommitted conflict resolutions will be lost.");
  const std::vector<std::string> labels = fx.app.popup_action_labels();
  REQUIRE(labels.size() == 2);
  CHECK(labels[0] == "Abort");
  CHECK(labels[1] == "Cancel");
  fx.app.popup_run_action(0); // Abort
  pump_service_until(fx.app,
                     [&] { return any_notice_contains(fx.app, "Cherry-pick aborted"); });
  // Wait for the refresh to install a snapshot (status() would be nil while
  // the cache is empty) that no longer carries unmerged rows.
  pump_service_until(fx.app, [&] {
    view.safe_script("ABORT_STATUS = otter.git.status()");
    return lua_type(view, "ABORT_STATUS") == sol::type::table &&
           !unmerged_present(fx.app);
  });

  // Abort restored the pre-pick state without recording an undo or emitting
  // an operation hook.
  CHECK_FALSE(std::filesystem::exists(cherry_pick_head));
  view.safe_script("CHERRYING = ABORT_STATUS.branch.cherry_picking");
  CHECK_FALSE(view["CHERRYING"].get<bool>());
  CHECK(view["OPS"].get<long long>() == 0);
  CHECK(try_head_oid(root) == before_oid);
  CHECK_FALSE(unmerged_present(fx.app));
  // Abort restored the worktree and index too: nothing left over, bytes back.
  CHECK(git_text(root, {"status", "--porcelain"}).empty());
  CHECK(read_bytes(root / "a.txt") == "one\nB\n");
  // The abort is still not an undo record after the card's Abort action.
  REQUIRE(wait_nothing_to_undo(fx.app));
}

TEST_CASE("git cherry-pick: an empty patch warns and leaves a pick to abort") {
  const auto root = make_git_repo("otter_ext7_pick_empty");
  force_branch_main(root);
  git_write(root / "a.txt", "base\n");
  commit_all(root, "base");
  git_write(root / "a.txt", "picked\n");
  commit_all(root, "pick me");
  const std::string first_oid = git_head_oid(root);
  // A later commit resets the same line so the first pick applies cleanly.
  git_write(root / "a.txt", "base\n");
  commit_all(root, "reset");
  const std::string before_oid = git_head_oid(root);

  Smart_app fx(root);
  REQUIRE(fx.app.git_panel_toggle());
  auto *panel = fx.app.git_panel_view();
  REQUIRE(panel != nullptr);
  git_panel_goto(fx.app, panel, "History");
  pump_service_until(fx.app, [&] { return panel->rows().size() == 3; });
  REQUIRE(panel->rows()[1].id == first_oid);
  REQUIRE(panel->select_row(1));

  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OPS = 0
    otter.hook.add("on_git_operation", function() OPS = OPS + 1 end)
  )lua");

  execute_command(fx.app, "git_cherry_pick_commit");
  pump_service_until(fx.app, [&] {
    return try_head_oid(root) != before_oid &&
           view["OPS"].get<long long>() == 1;
  });
  const std::string picked_oid = git_head_oid(root);
  REQUIRE(picked_oid != before_oid);

  // The refreshed History lists the new pick on top; picking it again applies
  // a patch already in HEAD, so git leaves the pick empty.
  pump_service_until(fx.app, [&] {
    return panel->rows().size() == 4 && panel->rows()[0].id == picked_oid;
  });
  REQUIRE(panel->select_row(0));

  execute_command(fx.app, "git_cherry_pick_commit");
  pump_service_until(fx.app, [&] {
    return any_notice_contains(fx.app, "Nothing to apply");
  });

  // Neither a success nor a conflict: no operation hook, HEAD unchanged, and
  // git left CHERRY_PICK_HEAD behind for the abort to clear.
  CHECK(view["OPS"].get<long long>() == 1);
  CHECK(try_head_oid(root) == picked_oid);
  CHECK(git_text(root, {"status", "--porcelain"}).empty());
  pump_service_until(fx.app, [&] {
    view.safe_script("PICKING = otter.git.status() ~= nil and "
                     "otter.git.status().branch.cherry_picking");
    return view["PICKING"].get<bool>();
  });

  execute_command(fx.app, "git_cherry_pick_abort");
  REQUIRE(fx.app.popup_count() == 1);
  CHECK(fx.app.popup_front_title() == "Abort cherry-pick?");
  fx.app.popup_run_action(0); // Abort
  pump_service_until(fx.app, [&] {
    return any_notice_contains(fx.app, "Cherry-pick aborted");
  });
  pump_service_until(fx.app, [&] {
    view.safe_script("PICKING = otter.git.status() ~= nil and "
                     "otter.git.status().branch.cherry_picking");
    return !view["PICKING"].get<bool>();
  });

  // Abort clears the pending pick and keeps the first pick's commit.
  CHECK_FALSE(std::filesystem::exists(root / ".git" / "CHERRY_PICK_HEAD"));
  CHECK(try_head_oid(root) == picked_oid);
  CHECK(git_text(root, {"status", "--porcelain"}).empty());
  CHECK(read_bytes(root / "a.txt") == "picked\n");
  // The abort is still not an undo record after the card's Abort action.
  REQUIRE(wait_nothing_to_undo(fx.app));
}

TEST_CASE("git cherry-pick: staged changes make git refuse without writing") {
  const auto root = make_git_repo("otter_ext7_pick_staged");
  force_branch_main(root);
  git_write(root / "a.txt", "base\n");
  commit_all(root, "base");
  git_write(root / "a.txt", "picked\n");
  commit_all(root, "pick me");
  const std::string first_oid = git_head_oid(root);
  git_write(root / "a.txt", "base\n");
  commit_all(root, "reset");
  const std::string before_oid = git_head_oid(root);
  // A staged change blocks the pick: git exits 128 and leaves HEAD alone.
  git_write(root / "staged.txt", "staged\n");
  REQUIRE(otter::git::run(root, {"add", "--", "staged.txt"},
                          otter::git::k_local_timeout)
              .ok());

  Smart_app fx(root);
  REQUIRE(fx.app.git_panel_toggle());
  auto *panel = fx.app.git_panel_view();
  REQUIRE(panel != nullptr);
  git_panel_goto(fx.app, panel, "History");
  pump_service_until(fx.app, [&] { return panel->rows().size() == 3; });
  REQUIRE(panel->rows()[1].id == first_oid);
  REQUIRE(panel->select_row(1));

  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OPS = 0
    otter.hook.add("on_git_operation", function() OPS = OPS + 1 end)
  )lua");

  execute_command(fx.app, "git_cherry_pick_commit");
  pump_service_until(fx.app, [&] {
    return any_notice_contains(fx.app, "local changes would be overwritten");
  });
  // Not the conflict path: HEAD stays, no hook, the notice is git's text.
  CHECK(try_head_oid(root) == before_oid);
  CHECK(view["OPS"].get<long long>() == 0);
  // A refusal records no undo: the stack stays empty.
  REQUIRE(wait_nothing_to_undo(fx.app));
}

TEST_CASE("git cherry-pick: a merge commit is refused without -m") {
  const auto root = make_git_repo("otter_ext7_pick_merge");
  force_branch_main(root);
  git_write(root / "a.txt", "base\n");
  commit_all(root, "base");
  REQUIRE(otter::git::run(root, {"checkout", "-q", "-b", "feature"},
                          otter::git::k_local_timeout)
              .ok());
  git_write(root / "f.txt", "feature\n");
  commit_all(root, "feature");
  REQUIRE(otter::git::run(root, {"checkout", "-q", "main"},
                          otter::git::k_local_timeout)
              .ok());
  // A non-fast-forward merge creates the merge commit we try to pick.
  REQUIRE(otter::git::run(root,
                          {"merge", "-q", "--no-ff", "feature", "-m",
                           "merge feature"},
                          otter::git::k_local_timeout)
              .ok());
  const std::string merge_oid = git_head_oid(root);

  Smart_app fx(root);
  REQUIRE(fx.app.git_panel_toggle());
  auto *panel = fx.app.git_panel_view();
  REQUIRE(panel != nullptr);
  git_panel_goto(fx.app, panel, "History");
  pump_service_until(fx.app, [&] { return panel->rows().size() == 3; });
  REQUIRE(panel->rows()[0].id == merge_oid);
  REQUIRE(panel->select_row(0)); // the merge commit sits at HEAD

  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OPS = 0
    otter.hook.add("on_git_operation", function() OPS = OPS + 1 end)
  )lua");

  execute_command(fx.app, "git_cherry_pick_commit");
  pump_service_until(fx.app,
                     [&] { return any_notice_contains(fx.app, "no -m"); });
  // git picks no side on its own: HEAD unchanged, no hook.
  CHECK(try_head_oid(root) == merge_oid);
  CHECK(view["OPS"].get<long long>() == 0);
  // A refusal records no undo: the stack stays empty.
  REQUIRE(wait_nothing_to_undo(fx.app));
}

TEST_CASE("git cherry-pick: a non-History selection refuses without writing") {
  const auto root = make_git_repo("otter_ext7_pick_selection");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  git_write(root / "a.txt", "one changed\n");
  const std::string before_oid = git_head_oid(root);

  Smart_app fx(root);
  REQUIRE(fx.app.git_panel_toggle());
  auto *panel = fx.app.git_panel_view();
  REQUIRE(panel != nullptr);
  // A Status group header and the one modified file.
  pump_service_until(fx.app, [&] { return panel->rows().size() == 2; });
  REQUIRE(panel->rows()[1].path == "a.txt");
  REQUIRE(panel->select_row(1)); // a Status row, not a commit

  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OPS = 0
    otter.hook.add("on_git_operation", function() OPS = OPS + 1 end)
  )lua");

  execute_command(fx.app, "git_cherry_pick_commit");
  pump_for(fx.app, std::chrono::milliseconds(150));
  CHECK(try_head_oid(root) == before_oid);
  CHECK(view["OPS"].get<long long>() == 0);
  CHECK(any_notice_contains(fx.app, "Select a History row"));
}

// ---------------------------------------------------------------------------
// G18-EXT10: in-app merge --abort
// ---------------------------------------------------------------------------

TEST_CASE("git merge: abort clears MERGE_HEAD and the unmerged rows") {
  const auto root = make_git_repo("otter_ext10_merge_abort");
  force_branch_main(root);
  make_merge_conflict(root, {"a.txt"});
  const std::string before_oid = git_head_oid(root);

  Smart_app fx(root);
  auto *panel = open_branches(fx.app, 2);
  select_branch_row(panel, "feature");

  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OPS = 0
    otter.hook.add("on_git_operation", function() OPS = OPS + 1 end)
  )lua");

  execute_command(fx.app, "git_merge_branch");
  pump_service_until(
      fx.app, [&] { return any_notice_contains(fx.app, "Merge conflicts"); });
  pump_service_until(fx.app, [&] { return unmerged_present(fx.app); });

  // The conflict left a merge in progress; otter.git.status() reads
  // MERGE_HEAD live, so the flag is true before the abort.
  view.safe_script("MERGING = otter.git.status().branch.merging");
  CHECK(view["MERGING"].get<bool>());
  const std::filesystem::path merge_head = root / ".git" / "MERGE_HEAD";
  CHECK(std::filesystem::exists(merge_head));
  REQUIRE(wait_nothing_to_undo(fx.app));

  execute_command(fx.app, "git_merge_abort");
  REQUIRE(fx.app.popup_count() == 1);
  CHECK(fx.app.popup_front_title() == "Abort merge?");
  CHECK(fx.app.popup_front_body() ==
        "Uncommitted conflict resolutions will be lost.");
  const std::vector<std::string> labels = fx.app.popup_action_labels();
  REQUIRE(labels.size() == 2);
  CHECK(labels[0] == "Abort");
  CHECK(labels[1] == "Cancel");
  fx.app.popup_run_action(0); // Abort
  pump_service_until(
      fx.app, [&] { return any_notice_contains(fx.app, "Merge aborted"); });
  // Wait for the refresh to install a snapshot (status() would be nil while
  // the cache is empty) that no longer carries unmerged rows.
  pump_service_until(fx.app, [&] {
    view.safe_script("ABORT_STATUS = otter.git.status()");
    return lua_type(view, "ABORT_STATUS") == sol::type::table &&
           !unmerged_present(fx.app);
  });

  // Abort restored the pre-merge state without recording an undo or emitting
  // an operation hook.
  CHECK_FALSE(std::filesystem::exists(merge_head));
  view.safe_script("MERGING = ABORT_STATUS.branch.merging");
  CHECK_FALSE(view["MERGING"].get<bool>());
  CHECK(view["OPS"].get<long long>() == 0);
  CHECK(try_head_oid(root) == before_oid);
  CHECK_FALSE(unmerged_present(fx.app));
  // The index and worktree are clean again, with main's bytes back.
  CHECK(git_text(root, {"status", "--porcelain"}).empty());
  CHECK(read_bytes(root / "a.txt") == "one\nmain\n");
  CHECK(stash_empty(root));
  // The abort is still not an undo record after the card's Abort action.
  REQUIRE(wait_nothing_to_undo(fx.app));
}

TEST_CASE("git merge: abort without a merge passes git's refusal through") {
  const auto root = make_git_repo("otter_ext10_merge_abort_none");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  const std::string before_oid = git_head_oid(root);

  Smart_app fx(root);

  // Same client environment as the command: take the exact 128 text.
  const auto probe = otter::git::run(root, {"merge", "--abort"},
                                     otter::git::k_local_timeout);
  REQUIRE_FALSE(probe.ok());
  REQUIRE(probe.exit_code == 128);
  std::string refusal = probe.err;
  while (!refusal.empty() &&
         (refusal.back() == '\n' || refusal.back() == '\r'))
    refusal.pop_back();
  REQUIRE_FALSE(refusal.empty());

  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OPS = 0
    otter.hook.add("on_git_operation", function() OPS = OPS + 1 end)
  )lua");

  execute_command(fx.app, "git_merge_abort");
  REQUIRE(fx.app.popup_count() == 1);
  CHECK(fx.app.popup_front_title() == "Abort merge?");
  fx.app.popup_run_action(0); // Abort
  pump_service_until(fx.app,
                     [&] { return any_notice_contains(fx.app, refusal); });

  // Nothing was in progress: git's own message is reported and no state moves.
  CHECK(try_head_oid(root) == before_oid);
  CHECK(git_text(root, {"status", "--porcelain"}).empty());
  CHECK(view["OPS"].get<long long>() == 0);
  REQUIRE(wait_nothing_to_undo(fx.app));
}

TEST_CASE("git merge: a stashed conflict keeps the stash and abort restores "
          "the tree") {
  const auto root = make_git_repo("otter_ext10_merge_abort_stashed");
  force_branch_main(root);
  git_write(root / "a.txt", "one\ntwo\n");
  commit_all(root, "base");
  REQUIRE(otter::git::run(root, {"checkout", "-q", "-b", "feature"},
                          otter::git::k_local_timeout)
              .ok());
  git_write(root / "a.txt", "one\nfeature\n");
  commit_all(root, "feature edit");
  REQUIRE(otter::git::run(root, {"checkout", "-q", "main"},
                          otter::git::k_local_timeout)
              .ok());
  git_write(root / "a.txt", "one\nmain\n");
  commit_all(root, "main edit");
  // A local edit on the same line the merge touches: the probe offers the
  // stash confirmation, and the merge conflicts once the tree is clean.
  git_write(root / "a.txt", "one\nlocal\n");
  const std::string before_oid = git_head_oid(root);

  Smart_app fx(root);
  auto *panel = open_branches(fx.app, 2);
  select_branch_row(panel, "feature");
  execute_command(fx.app, "git_merge_branch");
  pump_service_until(fx.app, [&] { return fx.app.popup_action_count() == 2; });
  fx.app.popup_run_action(0); // Stash & merge

  // The stashed conflict text names the stash exit; the entry stays for the
  // pop the user runs after the abort.
  pump_service_until(fx.app, [&] {
    return any_notice_contains(
        fx.app, "your local changes stay stashed (pop them from the Stash "
                "tab after abort)");
  });
  CHECK_FALSE(stash_empty(root));
  pump_service_until(fx.app, [&] { return unmerged_present(fx.app); });
  const std::filesystem::path merge_head = root / ".git" / "MERGE_HEAD";
  CHECK(std::filesystem::exists(merge_head));

  execute_command(fx.app, "git_merge_abort");
  REQUIRE(fx.app.popup_count() == 1);
  CHECK(fx.app.popup_front_title() == "Abort merge?");
  fx.app.popup_run_action(0); // Abort
  pump_service_until(fx.app,
                     [&] { return any_notice_contains(fx.app, "Merge aborted"); });
  pump_service_until(fx.app, [&] { return !unmerged_present(fx.app); });

  CHECK_FALSE(std::filesystem::exists(merge_head));
  CHECK(try_head_oid(root) == before_oid);
  CHECK(git_text(root, {"status", "--porcelain"}).empty());
  // The abort does not touch the stash: it stays for the user's pop.
  CHECK_FALSE(stash_empty(root));

  // Pop the stash the smart flow left behind to recover the local change.
  git_panel_goto(fx.app, panel, "Stash");
  pump_service_until(fx.app, [&] { return !panel->rows().empty(); });
  std::size_t stash_row = panel->rows().size();
  for (std::size_t i = 0; i < panel->rows().size(); ++i)
    if (panel->rows()[i].id == "stash@{0}")
      stash_row = i;
  REQUIRE(stash_row < panel->rows().size());
  REQUIRE(panel->select_row(stash_row));
  execute_command(fx.app, "git_stash_pop");
  pump_service_until(fx.app,
                     [&] { return any_notice_contains(fx.app, "Stash popped"); });
  CHECK(read_bytes(root / "a.txt") == "one\nlocal\n");
  CHECK(stash_empty(root));
  REQUIRE(wait_nothing_to_undo(fx.app));
}

TEST_CASE("git merge: abort after editing an auto-merged file passes the "
          "refusal through") {
  const auto root = make_git_repo("otter_ext10_merge_abort_notuptodate");
  force_branch_main(root);
  git_write(root / "a.txt", "a1\na2\na3\na4\na5\n");
  git_write(root / "b.txt", "b1\nb2\nb3\n");
  commit_all(root, "base");
  REQUIRE(otter::git::run(root, {"checkout", "-q", "-b", "feature"},
                          otter::git::k_local_timeout)
              .ok());
  // a.txt's edits sit on different lines, so it auto-merges; b.txt conflicts.
  git_write(root / "a.txt", "a1\na2\na3\na4\na5-feature\n");
  git_write(root / "b.txt", "b1\nb2-feature\nb3\n");
  commit_all(root, "feature edit");
  REQUIRE(otter::git::run(root, {"checkout", "-q", "main"},
                          otter::git::k_local_timeout)
              .ok());
  git_write(root / "a.txt", "a1-main\na2\na3\na4\na5\n");
  git_write(root / "b.txt", "b1\nb2-main\nb3\n");
  commit_all(root, "main edit");
  const std::string before_oid = git_head_oid(root);

  Smart_app fx(root);
  auto *panel = open_branches(fx.app, 2);
  select_branch_row(panel, "feature");
  execute_command(fx.app, "git_merge_branch");
  pump_service_until(fx.app,
                     [&] { return any_notice_contains(fx.app, "Merge conflicts"); });
  pump_service_until(fx.app, [&] { return unmerged_present(fx.app); });

  // a.txt auto-merged (staged, worktree clean); editing it gives reset
  // --merge an unstaged change it refuses to discard.
  git_write(root / "a.txt", "a1-main\na2\na3\na4\na5-feature-EDIT\n");
  CHECK(std::filesystem::exists(root / ".git" / "MERGE_HEAD"));

  execute_command(fx.app, "git_merge_abort");
  REQUIRE(fx.app.popup_count() == 1);
  CHECK(fx.app.popup_front_title() == "Abort merge?");
  fx.app.popup_run_action(0); // Abort
  pump_service_until(fx.app,
                     [&] { return any_notice_contains(fx.app, "not uptodate"); });

  // git's own refusal is reported and nothing moved: the merge stays.
  CHECK(std::filesystem::exists(root / ".git" / "MERGE_HEAD"));
  CHECK(try_head_oid(root) == before_oid);
  REQUIRE(wait_nothing_to_undo(fx.app));
}

TEST_CASE("git commit: the configured template seeds the message prompt") {
  const auto root = make_git_repo("otter_commit_template");
  force_branch_main(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  git_write(root / "a.txt", "two\n");
  REQUIRE(otter::git::run(root, {"add", "-A"}, otter::git::k_local_timeout)
              .ok());

  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(
      "otter.git.config.commit = { template = 'Subject: ' }");

  execute_command(fx.app, "git_commit");
  CHECK(fx.app.states().active_name() == "prompt");
  CHECK(fx.app.prompt_title() == "Commit message");
  CHECK(fx.app.prompt_text() == "Subject: ");

  // Cancelling leaves the staged change alone. The command layer drives the
  // prompt here: Smart_app has no window, so the SDL key path (and
  // pump_frame_for_test) would dereference a null window.
  view.safe_script("assert(otter.command.execute('prompt_cancel') == true)");
  CHECK(fx.app.states().active_name() != "prompt");
  const auto cached = otter::git::run(root, {"diff", "--cached", "--name-only"},
                                      otter::git::k_status_timeout);
  REQUIRE(cached.ok());
  CHECK(cached.out == "a.txt\n");
}

// -- interactive GIT_EDITOR through the Lua seam (G-K10) ---------------------

namespace {

std::string editor_trim_line_end(std::string text) {
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
    text.pop_back();
  return text;
}

std::string editor_head_subject(const std::filesystem::path &root) {
  const auto result = otter::git::run(
      root, {"log", "-1", "--format=%s"}, otter::git::k_status_timeout);
  REQUIRE(result.ok());
  return editor_trim_line_end(result.out);
}

void configure_editor_identity(const std::filesystem::path &root) {
  REQUIRE(otter::git::run(root, {"config", "user.name", "otter"},
                          otter::git::k_local_timeout)
              .ok());
  REQUIRE(otter::git::run(root, {"config", "user.email", "otter@test"},
                          otter::git::k_local_timeout)
              .ok());
  REQUIRE(otter::git::run(root, {"config", "commit.gpgsign", "false"},
                          otter::git::k_local_timeout)
              .ok());
}

bool editor_message_tab_active(otter::app::App &app) {
  return app.tab_count() != 0 &&
         app.tab_display_name(app.active_tab_index()) == "Git commit message";
}

bool editor_has_message_tab(otter::app::App &app) {
  for (std::size_t i = 0; i < app.tab_count(); ++i)
    if (app.tab_display_name(i) == "Git commit message")
      return true;
  return false;
}

struct Editor_timeout_reset {
  otter::app::App &app;
  ~Editor_timeout_reset() { app.clear_git_editor_timeout_for_test(); }
};

} // namespace

TEST_CASE("otter.git.commit_editor refuses without a kernel and lists its "
          "manifest row") {
  Engine_fixture fx;
  const std::vector<otter::script::ApiEntry> &manifest =
      fx.engine.bindings()->manifest();
  bool listed = false;
  for (const otter::script::ApiEntry &entry : manifest)
    if (entry.name == "git.commit_editor")
      listed = true;
  CHECK(listed);

  script_ok(fx.engine, "CALLED = false");
  const int id = script_value<int>(
      fx.engine,
      "return otter.git.commit_editor(function() CALLED = true end)");
  CHECK(id == 0);
  CHECK_FALSE(script_value<bool>(fx.engine, "return CALLED == true"));

  // The same refusal with a real App that has no git kernel (the headless
  // suite's default): the binding answers 0 and never registers a callback.
  Quiet_app_env quiet_env;
  otter::app::App app;
  REQUIRE(app.script() != nullptr);
  CHECK(app.git_client() == nullptr);
  script_ok(*app.script(), "APP_CALLED = false");
  const int app_id = script_value<int>(
      *app.script(),
      "return otter.git.commit_editor(function() APP_CALLED = true end)");
  CHECK(app_id == 0);
  CHECK_FALSE(script_value<bool>(*app.script(), "return APP_CALLED == true"));
}

TEST_CASE("git plugin: git_commit_editor commits after save and close") {
  const auto root = make_git_repo("otter_git_editor_command");
  force_branch_main(root);
  configure_editor_identity(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  git_write(root / "a.txt", "two\n");
  REQUIRE(otter::git::run(root, {"add", "-A"}, otter::git::k_local_timeout)
              .ok());
  const std::string base_oid = git_head_oid(root);

  const std::string cache = otter::test::fresh_temp_dir(
      "otter_git_editor_command_cache");
  std::filesystem::create_directories(cache);
  const otter::test::Scoped_env_var cache_env("OTTER_CACHE_DIR", cache.c_str());
  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(
      "OP = nil; otter.hook.add('on_git_operation', function(v) OP = v.op end)");

  execute_command(fx.app, "git_commit_editor");
  pump_service_until(fx.app, [&] {
    return fx.app.git_editor_sessions_for_test() == 1 &&
           editor_message_tab_active(fx.app);
  });
  REQUIRE(fx.app.editor().select_all());
  REQUIRE(fx.app.editor().on_text_input("plugin subject\n"));
  execute_command(fx.app, "save_file");
  pump_service_until(fx.app,
                     [&] { return !fx.app.tab_dirty(fx.app.active_tab_index()); });
  fx.app.tab_close();
  pump_service_until(fx.app,
                     [&] { return fx.app.git_editor_sessions_for_test() == 0; });
  // The session only leaves the map after its result was delivered to the
  // Lua callback (same service tick), so the hook has fired by now.
  CHECK(script_value<std::string>(*fx.app.script(), "return OP or ''") ==
        "commit");
  CHECK(editor_head_subject(root) == "plugin subject");
  CHECK(any_notice_contains(fx.app, "Committed"));

  // The commit is a normal undo record. Its after-state capture runs on the
  // service pump after the callback's done(true), so give those jobs time to
  // land before driving the undo (the same wait the prompt-commit tests use).
  settle(fx.app, std::chrono::milliseconds(300));
  command_until_head(fx.app, root, "git_undo", base_oid);
  CHECK(git_head_oid(root) == base_oid);
  REQUIRE(wait_nothing_to_undo(fx.app));
}

TEST_CASE("git plugin: an empty message fails the commit and records no undo") {
  const auto root = make_git_repo("otter_git_editor_empty_message");
  force_branch_main(root);
  configure_editor_identity(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  git_write(root / "a.txt", "two\n");
  REQUIRE(otter::git::run(root, {"add", "-A"}, otter::git::k_local_timeout)
              .ok());
  const std::string base_oid = git_head_oid(root);

  const std::string cache =
      otter::test::fresh_temp_dir("otter_git_editor_empty_cache");
  std::filesystem::create_directories(cache);
  const otter::test::Scoped_env_var cache_env("OTTER_CACHE_DIR", cache.c_str());
  Smart_app fx(root);
  execute_command(fx.app, "git_commit_editor");
  pump_service_until(fx.app, [&] { return editor_message_tab_active(fx.app); });
  REQUIRE(fx.app.editor().select_all());
  // Whitespace-only: git's cleanup strips it and aborts with "empty commit
  // message", i.e. the accept path reaches git but git then fails.
  REQUIRE(fx.app.editor().on_text_input(" "));
  execute_command(fx.app, "save_file");
  pump_service_until(fx.app,
                     [&] { return !fx.app.tab_dirty(fx.app.active_tab_index()); });
  fx.app.tab_close();
  pump_service_until(fx.app,
                     [&] { return fx.app.git_editor_sessions_for_test() == 0; });
  pump_service_until(fx.app,
                     [&] { return any_notice_contains(fx.app, "empty commit"); });

  CHECK(git_head_oid(root) == base_oid);
  REQUIRE(wait_nothing_to_undo(fx.app));
}

TEST_CASE("otter.git.commit_editor: an edit after saving cancels on close") {
  const auto root = make_git_repo("otter_git_editor_save_then_edit");
  force_branch_main(root);
  configure_editor_identity(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  git_write(root / "a.txt", "two\n");
  REQUIRE(otter::git::run(root, {"add", "-A"}, otter::git::k_local_timeout)
              .ok());
  const std::string base_oid = git_head_oid(root);

  const std::string cache =
      otter::test::fresh_temp_dir("otter_git_editor_save_then_edit_cache");
  std::filesystem::create_directories(cache);
  const otter::test::Scoped_env_var cache_env("OTTER_CACHE_DIR", cache.c_str());
  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(
      "R = nil; ID = otter.git.commit_editor(function(r) R = r end)");
  REQUIRE(script_value<int>(*fx.app.script(), "return ID") > 0);
  pump_service_until(fx.app, [&] { return editor_message_tab_active(fx.app); });

  REQUIRE(fx.app.editor().select_all());
  REQUIRE(fx.app.editor().on_text_input("saved subject\n"));
  execute_command(fx.app, "save_file");
  pump_service_until(fx.app,
                     [&] { return !fx.app.tab_dirty(fx.app.active_tab_index()); });
  // A save landed, but this edit is not in the file: closing must reject.
  REQUIRE(fx.app.editor().on_text_input("late"));
  fx.app.tab_close();
  REQUIRE(fx.app.popup_count() == 1);
  fx.app.popup_run_action(1); // Don't save

  pump_service_until(fx.app, [&] {
    return script_value<bool>(*fx.app.script(), "return R ~= nil");
  });
  CHECK(script_value<bool>(*fx.app.script(), "return R.cancelled == true"));
  CHECK(script_value<bool>(*fx.app.script(), "return R.code ~= 0"));
  CHECK(git_head_oid(root) == base_oid);
}

TEST_CASE("otter.git.commit_editor: the dirty-close card Save accepts") {
  const auto root = make_git_repo("otter_git_editor_card_save");
  force_branch_main(root);
  configure_editor_identity(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  git_write(root / "a.txt", "two\n");
  REQUIRE(otter::git::run(root, {"add", "-A"}, otter::git::k_local_timeout)
              .ok());

  const std::string cache =
      otter::test::fresh_temp_dir("otter_git_editor_card_save_cache");
  std::filesystem::create_directories(cache);
  const otter::test::Scoped_env_var cache_env("OTTER_CACHE_DIR", cache.c_str());
  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(
      "R = nil; ID = otter.git.commit_editor(function(r) R = r end)");
  REQUIRE(script_value<int>(*fx.app.script(), "return ID") > 0);
  pump_service_until(fx.app, [&] { return editor_message_tab_active(fx.app); });

  REQUIRE(fx.app.editor().on_text_input("card subject\n"));
  fx.app.tab_close();
  REQUIRE(fx.app.popup_count() == 1);
  fx.app.popup_run_action(0); // Save

  pump_service_until(fx.app, [&] {
    return script_value<bool>(*fx.app.script(), "return R ~= nil");
  });
  CHECK_FALSE(script_value<bool>(*fx.app.script(), "return R.cancelled == true"));
  CHECK(script_value<bool>(*fx.app.script(), "return R.code == 0"));
  CHECK(editor_head_subject(root) == "card subject");
}

TEST_CASE("otter.git.commit_editor: undo back to the save point accepts") {
  const auto root = make_git_repo("otter_git_editor_save_point");
  force_branch_main(root);
  configure_editor_identity(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  git_write(root / "a.txt", "two\n");
  REQUIRE(otter::git::run(root, {"add", "-A"}, otter::git::k_local_timeout)
              .ok());
  const std::string base_oid = git_head_oid(root);

  const std::string cache =
      otter::test::fresh_temp_dir("otter_git_editor_save_point_cache");
  std::filesystem::create_directories(cache);
  const otter::test::Scoped_env_var cache_env("OTTER_CACHE_DIR", cache.c_str());
  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(
      "OP = nil; otter.hook.add('on_git_operation', function(v) OP = v.op end)");

  execute_command(fx.app, "git_commit_editor");
  pump_service_until(fx.app, [&] { return editor_message_tab_active(fx.app); });
  REQUIRE(fx.app.editor().select_all());
  REQUIRE(fx.app.editor().on_text_input("saved subject\n"));
  execute_command(fx.app, "save_file");
  pump_service_until(fx.app,
                     [&] { return !fx.app.tab_dirty(fx.app.active_tab_index()); });
  // The ordinary save path recorded the save point: an edit followed by undo
  // back to it counts as saved even though doc.modified() may still be set.
  REQUIRE(fx.app.editor().on_text_input("late"));
  execute_command(fx.app, "undo");
  CHECK_FALSE(fx.app.tab_dirty(fx.app.active_tab_index()));

  fx.app.tab_close();
  pump_service_until(fx.app,
                     [&] { return fx.app.git_editor_sessions_for_test() == 0; });
  pump_service_until(fx.app, [&] {
    return editor_head_subject(root) == "saved subject" &&
           script_value<std::string>(*fx.app.script(), "return OP or ''") ==
               "commit";
  });
  // "Committed" is the plugin's code==0 / not-cancelled branch.
  CHECK(any_notice_contains(fx.app, "Committed"));
  CHECK_FALSE(any_notice_contains(fx.app, "Commit canceled"));

  settle(fx.app, std::chrono::milliseconds(300));
  command_until_head(fx.app, root, "git_undo", base_oid);
  CHECK(git_head_oid(root) == base_oid);
  REQUIRE(wait_nothing_to_undo(fx.app));
}

TEST_CASE("git plugin: closing the editor without saving cancels the commit") {
  const auto root = make_git_repo("otter_git_editor_plugin_cancel");
  force_branch_main(root);
  configure_editor_identity(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  git_write(root / "a.txt", "two\n");
  REQUIRE(otter::git::run(root, {"add", "-A"}, otter::git::k_local_timeout)
              .ok());
  const std::string base_oid = git_head_oid(root);

  const std::string cache =
      otter::test::fresh_temp_dir("otter_git_editor_plugin_cancel_cache");
  std::filesystem::create_directories(cache);
  const otter::test::Scoped_env_var cache_env("OTTER_CACHE_DIR", cache.c_str());
  Smart_app fx(root);
  execute_command(fx.app, "git_commit_editor");
  pump_service_until(fx.app, [&] { return editor_message_tab_active(fx.app); });
  fx.app.tab_close();
  pump_service_until(fx.app,
                     [&] { return fx.app.git_editor_sessions_for_test() == 0; });
  pump_service_until(fx.app,
                     [&] { return any_notice_contains(fx.app, "Commit canceled"); });

  CHECK(git_head_oid(root) == base_oid);
  REQUIRE(wait_nothing_to_undo(fx.app));
}

TEST_CASE("git editor: the message tab skips the session file and edit lock") {
  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", "1");
  const otter::test::Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  const otter::test::Scoped_env_var session_on("OTTER_NO_SESSION", nullptr);
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const otter::test::Scoped_env_var no_res("OTTER_RESOURCE_DIR", nullptr);

  const auto root = make_git_repo("otter_git_editor_session_lock");
  force_branch_main(root);
  configure_editor_identity(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  git_write(root / "a.txt", "two\n");
  REQUIRE(otter::git::run(root, {"add", "-A"}, otter::git::k_local_timeout)
              .ok());
  git_write(root / "notes.txt", "notes\n");

  const std::string cache =
      otter::test::fresh_temp_dir("otter_git_editor_session_lock_cache");
  std::filesystem::create_directories(cache);
  const otter::test::Scoped_env_var cache_env("OTTER_CACHE_DIR", cache.c_str());
  const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                              root.string().c_str());

  otter::app::App app;
  REQUIRE(app.git_client() != nullptr);
  pump_service_until(app, [&] { return cache_bound_to(app, root); });
  REQUIRE(app.load_file((root / "notes.txt").string()));
  REQUIRE(app.git_commit_editor(1));
  pump_service_until(app, [&] { return editor_message_tab_active(app); });
  const std::string message_path = app.session_path();
  CHECK(message_path.find("message.txt") != std::string::npos);

  REQUIRE(app.save_session());
  const std::string session_file = app.session_file_path();
  REQUIRE_FALSE(session_file.empty());
  auto content = otter::file::read_all(session_file);
  REQUIRE(content);
  CHECK(content->find("message.txt") == std::string::npos);
  CHECK(content->find("git-editor") == std::string::npos);

  // The edit lock freezes the ordinary file tab but not the message tab.
  REQUIRE(app.git_set_edit_lock(true));
  CHECK_FALSE(app.editor().read_only());
  REQUIRE(app.switch_tab(0));
  CHECK(app.editor().read_only());
  REQUIRE(app.switch_tab(1));
  CHECK_FALSE(app.editor().read_only());

  REQUIRE(app.editor().select_all());
  REQUIRE(app.editor().on_text_input("locked save\n"));
  auto *save = app.commands().find_by_name("save_file");
  REQUIRE(save != nullptr);
  REQUIRE(app.commands().execute(save->id).has_value());
  pump_service_until(app,
                     [&] { return !app.tab_dirty(app.active_tab_index()); });
  CHECK_FALSE(app.tab_dirty(app.active_tab_index()));

  app.tab_close();
  pump_service_until(app,
                     [&] { return app.git_editor_sessions_for_test() == 0; });
  CHECK(app.git_set_edit_lock(false));
  // The message tab is gone; the ordinary file tab is active and editable.
  CHECK(app.tab_display_name(app.active_tab_index()) == "notes.txt");
  CHECK_FALSE(app.editor().read_only());
}

TEST_CASE("otter.git.commit_editor: closing the editor cancels the job") {
  const auto root = make_git_repo("otter_git_editor_binding_cancel");
  force_branch_main(root);
  configure_editor_identity(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  git_write(root / "a.txt", "two\n");
  REQUIRE(otter::git::run(root, {"add", "-A"}, otter::git::k_local_timeout)
              .ok());
  const std::string base_oid = git_head_oid(root);

  const std::string cache = otter::test::fresh_temp_dir(
      "otter_git_editor_binding_cancel_cache");
  std::filesystem::create_directories(cache);
  const otter::test::Scoped_env_var cache_env("OTTER_CACHE_DIR", cache.c_str());
  Smart_app fx(root);
  sol::state_view view(fx.app.script()->lua_state()->raw());
  view.safe_script(
      "R = nil; ID = otter.git.commit_editor(function(r) R = r end)");
  REQUIRE(script_value<int>(*fx.app.script(), "return ID") > 0);
  pump_service_until(fx.app, [&] { return editor_message_tab_active(fx.app); });

  fx.app.tab_close();
  pump_service_until(fx.app, [&] {
    return script_value<bool>(*fx.app.script(), "return R ~= nil");
  });
  CHECK(script_value<bool>(*fx.app.script(), "return R.cancelled == true"));
  CHECK(script_value<bool>(*fx.app.script(), "return R.code ~= 0"));
  CHECK(git_head_oid(root) == base_oid);
}

TEST_CASE("otter.git.commit_editor: a timeout reports timed_out and closes the "
          "tab") {
  const auto root = make_git_repo("otter_git_editor_binding_timeout");
  force_branch_main(root);
  configure_editor_identity(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  git_write(root / "a.txt", "two\n");
  REQUIRE(otter::git::run(root, {"add", "-A"}, otter::git::k_local_timeout)
              .ok());
  const std::string base_oid = git_head_oid(root);

  const std::string cache = otter::test::fresh_temp_dir(
      "otter_git_editor_binding_timeout_cache");
  std::filesystem::create_directories(cache);
  const otter::test::Scoped_env_var cache_env("OTTER_CACHE_DIR", cache.c_str());
  Smart_app fx(root);
  Editor_timeout_reset reset{fx.app};
  fx.app.set_git_editor_timeout_for_test(std::chrono::milliseconds(5000));
  sol::state_view view(fx.app.script()->lua_state()->raw());
  const auto started = std::chrono::steady_clock::now();
  view.safe_script(
      "R = nil; ID = otter.git.commit_editor(function(r) R = r end)");
  REQUIRE(script_value<int>(*fx.app.script(), "return ID") > 0);
  pump_service_until(fx.app, [&] { return editor_message_tab_active(fx.app); });
  // The tab must be observed while the deadline is still in the future, not
  // reconstructed after a timeout that fired before it ever opened.
  CHECK(std::chrono::steady_clock::now() - started <
        std::chrono::milliseconds(5000));

  pump_service_until(fx.app, [&] {
    return script_value<bool>(*fx.app.script(), "return R ~= nil");
  });
  CHECK(script_value<bool>(*fx.app.script(), "return R.timed_out == true"));
  CHECK_FALSE(editor_has_message_tab(fx.app));
  CHECK(git_head_oid(root) == base_oid);
}

TEST_CASE("git plugin: a read-only instance refuses the commit editor") {
  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  const otter::test::Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  const otter::test::Scoped_env_var session_on("OTTER_NO_SESSION", nullptr);
  const otter::test::Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", "1");
  const otter::test::Scoped_env_var no_res("OTTER_RESOURCE_DIR", nullptr);
  otter::test::Leader_guard leader("<space>");

  const auto root = make_git_repo("otter_git_editor_read_only");
  force_branch_main(root);
  configure_editor_identity(root);
  git_write(root / "a.txt", "one\n");
  commit_all(root, "base");
  git_write(root / "a.txt", "two\n");
  REQUIRE(otter::git::run(root, {"add", "-A"}, otter::git::k_local_timeout)
              .ok());
  const std::string base_oid = git_head_oid(root);

  const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                              root.string().c_str());
  const std::string lock_path = otter::history::hashed_key_path(
      otter::platform::data_dir(), "workspaces", root.string(), ".lock");
  std::error_code ec;
  std::filesystem::create_directories(
      std::filesystem::path(lock_path).parent_path(), ec);
  otter::platform::File_lock held;
  REQUIRE(held.try_acquire(lock_path));

  otter::app::App app;
  REQUIRE(app.read_only());
  const auto exe_dir = otter::platform::executable_dir();
  app.script()->loader()->load_all(exe_dir.string());
  auto *loader = app.script()->loader();
  REQUIRE(loader != nullptr);
  pump_service_until(app, [&] {
    return loader->is_loaded("git") && cache_bound_to(app, root);
  });
  execute_command(app, "git_commit_editor");
  pump_service_until(app, [&] {
    return any_notice_contains(app, "Read-only instance");
  });
  CHECK(app.git_editor_sessions_for_test() == 0);
  CHECK_FALSE(editor_has_message_tab(app));
  CHECK(git_head_oid(root) == base_oid);
}

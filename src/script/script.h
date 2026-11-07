// The embedded Lua engine (otter::script): one lua_State, the five
// registries (hooks/slots/rules/modes/config), and the runaway guards.
// sol2 types never leave src/script.

#pragma once

#include "script/config_store.h"
#include "script/hook_dispatcher.h"
#include "script/memory_guard.h"
#include "script/result.h"
#include "script/rule_registry.h"
#include "script/slot_registry.h"

#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "key/alias.h"

namespace otter::app {
class App;
}

namespace otter::log {
class Logger;
}

namespace otter::document {
class Document;
}

namespace otter::script {

// LuaState, ApiBindings (api_bindings.h), ModeManager (mode_manager.h)
// and ScriptLoader (loader.h) are defined by their own headers.
class LuaState;
class ApiBindings;
class ModeManager;
class ScriptLoader;
struct Snapshot; // rollback.h, included by script.cpp

// One collected text property (ruling 3): the half-open byte range a rule
// wants a face applied to, with the face name. rule_name is stamped by
// batch B's rule driver; direct adds carry "".
struct Property_span {
  std::size_t start = 0;
  std::size_t finish = 0;
  std::string face;
  std::string rule_name;
};

// The engine owns the Lua state and every registry. Construction never
// touches the App (the pointer is stored only); initialize() builds the
// state and binds the API. A failed initialize means Lua is absent —
// the editor keeps its built-in behavior (the caller logs and continues).
class ScriptEngine {
  static const otter::log::Logger log_;

public:
  // Null is legal (registry-only tests pass nullptr); bindings that
  // need the App null-check inside bind_all.
  explicit ScriptEngine(app::App *app);
  ~ScriptEngine();

  ScriptEngine(const ScriptEngine &) = delete;
  ScriptEngine &operator=(const ScriptEngine &) = delete;
  ScriptEngine(ScriptEngine &&) = delete;
  ScriptEngine &operator=(ScriptEngine &&) = delete;

  // Build the Lua state and every subsystem, then bind the otter.* API.
  // False = Lua is absent this session; the editor keeps its built-in
  // behavior (the caller logs and continues).
  [[nodiscard]] bool initialize();

  // Per-frame entry (App::service_timers): the loader's pending load
  // queue drains, mergeable hooks fire once, and — at most once a
  // second — a memory verdict lands. The verdict drives ruling 10's
  // fallback: the first hard verdict reloads Lua wholesale, a second
  // disables it for the rest of the session.
  void tick();

  // Batch B wires these; the bodies below are empty (or store only).
  void run_visible_rules(document::Document &doc, std::size_t first_byte,
                         std::size_t last_byte);
  void on_document_opened(document::Document &doc, const std::string &path);
  void on_document_closed(document::Document &doc);
  void set_focused_doc(document::Document *doc);

  // Rendering read-only phase (ruling 3): while set, Lua buffer writes
  // throw and otter.properties.add is legal (batch B consumes the
  // collected spans in App::draw).
  bool render_phase() const { return render_phase_; }
  void set_render_phase(bool on) { render_phase_ = on; }

  // The focused document (null = none) — what the otter.buffer sugar and
  // editor bindings resolve at every call.
  document::Document *focused_doc() const { return focused_doc_; }

  // The path a document was opened under ("" when unknown — a document
  // focused without on_document_opened has none).
  std::string_view path_of(const document::Document *doc) const;

  // Text properties collected during the render phase (ruling 3). Batch
  // B's App::draw consumes and clears.
  std::vector<Property_span> &frame_properties() { return frame_properties_; }
  const std::vector<Property_span> &frame_properties() const {
    return frame_properties_;
  }

  // Subsystem accessors. lua_state()/bindings() return null until
  // initialize() ran; mode_manager() exists from initialize(), loader()
  // from A4 (a real ScriptLoader).
  LuaState *lua_state() { return lua_.get(); }
  ApiBindings *bindings() { return bindings_.get(); }
  ModeManager *mode_manager() { return modes_.get(); }
  ScriptLoader *loader() { return loader_.get(); }
  HookDispatcher &hooks() { return hooks_; }
  SlotRegistry &slots() { return slots_; }
  RuleRegistry &rules() { return rules_; }
  MemoryGuard &memory_guard() { return memory_; }
  ConfigStore &config() { return config_; }

  // The binding-time key alias registry (expand_key_name resolves
  // through it; rollback snapshots/restores it). Engine-owned since A4:
  // the old otter::lua Binder owned it, so multiple load_config calls
  // accumulate against one registry.
  key::alias::Name_registry &aliases() { return aliases_; }

  // The App this engine serves (null in registry-only tests). The
  // legacy otter.* tables degrade to script errors when null.
  app::App *app() const { return app_; }

  // Anonymous Lua command names ("lua#N"): monotonic per engine so the
  // rebuilt generation's names never collide with the swept generation's
  // names in the App's command registry.
  std::size_t next_anon_command() { return ++anon_commands_; }

  // The hook emission wrapper (ruling 16's `on` trigger evaluation):
  // the loader's pending table checks the event name first (a hit
  // enqueues the plugin), then the dispatcher emits as usual. Every
  // internal emitter — mode lifecycle hooks, the diagnostics hook —
  // goes through here, never through hooks().emit directly.
  template <class... Args>
  bool emit_hook(std::string_view name, std::span<const std::string> mode_stack,
                 Args &&...args) {
    if (on_trigger_note_)
      on_trigger_note_(name);
    return hooks_.emit(name, mode_stack, std::forward<Args>(args)...);
  }

  // Ruling 10's second-chance reload: the whole Lua side rebuilds — the
  // five registries, the loader's tables, the state itself, and every
  // App-side artifact the dying generation created (script commands and
  // their keymap rows, script states, aliases, the mx filter) swept back
  // to the C++ baseline — then load_all re-registers everything fresh,
  // so no dead closure of the destroyed state stays reachable and no
  // gen-2 re-registration can collide.
  void reload();

private:
  // Build a fresh Lua state, attach the memory guard, bind the API.
  // Shared by initialize() and reload().
  [[nodiscard]] bool build_state();

  // Member order IS the destruction contract (destroyed in reverse): the
  // Lua state is declared first so every sol handle in the registries
  // dies before the state does.
  std::unique_ptr<LuaState> lua_;
  std::unique_ptr<ApiBindings> bindings_;
  std::unique_ptr<ModeManager> modes_;
  HookDispatcher hooks_;
  SlotRegistry slots_;
  RuleRegistry rules_;
  MemoryGuard memory_;
  ConfigStore config_;
  std::unique_ptr<ScriptLoader> loader_;
  // The App pointer: stored only at construction; the legacy bindings
  // reach the editor state through it (degrading to script errors when
  // null).
  app::App *app_ = nullptr;
  document::Document *focused_doc_ = nullptr;
  // The path each engine-known document opened under (filled by
  // on_document_opened, dropped by on_document_closed).
  std::unordered_map<const document::Document *, std::string> doc_paths_;
  // The render-phase property collector (ruling 3).
  std::vector<Property_span> frame_properties_;
  bool render_phase_ = false;
  // The 1 s tick cadence for the memory verdicts.
  std::chrono::steady_clock::time_point last_tick_{};
  // The binding-time key alias registry.
  key::alias::Name_registry aliases_;
  // Monotonic counter behind next_anon_command().
  std::size_t anon_commands_ = 0;
  // Ruling 10's first/second hard-verdict tracker: false until the
  // first reload fired, then the next hard verdict disables Lua.
  bool hard_reloaded_ = false;
  // The loader's `on` trigger note, installed when the loader is
  // created (a std::function keeps script.h free of loader.h).
  std::function<void(std::string_view)> on_trigger_note_;
  // The C++-only baseline (take_snapshot before the first Lua ran):
  // reload() sweeps the App registries back to it. Kept behind a
  // pointer (rollback.h stays out of this header); declared last so it
  // is destroyed before the Lua state, like every other sol holder.
  std::unique_ptr<Snapshot> baseline_;
};

} // namespace otter::script

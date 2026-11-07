#include "script/script.h"

#include "app/app.h"
#include "script/api_bindings.h"
#include "script/loader.h"
#include "script/mode_manager.h"
#include "script/rollback.h"

#include "log/log.h"

#include <chrono>
#include <utility>

namespace otter::script {

const otter::log::Logger ScriptEngine::log_ = {};

ScriptEngine::ScriptEngine(app::App *app) : app_(app) {}

// Out of line: the unique_ptr members delete through types completed in
// this file (and, for the loader, through its header).
ScriptEngine::~ScriptEngine() = default;

bool ScriptEngine::build_state() {
  auto state = std::make_unique<LuaState>();
  // The guard registers with the state before any script can run.
  memory_.attach(state->raw());
  bindings_ = std::make_unique<ApiBindings>(*this);
  bindings_->bind_all(*state);
  lua_ = std::move(state);
  return true;
}

bool ScriptEngine::initialize() {
  // The mode manager and the loader are stateless toward Lua (the
  // loader keeps only file paths and its tables, which load_all
  // rebuilds), so they exist from the first initialize; the early
  // return below keeps the reload path from rebuilding them.
  if (modes_ == nullptr) {
    modes_ = std::make_unique<ModeManager>(hooks_);
    modes_->set_hook_emitter([this](std::string_view name,
                                    std::span<const std::string> mode_stack,
                                    const std::string &arg) {
      return emit_hook(name, mode_stack, arg);
    });
  }
  if (loader_ == nullptr) {
    loader_ = std::make_unique<ScriptLoader>(*this);
    on_trigger_note_ = [p = loader_.get()](std::string_view name) {
      p->note_on_trigger(name);
    };
  }
  if (lua_ != nullptr)
    return true;
  // The C++-only baseline, captured before the first Lua ran (the App's
  // setup_keymap predates this engine): reload() sweeps the App-owned
  // registries back to it, so the rebuilt generation re-registers from
  // scratch — no duplicate-name failures, no dead closures resurrected
  // by a rollback.
  baseline_ = std::make_unique<Snapshot>(take_snapshot(*this));
  return build_state();
}

void ScriptEngine::tick() {
  if (lua_ == nullptr || memory_.disabled())
    return;
  // The load queue drains every frame; a trigger enqueued since the
  // last tick loads here. Mergeable hooks fire once per tick.
  if (loader_ != nullptr)
    loader_->drain();
  hooks_.tick_pending();

  // Ruling 10: verdicts at most once per second. The first hard verdict
  // reloads Lua wholesale; a second one (the reload did not relieve the
  // pressure) disables it for the rest of the session.
  const std::chrono::steady_clock::time_point now =
      std::chrono::steady_clock::now();
  if (now - last_tick_ < std::chrono::seconds(1))
    return;
  last_tick_ = now;
  switch (memory_.tick()) {
  case MemoryGuard::Verdict::none:
    break;
  case MemoryGuard::Verdict::warn:
    log_.warning("Lua memory use crossed the {} MiB warning limit",
                 MemoryGuard::kWarnLimit >> 20);
    break;
  case MemoryGuard::Verdict::hard:
    if (!hard_reloaded_) {
      hard_reloaded_ = true;
      log_.warning("Lua memory use crossed the {} MiB hard limit; reloading",
                   MemoryGuard::kHardLimit >> 20);
      reload();
    } else {
      log_.error("Lua memory use crossed the {} MiB hard limit again; "
                 "disabling Lua for this session",
                 MemoryGuard::kHardLimit >> 20);
      memory_.disable();
    }
    break;
  }
}

// Batch B wires these; the bodies below are empty (or store only).
void ScriptEngine::run_visible_rules(document::Document &, std::size_t,
                                     std::size_t) {}

void ScriptEngine::on_document_opened(document::Document &doc,
                                      const std::string &path) {
  doc_paths_[&doc] = path;
  if (modes_ != nullptr)
    modes_->on_document_opened(doc, path);
  // The `for` trigger evaluation point (ruling 16): pending plugins
  // whose `for` list matches this document's extension or major mode
  // name enqueue here.
  if (loader_ != nullptr) {
    std::string major;
    if (const auto *state = modes_->state_for(doc))
      major = state->major;
    loader_->note_for_triggers(path, major);
  }
}

void ScriptEngine::on_document_closed(document::Document &doc) {
  doc_paths_.erase(&doc);
  if (modes_ != nullptr)
    modes_->on_document_closed(doc);
}

std::string_view ScriptEngine::path_of(const document::Document *doc) const {
  const auto found = doc_paths_.find(doc);
  return found == doc_paths_.end() ? std::string_view{} : found->second;
}

void ScriptEngine::set_focused_doc(document::Document *doc) {
  focused_doc_ = doc;
  if (modes_ != nullptr)
    modes_->set_focused_doc(doc);
}

void ScriptEngine::reload() {
  if (modes_ == nullptr || lua_ == nullptr)
    return; // never built: nothing to reload
  // Every sol reference of the dying state must drop WHILE the state is
  // still alive (their destructors luaL_unref through the state's
  // registry — touching a closed state corrupts the heap). The
  // registries refill from the baseline below.
  hooks_.clear();
  slots_.clear();
  rules_.clear();
  config_.clear();
  if (modes_ != nullptr)
    modes_->clear();
  frame_properties_.clear();
  // The loader's tables hold environments of the DYING state; they must
  // go before the state does (load_all rebuilds them).
  if (loader_ != nullptr)
    loader_->reset_for_reload();
  // The active state exits while its on_exit closure still runs on the
  // living state: after lua_.reset() it would be a dead handler call.
  if (app_ != nullptr)
    static_cast<void>(app_->states().switch_to_none());
  lua_.reset();
  // A rebuild failure leaves Lua absent (the same contract as the first
  // initialize); the caller sees the outcome through tick behavior.
  static_cast<void>(build_state());
  // The dying generation's App-side artifacts all go: script commands
  // whose handlers are closures of the dead state (and their keymap
  // rows), script states, aliases and the mx filter. restore_snapshot
  // puts the C++ baseline back so load_all re-registers everything
  // fresh — without this sweep the first gen-2 re-registration fails
  // and the per-file rollback resurrects dead handlers (a
  // use-after-free on the next keypress). It also wholesale-replaces
  // the five registries and the mode set with the C++ baseline rows
  // (cleared above, while the dying state could still free them).
  restore_snapshot(*this, *baseline_);
  if (app_ != nullptr)
    app_->set_mx_filter({}); // the old filter is a dead-state closure too
  // The latches reset so the next epoch can deliver the second hard
  // verdict (ruling 10); hard_reloaded_ stays — it IS the first/second
  // tracker. warned_ stays as well: the 256 MiB warning fires once per
  // session (ruling 10).
  memory_.reset_latches();
  if (loader_ != nullptr)
    loader_->load_all(loader_->builtin_dir());
}

} // namespace otter::script

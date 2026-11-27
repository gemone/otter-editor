// The per-file rollback (ruling 1: a broken script leaves the editor on
// its pre-script state): everything a file could touch, snapshotted
// before it runs and restored wholesale on failure. This is the old
// otter::lua Snapshot with the events map folded into the hooks
// registry and the new registries (hooks/slots/rules/config/modes/
// doc_states_) added.

#pragma once

#include "script/action_registry.h"
#include "script/config_store.h"
#include "script/hook_dispatcher.h"
#include "script/menu_registry.h"
#include "script/mode_manager.h"
#include "script/rule_registry.h"
#include "script/slot_registry.h"

#include "command/command.h"
#include "key/key.h"
#include "keymap/state.h"
#include "sol/sol.hpp"

#include <cstdint>
#include <string>
#include <utility>
#include <vector>
namespace otter::script {

class ScriptEngine;

// Everything a file could touch, as rows (sol functions copy as registry
// references, valid exactly as long as the snapshot lives — restore runs
// synchronously right after the failing file, so the state is alive).
struct Snapshot {
  // -- the classic six (the old otter::lua Snapshot) --------------------
  std::vector<std::pair<key::KeySequence, command::CommandId>> base;
  using State_bindings =
      std::vector<std::pair<key::KeySequence, command::CommandId>>;
  std::vector<std::pair<std::string, State_bindings>> states;
  std::vector<command::Command> commands; // full copies, ids included
  std::vector<std::pair<std::string, key::KeySequence>> aliases;
  key::Key leader;
  std::string active_state;

  // -- the A4 additions -------------------------------------------------
  std::vector<HookDispatcher::Row> hooks;
  std::vector<SlotRegistry::Row> slots;
  ActionRegistry::Rows actions;
  // Written for diagnostics only: the live registry owns the counter (a
  // reload bumps it; a rollback never rewrites it).
  std::uint64_t action_generation = 0;
  MenuRegistry::Rows menus;
  // otter.message.configure's anchor at snapshot time ("" = no App).
  std::string popup_position;
  std::vector<RuleDef> rules;
  ConfigStore::Rows config;
  std::vector<Mode_snapshot> modes;
  std::vector<Doc_state_snapshot> doc_states;
};

// The pre-run state of every registry (engine + App).
Snapshot take_snapshot(ScriptEngine &engine);

// Put everything back (the rollback path). The restore order is fixed:
// switch_to_none -> commands -> keymaps -> states set upkeep -> aliases/
// leader -> active_state -> hooks/slots/modes/rules/config/doc_states_
// wholesale replacement, plus the App's message.popup_position anchor.
// Returns a restore-failure note (empty on a clean restore); never throws.
// `announce_actions` false keeps the stale action-card warnings quiet (a
// detection probe's side effects always roll back, so announcing them would
// be noise).
std::string restore_snapshot(ScriptEngine &engine, const Snapshot &snapshot,
                             bool announce_actions = true);

} // namespace otter::script

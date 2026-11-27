#include "script/rollback.h"

#include "app/app.h"
#include "log/log.h"
#include "script/script.h"

#include <algorithm>
#include <utility>

namespace otter::script {

namespace {

const otter::log::Logger log_ = {};

// One protected on_exit during rollback is allowed to fail: the note
// goes into the returned string, the rest of the restore continues.
std::string exit_note(const keymap::state::Result<void> &off) {
  if (off)
    return {};
  return keymap::state::message(off.error());
}

} // namespace

Snapshot take_snapshot(ScriptEngine &engine) {
  Snapshot s;
  // The App-bound fields (base keymap, states, commands) need the App;
  // registry-only engines (tests) skip them and restore nothing there.
  if (app::App *app = engine.app()) {
    s.base = app->base_keymap().list_bindings();
    for (const std::string &n : app->states().names())
      if (const auto *st = app->states().find(n))
        s.states.emplace_back(n, st->keymap.list_bindings());
    for (const command::Command *cmd : app->commands().all())
      s.commands.push_back(*cmd);
  }
  s.aliases = engine.aliases().list();
  s.leader = key::leader_key();
  s.active_state = engine.app() ? engine.app()->states().active_name() : "";
  if (engine.app() != nullptr)
    s.popup_position =
        std::string(app::popup_anchor_name(engine.app()->popup_anchor()));
  s.hooks = engine.hooks().snapshot();
  s.slots = engine.slots().snapshot();
  s.actions = engine.actions().snapshot();
  s.action_generation = engine.actions().generation();
  s.menus = engine.menus().snapshot();
  s.rules = engine.rules().snapshot();
  s.config = engine.config().snapshot();
  if (ModeManager *modes = engine.mode_manager()) {
    s.modes = modes->snapshot();
    s.doc_states = modes->snapshot_doc_states();
  }
  return s;
}

std::string restore_snapshot(ScriptEngine &engine, const Snapshot &s,
                             bool announce_actions) {
  std::string rollback;
  // A failing on_exit must not abort the rest of the rollback;
  // switch_to_none already cleared the active name before the hook ran.
  if (app::App *app = engine.app()) {
    // The exit below runs the active state's on_exit. The popup state's
    // hook declines its front card, but the card is App state the snapshot
    // cannot put back: hold it through the exit and let the prune at the
    // end drop only the refs that actually died.
    app->set_popup_exit_guard(true);
    rollback = exit_note(app->states().switch_to_none());
    app->set_popup_exit_guard(false);

    // commands: whatever holds a snapshotted name now is dropped, the
    // snapshot goes back under its ORIGINAL id — bindings keep working.
    for (const command::Command &snap : s.commands) {
      if (const command::Command *cur = app->commands().find_by_name(snap.name))
        app->commands().unregister_command(cur->id);
      app->commands().restore(snap);
    }
    // script-added commands (absent from the snapshot) go too
    for (const command::Command *cur : app->commands().all()) {
      const bool known = std::any_of(
          s.commands.begin(), s.commands.end(),
          [&](const command::Command &c) { return c.id == cur->id; });
      if (!known)
        app->commands().unregister_command(cur->id);
    }
    // keymaps: base rebuilds from the rows.
    app->base_keymap().clear();
    for (const auto &[seq, id] : s.base)
      (void)app->base_keymap().bind(seq, id); // snapshot rows were valid
    // states: script-added states go, snapshotted keymaps rebuild.
    for (const std::string &n : app->states().names()) {
      const bool known =
          std::any_of(s.states.begin(), s.states.end(),
                      [&](const auto &e) { return e.first == n; });
      if (!known)
        app->states().unregister_state(n);
    }
    for (const auto &[name, bindings] : s.states) {
      auto *st = app->states().find(name);
      if (!st)
        continue; // script deleted a state and nothing re-added it: stays
      st->keymap.clear();
      for (const auto &[seq, id] : bindings)
        (void)st->keymap.bind(seq, id);
    }
    // The broken script may have removed the state that was active
    // before it ran; a vanished state is a no-op, never an error here.
    if (!s.active_state.empty() &&
        app->states().find(s.active_state) != nullptr)
      (void)app->states().switch_to(s.active_state);
    if (!s.popup_position.empty()) {
      if (const auto anchor = app::parse_popup_anchor(s.popup_position))
        app->set_popup_anchor(*anchor);
    }
  }

  // aliases + leader are engine-level (rollback restores them without
  // an App; the old Binder owned both).
  for (const auto &[name, seq] : engine.aliases().list())
    engine.aliases().unalias(name);
  for (const auto &[name, seq] : s.aliases)
    (void)engine.aliases().alias(name, key::format_seq(seq), /*override=*/true);
  key::set_leader(s.leader);

  // The new registries restore wholesale (ruling: clear + assign).
  engine.hooks().restore(s.hooks);
  engine.slots().restore(s.slots);
  engine.actions().restore(s.actions);
  if (s.action_generation != engine.actions().generation())
    log_.debug("restore: action snapshot generation {} != live {}",
               s.action_generation, engine.actions().generation());
  engine.menus().restore(s.menus);
  engine.rules().restore(s.rules);
  engine.config().restore(s.config);
  if (ModeManager *modes = engine.mode_manager()) {
    modes->restore(s.modes);
    modes->restore_doc_states(s.doc_states);
  }
  // Ordering is load-bearing: prune only AFTER the rows were restored, or
  // the failing file's own (still-registered) rows would mask its dead refs.
  // This single call serves reload AND probe AND per-file rollback.
  if (app::App *app = engine.app())
    app->prune_script_actions(announce_actions);
  return rollback;
}

} // namespace otter::script

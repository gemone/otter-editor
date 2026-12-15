// Mode definitions and the per-document mode stacks (ruling 5). A major
// mode is chosen by file extension when a document opens; minors opt in
// via auto_enable (with their `requires` chain) and stack on top of the
// major in enable order. The canonical stack is [major, minors...] — every
// hook/slot caller passes it as-is, because mode_key_candidates walks it
// in reverse (minors first, ruling 5's dispatch order).

#pragma once

#include "command/command.h"
#include "keymap/keymap.h"
#include "script/hook_dispatcher.h"
#include "script/plugin_scope.h"

#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace otter::document {
class Document;
}

namespace otter::script {

// One mode: identity, dependency, lifecycle and its own key layer
// (ruling 5). A2 constructs ModeDefs from C++ (tests); the Lua
// otter.mode.define binding (legacy_bindings) fills the same fields from
// the spec table — including flattening spec.keys into mode_keymap()
// with legacy_bindings' shared expand_key_name/flatten helpers.
struct ModeDef {
  enum class Type { major, minor };

  // Move-only: the key layer is owned, never silently cloned (A4's
  // snapshot path snapshots the layer's BINDINGS instead of the def).
  ModeDef() = default;
  ModeDef(ModeDef &&) = default;
  ModeDef &operator=(ModeDef &&) = default;

  // -- identity ------------------------------------------------------------
  std::string name;
  Type type = Type::major;
  // Major modes only: the extensions (".org", dot included) that open
  // into this mode. Case-insensitive; a later registration claiming the
  // same extension overwrites it with a warning (ruling 11).
  std::vector<std::string> extensions;

  // -- dependency (minors) -------------------------------------------------
  // Minors enabled first whenever this minor enables. `requires` is a
  // C++20 contextual keyword, so the field carries the trailing
  // underscore (the Lua spec key stays "requires").
  std::vector<std::string> requires_;
  // Called when a document opens (after the major is set); true enables
  // the minor through the full enable_minor_mode flow. Empty = never.
  std::function<bool(const document::Document &)> auto_enable;

  // The registering plugin's id ("" = host); the lifecycle and
  // auto_enable invocations re-push it (phase 20).
  std::string owner;

  // -- lifecycle ------------------------------------------------------------
  // Protected calls; a failure logs and the flow continues (never
  // leaves the mode half-off). setup/teardown run for major modes,
  // enable_fn/disable_fn for minors.
  sol::protected_function setup;
  sol::protected_function teardown;
  sol::protected_function enable_fn;
  sol::protected_function disable_fn;

  // -- key layer (ruling 5) --------------------------------------------------
  // The mode's own flat key layer; A2 ships it empty (the Lua keys table
  // flattens into it in A4). Every ModeDef has one so batch B's
  // dispatcher can probe the layer without null checks.
  keymap::Keymap &mode_keymap() {
    if (!keys_)
      keys_ = std::make_unique<keymap::Keymap>();
    return *keys_;
  }
  const keymap::Keymap *keymap() const { return keys_.get(); }

private:
  std::unique_ptr<keymap::Keymap> keys_;
};

// One registered mode as rollback rows: the def's identity/lifecycle
// fields (sol functions copy as registry references) plus the bindings
// of its key LAYER — the same shape the old Binder snapshotted for
// states. A def reconstructed from a row rebinds its layer from
// `bindings`; the unique_ptr-owned layer itself is never cloned.
struct Mode_snapshot {
  std::string name;
  std::string owner;
  ModeDef::Type type = ModeDef::Type::major;
  std::vector<std::string> extensions;
  std::vector<std::string> requires_;
  std::function<bool(const document::Document &)> auto_enable;
  sol::protected_function setup;
  sol::protected_function teardown;
  sol::protected_function enable_fn;
  sol::protected_function disable_fn;
  std::vector<std::pair<key::KeySequence, command::CommandId>> bindings;
};

// One document's mode state as a rollback row (the key is the raw
// document pointer, owned by the App — alive as long as the engine).
struct Doc_state_snapshot {
  const document::Document *doc = nullptr;
  std::string major;
  std::vector<std::string> minors;
};

// One document's mode state: the major (empty = none matched) plus the
// minors in enable order. mode_stack() lays this out canonically.
struct DocModeState {
  std::string major;
  std::vector<std::string> minors;
};

// Owns the mode registry and every document's stack. Construction takes
// the HookDispatcher the lifecycle hooks (on_minor_mode_enabled,
// on_minor_mode_disabled, on_major_mode_changed) fire through — the
// engine passes its own; the dispatcher must outlive this object
// (ScriptEngine's member order guarantees it).
class ModeManager {
  static const otter::log::Logger log_;

public:
  explicit ModeManager(HookDispatcher &hooks);

  // The owner stack is owned by the engine and stable for the manager's
  // lifetime; null is legal in registry-only tests.
  void set_owners(Owner_stack *owners) { owners_ = owners; }

  ModeManager(const ModeManager &) = delete;
  ModeManager &operator=(const ModeManager &) = delete;

  // Lifecycle hooks fire through this indirection; the default (set in
  // the constructor) emits straight on the owned dispatcher, the engine
  // overrides it with emit_hook so plugin `on` triggers enqueue before
  // the hooks run (ruling 16). One string argument only — that is every
  // shape the mode lifecycle emits.
  using Mode_hook_emit = std::function<bool(
      std::string_view name, std::span<const std::string> mode_stack,
      const std::string &arg)>;
  void set_hook_emitter(Mode_hook_emit emitter) {
    hook_emitter_ = std::move(emitter);
  }

  // -- registry ------------------------------------------------------------
  // Register or REPLACE a mode of the same name (user config overrides
  // built-ins) — a redefinition logs one warning. Major extensions are
  // indexed here; a later registration claiming an already-taken
  // extension overwrites the mapping with a warning (ruling 11).
  void register_mode(ModeDef def);

  // Remove a mode and its extension index entries; false when the name
  // is unknown. Open documents keep their state (the stack skips
  // unregistered names gracefully).
  bool unregister_mode(const std::string &name);

  // The registered mode, or null when unknown.
  const ModeDef *mode_def(const std::string &name) const;

  // The major a path's extension maps to, or an empty string when no
  // registered major claims it (ruling 11). A lazy `for` plugin can add
  // the mapping AFTER its document opened; the engine re-checks with
  // this before re-running the open flow.
  std::string major_for_path(const std::string &path) const;

  // The registry as rollback rows (defs + key-layer bindings); the
  // document states snapshot separately (snapshot_doc_states).
  [[nodiscard]] std::vector<Mode_snapshot> snapshot() const;
  // Replace the registry and its extension index with the rows, quietly
  // (rollback replaces what was there before — a redefinition warning
  // would be noise). Document states restore separately.
  void restore(const std::vector<Mode_snapshot> &rows);

  // The per-document stacks as rollback rows / the whole map replaced.
  [[nodiscard]] std::vector<Doc_state_snapshot> snapshot_doc_states() const;
  void restore_doc_states(const std::vector<Doc_state_snapshot> &rows);

  // Reset everything (the reload path): the registry, the extension
  // index and all document states. The focused document pointer stays
  // (the App still holds that document open).
  void clear();

  // -- document lifecycle ----------------------------------------------------
  // Choose the major by path extension, run its setup, then run every
  // minor's auto_enable(doc) — hits enable through the full
  // enable_minor_mode flow (requires chain, enable_fn, hook). No
  // matching extension means no major and an empty stack (ruling 11);
  // the auto_enable pass is skipped in that case.
  void on_document_opened(document::Document &doc, const std::string &path);

  // Run every minor's disable_fn (enable order), then the major's
  // teardown, then drop the state. A failure in any of them is logged
  // and the rest continues. Clears the focused pointer when it pointed
  // here.
  void on_document_closed(document::Document &doc);

  // Track the active document (hooks and slots fire along ITS stack).
  void set_focused_doc(document::Document *doc) { focused_doc_ = doc; }
  document::Document *focused_doc() const { return focused_doc_; }

  // -- minor modes -----------------------------------------------------------
  // Enable one minor: its `requires` chain is enabled first
  // (recursively; a cycle logs an error and rejects the whole chain),
  // then enable_fn, then the stack entry, then the
  // on_minor_mode_enabled hook. Already enabled = true (idempotent).
  bool enable_minor_mode(document::Document &doc, const std::string &name);

  // Disable one minor: refused (false) while another enabled minor
  // requires it; otherwise disable_fn, then the stack entry, then the
  // on_minor_mode_disabled hook.
  bool disable_minor_mode(document::Document &doc, const std::string &name);

  // Enable when off, disable when on. Returns whether the mode is
  // enabled afterwards.
  bool toggle_minor_mode(document::Document &doc, const std::string &name);

  // The enabled minors, in enable order.
  std::vector<std::string>
  active_minor_modes(const document::Document &doc) const;

  // -- major modes -----------------------------------------------------------
  // Old major teardown, then every enabled minor's disable_fn, then the
  // new major's setup and a fresh auto_enable pass, then the
  // on_major_mode_changed hook (the per-minor enable flows inside the
  // fresh pass DO fire their hooks; the mass disable does not — the
  // mode-change hook covers it). Unknown or non-major names are refused
  // (false); switching to the current major is a no-op.
  bool switch_major_mode(document::Document &doc, const std::string &name);

  // -- queries ---------------------------------------------------------------
  // The canonical stack (ruling 5): major at index 0, minors in enable
  // order after. Empty when the document has no major.
  std::vector<std::string> mode_stack(const document::Document &doc) const;

  // The key layers along the stack, REVERSED (later-enabled minors
  // first, the major's layer last) — batch B's dispatcher probes the
  // layers in this order. Layers of unregistered names are skipped.
  std::vector<const keymap::Keymap *>
  mode_keymaps(const document::Document &doc) const;
  // The FEEDABLE layers in the same order, each with its mode NAME: the
  // dispatcher feeds these and records the name as the pending owner's
  // identity (the pointer can dangle on a re-registration; see the
  // App's owner memory). Non-const like ModeDef::mode_keymap: a mode
  // registered without keys materializes its (empty) layer on demand,
  // so every registered mode contributes one.
  std::vector<std::pair<std::string, keymap::Keymap *>>
  mutable_mode_keymaps(document::Document &doc);

  // One mode's key layer, or null when the mode is unknown.
  const keymap::Keymap *keymap_for_mode(const std::string &name) const;

  // The document's state, or null when the document never opened.
  const DocModeState *state_for(const document::Document &doc) const;

private:
  // One hook emission through the indirection (the engine's emit_hook
  // when installed, the plain dispatcher otherwise).
  bool emit_mode_hook(const std::string &name,
                      const std::vector<std::string> &mode_stack,
                      const std::string &arg);

  // Recursive arm of enable_minor_mode: `visiting` carries the names on
  // the current `require` chain (the cycle guard).
  bool enable_minor_mode(document::Document &doc, const std::string &name,
                         std::unordered_set<std::string> &visiting);

  // The mutable state entry for `doc`, created (empty) when missing.
  DocModeState &state_of(document::Document &doc);

  // One protected lifecycle call; a failure logs and the flow continues.
  void run_lifecycle(std::string_view what, const ModeDef &def,
                     const sol::protected_function &fn);

  // The auto_enable pass: snapshot the minor names first (a hook may
  // register or unregister modes mid-pass), then enable every hit
  // through enable_minor_mode.
  void run_auto_enable(document::Document &doc);

  std::unordered_map<std::string, ModeDef> modes_;
  std::unordered_map<std::string, std::string> ext_to_major_;
  std::unordered_map<const document::Document *, DocModeState> doc_states_;
  document::Document *focused_doc_ = nullptr;
  Owner_stack *owners_ = nullptr;
  HookDispatcher &hooks_;
  Mode_hook_emit hook_emitter_; // null = emit straight on hooks_
};

} // namespace otter::script

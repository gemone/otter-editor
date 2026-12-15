#include "script/mode_manager.h"

#include "log/log.h"
#include "platform/path.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace otter::script {

const otter::log::Logger ModeManager::log_ = {};

namespace {

// Same normalization as the LSP manager's extension table: lowercase,
// leading dot included. Ruling 11 resolves conflicts by later-wins (the
// register_mode warnings cover it).
std::string normalized_extension(const std::string &path) {
  std::string ext =
      platform::path_to_utf8(platform::path_from_utf8(path).extension());
  std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  if (!ext.empty() && ext.front() != '.')
    ext.insert(ext.begin(), '.');
  return ext;
}

std::string lowered(std::string text) {
  std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return text;
}

} // namespace

ModeManager::ModeManager(HookDispatcher &hooks) : hooks_(hooks) {
  // The default indirection emits straight on the dispatcher; the
  // engine replaces this with its emit_hook in initialize().
  hook_emitter_ = [this](std::string_view name,
                         std::span<const std::string> mode_stack,
                         const std::string &arg) {
    return hooks_.emit(name, mode_stack, arg);
  };
}

void ModeManager::register_mode(ModeDef def) {
  const std::string name = def.name;
  if (name.empty()) {
    log_.warning("mode definition without a name ignored");
    return;
  }
  if (modes_.contains(name))
    log_.warning("mode '{}' redefined (later registration wins)", name);

  // Ruling 11: extension conflicts resolve by later-wins, with a warning
  // at the moment the mapping changes hands. Minors carry no extensions.
  if (def.type == ModeDef::Type::major) {
    for (std::string &ext : def.extensions) {
      ext = lowered(std::move(ext));
      if (!ext.empty() && ext.front() != '.')
        ext.insert(ext.begin(), '.');
      if (const auto it = ext_to_major_.find(ext);
          it != ext_to_major_.end() && it->second != name) {
        log_.warning("extension '{}' claimed by both '{}' and '{}'; "
                     "the later registration wins",
                     ext, it->second, name);
      }
      ext_to_major_.insert_or_assign(ext, name);
    }
  }
  modes_.insert_or_assign(name, std::move(def));
}

bool ModeManager::unregister_mode(const std::string &name) {
  if (modes_.erase(name) == 0)
    return false;
  std::erase_if(ext_to_major_,
                [&name](const auto &entry) { return entry.second == name; });
  return true;
}

const ModeDef *ModeManager::mode_def(const std::string &name) const {
  const auto it = modes_.find(name);
  return it == modes_.end() ? nullptr : &it->second;
}

std::string ModeManager::major_for_path(const std::string &path) const {
  const auto it = ext_to_major_.find(normalized_extension(path));
  return it == ext_to_major_.end() ? std::string() : it->second;
}

std::vector<Mode_snapshot> ModeManager::snapshot() const {
  std::vector<Mode_snapshot> rows;
  rows.reserve(modes_.size());
  for (const auto &[name, def] : modes_) {
    Mode_snapshot row;
    row.name = name;
    row.owner = def.owner;
    row.type = def.type;
    row.extensions = def.extensions;
    row.requires_ = def.requires_;
    row.auto_enable = def.auto_enable;
    row.setup = def.setup;
    row.teardown = def.teardown;
    row.enable_fn = def.enable_fn;
    row.disable_fn = def.disable_fn;
    row.bindings =
        def.keymap() != nullptr
            ? def.keymap()->list_bindings()
            : std::vector<std::pair<key::KeySequence, command::CommandId>>{};
    rows.push_back(std::move(row));
  }
  return rows;
}

void ModeManager::restore(const std::vector<Mode_snapshot> &rows) {
  // Quiet rebuild: the registry and the extension index go back
  // wholesale, without the redefinition warnings a live registration
  // would log — a rollback restores what was there, it does not
  // redefine anything.
  modes_.clear();
  ext_to_major_.clear();
  for (const Mode_snapshot &row : rows) {
    ModeDef def;
    def.name = row.name;
    def.owner = row.owner;
    def.type = row.type;
    def.extensions = row.extensions;
    def.requires_ = row.requires_;
    def.auto_enable = row.auto_enable;
    def.setup = row.setup;
    def.teardown = row.teardown;
    def.enable_fn = row.enable_fn;
    def.disable_fn = row.disable_fn;
    if (!row.bindings.empty()) {
      keymap::Keymap &layer = def.mode_keymap();
      for (const auto &[seq, id] : row.bindings)
        (void)layer.bind(seq, id); // snapshot rows were valid when recorded
    }
    // The extension-index bookkeeping mirrors register_mode, minus the
    // warnings (ruling 11: same normalization, later-wins conflict
    // policy is irrelevant here — the rows ARE the pre-state).
    for (std::string &ext : def.extensions) {
      ext = lowered(std::move(ext));
      if (!ext.empty() && ext.front() != '.')
        ext.insert(ext.begin(), '.');
      ext_to_major_.insert_or_assign(ext, def.name);
    }
    modes_.insert_or_assign(def.name, std::move(def));
  }
}

std::vector<Doc_state_snapshot> ModeManager::snapshot_doc_states() const {
  std::vector<Doc_state_snapshot> rows;
  rows.reserve(doc_states_.size());
  for (const auto &[doc, state] : doc_states_)
    rows.push_back({doc, state.major, state.minors});
  return rows;
}

void ModeManager::restore_doc_states(
    const std::vector<Doc_state_snapshot> &rows) {
  doc_states_.clear();
  for (const Doc_state_snapshot &row : rows)
    doc_states_.insert_or_assign(row.doc, DocModeState{row.major, row.minors});
}

void ModeManager::clear() {
  modes_.clear();
  ext_to_major_.clear();
  doc_states_.clear();
}

void ModeManager::on_document_opened(document::Document &doc,
                                     const std::string &path) {
  // Re-opening the same document resets its state.
  DocModeState &state = doc_states_[&doc];
  state.minors.clear();

  // One extension→major resolution, shared with the engine's predicate
  // (major_for_path) so the two can never disagree.
  const std::string major = major_for_path(path);
  if (major.empty()) {
    // Ruling 11: unknown extension = no major, empty stack; the
    // auto_enable pass belongs to a mode stack and is skipped.
    state.major.clear();
    return;
  }
  state.major = major;
  if (const ModeDef *major = mode_def(state.major))
    run_lifecycle("setup", *major, major->setup);
  run_auto_enable(doc);
}

void ModeManager::on_document_closed(document::Document &doc) {
  const auto it = doc_states_.find(&doc);
  if (it == doc_states_.end())
    return;
  // Minors unwind first, then the major (spec order); any failure is
  // logged and the rest continues.
  const ModeDef *major = mode_def(it->second.major);
  for (const std::string &minor : it->second.minors)
    if (const ModeDef *def = mode_def(minor))
      run_lifecycle("disable", *def, def->disable_fn);
  if (major)
    run_lifecycle("teardown", *major, major->teardown);
  doc_states_.erase(it);
  if (focused_doc_ == &doc)
    focused_doc_ = nullptr;
}

bool ModeManager::enable_minor_mode(document::Document &doc,
                                    const std::string &name) {
  std::unordered_set<std::string> visiting;
  return enable_minor_mode(doc, name, visiting);
}

bool ModeManager::enable_minor_mode(document::Document &doc,
                                    const std::string &name,
                                    std::unordered_set<std::string> &visiting) {
  const ModeDef *def = mode_def(name);
  if (def == nullptr || def->type != ModeDef::Type::minor)
    return false;

  DocModeState &state = state_of(doc);
  if (std::find(state.minors.begin(), state.minors.end(), name) !=
      state.minors.end())
    return true; // already enabled

  // Cycle guard: a name already on the enable chain is a `requires`
  // loop; the whole chain is rejected.
  if (!visiting.insert(name).second) {
    log_.error("minor mode '{}' requires itself (a `requires` cycle); "
               "the chain is rejected",
               name);
    return false;
  }

  // Dependencies first; a failed dependency rejects this mode too.
  for (const std::string &dep : def->requires_) {
    if (!enable_minor_mode(doc, dep, visiting)) {
      log_.warning("minor mode '{}' skipped: its dependency '{}' did not "
                   "enable",
                   name, dep);
      visiting.erase(name);
      return false;
    }
  }

  run_lifecycle("enable", *def, def->enable_fn);
  state.minors.push_back(name);
  const std::vector<std::string> stack = mode_stack(doc);
  emit_mode_hook("on_minor_mode_enabled", stack, name);
  visiting.erase(name);
  return true;
}

bool ModeManager::disable_minor_mode(document::Document &doc,
                                     const std::string &name) {
  const ModeDef *def = mode_def(name);
  if (def == nullptr)
    return false;
  DocModeState &state = state_of(doc);
  const auto it = std::find(state.minors.begin(), state.minors.end(), name);
  if (it == state.minors.end())
    return false;

  // Another enabled minor of THIS document holding a dependency on
  // `name` pins it on.
  for (const std::string &other : state.minors) {
    if (other == name)
      continue;
    const ModeDef *other_def = mode_def(other);
    if (other_def != nullptr &&
        std::find(other_def->requires_.begin(), other_def->requires_.end(),
                  name) != other_def->requires_.end())
      return false;
  }

  run_lifecycle("disable", *def, def->disable_fn);
  state.minors.erase(it);
  const std::vector<std::string> stack = mode_stack(doc);
  emit_mode_hook("on_minor_mode_disabled", stack, name);
  return true;
}

bool ModeManager::toggle_minor_mode(document::Document &doc,
                                    const std::string &name) {
  const DocModeState *state = state_for(doc);
  if (state != nullptr && std::find(state->minors.begin(), state->minors.end(),
                                    name) != state->minors.end())
    return !disable_minor_mode(doc, name);
  return enable_minor_mode(doc, name);
}

std::vector<std::string>
ModeManager::active_minor_modes(const document::Document &doc) const {
  const DocModeState *state = state_for(doc);
  return state == nullptr ? std::vector<std::string>{} : state->minors;
}

bool ModeManager::switch_major_mode(document::Document &doc,
                                    const std::string &name) {
  const ModeDef *next = mode_def(name);
  if (next == nullptr || next->type != ModeDef::Type::major)
    return false;
  DocModeState &state = state_of(doc);
  if (state.major == name)
    return true; // nothing to switch

  // Spec order: old major teardown, then the minors' disable_fn, then
  // the new major's setup and a fresh auto_enable pass. The mass
  // disable skips the per-minor hooks — on_major_mode_changed covers
  // the transition.
  if (const ModeDef *old = mode_def(state.major); old != nullptr)
    run_lifecycle("teardown", *old, old->teardown);
  for (const std::string &minor : state.minors)
    if (const ModeDef *def = mode_def(minor))
      run_lifecycle("disable", *def, def->disable_fn);
  state.minors.clear();
  state.major = name;

  run_lifecycle("setup", *next, next->setup);
  run_auto_enable(doc);
  const std::vector<std::string> stack = mode_stack(doc);
  emit_mode_hook("on_major_mode_changed", stack, name);
  return true;
}

std::vector<std::string>
ModeManager::mode_stack(const document::Document &doc) const {
  const DocModeState *state = state_for(doc);
  if (state == nullptr || state->major.empty())
    return {};
  std::vector<std::string> stack;
  stack.reserve(state->minors.size() + 1);
  stack.push_back(state->major);
  stack.insert(stack.end(), state->minors.begin(), state->minors.end());
  return stack;
}

std::vector<const keymap::Keymap *>
ModeManager::mode_keymaps(const document::Document &doc) const {
  const std::vector<std::string> stack = mode_stack(doc);
  std::vector<const keymap::Keymap *> layers;
  layers.reserve(stack.size());
  // Reversed: later-enabled minors first, the major's layer last.
  for (auto it = stack.rbegin(); it != stack.rend(); ++it)
    if (const ModeDef *def = mode_def(*it))
      layers.push_back(def->keymap());
  return layers;
}

std::vector<std::pair<std::string, keymap::Keymap *>>
ModeManager::mutable_mode_keymaps(document::Document &doc) {
  const std::vector<std::string> stack = mode_stack(doc);
  std::vector<std::pair<std::string, keymap::Keymap *>> layers;
  layers.reserve(stack.size());
  // Reversed like mode_keymaps: later-enabled minors first, the major's
  // layer last.
  for (auto it = stack.rbegin(); it != stack.rend(); ++it) {
    const auto found = modes_.find(*it);
    if (found == modes_.end())
      continue;
    layers.emplace_back(found->first, &found->second.mode_keymap());
  }
  return layers;
}

const keymap::Keymap *
ModeManager::keymap_for_mode(const std::string &name) const {
  const ModeDef *def = mode_def(name);
  return def == nullptr ? nullptr : def->keymap();
}

const DocModeState *
ModeManager::state_for(const document::Document &doc) const {
  const auto it = doc_states_.find(&doc);
  return it == doc_states_.end() ? nullptr : &it->second;
}

DocModeState &ModeManager::state_of(document::Document &doc) {
  return doc_states_[&doc];
}

bool ModeManager::emit_mode_hook(const std::string &name,
                                 const std::vector<std::string> &mode_stack,
                                 const std::string &arg) {
  if (hook_emitter_)
    return hook_emitter_(name, mode_stack, arg);
  return hooks_.emit(name, mode_stack, arg);
}

void ModeManager::run_lifecycle(std::string_view what, const ModeDef &def,
                                const sol::protected_function &fn) {
  if (!fn.valid())
    return;
  // The registering owner is active for the lifecycle call (phase 20).
  Plugin_scope scope(owners_, def.owner);
  const sol::protected_function_result r = fn();
  if (!r.valid()) {
    const sol::error e = r;
    log_.warning("mode '{}' {} failed: {}", def.name, what, e.what());
  }
}

void ModeManager::run_auto_enable(document::Document &doc) {
  // Snapshot the minor names first: a hook fired by one enable may
  // register or unregister modes while the pass is running.
  std::vector<std::string> minors;
  for (const auto &[name, def] : modes_) {
    if (def.type != ModeDef::Type::minor || !def.auto_enable)
      continue;
    Plugin_scope scope(owners_, def.owner);
    if (def.auto_enable(doc))
      minors.push_back(name);
  }
  for (const std::string &name : minors)
    static_cast<void>(enable_minor_mode(doc, name));
}

} // namespace otter::script

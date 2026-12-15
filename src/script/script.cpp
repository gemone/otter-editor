#include "script/script.h"

#include "app/app.h"
#include "document/property.h"
#include "script/api_bindings.h"
#include "script/binding_support.h"
#include "script/doc_usertype.h"
#include "script/git_bindings.h"
#include "script/git_jobs.h"
#include "script/language_bindings.h"
#include "script/loader.h"
#include "script/mode_manager.h"
#include "script/permission_denied.h"
#include "script/rollback.h"
#include "ui/file_tree_view.h"

#include "git/status.h"

#include "log/log.h"

#include "keymap/keymap.h"

#include <algorithm>
#include <chrono>
#include <utility>

namespace otter::script {

const otter::log::Logger ScriptEngine::log_ = {};

ScriptEngine::ScriptEngine(app::App *app) : app_(app) {}

bool ScriptEngine::has_permission(Permission permission) const {
  return plugins_.permits(owners_.current(), permission);
}

void ScriptEngine::require_permission(Permission permission,
                                      std::string_view action) const {
  if (has_permission(permission))
    return;
  throw Permission_denied(std::string(owners_.current()), permission,
                          std::string(action));
}

// Out of line: the unique_ptr members delete through types completed in
// this file (and, for the loader, through its header).
ScriptEngine::~ScriptEngine() = default;

// One rate-limited warning per 60 s window: the first failure logs, the
// next repeats only after a minute (the same cadence HookDispatcher
// applies to hook callback failures).
void ScriptEngine::warn_limited(std::string_view message) {
  const std::chrono::steady_clock::time_point now =
      std::chrono::steady_clock::now();
  if (last_rule_warn_ != std::chrono::steady_clock::time_point{} &&
      now - last_rule_warn_ < std::chrono::seconds(60))
    return;
  last_rule_warn_ = now;
  log_.warning(message);
}

// The string ask-points' shared tail: the three-state slot result maps
// onto the string contract — a string value becomes the string, nil, an
// error or any other type becomes "" (the built-in surface draws).
std::string ScriptEngine::string_answer_or_empty(const Slot_result &hit) {
  if (hit.status != Slot_result::Status::value ||
      hit.value.get_type(0) != sol::type::string)
    return {};
  return hit.value.get<std::string>(0);
}

void ScriptEngine::complete_git_job(std::uint64_t id, Git_job_result result) {
  // An unknown id is the reload/cancel/late-completion path: the callback
  // died with its generation, so there is nothing to invoke. A disabled
  // engine (memory circuit breaker) must not run Lua either.
  if (lua_ == nullptr || memory_.disabled() || git_jobs_ == nullptr ||
      !git_jobs_->has(id))
    return;
  sol::state_view lua(lua_->sol());
  sol::table args = lua.create_table();
  args["code"] = result.code;
  args["out"] = std::move(result.out);
  args["err"] = std::move(result.err);
  args["timed_out"] = result.timed_out;
  args["cancelled"] = result.cancelled;
  git_jobs_->complete(id, args);
}

void ScriptEngine::emit_git_status(const git::Repo_status &status) {
  // No subscriber and the build is pure overhead on the install cadence;
  // a disabled engine must not run Lua (memory circuit breaker).
  if (lua_ == nullptr || memory_.disabled() ||
      !hooks_.has("on_git_status"))
    return;
  // The table is built BEFORE any callback runs (one shape source with
  // otter.git.status(), D5): a callback that rebinds the cache can never
  // dangle the model reference the table was copied from.
  sol::state_view lua(lua_->sol());
  sol::table table = git_status_table(lua, status);
  emit_hook("on_git_status", std::span<const std::string>{}, table);
}

bool ScriptEngine::build_state() {
  auto state = std::make_unique<LuaState>();
  // The guard registers with the state before any script can run.
  memory_.attach(state->raw());
  bindings_ = std::make_unique<ApiBindings>(*this);
  bindings_->bind_all(*state);
  lua_ = std::move(state);
  return true;
}

bool ScriptEngine::initialize() {  // The mode manager and the loader are stateless toward Lua (the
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
  // The runtime grammar loader (spec §2): created with the other
  // engine-owned subsystems, before the state (its enqueue entry point is
  // reachable from the very first bind pass).
  if (grammar_loader_ == nullptr)
    grammar_loader_ = std::make_unique<Grammar_loader>(*this);
  // The otter.git callback registry holds sol handles, so it exists before
  // the first bind pass; reload() keeps it and clears it in place.
  if (git_jobs_ == nullptr)
    git_jobs_ = std::make_unique<Git_jobs>();
  // The owner stack outlives every registry (it is a plain engine member);
  // hand its address to each registry that invokes a Lua callback.
  hooks_.set_owners(&owners_);
  slots_.set_owners(&owners_);
  actions_.set_owners(&owners_);
  if (modes_ != nullptr)
    modes_->set_owners(&owners_);
  if (git_jobs_ != nullptr)
    git_jobs_->set_owners(&owners_);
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
  // A management reload was requested since the last frame: run it now,
  // outside any Lua call stack. The rebuilt state handles this frame.
  if (reload_requested_) {
    reload_requested_ = false;
    reload();
    return;
  }
  if (lua_ == nullptr || memory_.disabled())
    return;
  // The load queue drains every frame; a trigger enqueued since the
  // last tick loads here. Mergeable hooks fire once per tick.
  if (loader_ != nullptr && loader_->drain())
    reconcile_open_documents();
  hooks_.tick_pending();
  // Finished grammar compile jobs land here: the registry insert and the
  // on_language_loaded emission (or the failure notice) run on the main
  // thread, between frames.
  if (grammar_loader_ != nullptr)
    grammar_loader_->drain();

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

bool ScriptEngine::mode_attach_pending(const document::Document &doc,
                                       const std::string &path) const {
  if (modes_ == nullptr)
    return false;
  // A document with a major (or of manual minors) is left alone, and an
  // absent state (after reload() clears the mode manager) counts as
  // empty.
  const DocModeState *state = modes_->state_for(doc);
  if (state != nullptr && (!state->major.empty() || !state->minors.empty()))
    return false;
  return !modes_->major_for_path(path).empty();
}

void ScriptEngine::reconcile_open_documents(bool note_attached) {
  // A document opened while its mode did not exist yet — the file main()
  // opens before run() loads the built-in assets, or one opened before a
  // lazy `for` plugin registered the mode — still has an empty stack and
  // every language-filtered rule stays silent. Re-run the open flow now
  // that the extension table can resolve it; on_document_opened attaches
  // the major, runs its setup and re-notes the `for` triggers. Documents
  // left alone re-note directly when the caller asks (the post-load scan,
  // which must refresh every open document against the rebuilt table).
  for (const auto &[doc, path] : doc_paths_) {
    if (doc == nullptr)
      continue;
    if (mode_attach_pending(*doc, path))
      on_document_opened(const_cast<document::Document &>(*doc), path);
    else if (note_attached)
      note_for_triggers(*doc, path);
  }
}

void ScriptEngine::notify_open_documents() {
  if (loader_ == nullptr)
    return;
  // The load sequence re-scans the plugin table, so every open document
  // re-evaluates its `for` triggers against the fresh pending entries; a
  // document whose stack is still empty first re-runs the open flow
  // (which notes its triggers itself).
  reconcile_open_documents(/*note_attached=*/true);
}

// The render chain's rule pass (rulings 2/3): one budgeted protected
// call into the embedded Lua driver, then the collected spans move into
// the frame's property tree. Nothing here can break the frame: a failed
// call (script error, budget overrun) logs rate-limited and the render
// chain continues with whatever spans landed before the failure.
void ScriptEngine::run_visible_rules(document::Document &doc,
                                     std::size_t first_byte,
                                     std::size_t last_byte,
                                     document::PropertyIntervalTree &out) {
  if (lua_ == nullptr || memory_.disabled() || rules_.size() == 0)
    return;
  // The Lua driver reads the buffer through the otter.buffer sugar,
  // which resolves the FOCUSED document; a range asked for another
  // document cannot be served consistently, so the pass is skipped.
  if (focused_doc_ != &doc)
    return;
  set_render_phase(true);
  frame_properties_.clear();
  memory_.begin(MemoryGuard::kRuleTimeout);
  bool failed = false;
  std::string failure;
  if (const sol::protected_function run_all =
          lua_->sol()["otter"]["_internal"]["run_all_rules"];
      run_all.valid()) {
    const sol::protected_function_result result = run_all(
        static_cast<long long>(first_byte), static_cast<long long>(last_byte));
    if (!result.valid())
      failure = static_cast<const sol::error &>(result).what();
    failed = !result.valid();
  } else {
    failed = true;
    failure = "otter._internal.run_all_rules is missing";
  }
  memory_.end();
  set_render_phase(false);
  if (failed)
    warn_limited("rule driver failed: " + failure);
  // Collected spans become lua-rule properties (priority 10: on the
  // syntax pass's level, below the LSP diagnostics' 100). Partial output
  // from a failed frame still counts — a broken rule must not erase its
  // siblings' work.
  for (Property_span &span : frame_properties_) {
    document::PropertySpan prop;
    prop.start_byte = span.start;
    prop.end_byte = span.finish;
    prop.source = "lua-rule";
    prop.priority = 10;
    prop.props.emplace("face", span.face);
    out.insert(std::move(prop));
  }
  frame_properties_.clear();
}

// -- (B3) the four ask-points ----------------------------------------------
// The shared shape: guard the engine, walk the slot registry along the
// focused mode stack under the slot's budget, then parse the answer (or
// hand the default chain back). Slot errors were already logged (rate
// limited) by the registry.

int ScriptEngine::indent_columns(document::Document &doc, std::size_t line,
                                 std::size_t prev_line) {
  if (lua_ == nullptr || memory_.disabled() || focused_doc_ != &doc)
    return -1;
  const std::vector<std::string> stack = focused_mode_stack();
  memory_.begin(MemoryGuard::kCommandTimeout);
  Slot_result hit =
      slots_.invoke("indent.compute", stack, static_cast<long long>(line),
                    static_cast<long long>(prev_line),
                    sol::make_object(lua_->sol(), Doc_handle{this, &doc}));
  memory_.end();
  if (hit.status != Slot_result::Status::value ||
      hit.value.get_type(0) != sol::type::number)
    return -1; // nil / error / a non-number answer: the default applies
  return hit.value.get<int>(0);
}

std::optional<std::vector<Format_edit>>
ScriptEngine::format_before_save(document::Document &doc) {
  if (lua_ == nullptr || memory_.disabled() || focused_doc_ != &doc)
    return std::nullopt;
  const std::vector<std::string> stack = focused_mode_stack();
  memory_.begin(MemoryGuard::kFormatTimeout);
  Slot_result hit =
      slots_.invoke("format.before_save", stack,
                    sol::make_object(lua_->sol(), Doc_handle{this, &doc}));
  memory_.end();
  if (hit.status != Slot_result::Status::value ||
      hit.value.get_type(0) != sol::type::table)
    return std::nullopt; // nil / error / a non-table return: skip
  const sol::table batch = hit.value.get<sol::table>(0);
  const std::size_t count = batch.size();
  if (count == 0)
    return std::nullopt; // an empty batch is a skip, not a no-op save
  // One wrong row drops the whole batch (no partial application).
  std::vector<Format_edit> rows;
  rows.reserve(count);
  for (std::size_t i = 1; i <= count; ++i) {
    const sol::object entry = batch[i];
    if (entry.get_type() != sol::type::table)
      return std::nullopt;
    const sol::table row = entry;
    if (row["start"].get_type() != sol::type::number ||
        row["finish"].get_type() != sol::type::number ||
        row["text"].get_type() != sol::type::string)
      return std::nullopt;
    const long long start = row.get<long long>("start");
    const long long finish = row.get<long long>("finish");
    if (start < 0 || finish < 0)
      return std::nullopt;
    rows.push_back(Format_edit{static_cast<std::size_t>(start),
                               static_cast<std::size_t>(finish),
                               row.get<std::string>("text")});
  }
  return rows;
}

std::string ScriptEngine::statusline_text(const Statusline_material &material) {
  if (lua_ == nullptr || memory_.disabled())
    return {};
  const std::vector<std::string> stack = focused_mode_stack();
  sol::state_view view(lua_->sol());
  sol::table ed = view.create_table();
  ed["mode_badge"] = material.mode_badge;
  ed["line"] = material.line;
  ed["col"] = material.col;
  ed["line_count"] = material.line_count;
  ed["path"] = material.path;
  ed["dirty"] = material.dirty;
  return invoke_string_scoped("statusline.render",
                              MemoryGuard::kStatuslineTimeout, stack, ed);
}

std::string ScriptEngine::tabbar_text(const Tabbar_material &material,
                                      std::span<const std::string> mode_stack) {
  // statusline_text's contract, one bar up: the ask lives in
  // tab_bar_items() (never draw), the caller hands the stack in (one
  // copy per rebuild) and owns the frame-wide budget scope around the
  // loop (see MemoryGuard::begin_frame — one 20 ms stall per rebuild,
  // not one per tab; the per-ask arm inside invoke_string_scoped clamps
  // to that deadline). Every non-string answer lands on the built-in
  // title.
  if (lua_ == nullptr || memory_.disabled())
    return {};
  sol::state_view view(lua_->sol());
  sol::table tab_info = view.create_table();
  tab_info["index"] = material.index;
  tab_info["path"] = material.path;
  tab_info["name"] = material.name;
  tab_info["modified"] = material.modified;
  tab_info["language"] = material.language;
  tab_info["cursor_line"] = material.cursor_line;
  tab_info["cursor_col"] = material.cursor_col;
  tab_info["is_active"] = material.is_active;
  tab_info["is_untitled"] = material.is_untitled;
  // §7 keeps the tab's index as the slot's second argument — a handler
  // can target the tab without parsing the table.
  return invoke_string_scoped("tabbar.render", MemoryGuard::kTabBarTimeout,
                              mode_stack, tab_info,
                              static_cast<long long>(material.index));
}

bool ScriptEngine::has_slot(std::string_view name) const {
  return slots_.has_named_slot(name);
}

std::string
ScriptEngine::filetree_text(const ui::Filetree_row &material,
                            std::span<const std::string> mode_stack) {
  // tabbar_text's contract, one list over: the caller owns the frame
  // budget scope around the row loop (one 20 ms stall per pass, not one
  // per row) and hands the focused mode stack in. Every non-string
  // answer lands on the built-in row name. The row arrives as the view's
  // own Filetree_row: the engine reads its fields straight into the Lua
  // table (field-identical, so no per-row material copy).
  if (lua_ == nullptr || memory_.disabled())
    return {};
  sol::state_view view(lua_->sol());
  sol::table row = view.create_table();
  row["index"] = material.index;
  row["path"] = material.path;
  row["name"] = material.name;
  row["is_dir"] = material.is_dir;
  row["is_symlink"] = material.is_symlink;
  row["expanded"] = material.expanded;
  row["selected"] = material.selected;
  row["depth"] = material.depth;
  // The row's visible index as the slot's second argument, like §7's
  // tabbar.render — a handler can target a row without parsing the table.
  return invoke_string_scoped("filetree.render", MemoryGuard::kFileTreeTimeout,
                              mode_stack, row,
                              static_cast<long long>(material.index));
}

std::optional<std::string> ScriptEngine::hover_content(document::Document &doc,
                                                       std::size_t byte) {
  if (lua_ == nullptr || memory_.disabled() || focused_doc_ != &doc)
    return std::nullopt;
  const std::vector<std::string> stack = focused_mode_stack();
  memory_.begin(MemoryGuard::kCommandTimeout);
  Slot_result hit =
      slots_.invoke("hover.content", stack,
                    sol::make_object(lua_->sol(), Doc_handle{this, &doc}),
                    static_cast<long long>(byte));
  memory_.end();
  if (hit.status != Slot_result::Status::value ||
      hit.value.get_type(0) != sol::type::string)
    return std::nullopt; // the LSP hover pipeline continues
  return hit.value.get<std::string>(0);
}

void ScriptEngine::track_doc_handle(Doc_handle *handle) {
  doc_handles_.push_back(handle);
}

void ScriptEngine::untrack_doc_handle(Doc_handle *handle) {
  std::erase(doc_handles_, handle);
}

void ScriptEngine::null_doc_handles_for(const document::Document *doc) {
  for (Doc_handle *handle : doc_handles_)
    if (handle->doc == doc)
      handle->doc = nullptr;
}

void ScriptEngine::note_for_triggers(const document::Document &doc,
                                     const std::string &path) {
  if (loader_ == nullptr)
    return;
  std::string major;
  if (modes_ != nullptr) {
    if (const auto *state = modes_->state_for(doc))
      major = state->major;
  }
  loader_->note_for_triggers(path, major);
}

void ScriptEngine::on_document_opened(document::Document &doc,
                                      const std::string &path) {
  doc_paths_[&doc] = path;
  if (modes_ != nullptr)
    modes_->on_document_opened(doc, path);
  note_for_triggers(doc, path);
}

void ScriptEngine::on_document_closed(document::Document &doc) {
  // Doc objects held by Lua go inert BEFORE the buffer is replaced: any
  // method on them now throws "doc object has no document" instead of
  // reading (or writing) the replacement buffer's bytes.
  null_doc_handles_for(&doc);
  doc_paths_.erase(&doc);
  if (modes_ != nullptr)
    modes_->on_document_closed(doc);
}

std::string_view ScriptEngine::path_of(const document::Document *doc) const {
  const auto found = doc_paths_.find(doc);
  return found == doc_paths_.end() ? std::string_view{} : found->second;
}

std::vector<std::string> ScriptEngine::focused_mode_stack() const {
  if (modes_ == nullptr || focused_doc_ == nullptr)
    return {};
  return modes_->mode_stack(*focused_doc_);
}

void ScriptEngine::set_focused_doc(document::Document *doc) {
  focused_doc_ = doc;
  if (modes_ != nullptr)
    modes_->set_focused_doc(doc);
}

Menu_build ScriptEngine::build_menu(const Menu_row &row,
                                    const std::size_t max_rows) {
  Menu_build out;
  if (lua_ == nullptr)
    return out; // never built: no state, no card
  sol::state_view view(lua_->sol());
  sol::table info = view.create_table();
  // The u8string hop keeps multi-byte names intact (the binding_support
  // path_to_utf8 contract): the path AND its extension go through it — a
  // raw .string() can throw or mangle on Windows code pages.
  info["path"] = path_to_utf8(row.path).value_or(std::string{});
  info["name"] = row.name;
  info["is_dir"] = row.is_dir;
  info["is_symlink"] = row.is_symlink;
  info["expanded"] = row.expanded;
  info["depth"] = row.depth;
  // The extension token the filter compares: utf8-aware, dot stripped.
  std::string ext = path_to_utf8(row.path.extension()).value_or(std::string{});
  if (!ext.empty() && ext.front() == '.')
    ext.erase(0, 1);
  // One row per matching registration, in registration order: each
  // callback is re-wrapped with THIS row's info table and stored through
  // the same generation-tagged registry the message.post cards use.
  for (const MenuRegistry::Row &menu : menus_.rows()) {
    if (!MenuRegistry::matches(menu, row.is_dir, ext))
      continue;
    if (out.rows.size() == max_rows) {
      out.truncated = true;
      break;
    }
    sol::protected_function fn = menu.fn;
    sol::object info_obj = info;
    // sol2 v3.5 has no anonymous-function factory: the closure is built
    // through a scratch table (set_function), then extracted as a
    // reference-backed function — the scratch table itself is garbage
    // once the reference lands in the generation-tagged registry below.
    sol::table scratch = view.create_table();
    scratch.set_function("run", [fn, info_obj]() -> void {
      sol::protected_function_result result = fn(info_obj);
      // An inner error re-throws as a Lua error so the ActionRegistry's
      // protected call reports it (the card already closed: popup_run_action
      // pops before running, so the report lands after the card is gone).
      if (!result.valid()) {
        const sol::error e = result;
        throw sol::error(e.what());
      }
    });
    Menu_action action;
    action.label = menu.name;
    action.ref = actions_.add(
        menu.name, /*key=*/"",
        sol::protected_function(scratch.get<sol::function>("run")), menu.owner);
    out.rows.push_back(std::move(action));
  }
  if (out.truncated) {
    // At most one line per second (the ActionRegistry warn_limited
    // cadence): a context menu reopens often.
    const auto now = std::chrono::steady_clock::now();
    if (menu_truncate_warn_ == std::chrono::steady_clock::time_point{} ||
        now - menu_truncate_warn_ >= std::chrono::seconds(1)) {
      menu_truncate_warn_ = now;
      log_.warning("filetree_menu: context actions truncated to " +
                   std::to_string(max_rows));
    }
  }
  return out;
}

Git_menu_build ScriptEngine::build_git_menu(const std::string_view tab,
                                            const std::size_t max_rows) {
  Git_menu_build out;
  if (lua_ == nullptr || app_ == nullptr)
    return out; // no state, or no registry to resolve names against
  sol::state_view view(lua_->sol());
  try {
    const sol::object menu_obj = view["otter"]["git"]["menu"];
    if (menu_obj.get_type() != sol::type::table)
      return out;
    const sol::object tab_obj = menu_obj.as<sol::table>()[std::string(tab)];
    if (tab_obj.get_type() != sol::type::table)
      return out; // no array for this tab: nothing to build
    const sol::table entries = tab_obj.as<sol::table>();
    const std::size_t count = entries.size();
    std::string unknown;
    for (std::size_t i = 1; i <= count; ++i) {
      // Declarative data, not a callback contract: a malformed entry is
      // ignored silently rather than reported.
      const sol::object entry_obj = entries[i];
      if (entry_obj.get_type() != sol::type::table)
        continue;
      const sol::table entry = entry_obj.as<sol::table>();
      const sol::object label_obj = entry["label"];
      const sol::object command_obj = entry["command"];
      if (label_obj.get_type() != sol::type::string ||
          command_obj.get_type() != sol::type::string)
        continue;
      const std::string label = label_obj.as<std::string>();
      const std::string name = command_obj.as<std::string>();
      if (label.empty() || name.empty())
        continue;
      const command::Command *cmd = app_->commands().find_by_name(name);
      if (cmd == nullptr) {
        out.skipped.push_back(name);
        if (!unknown.empty())
          unknown += ", ";
        unknown += name;
        continue;
      }
      if (out.rows.size() >= max_rows) {
        out.truncated = true;
        break;
      }
      // Only a boolean true marks a row as agnostic; any other value (or a
      // missing key) keeps the row bound to the pressed row. Agnostic rows
      // are for WHOLE-TAB actions only: marking a selection-dependent row
      // (e.g. Branches Checkout) makes it act on the current selection after
      // a refs install instead of the pressed row.
      const sol::object agnostic_obj = entry["row_agnostic"];
      const bool row_agnostic =
          agnostic_obj.get_type() == sol::type::boolean &&
          agnostic_obj.as<bool>();
      out.rows.push_back(Git_menu_action{label, cmd->id, row_agnostic});
    }
    // One line per build naming every skipped command: the menu is small and
    // the user should learn the whole typo set from one open.
    if (!unknown.empty())
      log_.warning("git menu '{}': unknown commands: {}", tab, unknown);
  } catch (const sol::error &e) {
    log_.warning("git menu '{}': {}", tab, e.what());
    return Git_menu_build{};
  } catch (const std::exception &e) {
    log_.warning("git menu '{}': {}", tab, e.what());
    return Git_menu_build{};
  }
  if (out.truncated) {
    // At most one line per second (the build_menu cadence): a context menu
    // reopens often.
    const auto now = std::chrono::steady_clock::now();
    if (git_menu_truncate_warn_ == std::chrono::steady_clock::time_point{} ||
        now - git_menu_truncate_warn_ >= std::chrono::seconds(1)) {
      git_menu_truncate_warn_ = now;
      log_.warning("git menu '{}': truncated to {} rows", tab, max_rows);
    }
  }
  return out;
}

std::vector<std::string> default_git_panel_tab_order() {
  return {"status",   "branches", "tags",    "remotes",
          "history",  "stash",    "worktrees"};
}

Git_panel_config ScriptEngine::git_panel_config() {
  Git_panel_config out;
  if (lua_ == nullptr)
    return out; // no state: every field keeps its default
  sol::state_view view(lua_->sol());
  try {
    const sol::object panel_obj = view["otter"]["git"]["panel"];
    if (panel_obj.get_type() != sol::type::table)
      return out;
    const sol::table panel = panel_obj.as<sol::table>();
    // position: only the three named spellings are meaningful; anything
    // else (a wrong type, a typo, nil) keeps the left default.
    const sol::object position_obj = panel["position"];
    if (position_obj.get_type() == sol::type::string) {
      const std::string position = position_obj.as<std::string>();
      if (position == "right")
        out.position = Git_panel_config::Position::right;
      else if (position == "bottom")
        out.position = Git_panel_config::Position::bottom;
      else if (position == "left")
        out.position = Git_panel_config::Position::left;
    }
    // collapse_on_conflict: a non-boolean (nil included) means true.
    const sol::object collapse_obj = panel["collapse_on_conflict"];
    if (collapse_obj.get_type() == sol::type::boolean)
      out.collapse_on_conflict = collapse_obj.as<bool>();
    // tab_order: a 1-based array of contract names. Unknown and duplicate
    // names are dropped; any valid name keeps its configured slot and the
    // missing ones follow in the shipped order. An absent, empty or fully
    // invalid array keeps the shipped order.
    const sol::object order_obj = panel["tab_order"];
    if (order_obj.get_type() == sol::type::table) {
      const sol::table list = order_obj.as<sol::table>();
      const std::vector<std::string> defaults = default_git_panel_tab_order();
      std::vector<std::string> order;
      const std::size_t count = list.size();
      for (std::size_t i = 1; i <= count; ++i) {
        const sol::object entry = list[i];
        if (entry.get_type() != sol::type::string)
          continue;
        const std::string name = entry.as<std::string>();
        if (std::find(defaults.begin(), defaults.end(), name) == defaults.end())
          continue; // unknown contract name
        if (std::find(order.begin(), order.end(), name) != order.end())
          continue; // duplicate: first occurrence wins
        order.push_back(name);
      }
      if (!order.empty()) {
        for (const std::string &name : defaults)
          if (std::find(order.begin(), order.end(), name) == order.end())
            order.push_back(name);
        out.tab_order = std::move(order);
      }
    }
    // default_tab: only an exact contract name selects another start tab;
    // anything else (wrong type, typo, absent) keeps Status.
    const sol::object default_tab_obj = panel["default_tab"];
    if (default_tab_obj.get_type() == sol::type::string) {
      const std::string name = default_tab_obj.as<std::string>();
      const std::vector<std::string> defaults = default_git_panel_tab_order();
      if (std::find(defaults.begin(), defaults.end(), name) != defaults.end())
        out.default_tab = name;
    }
    // tabs_enabled: a 1-based array of contract names. Unknown and duplicate
    // names are dropped, first occurrence wins; an absent, empty or fully
    // invalid array leaves the vector empty (= every tab enabled).
    const sol::object enabled_obj = panel["tabs_enabled"];
    if (enabled_obj.get_type() == sol::type::table) {
      const sol::table list = enabled_obj.as<sol::table>();
      const std::vector<std::string> defaults = default_git_panel_tab_order();
      std::vector<std::string> enabled;
      const std::size_t count = list.size();
      for (std::size_t i = 1; i <= count; ++i) {
        const sol::object entry = list[i];
        if (entry.get_type() != sol::type::string)
          continue;
        const std::string name = entry.as<std::string>();
        if (std::find(defaults.begin(), defaults.end(), name) == defaults.end())
          continue; // unknown contract name
        if (std::find(enabled.begin(), enabled.end(), name) != enabled.end())
          continue; // duplicate: first occurrence wins
        enabled.push_back(name);
      }
      out.tabs_enabled = std::move(enabled);
    }
  } catch (const sol::error &e) {
    log_.warning("git panel config: {}", e.what());
    return Git_panel_config{};
  } catch (const std::exception &e) {
    log_.warning("git panel config: {}", e.what());
    return Git_panel_config{};
  }
  return out;
}

void ScriptEngine::reload() {
  if (modes_ == nullptr || lua_ == nullptr)
    return; // never built: nothing to reload
  ++reload_generation_; // App observes completed reloads across a tick
  // No callback is running now (reload is host-driven between frames), so
  // the old generation's owner must not leak into the rebuilt one.
  owners_.clear();
  // Every sol reference of the dying state must drop WHILE the state is
  // still alive (their destructors luaL_unref through the state's
  // registry — touching a closed state corrupts the heap). The
  // registries refill from the baseline below.
  hooks_.clear();
  // Pending otter.git callbacks are handles of the dying state too: drop
  // them before the state closes (the completions become unknown ids).
  if (git_jobs_ != nullptr)
    git_jobs_->clear();
  slots_.clear();
  // Bump BEFORE clearing: every ref the dying generation handed to the App
  // then reads stale_generation (the App's cards are pruned below, inside
  // restore_snapshot, while the state can still free these refs).
  actions_.next_generation();
  actions_.clear();
  menus_.clear();
  rules_.clear();
  config_.clear();
  if (modes_ != nullptr)
    modes_->clear();
  frame_properties_.clear();
  // The loader's tables hold environments of the DYING state; they must
  // go before the state does (load_all rebuilds them).
  if (loader_ != nullptr)
    loader_->reset_for_reload();
  // The dying generation's App-side artifacts all go WHILE the state can
  // still free them: script commands whose handlers are closures of the
  // dying state (and their keymap rows), script states, aliases — the
  // baseline replaces them so load_all re-registers everything fresh
  // (without this sweep the first gen-2 re-registration fails and the
  // per-file rollback resurrects dead handlers). The Command destructors
  // luaL_unref through the dying state, so this MUST run before
  // lua_.reset(); restore_snapshot's switch_to_none also exits the
  // active state while its on_exit closure still runs on the living
  // state. It also wholesale-replaces the five registries and the mode
  // set with the C++ baseline rows (cleared above, while the dying state
  // could still free them), and the layout sweep resets the tree,
  // visibility, focus and the script-created panels to the C++ default —
  // load_all re-applies the config files afterwards.
  restore_snapshot(*this, *baseline_);
  // Panel key layers are App-side artifacts too, but the baseline snapshot
  // does not own them: otter.panel.bind installs script-command rows into
  // them, and those ids die with the swept generation. Drop only the
  // now-dangling rows — the panel's C++ default rows point at commands that
  // survive, so they stay. load_all reinstalls the rebuilt generation's
  // panel bindings.
  if (app_ != nullptr)
    for (ui::Panel *panel : app_->focus_manager().all_panels()) {
      keymap::Keymap *layer = panel->key_layer();
      if (layer == nullptr)
        continue;
      for (const auto &binding : layer->list_bindings())
        if (app_->commands().get(binding.second) == nullptr)
          layer->remove_command(binding.second);
    }
  if (app_ != nullptr) {
    app_->set_mx_filter({}); // the old filter is a dead-state closure too
    // A prompt waiting for the service tick holds callbacks of the dying
    // state; drop them while the state can still free them.
    app_->clear_pending_prompt();
    // A smart git flow that held the edit lock is gone with its callbacks:
    // its finish() can no longer run, so release the lock here (every buffer
    // would otherwise stay read-only).
    app_->git_set_edit_lock(false);
  }
  lua_.reset();
  // A rebuild failure leaves Lua absent (the same contract as the first
  // initialize); the caller sees the outcome through tick behavior.
  static_cast<void>(build_state());
  // The latches reset so the next epoch can deliver the second hard
  // verdict (ruling 10); hard_reloaded_ stays — it IS the first/second
  // tracker. warned_ stays as well: the 256 MiB warning fires once per
  // session (ruling 10).
  memory_.reset_latches();
  if (loader_ != nullptr) {
    loader_->load_all(loader_->builtin_dir());
    // Documents stay open across a reload; their `for` triggers must be
    // re-evaluated against the rebuilt pending table.
    notify_open_documents();
  }
}

} // namespace otter::script

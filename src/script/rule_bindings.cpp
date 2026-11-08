#include "script/rule_bindings.h"

#include "log/log.h"
#include "script/mode_manager.h"

#include <chrono>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>

namespace otter::script {

const otter::log::Logger Rule_bindings::log_ = {};

namespace {

// The execution loop (spec §1): forward line iteration over the focused
// buffer, rules in registry order, each match handed to apply with the
// line's start byte (plus the rule's name as an extra argument, so spans
// land attributed without the rule author naming themselves). A failed
// match, a broken iterator or a failing apply is reported through
// rule_error and the loop continues; the whole chunk runs under the C++
// driver's 50 ms budget, so a runaway rule cannot outlive its frame.
// Every payload goes through tostring first: rule_error's detail is a
// bound std::string, and a raw non-string error value (a bare error(),
// a number, a table) would raise a SECOND error at the call site — the
// report itself is outside any pcall, so one odd payload must never
// abort the whole frame's rule loop (ruling 3's continue contract).
constexpr std::string_view kRulesRuntime = R"lua(
function otter._internal.run_all_rules(first_byte, last_byte)
  local rules = otter._internal.rules()
  if next(rules) == nil then return end
  local first_line = otter.buffer.line_of_offset(first_byte)
  local last_line = otter.buffer.line_of_offset(last_byte)
  local report = function(rule, phase, payload)
    otter._internal.rule_error(rule.name, phase, tostring(payload))
  end
  for line = first_line, last_line do
    local text = otter.buffer.line(line)
    local line_start = otter.buffer.offset_of_line(line)
    for _, rule in ipairs(rules) do
      local matched, iter = pcall(rule.match, text)
      if not matched then
        report(rule, "match", iter)
      elseif iter ~= nil then
        local ok, iter_err = pcall(function()
          for m in iter do
            local applied, apply_err =
                pcall(rule.apply, m, line_start, rule.name)
            if not applied then
              report(rule, "apply", apply_err)
            end
          end
        end)
        if not ok then
          report(rule, "match", iter_err)
          -- a broken iterator ends only this rule's turn; the frame continues
        end
      end
    end
  end
end
)lua";

// At most one warning line per rule per 60 s (ruling 13's log contract):
// enforced inside the rule_error closure via the captured latch map.

} // namespace

Rule_bindings::Rule_bindings(ScriptEngine &engine,
                             std::vector<ApiEntry> *manifest)
    : engine_(engine), manifest_(manifest) {}

void Rule_bindings::bind_all(sol::state &lua) {
  // Closures capture copies bound to the engine object and the manifest
  // vector — never `this` (the binder dies when bind_all returns).
  ScriptEngine &engine = engine_;
  std::vector<ApiEntry> *manifest = manifest_;
  auto warn_latches = std::make_shared<
      std::unordered_map<std::string, std::chrono::steady_clock::time_point>>();

  sol::table otter = lua["otter"].get_or_create<sol::table>();
  sol::table internal = otter["_internal"].get_or_create<sol::table>();

  // The registry as the loop's input: rules sorted by (order, name),
  // each row carrying what the loop needs (match/apply plus the filter
  // fields for tooling). should_run applies ruling 2's filter against
  // the FOCUSED document (enabled ∧ language match ∧ modes overlap) —
  // the loop only ever sees rules that may run on this buffer.
  internal.set_function("rules", [&engine](sol::this_state ts) {
    sol::state_view view(ts);
    sol::table out = view.create_table();
    std::string language;
    std::vector<std::string> mode_stack;
    if (engine.mode_manager() != nullptr && engine.focused_doc() != nullptr) {
      mode_stack = engine.mode_manager()->mode_stack(*engine.focused_doc());
      if (!mode_stack.empty())
        language = mode_stack.front();
    }
    int index = 1;
    for (const RuleDef *def : engine.rules().ordered()) {
      if (!should_run(*def, language, mode_stack))
        continue;
      sol::table row = view.create_table();
      row["name"] = def->name;
      row["scope"] = def->scope;
      row["language"] = def->language;
      sol::table modes = view.create_table();
      for (std::size_t i = 0; i < def->modes.size(); ++i)
        modes[i + 1] = def->modes[i];
      row["modes"] = modes;
      row["match"] = def->match;
      row["apply"] = def->apply;
      row["enabled"] = def->enabled;
      out[index++] = row;
    }
    return out;
  });
  record_api_entry(manifest, "_internal.rules", "", "table");

  // One rate-limited warning per rule per 60 s; the loop calls this
  // instead of letting an error abort the frame.
  internal.set_function(
      "rule_error",
      [warn_latches](const std::string &name, const std::string &phase,
                     const std::string &detail) {
        const std::chrono::steady_clock::time_point now =
            std::chrono::steady_clock::now();
        auto it = warn_latches->find(name);
        if (it == warn_latches->end()) {
          warn_latches->emplace(name, now);
        } else if (now - it->second < std::chrono::seconds(60)) {
          return;
        } else {
          it->second = now;
        }
        log_.warning("rule '" + name + "' " + phase + " failed: " + detail);
      });
  record_api_entry(manifest, "_internal.rule_error",
                   "name:string, phase:string, detail:string", "");

  // The chunk runs once per rebuild; it only defines run_all_rules, so a
  // failure is an engine bug (logged, the rule pass degrades to no-ops).
  const sol::protected_function_result chunk =
      lua.safe_script(std::string(kRulesRuntime), sol::script_pass_on_error);
  if (!chunk.valid())
    log_.error("rule driver install failed: " +
               std::string(static_cast<const sol::error &>(chunk).what()));
  record_api_entry(manifest, "_internal.run_all_rules",
                   "first_byte:number, last_byte:number", "");
}

} // namespace otter::script

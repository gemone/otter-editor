#include "script/hook_bindings.h"

#include <string>
#include <utility>
#include <vector>

namespace otter::script {

namespace {

// The optional trailing {mode = "..."} table names the registration
// point; absent or without `mode` = the global point.
std::string mode_option(sol::variadic_args va) {
  if (va.size() == 0)
    return {};
  const sol::object opts = va[0];
  if (opts.get_type() != sol::type::table)
    return {};
  const sol::object mode = opts.as<sol::table>()["mode"];
  if (mode.get_type() != sol::type::string)
    return {};
  return mode.as<std::string>();
}

} // namespace

Hook_bindings::Hook_bindings(ScriptEngine &engine,
                             std::vector<ApiEntry> *manifest)
    : engine_(engine), manifest_(manifest) {}

void Hook_bindings::bind_all(sol::state &lua) {
  // Closures capture copies bound to the engine object and the manifest
  // vector — never `this` (the binder dies when bind_all returns).
  ScriptEngine &engine = engine_;
  std::vector<ApiEntry> *manifest = manifest_;

  sol::table otter = lua["otter"].get_or_create<sol::table>();
  sol::table hook = otter["hook"].get_or_create<sol::table>();

  hook.set_function(
      "add",
      [&engine](const std::string &name, sol::protected_function fn,
                sol::variadic_args va) {
        engine.hooks().add(ModeKey{name, mode_option(va)}, std::move(fn),
                           std::string(engine.current_owner()));
      });
  record_api_entry(manifest, "hook.add", "name:string, fn:function, {mode?}=",
                   "");

  hook.set_function(
      "remove",
      [&engine](const std::string &name, sol::protected_function fn,
                sol::variadic_args va) {
        return engine.hooks().remove(ModeKey{name, mode_option(va)}, fn);
      });
  record_api_entry(manifest, "hook.remove",
                   "name:string, fn:function, {mode?}=", "boolean");

  hook.set_function("clear", [&engine](const std::string &name) {
    engine.hooks().clear(name);
  });
  record_api_entry(manifest, "hook.clear", "name:string", "");

  // The Lua-side emitter: same dispatcher template as the C++ call
  // sites (ruling 4). One optional payload, forwarded by value so every
  // callback sees the same object; registering a false return still
  // stops propagation, exactly like an internal emission.
  hook.set_function("emit", [&engine](const std::string &name,
                                      sol::variadic_args va) -> bool {
    if (va.size() == 0)
      return engine.emit_hook(name, {});
    const sol::object payload = va[0];
    return engine.emit_hook(name, {}, payload);
  });
  record_api_entry(manifest, "hook.emit", "name:string, payload?=",
                   "boolean");
}

} // namespace otter::script

// otter.log / otter.time / otter.config / otter._internal — the small
// bindings: four-level logging (the Logger prefix is the compile-time
// source_location default at these wrappers), steady-clock now_ms, the
// ConfigStore forwarders, and the _internal surface (api_manifest plus
// focused_doc, the doc-object getter the tests use).

#pragma once

#include "script/api_bindings.h"

#include <sol/sol.hpp>

namespace otter::script {

// Binds otter.log/time/config/_internal. Constructed for the duration of
// ApiBindings::bind_all.
class Misc_bindings {
public:
  Misc_bindings(ScriptEngine &engine, std::vector<ApiEntry> *manifest);

  void bind_all(sol::state &lua);

private:
  ScriptEngine &engine_;
  std::vector<ApiEntry> *manifest_;
  static const otter::log::Logger log_;
};

} // namespace otter::script

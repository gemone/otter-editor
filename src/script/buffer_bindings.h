// otter.buffer.<name> — the focused-document sugar (ruling 6): the same
// method set as the doc usertype, resolved against the engine's focused
// document at every call. No focused document throws "no focused
// document".

#pragma once

#include "script/api_bindings.h"
#include "script/doc_usertype.h"

#include <sol/sol.hpp>

namespace otter::script {

// Binds the otter.buffer table. Constructed for the duration of
// ApiBindings::bind_all.
class Buffer_bindings {
public:
  Buffer_bindings(ScriptEngine &engine, std::vector<ApiEntry> *manifest);

  void bind_all(sol::state &lua);

private:
  ScriptEngine &engine_;
  std::vector<ApiEntry> *manifest_;
};

} // namespace otter::script

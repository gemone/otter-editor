// otter.properties.add(start, finish, face) — the rules' only write
// channel (ruling 3): legal ONLY during the render phase, stored into the
// engine's frame_properties() collector that batch B's App::draw consumes.
// start > finish is swapped; face must be a non-empty string.

#pragma once

#include "script/api_bindings.h"

#include <sol/sol.hpp>

namespace otter::script {

// Binds the otter.properties.add function. Constructed for the duration
// of ApiBindings::bind_all.
class Property_bindings {
public:
  Property_bindings(ScriptEngine &engine, std::vector<ApiEntry> *manifest);

  void bind_all(sol::state &lua);

private:
  ScriptEngine &engine_;
  std::vector<ApiEntry> *manifest_;
};

} // namespace otter::script

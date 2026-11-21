#pragma once

#include "script/api_bindings.h"

namespace otter::script {

class ScriptEngine;

// otter.message.*: post one-off messages through the notification centre
// (severity, lifetime, dedup) instead of writing the status line directly.
class Message_bindings {
public:
  Message_bindings(ScriptEngine &engine, std::vector<ApiEntry> *manifest);

  void bind_all(sol::state &lua);

private:
  ScriptEngine &engine_;
  std::vector<ApiEntry> *manifest_;
};

} // namespace otter::script

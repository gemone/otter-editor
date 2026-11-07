// The otter.* binding pass: one ApiBindings owns the manifest and calls
// each sub-binder (buffer/editor/property/misc now, the legacy
// key/keymap/state/command/mx/lsp pass in A4). The sub-binders are
// constructed for the duration of bind_all; every Lua closure they set
// captures the ScriptEngine and the manifest by VALUE, never the binder
// itself, so nothing dangling rides on the (short-lived) binder objects.

#pragma once

#include "script/script.h"

#include <cstddef>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace otter::script {

class LuaState;

// One hand-written manifest row, pushed next to the set_function it
// describes ({name, params, returns}; batch C compares the name set).
struct ApiEntry {
  std::string name;
  std::string params;
  std::string returns;
};

// Records one manifest row; the null manifest (registry-only tests)
// skips. Binders call this beside every set_function.
inline void record_api_entry(std::vector<ApiEntry> *manifest, std::string name,
                             std::string params, std::string returns) {
  if (manifest != nullptr)
    manifest->push_back(
        ApiEntry{std::move(name), std::move(params), std::move(returns)});
}

// Lua numbers arrive as long long; the document layer counts in
// std::size_t. Negative offsets are script bugs, rejected here so the
// unsigned conversion can never wrap.
inline std::size_t offset_arg(long long value, std::string_view what) {
  if (value < 0)
    throw std::invalid_argument(std::string(what) + " must be non-negative");
  return static_cast<std::size_t>(value);
}

// The binding pass over one Lua state.
class ApiBindings {
public:
  explicit ApiBindings(ScriptEngine &engine);

  // Binds otter.* onto the state in order: the doc usertype, then the
  // buffer/editor/property/misc tables. Called once per initialize and
  // again by every reload() (each rebuild gets a fresh bind pass); the
  // manifest is cleared first to make that re-entry safe anyway.
  void bind_all(LuaState &state);

  // The rows pushed during bind_all, in registration order.
  const std::vector<ApiEntry> &manifest() const { return manifest_; }

private:
  ScriptEngine &engine_;
  std::vector<ApiEntry> manifest_;
};

} // namespace otter::script

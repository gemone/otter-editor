#include "script/lua_state.h"

namespace otter::script {

LuaState::LuaState() {
  // Every standard library: bindings (A3/A4) and user scripts see the
  // same surface the old src/lua bridge had, plus the rest of the
  // standard sandbox.
  state_.open_libraries(sol::lib::base, sol::lib::package, sol::lib::coroutine,
                        sol::lib::string, sol::lib::os, sol::lib::math,
                        sol::lib::table, sol::lib::io, sol::lib::debug,
                        sol::lib::bit32, sol::lib::utf8);
  // The count hook stores its budget pointer here and treats null as "no
  // budget armed"; the MemoryGuard owns the pointee.
  *static_cast<void **>(lua_getextraspace(raw())) = nullptr;
}

} // namespace otter::script

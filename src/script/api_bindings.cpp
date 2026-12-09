#include "script/api_bindings.h"

#include "script/buffer_bindings.h"
#include "script/doc_usertype.h"
#include "script/editor_bindings.h"
#include "script/git_bindings.h"
#include "script/history_bindings.h"
#include "script/hook_bindings.h"
#include "script/language_bindings.h"
#include "script/legacy_bindings.h"
#include "script/message_bindings.h"
#include "script/misc_bindings.h"
#include "script/property_bindings.h"
#include "script/rule_bindings.h"
#include "script/search_bindings.h"
#include "script/tab_bindings.h"
#include "script/terminal_bindings.h"
#include "script/ts_bindings.h"
#include "script/view_bindings.h"
#include "script/workspace_bindings.h"

namespace otter::script {

ApiBindings::ApiBindings(ScriptEngine &engine) : engine_(engine) {}

void ApiBindings::bind_all(LuaState &state) {
  // bind_all runs once per initialize(); clear() makes a re-entry safe
  // anyway. The doc usertype first — every binder below pushes Doc_handle
  // objects; the legacy surface last so `otter` already carries the A3
  // tables (and the loader tables it forwards to exist).
  manifest_.clear();
  sol::state &lua = state.sol();
  register_doc_usertype(lua, &manifest_);

  Buffer_bindings(engine_, &manifest_).bind_all(lua);
  Editor_bindings(engine_, &manifest_).bind_all(lua);
  Hook_bindings(engine_, &manifest_).bind_all(lua);
  Property_bindings(engine_, &manifest_).bind_all(lua);
  Rule_bindings(engine_, &manifest_).bind_all(lua);
  Language_bindings(engine_, &manifest_).bind_all(lua);
  Ts_bindings(engine_, &manifest_).bind_all(lua);
  Misc_bindings(engine_, &manifest_).bind_all(lua);
  View_bindings(engine_, &manifest_).bind_all(lua);
  Workspace_bindings(engine_, &manifest_).bind_all(lua);
  Terminal_bindings(engine_, &manifest_).bind_all(lua);
  Tab_bindings(engine_, &manifest_).bind_all(lua);
  History_bindings(engine_, &manifest_).bind_all(lua);
  Search_bindings(engine_, &manifest_).bind_all(lua);
  Message_bindings(engine_, &manifest_).bind_all(lua);
  Git_bindings(engine_, &manifest_).bind_all(lua);
  Legacy_bindings(engine_, &manifest_).bind_all(lua);
}

} // namespace otter::script

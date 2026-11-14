// otter.search: the document-search engine knobs (regex mode and the PCRE2
// match timeout). The prompt and commands live in App; this surface only
// reads/writes those settings so init.lua can configure them.
//
// ERROR POLICY: same as the other binders — an out-of-range timeout or a
// call with no editor session returns false and logs one warning.

#pragma once

#include "script/api_bindings.h"

#include <sol/sol.hpp>

namespace otter::script {

class ScriptEngine;

class Search_bindings {
public:
  Search_bindings(ScriptEngine &engine, std::vector<ApiEntry> *manifest);

  void bind_all(sol::state &lua);

private:
  ScriptEngine &engine_;
  std::vector<ApiEntry> *manifest_;
};

} // namespace otter::script

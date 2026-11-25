// The otter.lua type-surface generator and its parity check, in one place.
//
// The runtime API manifest (ApiEntry: name/params/returns) is the single
// source of truth for the SHAPE of every otter.* function; otter.lua owns
// the prose (descriptions, hand-curated example types). This header turns
// the manifest's compact spelling (`name:number`, `options?:table`,
// `{mode?}=`, `number|nil`, `doc`, ...) into canonical LuaLS annotation
// text, so the generator tool and the CI parity test can never disagree
// about the expected signature.
//
// Why this lives in src/script rather than tools/: the parity test links
// against the exact same canonicalization. The trade-off is that this
// generator-only translation unit ships in the app.
#pragma once

#include "script/api_bindings.h"

#include <string>
#include <string_view>
#include <vector>

namespace otter::script {

// One parameter after canonicalization: the manifest name and its LuaLS
// type text (an optional parameter carries a trailing '?').
struct Canonical_param {
  std::string name;
  std::string type;
};

// Canonical LuaLS annotation text for one manifest row. `canonical_params`
// fans a comma-separated `params` string out into name/type rows (braces,
// angle brackets and parentheses are respected, so structured types stay
// intact); `canonical_returns` maps the one `returns` token (empty and
// "nil" both mean "no @return line").
std::vector<Canonical_param> canonical_params(const ApiEntry &entry);
std::string canonical_returns(const ApiEntry &entry);

// One `function otter.x.y(...) end` declaration parsed out of otter.lua.
// `doc:` methods are never declared this way (they live on the ---@class
// block), so they never appear here.
struct Lua_declaration {
  std::string name;                      // dotted, without the "otter." prefix
  std::vector<std::string> params;       // declaration parameter names
  std::vector<std::string> param_types;  // ---@param type tokens, in order
  std::vector<std::string> return_types; // ---@return type tokens, in order
};

std::vector<Lua_declaration> parse_lua_declarations(std::string_view text);

// Rewrite ONLY the declaration lines (the function signature and the
// ---@param/---@return type annotations) from `manifest`; every description
// line, the header, the namespace tables, the otter.doc class and the
// aliases stay byte-identical. The tool writes the result to disk; the test
// runs it in memory and expects the checked-in file unchanged (idempotence).
std::string rewrite_lua_types(std::string_view text,
                              const std::vector<ApiEntry> &manifest);

// Normalizes Lua's one numeric type for comparison: `number` and `integer`
// are the same value domain, so the parity test treats them as equal.
std::string normalize_lua_type(std::string_view type);

} // namespace otter::script

// Regenerates src/script/lua-types/otter.lua's declaration lines from the
// runtime API manifest (see lua_types_gen.h). The manifest only exists after
// ScriptEngine::initialize(), so this runs at tool time, not build time.
//
//   gen_lua_types [path/to/otter.lua]   # stdout; xmake gen-lua-types writes it
#include "script/api_bindings.h"
#include "script/lua_types_gen.h"
#include "script/script.h"

#include <exception>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>

int main(int argc, char **argv) {
  const std::string path =
      argc > 1 ? argv[1] : "src/script/lua-types/otter.lua";
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    std::cerr << "gen_lua_types: cannot read " << path << '\n';
    return 1;
  }
  const std::string text{std::istreambuf_iterator<char>(in),
                         std::istreambuf_iterator<char>()};

  otter::script::ScriptEngine engine{nullptr};
  if (!engine.initialize()) {
    std::cerr << "gen_lua_types: the script engine failed to initialize\n";
    return 1;
  }
  try {
    std::cout << otter::script::rewrite_lua_types(
        text, engine.bindings()->manifest());
  } catch (const std::exception &error) {
    std::cerr << "gen_lua_types: " << error.what() << '\n';
    return 1;
  }
  return 0;
}

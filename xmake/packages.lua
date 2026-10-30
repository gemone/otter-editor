-- Local package definitions (fonts + tree-sitter grammars) and every
-- external requirement in one place.

includes("font_jetbrains_mono.lua")
includes("ttf_unifont.lua")
includes("tree_sitter_c.lua")
includes("tree_sitter_cpp.lua")
includes("tree_sitter_lua.lua")

add_requires("libsdl3", "libsdl3_ttf", "ttf-jetbrains-mono 2.304",
             "ttf-unifont 16.0.04", "doctest 2.5.3", "tree-sitter v0.26.13",
             "tree-sitter-c 0.23.4", "tree-sitter-cpp 0.23.4",
             "tree-sitter-lua 0.5.0")

-- Local package definitions (fonts + tree-sitter grammars) and every
-- external requirement in one place.

includes("packages/ttf_jetbrains_mono.lua")
includes("packages/ttf_unifont.lua")
includes("packages/ttf_unifont_upper.lua")
-- grammar manifest first: requires derive from it
-- (xmake/packages/grammar_manifest.lua; per-language package files carry
-- url + hash)
includes("packages/librio.lua")
includes("packages/nanosvg.lua")
includes("packages/grammar_manifest.lua")
includes("packages/tree_sitter_c.lua")
includes("packages/tree_sitter_cpp.lua")
includes("packages/tree_sitter_lua.lua")
includes("packages/tree_sitter_json.lua")
includes("packages/tree_sitter_python.lua")
includes("packages/tree_sitter_rust.lua")
includes("packages/tree_sitter_javascript.lua")
includes("packages/tree_sitter_go.lua")

add_requires("libsdl3", "libsdl3_ttf", "ttf-jetbrains-mono 2.304",
             "ttf-unifont 16.0.04", "ttf-unifont-upper 16.0.04",
             "doctest 2.5.3", "tree-sitter v0.26.13",
             "lua 5.4.7", "sol2 v3.5.0", "blake3 1.8.7",
             "nlohmann_json 3.11.3", "librio 0.5.32",
             "nanosvg 239e102ec2c691f2902e20ace2ed36ee4a35cfe6")
-- PCRE2 for regex search: system pkg-config on Unix, the xmake recipe on
-- Windows (there is no system pcre2 there).
if is_plat("windows") then
    add_requires("pcre2 10.47")
else
    add_requires("pkgconfig::libpcre2-8")
end
for _, g in ipairs(grammar_manifest()) do
    add_requires(string.format("tree-sitter-%s %s", g.name, g.version))
end

add_rules("mode.debug", "mode.release")

-- clang is the toolchain used throughout development; pinned here so it
-- survives `xmake clean --all` (which wipes .xmake/config).
set_toolchains("clang")

-- Regenerate compile_commands.json after each build so clangd (Helix/VS Code)
-- always sees the exact flags and package include paths xmake uses.
add_rules("plugin.compile_commands.autoupdate", {lsp = "clangd"})

-- Project layout: this file only pins the toolchain and pulls in the parts.
--   xmake/packages.lua   local package definitions + add_requires
--   xmake/modules/{fonts,grammars}.lua  asset shipping helpers
--   xmake/targets/*.lua  targets grouped by layer (text, ui, tests, otter)
-- Headers live under src/ and are included as "dir/name.h" from everywhere
-- (sources and tests alike), so expose src once, globally.
add_includedirs("src")

includes("xmake/packages.lua")
includes("xmake/targets/platform.lua")
includes("xmake/targets/text.lua")
includes("xmake/targets/ui.lua")
includes("xmake/targets/tests.lua")
includes("xmake/targets/otter.lua")

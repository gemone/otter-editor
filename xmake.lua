add_rules("mode.debug", "mode.release")

-- POSIX builds use clang throughout development; Windows uses MSVC, which
-- the package ports expect (e.g. blake3's MASM sources). Pinned here so both
-- survive `xmake clean --all` (which wipes .xmake/config).
if is_plat("windows") then
    set_toolchains("msvc")
    -- The tree is UTF-8: tests and asset strings carry UTF-8 bytes. Without
    -- /utf-8 MSVC decodes sources with the system code page, turning those
    -- literals into mojibake (fuzzy matching of non-ASCII file names broke).
    add_cxflags("/utf-8", {force = true})
else
    set_toolchains("clang")
end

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
includes("xmake/targets/log.lua")
includes("xmake/targets/platform.lua")
includes("xmake/targets/text.lua")
includes("xmake/targets/ui.lua")
includes("xmake/targets/tests.lua")
includes("xmake/targets/otter.lua")

-- Regenerate src/script/lua-types/otter.lua's declaration lines from the
-- runtime API manifest. The manifest only exists after ScriptEngine::
-- initialize(), so this is a tool-time task (see tools/gen_lua_types.cpp),
-- not a build step. The tool prints the whole file to stdout; the task
-- writes it back to the source path.
--
-- WHY this task lives in the root xmake.lua and carries set_menu{}: under
-- xmake v3.1.2 a project task is only invocable from the command line when
-- it is registered at root scope AND advertises a menu entry. Defining it
-- inside xmake/targets/*.lua (an include) or omitting set_menu{} leaves it
-- silently unreachable ("task not found") even though the script parses.
task("gen-lua-types")
    set_category("action")
    set_menu {
        usage = "xmake gen-lua-types",
        description = "Regenerate src/script/lua-types/otter.lua from the API manifest."
    }
    on_run(function ()
        os.exec("xmake build -y gen_lua_types")
        local build = path.join(os.projectdir(), "build")
        local found = table.join(
            os.files(path.join(build, "**", "gen_lua_types")),
            os.files(path.join(build, "**", "gen_lua_types.exe")))
        assert(#found >= 1, "gen_lua_types binary not found under " .. build)
        local source = path.join(os.projectdir(), "src", "script", "lua-types",
                                 "otter.lua")
        local out = os.iorunv(found[1], {source})
        io.writefile(source, out)
        print("wrote " .. source)
    end)

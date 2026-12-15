add_rules("mode.debug", "mode.release")

-- Project license (also clears the ttf-unifont package warning: the font
-- is GPL-2.0-or-later WITH a font-embedding exception, whose "or-later"
-- lets this project use it under GPL-3.0-or-later).
set_license("GPL-3.0-or-later")

-- POSIX builds use clang throughout development; Windows uses MSVC, which
-- the package ports expect (e.g. blake3's MASM sources). Pinned here so both
-- survive `xmake clean --all` (which wipes .xmake/config).
if is_plat("windows") then
    set_toolchains("msvc")
    -- The tree is UTF-8: tests and asset strings carry UTF-8 bytes. Without
    -- /utf-8 MSVC decodes sources with the system code page, turning those
    -- literals into mojibake (fuzzy matching of non-ASCII file names broke).
    add_cxflags("/utf-8", {force = true})
    -- The doctest suites (app_test, script_test now) put more code sections
    -- into one object than MSVC's default cap allows: fatal C1128. The larger
    -- format is the compiler's own recommendation and costs nothing here.
    add_cxflags("/bigobj", {force = true})
else
    set_toolchains("clang")
end

-- Regenerate compile_commands.json after each build so clangd (Helix/VS Code)
-- always sees the exact flags and package include paths xmake uses.
add_rules("plugin.compile_commands.autoupdate", {lsp = "clangd"})

-- First-class ASan lane: `xmake f -o build-asan --asan=y && xmake -y`.
--
-- The option raises instead of warning because a lane that silently builds
-- without instrumentation is worse than no lane. The guards also enforce the
-- isolation contract: ASan-instrumented objects must never land in the
-- default `build/` — a later default-lane build would link them into an
-- uninstrumented binary (the mixed-ASan-object hazard: in an earlier
-- scratch build it mixed ASan and non-ASan objects and aborted with glibc
-- sysmalloc asserts), so the lane is rejected unless it owns a dedicated
-- builddir.
-- Known soft edge (safe, but not fatal): xmake itself RESETS asan=false
-- when a cached asan=y lane is reconfigured with only -o or --mode changed
-- (reproduced 3x, silent). The end state is still safe — the flag and the
-- builddir move together, so objects never mix — but the lane exits without
-- a diagnostic; re-pass --asan=y explicitly.
--
-- KNOWN v1 LIMITATION (documented, deliberately NOT fixed here): the
-- gen-lua-types task below hardcodes projectdir()/build (see the task's
-- on_run), so under build-asan it would inspect the default lane's binary. Regenerating
-- Lua types must run from the default lane.
option("asan")
    set_default(false)
    set_showmenu(true)
    set_description(
        "Build with AddressSanitizer (Linux/macOS; requires -o <builddir>)")
    -- The lane guards run here (after_check) rather than inline in xmake.lua:
    -- the xmake.lua root scope sandbox blocks error/raise/pcall/assert and
    -- even import outright (xmake 3.1.2, measured: each is intercepted with
    -- "unknown interface"), while script scopes like this one may raise.
    -- after_check runs on every `xmake f` after the value resolves, so the
    -- guard always sees the final asan/builddir combination.
    after_check(function (option)
        if not option:enabled() then
            return
        end
        local config = import("core.project.config")
        if is_plat("windows") then
            raise("asan lane is Linux/macOS only in v1; configure without --asan=y on Windows")
        end
        local builddir = config.get("builddir") or "build"
        if builddir == "build" then
            raise("asan=y in the default build dir would mix ASan objects into the default lane (a later non-ASan build silently links them). Pass -o build-asan (or any non-default builddir) to isolate the lane.")
        end
    end)
option_end()

-- Per-target ASan policy, applied INSIDE every project target scope by the
-- helper below. The policy must not be set at root (project) scope: xmake
-- propagates the root-scope build.sanitizer.address policy into third-party
-- package builds (configs.asan), and the lane deliberately keeps packages
-- uninstrumented — mixed instrumentation across the libraries the binary
-- links changes what LSan can attribute and doubles the runtime's shadow
-- bookkeeping for no benefit.
--
-- Called from inside a target block, set_policy binds to that target's
-- scope, so each helper call instruments exactly one target.
function otter_asan_policy()
    if has_config("asan") then
        set_policy("build.sanitizer.address", true)
    end
end

-- The application version, single-sourced here so the binary, the manifest
-- min_otter_version gate (src/version.h) and the installer cannot drift.
-- `xmake/targets/otter.lua` calls the same helper for set_version().
function otter_version()
    return "0.20.0"
end
add_defines('OTTER_VERSION_STRING="' .. otter_version() .. '"')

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
includes("xmake/targets/git.lua")
includes("xmake/targets/text.lua")
includes("xmake/targets/ui.lua")
includes("xmake/targets/terminal.lua")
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

-- Test binaries (one per suite) and the rope micro-benchmark.

-- Asset shipping: xmake keeps only ONE after_build script per target (a
-- later after_build() replaces the earlier one), so a target that needs
-- several asset sets ships them from a single closure. The closure calls
-- the helpers in xmake/modules/test_assets.lua through import(): a
-- script-local helper called from the sandboxed hook body loses `os` and
-- `import`, while an imported module keeps them.
local function ship_assets(target, lua, grammar, examples)
    after_build(function (target)
        local assets = import("test_assets", {rootdir = path.join(os.projectdir(), "xmake", "modules")})
        if grammar then
            assets.ship_grammar_fixture(target)
        end
        if lua then
            assets.ship_lua_assets(target)
        end
        if examples then
            assets.ship_examples(target)
        end
    end)
end

local function otter_test(name, deps)
    target("test_" .. name)
        set_kind("binary")
        set_default(false)
        set_languages("c++23")
        add_deps(deps)
        add_packages("doctest")
        add_files("$(projectdir)/tests/" .. name .. "_test.cpp")
        add_tests(name)
end

otter_test("log", "log")
otter_test("core", "core")
otter_test("process", {"process", "platform"})
otter_test("rope", "document")
otter_test("document", "document")
otter_test("property", "document")
otter_test("render", {"render", "document"})
otter_test("lsp", {"lsp", "document"})
ship_assets(target("test_lsp"), true, false)
otter_test("file", "file")
-- The platform suite drives compile_shared_lib, whose implementation
-- compiles into the process target (see platform.lua).
otter_test("platform", {"platform", "process"})
ship_assets(target("test_platform"), false, true)
otter_test("command", "command")
otter_test("key", "key")
otter_test("alias", "key")
otter_test("keymap", "keymap")
otter_test("editor", {"editor", "document"})
otter_test("history", "history")
otter_test("history_integration", "editor")
otter_test("history_power_loss", "history")

-- Million-action soak (manual, not part of `xmake test`): it writes >1M
-- WAL records and checks every timeline state. Run with
--   OTTER_SOAK_ACTIONS=1000000 xmake run test_history_soak
target("test_history_soak")
    set_kind("binary")
    set_default(false)
    set_languages("c++23")
    add_deps("history")
    add_packages("doctest")
    add_files("$(projectdir)/tests/history_soak_test.cpp")

-- Power-loss harness (manual): an external watcher hard-resets the VM when
-- the marker file appears, then the saved file must be all-old or all-new.
-- See tests/file_power_loss.cpp for the protocol.
target("test_file_power_loss")
    set_kind("binary")
    set_default(false)
    set_languages("c++23")
    add_deps("file")
    add_files("$(projectdir)/tests/file_power_loss.cpp")

-- Config layer: the legacy otter.* surface driven through App::load_config
-- (no window needed; the Lua/sol2 packages arrive through the app
-- dependency, sol2's include-root workaround below matches the app
-- target's).
target("test_config")
    set_kind("binary")
    set_default(false)
    set_languages("c++23")
    add_deps("app")
    add_packages("doctest", "lua", "sol2")
    add_files("$(projectdir)/tests/config_test.cpp")
    add_tests("config")
    -- One after_build for both asset sets: the built-in Lua assets the
    -- loader phase reads, plus the shipped example config the end-to-end
    -- example test loads.
    ship_assets(target("test_config"), true, false, true)
    on_config(function (target)
        -- same workaround as the app target: sol2's compat header
        -- includes <lua/lauxlib.h>, which lives one level up
        for _, pkg in ipairs(target:orderpkgs()) do
            if pkg:name() == "lua" then
                target:add("sysincludedirs", path.join(pkg:installdir(), "include"))
            end
        end
    end)

-- Script engine (batch A1): registries + guards, no window needed.
-- src/script compiles into BOTH the app library and this binary (the spec
-- §2.2 arrangement: each target compiles its own copy); the lua/sol2
-- packages and sol2's include-root workaround arrive here directly.
target("test_script")
    set_kind("binary")
    set_default(false)
    set_languages("c++23")
    -- The A4 loader + legacy surface compile app.h (App inline accessors)
    -- and call LspManager/platform functions, so lsp and platform join
    -- the dependency list; tree-sitter arrives for app.h's syntax chain.
    -- C2: otter.language/ts reach the Syntax_engine and the runtime
    -- registry, so syntax (and its grammar registry) joins the list.
    add_deps("document", "editor", "keymap", "command", "key", "log",
             "lsp", "platform", "syntax")
    add_packages("lua", "sol2", "doctest", "tree-sitter")
    -- grammar packages derive from the manifest (single source of truth):
    -- the built-in registry must stay intact next to the runtime path.
    for _, g in ipairs(grammar_manifest()) do
        add_packages("tree-sitter-" .. g.name)
    end
    if has_config("static-grammars") then
        add_options("static-grammars")
    end
    add_files("$(projectdir)/src/script/*.cpp")
    add_files("$(projectdir)/tests/script_test.cpp")
    add_tests("script")
    -- The grammar fixture and the built-in Lua assets (see ship_assets).
    ship_assets(target("test_script"), true, true)
    on_config(function (target)
        -- same workaround as the app target: sol2's compat header
        -- includes <lua/lauxlib.h>, which lives one level up
        for _, pkg in ipairs(target:orderpkgs()) do
            if pkg:name() == "lua" then
                target:add("sysincludedirs", path.join(pkg:installdir(), "include"))
            end
        end
    end)

-- Headless app loop (SDL dummy driver + pushed events).
target("test_app")
    set_kind("binary")
    set_default(false)
    set_languages("c++23")
    add_deps("app")
    add_packages("libsdl3", "ttf-jetbrains-mono", "ttf-unifont",
                 "ttf-unifont-upper", "doctest", "lua", "sol2")
    add_files("$(projectdir)/tests/app_test.cpp")
    add_tests("app")
    after_build(function (target)
        os.cp("$(projectdir)/plugins/modal_vim.lua", target:targetdir())
        import("test_assets", {rootdir = path.join(os.projectdir(), "xmake", "modules")}).ship_lua_assets(target)
        import("fonts", {rootdir = path.join(os.projectdir(), "xmake", "modules")}).ship_font(target)
    end)
    on_config(function (target)
        -- same workaround as the app target: sol2's compat header
        -- includes <lua/lauxlib.h>, which lives one level up
        for _, pkg in ipairs(target:orderpkgs()) do
            if pkg:name() == "lua" then
                target:add("sysincludedirs", path.join(pkg:installdir(), "include"))
            end
        end
    end)

-- tree-sitter grammars + queries ship next to this binary so the dlopen
-- fallback and highlight loading find them.
target("test_syntax")
    set_kind("binary")
    set_default(false)
    set_languages("c++23")
    add_deps("syntax")
    add_packages("doctest")
    -- grammar packages derive from the manifest (single source of truth)
    for _, g in ipairs(grammar_manifest()) do
        add_packages("tree-sitter-" .. g.name)
    end
    if has_config("static-grammars") then
        add_options("static-grammars")
    end
    add_files("$(projectdir)/tests/syntax_test.cpp")
    add_tests("syntax")
    after_build(function (target)
        import("grammars", {rootdir = path.join(os.projectdir(), "xmake", "modules")}).ship_grammars(target)
    end)

-- Micro-benchmark for the rope (performance track baselines). Not a test:
-- run manually via `xmake run bench_rope [scale]`; chunk size can be swept
-- with a temporary add_defines("OTTER_MAX_LEAF_BYTES=...").
target("bench_rope")
    set_kind("binary")
    set_default(false)
    set_languages("c++23")
    add_deps("document")
    add_files("$(projectdir)/tests/bench_rope.cpp")

-- Manual streaming-Rope benchmark (not a test): open/edit/save a huge file
-- through the mmap skeleton and print timings.
--   xmake run bench_stream -- <file> [edit-offset]
target("bench_stream")
    set_kind("binary")
    set_default(false)
    set_languages("c++23")
    add_deps("document", "file", "history")
    add_files("$(projectdir)/tests/bench_stream.cpp")
    if is_plat("windows") then
        add_syslinks("psapi")
    end

-- Manual log benchmark (not a test), kept as the logger's performance
-- baseline:
--   xmake run bench_log short 200000 2>/dev/null
target("bench_log")
    set_kind("binary")
    set_default(false)
    set_languages("c++23")
    add_deps("log")
    add_files("$(projectdir)/tests/bench_log.cpp")

-- Manual full-edit benchmark (not a test): generate a fixture, run structured
-- head/middle/tail edits, erase, undo/redo, save and reopen verification, and
-- print per-phase wall time, process CPU and RSS.
--   xmake run bench_edit generate <path> <bytes>
--   xmake run bench_edit run <path>
target("bench_edit")
    set_kind("binary")
    set_default(false)
    set_languages("c++23")
    add_deps("document", "editor", "file", "history")
    add_files("$(projectdir)/tests/bench_edit.cpp")
    if is_plat("windows") then
        add_syslinks("psapi")
    end

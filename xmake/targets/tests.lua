-- Test binaries (one per suite) and the rope micro-benchmark.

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

otter_test("core", "core")
otter_test("rope", "document")
otter_test("document", "document")
otter_test("file", "file")
otter_test("platform", "platform")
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

-- Lua config layer: init.lua flattening + rollback (no window needed;
-- the Lua/sol2 packages arrive through the app dependency).
otter_test("config", "app")

-- Headless app loop (SDL dummy driver + pushed events).
target("test_app")
    set_kind("binary")
    set_default(false)
    set_languages("c++23")
    add_deps("app")
    add_packages("libsdl3", "ttf-jetbrains-mono", "ttf-unifont", "doctest")
    add_files("$(projectdir)/tests/app_test.cpp")
    add_tests("app")
    after_build(function (target)
        os.cp("$(projectdir)/plugins/modal_vim.lua", target:targetdir())
        import("fonts", {rootdir = path.join(os.projectdir(), "xmake", "modules")}).ship_font(target)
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

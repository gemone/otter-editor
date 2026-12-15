-- Test binaries (one per suite) and the rope micro-benchmark.

-- Asset shipping: xmake keeps only ONE after_build script per target (a
-- later after_build() replaces the earlier one), so a target that needs
-- several asset sets ships them from a single closure. The closure calls
-- the helpers in xmake/modules/test_assets.lua through import(): a
-- script-local helper called from the sandboxed hook body loses `os` and
-- `import`, while an imported module keeps them.
local function ship_assets(target, lua, grammar, examples, font)
    after_build(function (target)
        local modules = path.join(os.projectdir(), "xmake", "modules")
        local assets = import("test_assets", {rootdir = modules})
        if grammar then
            assets.ship_grammar_fixture(target)
        end
        if lua then
            assets.ship_script_assets(target)
        end
        if examples then
            assets.ship_examples(target)
        end
        if font then
            import("fonts", {rootdir = modules}).ship_font(target)
        end
    end)
end

-- sol2's compat header includes <lua/lauxlib.h>, which lives one level up
-- from the package's include root: the app target's workaround, shared by
-- every test target that compiles sol2 code. (import() is only available
-- inside hook bodies here, so the hook itself is the helper.)
local function sol2_include_root()
    on_config(function (target)
        for _, pkg in ipairs(target:orderpkgs()) do
            if pkg:name() == "lua" then
                target:add("sysincludedirs", path.join(pkg:installdir(), "include"))
            end
        end
    end)
end

-- A headless app loop (SDL dummy driver + pushed events): the binary links
-- the app and ships the built-in Lua assets and the font next to itself.
local function headless_app_test(name)
    target("test_" .. name)
        set_kind("binary")
        set_default(false)
        set_languages("c++23")
        otter_asan_policy()
        add_deps("app")
        add_packages("libsdl3", "ttf-jetbrains-mono", "ttf-unifont",
                     "ttf-unifont-upper", "doctest", "lua", "sol2")
        add_files("$(projectdir)/tests/" .. name .. "_test.cpp")
        add_tests(name)
        ship_assets(target("test_" .. name), true, false, false, true)
        sol2_include_root()
end

local function otter_test(name, deps)
    target("test_" .. name)
        set_kind("binary")
        set_default(false)
        set_languages("c++23")
        otter_asan_policy()
        add_deps(deps)
        add_packages("doctest")
        add_files("$(projectdir)/tests/" .. name .. "_test.cpp")
        add_tests(name)
end

otter_test("log", "log")
otter_test("core", "core")
otter_test("process", {"process", "platform"})
-- Git CLI runner: argv passthrough, stderr capture, timeout kill, stop
-- cancellation and the shell path (a real git, no fake process).
otter_test("git", "git")
otter_test("rope", "document")
otter_test("document", "document")
otter_test("property", "document")
otter_test("render", {"render", "document", "platform"})
-- Ship the authored palette so the test can assert the shipped dark.json still
-- carries the icon.* style ids (not just the built-in default_theme()).
after_build(function (target)
    import("render_assets", {rootdir = path.join(os.projectdir(), "xmake", "modules")}).ship_themes(target)
end)
otter_test("lsp", {"lsp", "document"})
ship_assets(target("test_lsp"), true, false)
otter_test("file", "file")
-- File tree data model: lazy loading, filtering, ordering, selection.
otter_test("tree", "file")
-- Fuzzy file finder: background index, generation guard, ranking (SDL-free).
otter_test("fuzzy", "file")
-- Internal file manager model: listing order, parent hop, bad paths.
otter_test("browser", "file")
-- File-tree operations: create/rename/remove/copy contracts and messages.
otter_test("file_operations", "file")
-- File watcher backends: polling snapshots and (Linux) inotify events.
otter_test("watcher", "file")
-- The platform suite drives compile_shared_lib, whose implementation
-- compiles into the process target (see platform.lua).
otter_test("platform", {"platform", "process"})
ship_assets(target("test_platform"), false, true)
-- Platform I/O: file metadata (single and batched) and, as it lands, the
-- file/lock/cache/executor layer from the Windows I/O document.
otter_test("platform_io", {"platform"})
otter_test("command", "command")
otter_test("key", "key")
otter_test("alias", "key")
otter_test("keymap", "keymap")
-- The overlay caret math: one Line_edit type replacing four hand copies (D3).
otter_test("line_edit", "log")
otter_test("editor", {"editor", "document"})
-- Soft wrap: the column model and the visual-row display map (no window).
otter_test("display_map", {"editor", "document"})
-- Literal search model: matches, navigation and replace-one mapping.
otter_test("search", {"editor", "document"})
-- Layout tree maths: weights, visibility, integer edges (no window).
otter_test("layout", "ui")
-- List rows: hit testing, scroll clamping and reveal math (no window).
otter_test("list_view", "ui")
-- File-tree icons: name/extension/category priority and theme style names
-- (no window).
otter_test("icons", "ui")
-- Overlay scrollbar geometry: tracks, thumbs, hit-test, fraction (no window).
otter_test("scrollbar", "ui")
-- Panel registry + focus cycling (no window).
otter_test("focus", "ui")
-- Output log: model (cap eviction, follow-the-tail, UTF-8 truncation) plus the
-- render pass against a recording Backend fake. The output view lives in the
-- SDL-free ui target (render::Backend is a header-only interface), so this
-- suite links no SDL/freetype and opens no window.
otter_test("output_view", "ui")
-- The git panel content: row geometry, wheel scrolling, rect-local press
-- hit-testing and rebuild selection preservation against a recording Backend.
otter_test("git_view", {"ui_panel", "render"})
-- The plugin manager content: sectioned rows, header-skipping navigation,
-- id selection and activation delivery (no window, no backend).
otter_test("plugin_view", {"ui_panel", "render"})
-- Terminal core: key/mod/UTF-8 vocabulary plus a gated real-PTY smoke
-- (OTTER_TERMINAL=1); the default suite never spawns a shell.
otter_test("terminal", "terminal")
otter_test("history", "history")
-- Linear histories: navigation timeline, recency logs and their files.
otter_test("history_linear", "history")
otter_test("history_integration", "editor")
-- Power-loss crash images; the suspended-edit-job case drives the Editor's
-- streaming delete, so the editor library is linked too.
otter_test("history_power_loss", {"history", "editor"})

-- Million-action soak (manual, not part of `xmake test`): it writes >1M
-- WAL records and checks every timeline state. Run with
--   OTTER_SOAK_ACTIONS=1000000 xmake run test_history_soak
target("test_history_soak")
    set_kind("binary")
    set_default(false)
    set_languages("c++23")
    otter_asan_policy()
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
    otter_asan_policy()
    add_deps("file")
    add_files("$(projectdir)/tests/file_power_loss.cpp")

-- Config layer: the legacy otter.* surface driven through App::load_config
-- (no window needed; the Lua/sol2 packages arrive through the app
-- dependency; sol2's include-root workaround arrives through
-- sol2_include_root()).
target("test_config")
    set_kind("binary")
    set_default(false)
    set_languages("c++23")
    otter_asan_policy()
    add_deps("app")
    -- The font packages let ship_font find the TTFs next to the binary:
    -- the two App-run cases (the mx filter, the broken-init.lua fallback)
    -- run the full startup, which opens the compiled-in default font
    -- from the exe dir.
    add_packages("doctest", "lua", "sol2", "ttf-jetbrains-mono",
                 "ttf-unifont", "ttf-unifont-upper")
    add_files("$(projectdir)/tests/config_test.cpp")
    add_tests("config")
    -- One after_build for both asset sets: the built-in Lua assets the
    -- loader phase reads, the shipped example config the end-to-end
    -- example test loads, and the font the App-run cases open at startup.
    ship_assets(target("test_config"), true, false, true, true)
    sol2_include_root()

-- Script engine (batch A1): registries + guards, no window needed.
-- src/script compiles into BOTH the app library and this binary (the spec
-- §2.2 arrangement: each target compiles its own copy); the lua/sol2
-- packages and sol2's include-root workaround arrive here directly.
target("test_script")
    set_kind("binary")
    set_default(false)
    set_languages("c++23")
    otter_asan_policy()
    -- The A4 loader + legacy surface compile app.h (App inline accessors)
    -- and call LspManager/platform functions, so lsp and platform join
    -- the dependency list; tree-sitter arrives for app.h's syntax chain.
    -- C2: otter.language/ts reach the Syntax_engine and the runtime
    -- registry, so syntax (and its grammar registry) joins the list.
    -- The view-control binder (otter.panel/otter.layout) reaches the panel
    -- registry and layout tree through App's INLINE accessors only.
    -- The workspace binder (otter.filetree/file/output/fuzzy) calls
    -- out-of-line App methods (load_file, append_output, the shared file
    -- operations) and the file-tree panel, so the App archive and its
    -- SDL/render dependency chain join here; this target's own copies of
    -- src/script/*.cpp still define the script symbols, so the archive's
    -- duplicate members are never pulled.
    add_deps("app", "document", "editor", "keymap", "command", "key", "log",
             "lsp", "platform", "syntax", "ui")
    add_packages("libsdl3", "libsdl3_ttf", "ttf-jetbrains-mono",
                 "ttf-unifont", "ttf-unifont-upper",
                 "lua", "sol2", "doctest", "tree-sitter")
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
    -- The grammar fixture and the built-in Lua assets, plus the font: the
    -- four App-run cases (tabbar.render, count-budget, on_before_tab_close,
    -- filetree_menu) run the full startup, which opens the compiled-in
    -- default font from the exe dir.
    ship_assets(target("test_script"), true, true, false, true)
    sol2_include_root()

-- The otter.lua type-surface generator: compiles its own copy of src/script
-- (like test_script) so it can initialize a null-App ScriptEngine and read
-- bindings()->manifest(). It prints the rewritten otter.lua to stdout; the
-- `gen-lua-types` task below redirects that to the source file.
target("gen_lua_types")
    set_kind("binary")
    set_default(false)
    set_languages("c++23")
    otter_asan_policy()
    add_deps("app", "document", "editor", "keymap", "command", "key", "log",
             "lsp", "platform", "syntax", "ui")
    add_packages("libsdl3", "libsdl3_ttf", "ttf-jetbrains-mono",
                 "ttf-unifont", "ttf-unifont-upper",
                 "lua", "sol2", "doctest", "tree-sitter")
    for _, g in ipairs(grammar_manifest()) do
        add_packages("tree-sitter-" .. g.name)
    end
    if has_config("static-grammars") then
        add_options("static-grammars")
    end
    add_files("$(projectdir)/src/script/*.cpp")
    add_files("$(projectdir)/tools/gen_lua_types.cpp")
    sol2_include_root()

-- test_app: the headless app loop itself. test_tabs (stage 14): the tab
-- list (open/switch/close, per-tab state, the save job's owner routing, the
-- watcher's background latch) on the same loop. test_lsp_landing: the
-- per-tab LSP landing judge/latch/promote unit (injected responses, no
-- server, no window beyond the headless loop).
headless_app_test("app")
headless_app_test("tabs")
headless_app_test("session")
headless_app_test("lsp_landing")
-- Terminal panel wiring: the built-in panel, toggle/close lifecycle and
-- focus handoff. The real-PTY cases are gated by OTTER_TERMINAL=1.
headless_app_test("terminal_app")

-- tree-sitter grammars + queries ship next to this binary so the dlopen
-- fallback and highlight loading find them.
target("test_syntax")
    set_kind("binary")
    set_default(false)
    set_languages("c++23")
    otter_asan_policy()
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
    otter_asan_policy()
    add_deps("document")
    add_files("$(projectdir)/tests/bench_rope.cpp")

-- Manual streaming-Rope benchmark (not a test): open/edit/save a huge file
-- through the mmap skeleton and print timings.
--   xmake run bench_stream -- <file> [edit-offset]
target("bench_stream")
    set_kind("binary")
    set_default(false)
    set_languages("c++23")
    otter_asan_policy()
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
    otter_asan_policy()
    add_deps("log")
    add_files("$(projectdir)/tests/bench_log.cpp")
    if is_plat("windows") then
        add_syslinks("psapi")
    end

-- Manual full-edit benchmark (not a test): generate a fixture, run structured
-- head/middle/tail edits, erase, undo/redo, save and reopen verification, and
-- print per-phase wall time, process CPU and RSS.
--   xmake run bench_edit generate <path> <bytes>
--   xmake run bench_edit run <path>
target("bench_edit")
    set_kind("binary")
    set_default(false)
    set_languages("c++23")
    otter_asan_policy()
    add_deps("document", "editor", "file", "history")
    add_files("$(projectdir)/tests/bench_edit.cpp")
    if is_plat("windows") then
        add_syslinks("psapi")
    end

-- Manual history benchmark (not a test): the undo journal's save-path
-- latency fixture. Phase A records through the DEFAULT auto-checkpoint
-- threshold (a crossing enqueues a worker job; the slowest single record
-- shows the enqueue-side mutex window behind a mid-fold job) and Phase B
-- times the mark_saved enqueue + the worker drain with the threshold
-- disabled. Measured numbers belong to the fix's commit/task notes.
--   xmake run bench_history
target("bench_history")
    set_kind("binary")
    set_default(false)
    set_languages("c++23")
    otter_asan_policy()
    add_deps("document", "history")
    add_files("$(projectdir)/tests/bench_history.cpp")

-- Manual render/scroll benchmark: headless dummy driver, opens a source
-- file, drives a 5 s wheel burst; pair with perf stat/record. OTTER_RENDER_STATS
-- is set by the binary itself.
target("bench_render")
    set_kind("binary")
    set_default(false)
    set_languages("c++23")
    otter_asan_policy()
    add_deps("app")
    add_packages("libsdl3", "ttf-jetbrains-mono", "ttf-unifont",
                 "ttf-unifont-upper", "lua", "sol2")
    add_files("$(projectdir)/tests/bench_render.cpp")
    ship_assets(target("bench_render"), true, false, false, true)
    sol2_include_root()

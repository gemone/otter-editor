-- UI layers: SDL wrapper, rendering abstraction, application shell.

-- Thin RAII wrapper over SDL3/SDL3_ttf (sdl.cpp is the only SDL include
-- point in the repository).
target("sdl")
    set_kind("static")
    set_languages("c++23")
    otter_asan_policy()
    add_deps("platform", "log")
    add_packages("libsdl3", "libsdl3_ttf")
    add_files("$(projectdir)/src/sdl/*.cpp")

-- Rendering abstraction on top of the sdl wrapper.
target("render")
    set_kind("static")
    set_languages("c++23")
    otter_asan_policy()
    add_deps("sdl", "log")
    add_packages("nlohmann_json", "nanosvg")
    add_files("$(projectdir)/src/render/*.cpp")

-- LSP client: JSON-RPC, transports, document sync, diagnostics. The public
-- headers expose nlohmann::json message types, so the package propagates.
target("lsp")
    set_kind("static")
    set_languages("c++23")
    otter_asan_policy()
    add_deps("document", "process", "platform", "log")
    add_packages("nlohmann_json", {public = true})
    add_files("$(projectdir)/src/lsp/*.cpp")

-- Application shell: event loop, editor wiring, window/backend ownership.
-- The script engine (src/script) builds into the same library (it calls
-- App-level accessors, so a separate target would need a dependency cycle).
target("app")
    set_kind("static")
    set_languages("c++23")
    otter_asan_policy()
    add_deps("platform", "log", "editor", "document", "file", "history", "keymap", "sdl", "render", "syntax", "lsp", "ui", "ui_panel", "terminal", "git")
    add_packages("libsdl3", "libsdl3_ttf", "ttf-jetbrains-mono", "ttf-unifont",
                 "ttf-unifont-upper", "lua", "sol2")
    -- app.h includes syntax/syntax.h, which includes <tree_sitter/api.h>:
    -- the include dirs must reach every dependent target.
    add_packages("tree-sitter", {public = true})
    add_files("$(projectdir)/src/app/*.cpp",
              "$(projectdir)/src/script/*.cpp")
    after_build(function (target)
        -- The script module's own assets: builtin/ (the loader's built-in
        -- phase) and types/ (the LuaLS --doc meta). The render module
        -- ships its theme palette alongside.
        local modules = path.join(os.projectdir(), "xmake", "modules")
        local script_assets = import("script_assets", {rootdir = modules})
        script_assets.ship_builtin(target)
        script_assets.ship_types(target)
        import("render_assets", {rootdir = modules}).ship_themes(target)
        import("render_assets", {rootdir = modules}).ship_logo(target)
    end)
    on_config(function (target)
        -- sol2's compat header includes <lua/lauxlib.h>; the lua package
        -- installs headers under include/lua/, so expose the include ROOT
        -- next to the package's own path.
        for _, pkg in ipairs(target:orderpkgs()) do
            if pkg:name() == "lua" then
                target:add("sysincludedirs", path.join(pkg:installdir(), "include"))
            end
        end
    end)
    on_load(function (target)
        import("fonts", {rootdir = path.join(os.projectdir(), "xmake", "modules")}).define_default_font(target)
    end)

-- Layout tree, focus registry and the file-tree icon map: pure view data with
-- no font, SDL or render backend, so the tests that exercise them
-- (test_layout, test_focus, test_icons) never link SDL/freetype.
--
-- The panel container and the output log content live here too: Panel forwards
-- to a Widget, and both the output view's render() and the Widget interface
-- consume only the render::Backend interface (header-only; sdl/sdl.h declares
-- opaque handles and includes no SDL headers), so the SDL-free test suite can
-- drive them with a recording backend. Their key-layer defaults need the
-- command/key/keymap registries, which are themselves dependency-free.
target("ui")
    set_kind("static")
    set_languages("c++23")
    otter_asan_policy()
    add_deps("command", "key", "keymap")
    add_files("$(projectdir)/src/ui/layout.cpp",
              "$(projectdir)/src/ui/panel.cpp",
              "$(projectdir)/src/ui/scrollbar.cpp",
              "$(projectdir)/src/ui/tab_bar.cpp",
              "$(projectdir)/src/ui/focus_manager.cpp",
              "$(projectdir)/src/ui/icons.cpp",
              "$(projectdir)/src/ui/output_view.cpp")

-- The editor and file-tree views paint through render::Backend (and thus
-- SDL); keeping them in their own library lets the render-free tests stay
-- light. They own none of the state they show (Document/Editor/Viewport stay
-- in App), so this target deliberately does not depend on app: no cycle.
target("ui_panel")
    set_kind("static")
    set_languages("c++23")
    otter_asan_policy()
    add_deps("ui", "log", "editor", "document", "render", "keymap", "file")
    add_files("$(projectdir)/src/ui/editor_view.cpp",
              "$(projectdir)/src/ui/file_tree_view.cpp",
              "$(projectdir)/src/ui/dashboard_view.cpp",
              "$(projectdir)/src/ui/plugin_view.cpp",
              "$(projectdir)/src/ui/git_view.cpp",
              "$(projectdir)/src/ui/placeholder_view.cpp")

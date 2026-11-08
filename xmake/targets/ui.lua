-- UI layers: SDL wrapper, rendering abstraction, application shell.

-- Thin RAII wrapper over SDL3/SDL3_ttf (sdl.cpp is the only SDL include
-- point in the repository).
target("sdl")
    set_kind("static")
    set_languages("c++23")
    add_deps("platform", "log")
    add_packages("libsdl3", "libsdl3_ttf")
    add_files("$(projectdir)/src/sdl/*.cpp")

-- Rendering abstraction on top of the sdl wrapper.
target("render")
    set_kind("static")
    set_languages("c++23")
    add_deps("sdl", "log")
    add_packages("nlohmann_json")
    add_files("$(projectdir)/src/render/*.cpp")

-- LSP client: JSON-RPC, transports, document sync, diagnostics. The public
-- headers expose nlohmann::json message types, so the package propagates.
target("lsp")
    set_kind("static")
    set_languages("c++23")
    add_deps("document", "process", "platform", "log")
    add_packages("nlohmann_json", {public = true})
    add_files("$(projectdir)/src/lsp/*.cpp")

-- Application shell: event loop, editor wiring, window/backend ownership.
-- The script engine (src/script) builds into the same library (it calls
-- App-level accessors, so a separate target would need a dependency cycle).
target("app")
    set_kind("static")
    set_languages("c++23")
    add_deps("platform", "log", "editor", "document", "file", "history", "keymap", "sdl", "render", "syntax", "lsp")
    add_packages("libsdl3", "libsdl3_ttf", "ttf-jetbrains-mono", "ttf-unifont",
                 "ttf-unifont-upper", "lua", "sol2")
    -- app.h includes syntax/syntax.h, which includes <tree_sitter/api.h>:
    -- the include dirs must reach every dependent target.
    add_packages("tree-sitter", {public = true})
    add_files("$(projectdir)/src/app/*.cpp",
              "$(projectdir)/src/script/*.cpp")
    after_build(function (target)
        os.cp("$(projectdir)/plugins/modal_vim.lua", target:targetdir())
        -- The built-in Lua assets: modes/ loads through the loader's
        -- built-in phase, queries/default_keymap.lua is the init.lua
        -- failure fallback, queries/types/otter.lua is the LuaLS meta
        -- the lua-language-server's --doc points at.
        import("lua_assets",
               {rootdir = path.join(os.projectdir(), "xmake", "modules")})
            .ship(target)
        local themes = path.join(target:targetdir(), "themes")
        os.mkdir(themes)
        os.cp("$(projectdir)/themes/*.json", themes)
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

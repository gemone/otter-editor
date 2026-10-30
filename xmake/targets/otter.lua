-- The editor binary.

target("otter")
    set_kind("binary")
    set_languages("c++23")
    add_deps("app", "syntax")
    add_files("$(projectdir)/src/main.cpp")
    add_packages("libsdl3", "ttf-jetbrains-mono", "ttf-unifont",
                 "tree-sitter-c", "tree-sitter-cpp", "tree-sitter-lua")

    if is_plat("windows") then
        add_defines("SDL_MAIN_HANDLED")
    end

    -- Ship assets next to the executable so the binary stays relocatable.
    after_build(function (target)
        import("assets", {rootdir = path.join(os.projectdir(), "xmake", "modules")}).ship_assets(target)
    end)

-- UI layers: SDL wrapper, rendering abstraction, application shell.

-- Thin RAII wrapper over SDL3/SDL3_ttf (sdl.cpp is the only SDL include
-- point in the repository).
target("sdl")
    set_kind("static")
    set_languages("c++23")
    add_packages("libsdl3", "libsdl3_ttf")
    add_files("$(projectdir)/src/sdl/*.cpp")

-- Rendering abstraction on top of the sdl wrapper.
target("render")
    set_kind("static")
    set_languages("c++23")
    add_deps("sdl")
    add_files("$(projectdir)/src/render/*.cpp")

-- Application shell: event loop, editor wiring, window/backend ownership.
target("app")
    set_kind("static")
    set_languages("c++23")
    add_deps("editor", "document", "file", "keymap", "sdl", "render", "syntax")
    add_packages("libsdl3", "libsdl3_ttf", "ttf-jetbrains-mono", "ttf-unifont",
                 "tree-sitter")
    add_files("$(projectdir)/src/app/*.cpp")
    on_load(function (target)
        import("fonts", {rootdir = path.join(os.projectdir(), "xmake", "modules")}).define_default_font(target)
    end)

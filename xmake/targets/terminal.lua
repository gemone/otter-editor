-- Terminal panel: the librio-backed terminal core (PTY, VT state, render
-- pull API) plus the Terminal_view widget that paints it through
-- render::Backend. librio arrives as an xmake package (xmake/packages/librio.lua),
-- so no Rust source or static archive lives in the tree.
--
-- The C ABI is touched by exactly one translation unit (src/terminal/rio.cpp):
-- Terminal_view and the App integrate against the neutral types in
-- src/terminal/rio.h, so a librio upgrade changes one file.
target("terminal")
    set_kind("static")
    set_languages("c++23")
    otter_asan_policy()
    add_deps("log", "platform", "key", "keymap", "command", "ui", "render", "sdl")
    add_packages("librio", "libsdl3", "libsdl3_ttf")
    add_files("$(projectdir)/src/terminal/*.cpp")

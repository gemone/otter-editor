add_rules("mode.debug", "mode.release")

-- Regenerate compile_commands.json after each build so clangd (Helix/VS Code)
-- always sees the exact flags and package include paths xmake uses.
add_rules("plugin.compile_commands.autoupdate", {lsp = "clangd"})

add_requires("libsdl3")

target("otter")
    set_kind("binary")
    add_files("src/*.cpp")
    add_packages("libsdl3")


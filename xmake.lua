add_rules("mode.debug", "mode.release")

-- Regenerate compile_commands.json after each build so clangd (Helix/VS Code)
-- always sees the exact flags and package include paths xmake uses.
add_rules("plugin.compile_commands.autoupdate", {lsp = "clangd"})

add_requires("libsdl3")

target("otter")
    set_kind("binary")
    set_languages("c++20")
    add_files("src/**.cpp")
    add_includedirs("src")
    add_packages("libsdl3")

    if is_plat("windows") then
        add_defines("SDL_MAIN_HANDLED")
    end

    -- Windows loads SDL3.dll next to the executable. System-provided packages
    -- have no install dir, so skip the copy when the DLL isn't there.
    after_build(function (target)
        if is_plat("windows") then
            local pkg = target:pkgs()["libsdl3"]
            local installdir = pkg and pkg:installdir()
            local dll = installdir and path.join(installdir, "bin", "SDL3.dll")
            if dll and os.isfile(dll) then
                os.cp(dll, target:targetdir())
            end
        end
    end)

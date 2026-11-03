-- The editor binary.

target("otter")
    set_kind("binary")
    set_languages("c++23")
    add_deps("app", "syntax")
    add_files("$(projectdir)/src/main.cpp")
    -- tree-sitter headers ride in through app.h -> syntax/syntax.h; the
    -- package must be declared here or the include only resolves where a
    -- system tree-sitter exists (Linux CI/dev), not on Windows/macOS.
    add_packages("libsdl3", "ttf-jetbrains-mono", "ttf-unifont", "tree-sitter")
    -- grammar packages derive from the manifest (single source of truth)
    for _, g in ipairs(grammar_manifest()) do
        add_packages("tree-sitter-" .. g.name)
    end

    if is_plat("windows") then
        add_defines("SDL_MAIN_HANDLED")
    end

    -- Ship assets next to the executable so the binary stays relocatable.
    after_build(function (target)
        local modules = {rootdir = path.join(os.projectdir(), "xmake", "modules")}
        import("fonts", modules).ship_font(target)
        import("grammars", modules).ship_grammars(target)

        -- Windows loads SDL3.dll next to the executable. System-provided
        -- packages have no install dir, so skip the copy when it isn't there.
        if is_plat("windows") then
            local sdl_pkg = target:pkgs()["libsdl3"]
            local installdir = sdl_pkg and sdl_pkg:installdir()
            local dll = installdir and path.join(installdir, "bin", "SDL3.dll")
            if dll and os.isfile(dll) then
                os.cp(dll, target:targetdir())
            end
        end
    end)

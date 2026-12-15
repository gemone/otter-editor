-- The editor binary.

target("otter")
    set_kind("binary")
    set_languages("c++23")
    set_version(otter_version())
    otter_asan_policy()
    add_deps("app", "syntax")
    add_files("$(projectdir)/src/main.cpp")
    -- tree-sitter headers ride in through app/syntax, which export the
    -- package as public usage (see xmake/targets/ui.lua and text.lua);
    -- declaring it again here would mask a broken propagation.
    add_packages("libsdl3", "ttf-jetbrains-mono", "ttf-unifont",
                 "ttf-unifont-upper")
    -- grammar packages derive from the manifest (single source of truth)
    for _, g in ipairs(grammar_manifest()) do
        add_packages("tree-sitter-" .. g.name)
    end

    if is_plat("windows") then
        add_defines("SDL_MAIN_HANDLED")
    end

    -- The install layout names the consumer (docs/assets.md): four
    -- INDEPENDENT groups — merging them would hide that queries,
    -- types, builtin and plugins each have their own loader. `rootdir`
    -- anchors the relative path so subdirs survive (queries/<lang>/,
    -- builtin/modes/); without it xmake installs the matched files flat.
    add_installfiles("$(projectdir)/src/syntax/queries/**",
                     {rootdir = "$(projectdir)/src/syntax/queries",
                      prefixdir = "share/otter/queries"})
    add_installfiles("$(projectdir)/src/script/lua-types/*.lua",
                     {prefixdir = "share/otter/types"})
    add_installfiles("$(projectdir)/src/script/builtin/**",
                     {rootdir = "$(projectdir)/src/script/builtin",
                      prefixdir = "share/otter/builtin"})
    add_installfiles("$(projectdir)/src/script/plugins/**",
                     {rootdir = "$(projectdir)/src/script/plugins",
                      prefixdir = "share/otter/plugins"})

    -- Ship assets next to the executable so the binary stays relocatable.
    after_build(function (target)
        local modules = {rootdir = path.join(os.projectdir(), "xmake", "modules")}
        import("fonts", modules).ship_font(target)
        import("grammars", modules).ship_grammars(target)
        -- The built-in plugins (asset-ownership B): copied next to the
        -- binary the same way builtin/ is.
        import("script_assets", modules).ship_plugins(target)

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

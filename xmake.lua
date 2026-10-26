add_rules("mode.debug", "mode.release")

-- clang is required: C++20 modules build with clang-style BMIs (.pcm) that
-- clangd can also consume, and `import std` needs the std module policy.
-- Pinned here so it survives `xmake clean --all` (which wipes .xmake/config).
set_toolchains("clang")
set_policy("build.c++.modules.std", true)

-- Regenerate compile_commands.json after each build so clangd (Helix/VS Code)
-- always sees the exact flags and package include paths xmake uses.
add_rules("plugin.compile_commands.autoupdate", {lsp = "clangd"})

includes("xmake/font_jetbrains_mono.lua")

add_requires("libsdl3", "libsdl3_ttf", "ttf-jetbrains-mono 2.304", "doctest 2.5.3")

local function font_asset_path(pkg)
    return path.join(pkg:installdir(), "assets", "JetBrainsMono-Regular.ttf")
end

-- clang -O1+ trips over libstdc++'s std.cc (fortify wrappers gain internal
-- linkage, breaking `export using std::printf`). The std BMI is a precompile
-- only — runtime code comes from libstdc++.so — so build it at -O0. Applied
-- to every target that participates in the std module.
local function fix_std_module(target)
    if not target:policy("build.c++.modules.std") then
        return
    end
    local support = import("rules.c++.modules.support",
                           {rootdir = os.programdir(), anonymous = true})
    for _, sourcefile in ipairs(support.get_stdmodules(target) or {}) do
        target:fileconfig_set(sourcefile, {cxxflags = "-O0"})
    end
end

-- The document core is SDL-free, so it builds as its own library that both
-- the editor binary and the tests link against. The .mpp units are marked
-- public so dependent targets can `import otter.document`.
target("document")
    set_kind("static")
    set_languages("c++23")
    add_files("src/document/*.mpp", {public = true})
    add_files("src/document/*.cpp")
    on_config(fix_std_module)

-- Cursor/editing layer on top of otter.document, also SDL-free.
target("editor")
    set_kind("static")
    set_languages("c++23")
    add_deps("document")
    add_files("src/editor/*.mpp", {public = true})
    add_files("src/editor/*.cpp")
    on_config(fix_std_module)

target("test_rope")
    set_kind("binary")
    set_default(false)
    set_languages("c++23")
    add_deps("document")
    add_packages("doctest")
    add_files("tests/rope_test.cpp")
    add_tests("rope")
    on_config(fix_std_module)

target("test_document")
    set_kind("binary")
    set_default(false)
    set_languages("c++23")
    add_deps("document")
    add_packages("doctest")
    add_files("tests/document_test.cpp")
    add_tests("document")
    on_config(fix_std_module)

target("test_editor")
    set_kind("binary")
    set_default(false)
    set_languages("c++23")
    add_deps("editor", "document")
    add_packages("doctest")
    add_files("tests/editor_test.cpp")
    add_tests("editor")
    on_config(fix_std_module)

target("otter")
    set_kind("binary")
    set_languages("c++23")
    add_deps("document", "editor")
    add_files("src/**.cpp", "src/**.mpp")
    remove_files("src/document/*.cpp", "src/document/*.mpp",
                 "src/editor/*.cpp", "src/editor/*.mpp")
    add_packages("libsdl3", "libsdl3_ttf", "ttf-jetbrains-mono")
    on_config(fix_std_module)

    on_load(function (target)
        local pkg = target:pkg("ttf-jetbrains-mono")
        if not pkg then
            raise("package(ttf-jetbrains-mono) not found")
        end
        -- Only the file name is compiled in; the font itself is copied next to
        -- the executable in after_build and found via SDL_GetBasePath().
        target:add("defines", string.format('OTTER_DEFAULT_FONT="%s"',
            path.filename(font_asset_path(pkg))))
    end)

    on_config(fix_std_module)

    if is_plat("windows") then
        add_defines("SDL_MAIN_HANDLED")
    end

    -- Ship assets next to the executable so the binary stays relocatable.
    after_build(function (target)
        local font_pkg = target:pkgs()["ttf-jetbrains-mono"]
        local font = font_pkg and font_asset_path(font_pkg)
        if font and os.isfile(font) then
            os.cp(font, target:targetdir())
        end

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

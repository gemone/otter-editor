add_rules("mode.debug", "mode.release")

-- clang is the toolchain used throughout development; pinned here so it
-- survives `xmake clean --all` (which wipes .xmake/config).
set_toolchains("clang")

-- Regenerate compile_commands.json after each build so clangd (Helix/VS Code)
-- always sees the exact flags and package include paths xmake uses.
add_rules("plugin.compile_commands.autoupdate", {lsp = "clangd"})

includes("xmake/font_jetbrains_mono.lua")
includes("xmake/ttf_unifont.lua")

add_requires("libsdl3", "libsdl3_ttf", "ttf-jetbrains-mono 2.304", "ttf-unifont 16.0.04", "doctest 2.5.3")

local function font_asset_path(pkg)
    return path.join(pkg:installdir(), "assets", "JetBrainsMono-Regular.ttf")
end

local function unifont_asset_path(pkg)
    local files = os.files(path.join(pkg:installdir(), "assets", "*.otf"))
    return files and files[1] or nil
end

-- Compile the default font FILE NAME into a target (the font itself ships
-- next to the executable; see ship_font).
local function define_default_font(target)
    local pkg = target:pkg("ttf-jetbrains-mono")
    if not pkg then
        raise("package(ttf-jetbrains-mono) not found")
    end
    target:add("defines", string.format('OTTER_DEFAULT_FONT="%s"',
        path.filename(font_asset_path(pkg))))
    local uni = target:pkg("ttf-unifont")
    local otf = uni and unifont_asset_path(uni)
    if otf then
        target:add("defines", string.format('OTTER_UNIFONT_FONT="%s"',
            path.filename(otf)))
    end
end

-- Copy the fonts next to a binary so SDL_GetBasePath() finds them.
local function ship_font(target)
    local pkg = target:pkgs()["ttf-jetbrains-mono"]
    local font = pkg and font_asset_path(pkg)
    if font and os.isfile(font) then
        os.cp(font, target:targetdir())
    end
    local uni = target:pkgs()["ttf-unifont"]
    local otf = uni and unifont_asset_path(uni)
    if otf and os.isfile(otf) then
        os.cp(otf, target:targetdir())
    end
end

-- Headers live under src/ and are included as "dir/name.h" from everywhere
-- (sources and tests alike), so expose src once, globally.
add_includedirs("src")

-- Byte-level primitives (bitmap index construction, rank/select). The SIMD
-- TU below is the only place with compiler intrinsics; it alone gets the
-- AVX2/BMI2 flags, everything else stays generic. Define OTTER_NO_SIMD to
-- force the portable scalar path (the flags then simply go unused).
target("core")
    set_kind("static")
    set_languages("c++23")
    add_files("src/core/*.cpp")
    on_config(function (target)
        -- -mavx2/-mbmi2 are GCC/Clang flags for x86_64 only. Other
        -- toolchains (MSVC needs /arch:AVX2 and never defines __BMI2__) or
        -- architectures (aarch64/NEON, ...) build the scalar fallback in
        -- primitives.cpp, so no flags are added for them.
        local _, toolname = target:tool("cxx")
        local gcc_like = toolname and (toolname:startswith("clang") or
                                       toolname == "gcc" or toolname == "gxx")
        if not gcc_like or not is_arch("x86_64", "x64") then
            return
        end
        target:fileconfig_set("src/core/primitives.cpp",
                              {cxflags = {"-mavx2", "-mbmi2"}})
    end)

-- The document core is SDL-free, so it builds as its own library that both
-- the editor binary and the tests link against.
target("document")
    set_kind("static")
    set_languages("c++23")
    add_deps("core")
    add_files("src/document/*.cpp")

-- Cursor/editing layer on top of otter::document, also SDL-free.
target("editor")
    set_kind("static")
    set_languages("c++23")
    add_deps("document")
    add_files("src/editor/*.cpp")

target("test_core")
    set_kind("binary")
    set_default(false)
    set_languages("c++23")
    add_deps("core")
    add_packages("doctest")
    add_files("tests/core_test.cpp")
    add_tests("core")

target("test_rope")
    set_kind("binary")
    set_default(false)
    set_languages("c++23")
    add_deps("document")
    add_packages("doctest")
    add_files("tests/rope_test.cpp")
    add_tests("rope")

target("test_document")
    set_kind("binary")
    set_default(false)
    set_languages("c++23")
    add_deps("document")
    add_packages("doctest")
    add_files("tests/document_test.cpp")
    add_tests("document")

target("test_editor")
    set_kind("binary")
    set_default(false)
    set_languages("c++23")
    add_deps("editor", "document")
    add_packages("doctest")
    add_files("tests/editor_test.cpp")
    add_tests("editor")

-- Micro-benchmark for the rope (performance track baselines). Not a test:
-- run manually via `xmake run bench_rope [scale]`; chunk size can be swept
-- with a temporary add_defines("OTTER_MAX_LEAF_BYTES=...").
target("bench_rope")
    set_kind("binary")
    set_default(false)
    set_languages("c++23")
    add_deps("document")
    add_files("tests/bench_rope.cpp")

-- Thin RAII wrapper over SDL3/SDL3_ttf (sdl.cpp is the only SDL include
-- point in the repository).
target("sdl")
    set_kind("static")
    set_languages("c++23")
    add_packages("libsdl3", "libsdl3_ttf")
    add_files("src/sdl/*.cpp")

-- Rendering abstraction on top of the sdl wrapper.
target("render")
    set_kind("static")
    set_languages("c++23")
    add_deps("sdl")
    add_files("src/render/*.cpp")

-- Application shell: event loop, editor wiring, window/backend ownership.
target("app")
    set_kind("static")
    set_languages("c++23")
    add_deps("editor", "document", "sdl", "render")
    add_packages("libsdl3", "libsdl3_ttf", "ttf-jetbrains-mono", "ttf-unifont")
    add_files("src/app/*.cpp")
    on_load(define_default_font)

target("test_app")
    set_kind("binary")
    set_default(false)
    set_languages("c++23")
    add_deps("app")
    add_packages("libsdl3", "ttf-jetbrains-mono", "unifont", "doctest")
    add_files("tests/app_test.cpp")
    add_tests("app")
    after_build(ship_font)

target("otter")
    set_kind("binary")
    set_languages("c++23")
    add_deps("app")
    add_files("src/main.cpp")
    add_packages("libsdl3", "ttf-jetbrains-mono", "ttf-unifont")

    if is_plat("windows") then
        add_defines("SDL_MAIN_HANDLED")
    end

    -- Ship assets next to the executable so the binary stays relocatable.
    after_build(function (target)
        ship_font(target)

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

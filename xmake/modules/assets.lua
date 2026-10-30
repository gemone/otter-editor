-- Asset shipping helpers (project module: callbacks import("assets") and
-- get these functions; module scope runs with the full os/path APIs that
-- description-scope code does not have).

local function font_asset_path(pkg)
    return path.join(pkg:installdir(), "assets", "JetBrainsMono-Regular.ttf")
end

local function unifont_asset_path(pkg)
    local files = os.files(path.join(pkg:installdir(), "assets", "*.otf"))
    return files and files[1] or nil
end

-- Compile the default font FILE NAMES into a target (the fonts themselves
-- ship next to the executable; see ship_font).
function define_default_font(target)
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
local function copy_fonts(target)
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

-- Copy grammar .so files (dynamic mode) and highlight queries next to a
-- binary (Helix runtime layout: runtime/queries/<lang>/highlights.scm;
-- the packages install them under share/tree-sitter/queries/<lang>/).
local function copy_grammars(target)
    local parent = target:targetdir():match("^(.*)/[^/]+$") -- strip binary dir
    local gramdir = path.join(parent, "grammars")
    if os.isdir(gramdir) then
        os.cp(path.join(gramdir, "*.so"), target:targetdir())
    end
    for _, lang in ipairs({"c", "cpp", "lua"}) do
        local pkg = target:pkgs()["tree-sitter-" .. lang]
        if pkg then
            local q = path.join(pkg:installdir(), "share", "tree-sitter",
                                "queries", lang, "highlights.scm")
            if os.isfile(q) then
                local dest = path.join(target:targetdir(), "runtime",
                                       "queries", lang)
                os.mkdir(dest)
                os.cp(q, dest)
            end
        end
    end
end

function ship_font(target)
    copy_fonts(target)
end

function ship_grammars(target)
    copy_grammars(target)
end

-- Everything a relocatable binary needs next to it.
function ship_assets(target)
    copy_fonts(target)
    copy_grammars(target)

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
end

-- Font shipping: paths, compile-time names, and copy-next-to-binary.

function font_asset_path(pkg)
    return path.join(pkg:installdir(), "assets", "JetBrainsMono-Regular.ttf")
end

function unifont_asset_path(pkg)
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
    local upper = target:pkg("ttf-unifont-upper")
    local upper_otf = upper and unifont_asset_path(upper)
    if upper_otf then
        target:add("defines", string.format('OTTER_UNIFONT_UPPER_FONT="%s"',
            path.filename(upper_otf)))
    end
end

-- Copy the fonts next to a binary so SDL_GetBasePath() finds them.
function ship_font(target)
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
    local upper = target:pkgs()["ttf-unifont-upper"]
    local upper_otf = upper and unifont_asset_path(upper)
    if upper_otf and os.isfile(upper_otf) then
        os.cp(upper_otf, target:targetdir())
    end
end

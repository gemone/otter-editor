-- Grammar shipping: dynamic-mode .so files and highlight queries next to a
-- binary (Helix runtime layout: runtime/queries/<lang>/highlights.scm; the
-- grammar packages install them under share/tree-sitter/queries/<lang>/).

function ship_grammars(target)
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

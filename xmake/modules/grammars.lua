-- Grammar shipping: dynamic-mode .so files and highlight queries next to a
-- binary (Helix runtime layout: runtime/queries/<lang>/highlights.scm; the
-- grammar packages install them under share/tree-sitter/queries/<lang>/).

-- Manifest access for module-scope consumers (registry_gen reuses this);
-- description scope reads the global grammar_manifest() directly.
function manifest()
    return import("grammar_manifest",
                  {rootdir = path.join(os.projectdir(), "xmake", "packages")})
               .grammar_manifest()
end

function ship_grammars(target)
    local parent = path.directory(target:targetdir()) -- strip binary dir
    local gramdir = path.join(parent, "grammars")
    if os.isdir(gramdir) then
        os.cp(path.join(gramdir, "*.so"), target:targetdir())
    end
    for _, g in ipairs(manifest()) do
        local lang = g.name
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

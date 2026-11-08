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

local function highlight_query(target, lang)
    -- A repo-owned query (src/syntax/queries/<lang>/highlights.scm) wins
    -- over the package's: the repo file's capture names are aligned with
    -- the editor's capture map and predicate-free (the engine evaluates no
    -- predicates, so a package query with #eq?/#match? rows would color
    -- every candidate).
    local repo = path.join(os.projectdir(), "src", "syntax", "queries", lang,
                           "highlights.scm")
    if os.isfile(repo) then
        return repo
    end
    local pkg = target:pkgs()["tree-sitter-" .. lang]
    if not pkg then
        return nil
    end
    local q = path.join(pkg:installdir(), "share", "tree-sitter", "queries",
                        lang, "highlights.scm")
    return os.isfile(q) and q or nil
end

function ship_grammars(target)
    local parent = path.directory(target:targetdir()) -- strip binary dir
    local gramdir = path.join(parent, "grammars")
    if os.isdir(gramdir) then
        os.cp(path.join(gramdir, "*.so"), target:targetdir())
    end
    for _, g in ipairs(manifest()) do
        local lang = g.name
        local q = highlight_query(target, lang)
        if q then
            local content = io.readfile(q) or ""
            if g.inherits then
                -- Helix's `inherits:` convention: a grammar whose query
                -- only adds its own keywords is prepended by its parent's.
                local base = highlight_query(target, g.inherits)
                if base then
                    content = (io.readfile(base) or "") .. "\n" .. content
                end
            end
            local dest = path.join(target:targetdir(), "runtime",
                                   "queries", lang)
            os.mkdir(dest)
            io.writefile(path.join(dest, "highlights.scm"), content)
        end
    end
end

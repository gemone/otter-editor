-- Grammar manifest: the single source of truth for which languages the
-- editor builds in. Adding a language = its package definition under
-- xmake/ (url + hash) + one entry here. Everything else derives from this
-- list: add_requires, the generated registry (symbols + extension map),
-- and the highlight-query shipping.
--
-- Consumed two ways: description scope (via includes, as the global
-- grammar_manifest()) and build callbacks (import with an explicit
-- rootdir).

function grammar_manifest()
    return {
        {
            name = "c",
            version = "0.23.4",
            extensions = {"c", "h"},
        },
        {
            name = "cpp",
            version = "0.23.4",
            extensions = {"cpp", "cc", "cxx", "hpp", "hxx"},
            -- The cpp package's highlights.scm only covers cpp-specific
            -- keywords; upstream expects it to be merged with the c query.
            inherits = "c",
        },
        {
            name = "lua",
            version = "0.5.0",
            extensions = {"lua"},
        },
        {
            name = "json",
            version = "0.24.8",
            extensions = {"json"},
        },
        {
            name = "python",
            version = "0.25.0",
            extensions = {"py", "pyi"},
        },
        {
            name = "rust",
            version = "0.24.2",
            extensions = {"rs"},
        },
        {
            name = "javascript",
            version = "0.25.0",
            extensions = {"js", "jsx", "mjs", "cjs"},
        },
        {
            name = "go",
            version = "0.25.0",
            extensions = {"go"},
        },
    }
end

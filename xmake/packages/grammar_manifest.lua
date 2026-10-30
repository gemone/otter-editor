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
        },
        {
            name = "lua",
            version = "0.5.0",
            extensions = {"lua"},
        },
    }
end

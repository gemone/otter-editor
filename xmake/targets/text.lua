-- Text engine layers: primitives, rope document, editor, tree-sitter.
-- (The global add_includedirs("src") lives in the root xmake.lua: relative
-- paths here resolve against xmake/targets/.)

-- Byte-level primitives (bitmap index construction, rank/select). The SIMD
-- TU below is the only place with compiler intrinsics; it alone gets the
-- AVX2/BMI2 flags, everything else stays generic. Define OTTER_NO_SIMD to
-- force the portable scalar path (the flags then simply go unused).
target("core")
    set_kind("static")
    set_languages("c++23")
    otter_asan_policy()
    add_files("$(projectdir)/src/core/*.cpp")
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
        -- the target normalizes $(projectdir)/-anchored files to plain
        -- project-relative keys: "src/core/primitives.cpp"
        if is_plat("windows") then
            -- clang-cl / cl.exe style drivers take the MSVC flag form
            target:fileconfig_set("src/core/primitives.cpp",
                                  {cxflags = {"/arch:AVX2"}})
        else
            target:fileconfig_set("src/core/primitives.cpp",
                                  {cxflags = {"-mavx2", "-mbmi2"}})
        end
    end)

-- The document core is SDL-free, so it builds as its own library that both
-- the editor binary and the tests link against.
target("document")
    set_kind("static")
    set_languages("c++23")
    otter_asan_policy()
    add_deps("core", "platform")
    add_files("$(projectdir)/src/document/*.cpp")

-- Cursor/editing layer on top of otter::document, also SDL-free.
target("editor")
    set_kind("static")
    set_languages("c++23")
    otter_asan_policy()
    add_deps("document", "history", "log")
    -- public: regex search lives in this library, consumers link PCRE2 too.
    if is_plat("windows") then
        add_packages("pcre2", {public = true})
    else
        add_packages("pkgconfig::libpcre2-8", {public = true})
    end
    add_files("$(projectdir)/src/editor/*.cpp")

-- Undo journal + linear histories: SDL-free, layered on document + file.
target("history")
    set_kind("static")
    set_languages("c++23")
    otter_asan_policy()
    add_deps("document", "file", "platform")
    -- public: binaries that link the journal also need the BLAKE3 objects.
    add_packages("blake3", {public = true})
    -- linear_history.cpp parses/writes JSON; the header stays package-free.
    add_packages("nlohmann_json")
    add_files("$(projectdir)/src/history/*.cpp")

-- File session: metadata + disk I/O for the edited file (SDL-free).
target("file")
    set_kind("static")
    set_languages("c++23")
    otter_asan_policy()
    -- The tree's directory listing classifies entries through the platform
    -- metadata layer (the batched stat query), so file now sits above
    -- platform — platform still depends on nothing above it.
    add_deps("platform")
    add_files("$(projectdir)/src/file/*.cpp")

-- Commands: the single entity behind bindings, M-x and which-key.
-- SDL-free, dependency-free.
target("command")
    set_kind("static")
    set_languages("c++23")
    otter_asan_policy()
    add_files("$(projectdir)/src/command/*.cpp")

-- Key vocabulary: parsing/formatting, modifiers, leader, aliases.
target("key")
    set_kind("static")
    set_languages("c++23")
    otter_asan_policy()
    add_files("$(projectdir)/src/key/*.cpp")

-- The prefix-tree keymap and modal states on top of key + command.
target("keymap")
    set_kind("static")
    set_languages("c++23")
    otter_asan_policy()
    add_deps("key", "command")
    add_files("$(projectdir)/src/keymap/*.cpp")

-- Embedded grammars (default): the language sources compile into the
-- binary and register directly; disable with --static-grammars=n to rely
-- on the runtime-loaded shared libraries instead.
option("static-grammars")
    set_default(true)
    set_showmenu(true)
    set_description("Compile the grammars into the binary (dynamic .so loading stays available as fallback)")
    add_defines("OTTER_STATIC_GRAMMARS")
option_end()

-- tree-sitter incremental parsing. The grammar registry (symbol table +
-- extension map) is GENERATED from the grammar manifest at configure time
-- by xmake/modules/registry_gen.lua and attached dynamically; adding a
-- language = its package file + one manifest entry, no C++ changes.
target("syntax")
    set_kind("static")
    set_languages("c++23")
    otter_asan_policy()
    add_deps("document", "platform", "log")
    add_options("static-grammars")
    -- runtime lib header + the grammar libs (link info propagates to the
    -- binaries that link syntax; the registry references their symbols)
    -- syntax.h includes <tree_sitter/api.h>; dependents need the include dirs
    add_packages("tree-sitter", {public = true})
    for _, g in ipairs(grammar_manifest()) do
        add_packages("tree-sitter-" .. g.name)
    end
    add_files("$(projectdir)/src/syntax/*.cpp")
    on_config(function (target)
        import("registry_gen", {rootdir = path.join(os.projectdir(),
                                                    "xmake", "modules")}).generate()
        target:add("files", path.join(os.projectdir(), "build", ".gens",
                                     "syntax", "grammar_registry.cpp"))
    end)

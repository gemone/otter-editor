-- Grammar registry generation: renders the symbol table + extension map
-- from xmake/packages/grammar_manifest.lua into
-- build/.gens/syntax/grammar_registry.cpp. Runs in module scope (full
-- io/os APIs); the syntax target's on_config just forwards here.

local function manifest()
    return import("grammars", {rootdir = path.join(os.projectdir(),
                                                   "xmake", "modules")}).manifest()
end

function generate()
    local externs = {}
    local entries = {}
    local ext_pairs = {}
    for _, g in ipairs(manifest()) do
        table.insert(externs, string.format(
            '    extern "C" const TSLanguage *tree_sitter_%s(void);', g.name))
        table.insert(entries, string.format('    {"%s", tree_sitter_%s},',
                                            g.name, g.name))
        for _, e in ipairs(g.extensions) do
            table.insert(ext_pairs, string.format('{"%s", "%s"}', e, g.name))
        end
    end

    local file = path.join(os.projectdir(), "build", ".gens", "syntax",
                           "grammar_registry.cpp")
    os.mkdir(path.directory(file))
    io.writefile(file, table.concat({
        "// GENERATED from xmake/packages/grammar_manifest.lua — do not edit.",
        '#include "syntax/syntax.h"',
        "",
        "#include <utility>",
        "#include <vector>",
        "",
        "namespace otter::syntax {",
        "",
        "#if defined(OTTER_STATIC_GRAMMARS)",
        "namespace {",
        table.concat(externs, "\n"),
        "",
        "struct Grammar_entry {",
        '    const char *name;',
        "    const TSLanguage *(*symbol)(void);",
        "};",
        "const Grammar_entry kGrammars[] = {",
        table.concat(entries, "\n"),
        "};",
        "} // namespace",
        "",
        "const TSLanguage *builtin_grammar(std::string_view name) {",
        "    for (const auto &g : kGrammars) {",
        "        if (name == g.name)",
        "            return g.symbol();",
        "    }",
        "    return nullptr;",
        "}",
        "",
        "const std::vector<std::pair<std::string_view, std::string_view>> &",
        "builtin_extension_map() {",
        "    static const std::vector<",
        "        std::pair<std::string_view, std::string_view>> map = {",
        "        " .. table.concat(ext_pairs, ", ") .. ",",
        "    };",
        "    return map;",
        "}",
        "#else",
        "const TSLanguage *builtin_grammar(std::string_view) {",
        "    return nullptr;",
        "}",
        "const std::vector<std::pair<std::string_view, std::string_view>> &",
        "builtin_extension_map() {",
        "    static const std::vector<",
        "        std::pair<std::string_view, std::string_view>> empty;",
        "    return empty;",
        "}",
        "#endif",
        "",
        "} // namespace otter::syntax",
        "",
    }, "\n"))
end

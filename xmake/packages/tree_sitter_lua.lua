-- tree-sitter Lua grammar: parser built by upstream CMake as a static
-- library (linked into the binary; the dynamic .so path stays available
-- via dlopen), highlight queries shipped as assets.
package("tree-sitter-lua")
    set_homepage("https://github.com/tree-sitter-grammars/tree-sitter-lua")
    set_description("Lua grammar for tree-sitter")
    set_license("MIT")

    add_urls("https://github.com/tree-sitter-grammars/tree-sitter-lua/archive/refs/tags/v$(version).tar.gz")
    add_versions("0.5.0",
        "cf01b93f4b61b96a6d27942cf28eeda4cbce7d503c3bef773a8930b3d778a2d9")
    add_configs("shared", {description = "Build shared library.", default = false, type = "boolean"})

    on_install(function (package)
        local configs = {"-DBUILD_TESTING=OFF"}
        table.insert(configs, "-DBUILD_SHARED_LIBS=" .. (package:config("shared") and "ON" or "OFF"))
        -- upstream cmake installs the parser library and the queries
        -- (share/tree-sitter/queries/<lang>/*.scm)
        import("package.tools.cmake").install(package, configs)
    end)
package_end()

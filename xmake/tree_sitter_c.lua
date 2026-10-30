-- tree-sitter C grammar: parser built by upstream CMake as a static
-- library (linked into the binary; the dynamic .so path stays available
-- via dlopen), highlight queries shipped as assets.
package("tree-sitter-c")
    set_homepage("https://github.com/tree-sitter/tree-sitter-c")
    set_description("C grammar for tree-sitter")
    set_license("MIT")

    add_urls("https://github.com/tree-sitter/tree-sitter-c/archive/refs/tags/v$(version).tar.gz")
    add_versions("0.23.4",
        "b66c5043e26d84e5f17a059af71b157bcf202221069ed220aa1696d7d1d28a7a")
    add_configs("shared", {description = "Build shared library.", default = false, type = "boolean"})

    on_install(function (package)
        local configs = {"-DBUILD_TESTING=OFF"}
        table.insert(configs, "-DBUILD_SHARED_LIBS=" .. (package:config("shared") and "ON" or "OFF"))
        -- upstream cmake installs the parser library and the queries
        -- (share/tree-sitter/queries/<lang>/*.scm)
        import("package.tools.cmake").install(package, configs)
    end)
package_end()

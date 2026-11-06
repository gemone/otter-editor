-- tree-sitter Go grammar: parser built by upstream CMake as a static
-- library (linked into the binary; the dynamic .so path stays available
-- via dlopen), highlight queries shipped under share/tree-sitter/.
package("tree-sitter-go")
    set_homepage("https://github.com/tree-sitter/tree-sitter-go")
    set_description("Go grammar for tree-sitter")
    set_license("MIT")

    add_urls("https://github.com/tree-sitter/tree-sitter-go/archive/refs/tags/v$(version).tar.gz")
    add_versions("0.25.0",
        "2dc241b97872c53195e01b86542b411a3c1a6201d9c946c78d5c60c063bba1ef")
    add_configs("shared", {description = "Build shared library.", default = false, type = "boolean"})

    on_install(function (package)
        local configs = {"-DBUILD_TESTING=OFF"}
        table.insert(configs, "-DBUILD_SHARED_LIBS=" .. (package:config("shared") and "ON" or "OFF"))

        local dest = path.join(package:installdir(), "share", "tree-sitter", "queries", "go")
        os.mkdir(dest)
        local found = os.files("queries/*.scm") or {}
        for _, q in ipairs(os.files("tree-sitter-go-*/queries/*.scm") or {}) do
            table.insert(found, q)
        end
        if #found == 0 then
            raise("tree-sitter-go: highlight queries not found in the extracted sources")
        end
        for _, q in ipairs(found) do
            os.cp(q, dest)
        end

        import("package.tools.cmake").install(package, configs)
    end)
package_end()

-- tree-sitter JavaScript grammar: parser built by upstream CMake as a
-- static library (linked into the binary; the dynamic .so path stays
-- available via dlopen), highlight queries shipped under share/tree-sitter/.
package("tree-sitter-javascript")
    set_homepage("https://github.com/tree-sitter/tree-sitter-javascript")
    set_description("JavaScript grammar for tree-sitter")
    set_license("MIT")

    add_urls("https://github.com/tree-sitter/tree-sitter-javascript/archive/refs/tags/v$(version).tar.gz")
    add_versions("0.25.0",
        "9712fc283d3dc01d996d20b6392143445d05867a7aad76fdd723824468428b86")
    add_configs("shared", {description = "Build shared library.", default = false, type = "boolean"})

    on_install(function (package)
        local configs = {"-DBUILD_TESTING=OFF"}
        table.insert(configs, "-DBUILD_SHARED_LIBS=" .. (package:config("shared") and "ON" or "OFF"))

        local dest = path.join(package:installdir(), "share", "tree-sitter", "queries", "javascript")
        os.mkdir(dest)
        local found = os.files("queries/*.scm") or {}
        for _, q in ipairs(os.files("tree-sitter-javascript-*/queries/*.scm") or {}) do
            table.insert(found, q)
        end
        if #found == 0 then
            raise("tree-sitter-javascript: highlight queries not found in the extracted sources")
        end
        for _, q in ipairs(found) do
            os.cp(q, dest)
        end

        import("package.tools.cmake").install(package, configs)
    end)
package_end()

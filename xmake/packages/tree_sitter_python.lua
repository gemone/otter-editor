-- tree-sitter Python grammar: parser built by upstream CMake as a static
-- library (linked into the binary; the dynamic .so path stays available
-- via dlopen), highlight queries shipped under share/tree-sitter/.
package("tree-sitter-python")
    set_homepage("https://github.com/tree-sitter/tree-sitter-python")
    set_description("Python grammar for tree-sitter")
    set_license("MIT")

    add_urls("https://github.com/tree-sitter/tree-sitter-python/archive/refs/tags/v$(version).tar.gz")
    add_versions("0.25.0",
        "4609a3665a620e117acf795ff01b9e965880f81745f287a16336f4ca86cf270c")
    add_configs("shared", {description = "Build shared library.", default = false, type = "boolean"})

    on_install(function (package)
        local configs = {"-DBUILD_TESTING=OFF"}
        table.insert(configs, "-DBUILD_SHARED_LIBS=" .. (package:config("shared") and "ON" or "OFF"))

        local dest = path.join(package:installdir(), "share", "tree-sitter", "queries", "python")
        os.mkdir(dest)
        local found = os.files("queries/*.scm") or {}
        for _, q in ipairs(os.files("tree-sitter-python-*/queries/*.scm") or {}) do
            table.insert(found, q)
        end
        if #found == 0 then
            raise("tree-sitter-python: highlight queries not found in the extracted sources")
        end
        for _, q in ipairs(found) do
            os.cp(q, dest)
        end

        import("package.tools.cmake").install(package, configs)
    end)
package_end()

-- tree-sitter JSON grammar: parser built by upstream CMake as a static
-- library (linked into the binary; the dynamic .so path stays available
-- via dlopen), highlight queries shipped under share/tree-sitter/.
package("tree-sitter-json")
    set_homepage("https://github.com/tree-sitter/tree-sitter-json")
    set_description("JSON grammar for tree-sitter")
    set_license("MIT")

    add_urls("https://github.com/tree-sitter/tree-sitter-json/archive/refs/tags/v$(version).tar.gz")
    add_versions("0.24.8",
        "acf6e8362457e819ed8b613f2ad9a0e1b621a77556c296f3abea58f7880a9213")
    add_configs("shared", {description = "Build shared library.", default = false, type = "boolean"})

    on_install(function (package)
        local configs = {"-DBUILD_TESTING=OFF"}
        table.insert(configs, "-DBUILD_SHARED_LIBS=" .. (package:config("shared") and "ON" or "OFF"))

        -- copy the queries BEFORE cmake (whose tooling changes the working
        -- directory); this repo's cmake does not install them
        local dest = path.join(package:installdir(), "share", "tree-sitter", "queries", "json")
        os.mkdir(dest)
        local found = os.files("queries/*.scm") or {}
        for _, q in ipairs(os.files("tree-sitter-json-*/queries/*.scm") or {}) do
            table.insert(found, q)
        end
        if #found == 0 then
            raise("tree-sitter-json: highlight queries not found in the extracted sources")
        end
        for _, q in ipairs(found) do
            os.cp(q, dest)
        end

        import("package.tools.cmake").install(package, configs)
    end)
package_end()

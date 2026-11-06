-- tree-sitter Rust grammar: parser built by upstream CMake as a static
-- library (linked into the binary; the dynamic .so path stays available
-- via dlopen), highlight queries shipped under share/tree-sitter/.
package("tree-sitter-rust")
    set_homepage("https://github.com/tree-sitter/tree-sitter-rust")
    set_description("Rust grammar for tree-sitter")
    set_license("MIT")

    add_urls("https://github.com/tree-sitter/tree-sitter-rust/archive/refs/tags/v$(version).tar.gz")
    add_versions("0.24.2",
        "061e90a539a55a6aa65dceb0ad6425c50ab1a6e3e6d4ba430e2795ed4550f10e")
    add_configs("shared", {description = "Build shared library.", default = false, type = "boolean"})

    on_install(function (package)
        local configs = {"-DBUILD_TESTING=OFF"}
        table.insert(configs, "-DBUILD_SHARED_LIBS=" .. (package:config("shared") and "ON" or "OFF"))

        local dest = path.join(package:installdir(), "share", "tree-sitter", "queries", "rust")
        os.mkdir(dest)
        local found = os.files("queries/*.scm") or {}
        for _, q in ipairs(os.files("tree-sitter-rust-*/queries/*.scm") or {}) do
            table.insert(found, q)
        end
        if #found == 0 then
            raise("tree-sitter-rust: highlight queries not found in the extracted sources")
        end
        for _, q in ipairs(found) do
            os.cp(q, dest)
        end

        import("package.tools.cmake").install(package, configs)
    end)
package_end()

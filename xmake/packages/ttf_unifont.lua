-- GNU Unifont (ttf-unifont), the BMP-coverage fallback font (CJK glyphs that JetBrains
-- Mono lacks). Fetched from a GNU mirror; xmake.lua copies the installed
-- otf next to the executable at build time.
package("ttf-unifont")
    set_homepage("https://unifoundry.com/unifont/")
    set_description("GNU Unifont — fallback font covering the entire BMP")
    set_license("GPL-2.0-or-later with font-embedding exception")

    add_urls(
        "https://mirrors.tuna.tsinghua.edu.cn/gnu/unifont/unifont-$(version)/unifont-$(version).otf",
        "https://ftp.gnu.org/gnu/unifont/unifont-$(version)/unifont-$(version).otf",
        "https://mirrors.kernel.org/gnu/unifont/unifont-$(version)/unifont-$(version).otf")
    add_versions("16.0.04",
        "0e3981ab552231b5a2a870f2b61741903a4bf25c23ef5aeb05fdced1b3c7af4d")

    on_install(function (package)
        local assets = package:installdir("assets")
        os.mkdir(assets)
        -- Single-file downloads land in the package cache dir named after
        -- the PACKAGE (not the url file name); the source cwd stays empty.
        local cache = package:cachedir()
        local src = path.join(cache, "ttf-unifont-" .. package:version() .. ".otf")
        if not os.isfile(src) then
            src = (os.files("*.otf") or {})[1]
        end
        if not src then
            raise("ttf-unifont: downloaded .otf not found")
        end
        os.cp(src, path.join(assets, "unifont.otf"))
    end)
package_end()

-- GNU Unifont Upper (ttf-unifont-upper), the companion face to ttf-unifont:
-- it covers the upper planes, including the emoji (U+1F300+) that the BMP
-- font cannot. Both are fallbacks behind JetBrains Mono.
package("ttf-unifont-upper")
    set_homepage("https://unifoundry.com/unifont/")
    set_description("GNU Unifont Upper — fallback font covering the upper planes")
    set_license("GPL-2.0-or-later with font-embedding exception")

    add_urls(
        "https://mirrors.tuna.tsinghua.edu.cn/gnu/unifont/unifont-$(version)/unifont_upper-$(version).otf",
        "https://ftp.gnu.org/gnu/unifont/unifont-$(version)/unifont_upper-$(version).otf",
        "https://mirrors.kernel.org/gnu/unifont/unifont-$(version)/unifont_upper-$(version).otf")
    add_versions("16.0.04",
        "fc8c6e9c4958243cef651c87cfbd916916f3545215d3ebcae92366b6edbb2f05")

    on_install(function (package)
        local assets = package:installdir("assets")
        os.mkdir(assets)
        -- Single-file downloads may land under the package name or the url
        -- basename depending on the xmake version; accept either.
        local cache = package:cachedir()
        local src = path.join(cache, "ttf-unifont-upper-" .. package:version() .. ".otf")
        if not os.isfile(src) then
            src = path.join(cache, "unifont_upper-" .. package:version() .. ".otf")
        end
        if not os.isfile(src) then
            local files = os.files(path.join(cache, "*.otf"))
            src = files and files[1]
        end
        if not src or not os.isfile(src) then
            raise("ttf-unifont-upper: downloaded .otf not found")
        end
        os.cp(src, path.join(assets, "unifont_upper.otf"))
    end)
package_end()

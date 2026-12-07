-- nanosvg: the single-header SVG parser + rasterizer (zlib). Header-only:
-- the dashboard's logo rasterizes through it and there is no library to
-- build; the commit pin replaces an upstream version tag (the repo does
-- not cut releases).
package("nanosvg")
    set_kind("library", {headeronly = true})
    set_homepage("https://github.com/memononen/nanosvg")
    set_description("Lightweight 2D vector graphic (SVG) parser and rasterizer")
    set_license("zlib")

    -- The github archive form keeps the .tar.gz suffix (codeload's
    -- extensionless redirect name makes xmake skip the unpack).
    add_urls("https://github.com/memononen/nanosvg/archive/$(version).tar.gz")
    add_versions("239e102ec2c691f2902e20ace2ed36ee4a35cfe6",
        "2bc68bdb518d7800252042e5cad50a0ab321596f0cbf49ef2a752926329063d2")

    on_install(function (package)
        -- The codeload archive keeps its top directory (nanosvg-<sha>/);
        -- locate the headers under it.
        local src = "src"
        if not os.isfile(path.join(src, "nanosvg.h")) then
            for _, dir in ipairs(os.dirs("nanosvg-*")) do
                if os.isfile(path.join(dir, "src", "nanosvg.h")) then
                    src = path.join(dir, "src")
                    break
                end
            end
        end
        os.cp(path.join(src, "nanosvg.h"), package:installdir("include"))
        os.cp(path.join(src, "nanosvgrast.h"), package:installdir("include"))
        os.cp(path.join(path.directory(src), "LICENSE.txt"),
              path.join(package:installdir(), "share", "license",
                        package:name()))
    end)

    on_test(function (package)
        assert(package:has_cincludes("nanosvg.h"))
    end)

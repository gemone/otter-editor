-- JetBrains Mono, fetched from the upstream GitHub release.
-- xmake.lua copies the installed ttf next to the executable at build time.
package("ttf-jetbrains-mono")
    set_homepage("https://www.jetbrains.com/lp/mono/")
    set_description("JetBrains Mono, a monospace font for developers")
    set_license("OFL-1.1")

    local url = "https://github.com/JetBrains/JetBrainsMono/releases/download/" ..
        "v$(version)/JetBrainsMono-$(version).zip"
    add_urls(url)
    add_versions("2.304",
        "6f6376c6ed2960ea8a963cd7387ec9d76e3f629125bc33d1fdcd7eb7012f7bbf")

    on_install(function (package)
        local assets = package:installdir("assets")
        os.cp("fonts/ttf/JetBrainsMono-Regular.ttf", assets)
        os.cp("OFL.txt", assets)
    end)
package_end()

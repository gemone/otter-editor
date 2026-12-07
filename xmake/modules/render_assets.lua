-- Render module assets: the built-in theme palette (<targetdir>/themes/),
-- parsed by render::load_theme. The App picks themes/dark.json under the
-- executable directory; a missing file leaves the built-in default.

function ship_themes(target)
    local themes = path.join(target:targetdir(), "themes")
    os.mkdir(themes)
    os.cp("$(projectdir)/src/render/themes/*.json", themes)
end

-- The dashboard's welcome logo: a single SVG beside the binary, resolved
-- like the themes (executable dir, OTTER_RESOURCE_DIR overrides).
function ship_logo(target)
    os.cp("$(projectdir)/src/render/assets/logo.svg",
          path.join(target:targetdir(), "logo.svg"))
end

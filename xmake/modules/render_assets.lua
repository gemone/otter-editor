-- Render module assets: the built-in theme palette (<targetdir>/themes/),
-- parsed by render::load_theme. The App picks themes/dark.json under the
-- executable directory; a missing file leaves the built-in default.

function ship_themes(target)
    local themes = path.join(target:targetdir(), "themes")
    os.mkdir(themes)
    os.cp("$(projectdir)/src/render/themes/*.json", themes)
end

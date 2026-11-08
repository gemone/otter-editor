-- Built-in Lua asset shipping for the app and test binaries: modes/ +
-- queries/ (default_keymap.lua, types/otter.lua) land next to the
-- executable, where the loader's built-in phase and the CI consistency
-- test resolve them; config.lua is generated at build time (the runtime
-- refresh at the configpath restart rewrites it with the absolute types
-- path -- LuaLS resolves relative library entries against the workspace
-- root, not the config file's directory).

function ship(target)
    local modes = path.join(target:targetdir(), "modes")
    os.mkdir(modes)
    os.cp("$(projectdir)/modes/*.lua", modes)
    local queries = path.join(target:targetdir(), "queries")
    os.mkdir(queries)
    os.cp("$(projectdir)/queries/default_keymap.lua", queries)
    local types = path.join(queries, "types")
    os.mkdir(types)
    os.cp("$(projectdir)/queries/types/otter.lua", types)
    io.writefile(path.join(types, "config.lua"),
        "-- LuaLS fallback configuration: the built-in editor API type\n" ..
        "-- definitions (queries/types/otter.lua). Rewritten by the editor\n" ..
        "-- at the configpath restart with the runtime path.\n" ..
        "return {\n" ..
        "    workspace = { library = { './' } },\n" ..
        "}\n")
end

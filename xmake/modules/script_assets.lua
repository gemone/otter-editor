-- Script module assets, shipped next to the executable under the names
-- their loaders expect:
--
--   builtin/  ScriptLoader::load_all (modal_vim, shared helpers, modes/)
--   types/    lua-language-server's --doc (Otter itself never reads it)
--
-- Both copies are gated independently so a test binary that needs only
-- one of them does not drag in the other. config.lua is generated at
-- build time as the fallback template; the runtime refresh at the
-- configpath restart rewrites it with the absolute types path — LuaLS
-- resolves relative library entries against the workspace root, not the
-- config file's directory.

function ship_builtin(target)
    local builtin = path.join(target:targetdir(), "builtin")
    local modes = path.join(builtin, "modes")
    os.mkdir(builtin)
    os.mkdir(modes)
    os.cp("$(projectdir)/src/script/builtin/modal_vim.lua", builtin)
    os.cp("$(projectdir)/src/script/builtin/shared.lua", builtin)
    os.cp("$(projectdir)/src/script/builtin/default_keymap.lua", builtin)
    os.cp("$(projectdir)/src/script/builtin/default_keys.lua", builtin)
    os.cp("$(projectdir)/src/script/builtin/modes/*.lua", modes)
end

function ship_types(target)
    local types = path.join(target:targetdir(), "types")
    os.mkdir(types)
    os.cp("$(projectdir)/src/script/lua-types/otter.lua", types)
    io.writefile(path.join(types, "config.lua"),
        "-- LuaLS fallback configuration: the built-in editor API type\n" ..
        "-- definitions (types/otter.lua). Rewritten by the editor\n" ..
        "-- at the configpath restart with the runtime path.\n" ..
        "return {\n" ..
        "    workspace = { library = { './' } },\n" ..
        "}\n")
end

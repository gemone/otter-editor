-- Asset shipping for the test binaries (xmake/targets/tests.lua).
--
-- These helpers live in a module rather than as locals in the target
-- script: xmake runs an after_build body in a sandbox, and a script-local
-- function called from that body loses the sandbox environment (`os` and
-- `import` are unavailable inside it). An imported module keeps it, so a
-- hook only imports this module and calls the functions.

-- The runtime-grammar compile fixture (the vendored hosts grammar),
-- resolved through executable_dir()/grammar_fixtures.
function ship_grammar_fixture(target)
    os.cp("$(projectdir)/tests/fixtures/grammars",
          target:targetdir() .. "/grammar_fixtures")
end

-- The built-in Lua assets: the loader's built-in phase (builtin/) and the
-- LuaLS meta the manifest consistency test reads (types/).
function ship_script_assets(target)
    local assets = import("script_assets",
                          {rootdir = path.join(os.projectdir(), "xmake", "modules")})
    assets.ship_builtin(target)
    assets.ship_types(target)
    -- The built-in plugins: the loader's built-in root is
    -- <resource_root>/plugins, and the tests' resource root is their exe dir.
    assets.ship_plugins(target)
end

-- The shipped example config the end-to-end example test loads. Replace
-- wholesale: os.cp would nest a second examples/ inside the existing one.
function ship_examples(target)
    os.rm(target:targetdir() .. "/examples")
    os.cp("$(projectdir)/examples", target:targetdir() .. "/examples")
end

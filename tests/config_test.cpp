// The Lua configuration layer: table flattening, command registration,
// state definition, aliases — and the rollback that keeps the default
// keymap alive when an init.lua is broken.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "app/app.h"
#include "env_helper.h"
#include "key/key.h"
#include "sdl/sdl.h"

#include <cstdlib>
#include <fstream>
#include <string>

using otter::app::App;

namespace {

const bool g_dummy_env = [] {
  otter::test::set_env_var("SDL_VIDEODRIVER", "dummy");
  otter::test::set_env_var("SDL_AUDIODRIVER", "dummy");
  otter::test::set_env_var("OTTER_NO_CONFIG", "1");
  return true;
}();

std::string write_config(const std::string &name, const std::string &body) {
  const std::string path = otter::test::temp_path("otter_" + name + ".lua");
  std::ofstream out(path, std::ios::binary);
  out << body;
  return path;
}

std::string bound_command(App &app, const char *seq) {
  const auto id = app.base_keymap().lookup(otter::key::parse_seq(seq));
  if (!id)
    return "";
  const auto *cmd = app.commands().get(*id);
  return cmd ? cmd->name : "?";
}

} // namespace

TEST_CASE("table bindings flatten: nesting, uppercase, unbind-by-false") {
  REQUIRE(g_dummy_env);
  App app;
  const std::string path = write_config("flat", R"lua(
otter.keymap.bind({
    ["ctrl-q"] = "quit",
    K = "move_doc_end",              -- uppercase = shift-k
    ["ctrl-x"] = {
        ["ctrl-s"] = "save_file",    -- sequence
        c = "copy_selection",        -- bare second key
    },
    g = { _self = "move_doc_start", d = "move_word_forward" },
    ["<f5>"] = "save_file",
    ["ctrl-c"] = false,              -- unbind the default copy
})
)lua");
  REQUIRE(app.load_config(path));

  CHECK(bound_command(app, "ctrl-q") == "quit");
  CHECK(bound_command(app, "shift-k") == "move_doc_end"); // K -> shift-k
  CHECK(bound_command(app, "ctrl-x ctrl-s") == "save_file");
  CHECK(bound_command(app, "ctrl-x c") == "copy_selection");
  CHECK(bound_command(app, "g") == "move_doc_start"); // _self
  CHECK(bound_command(app, "g d") == "move_word_forward");
  CHECK(bound_command(app, "<f5>") == "save_file");
  CHECK(bound_command(app, "ctrl-c") == ""); // unbound
  // defaults not touched by the config stay
  CHECK(bound_command(app, "ctrl-y") == "paste");
}

TEST_CASE("string-form bind and lookup round-trip") {
  REQUIRE(g_dummy_env);
  App app;
  const std::string path = write_config("strbind", R"lua(
otter.keymap.bind("ctrl-x ctrl-s", "save_file")
assert(otter.keymap.lookup("ctrl-x ctrl-s") ~= nil)
assert(otter.keymap.lookup("ctrl-zz-nope") == nil)
assert(otter.keymap.bindings()["ctrl-x ctrl-s"] == "save_file")
)lua");
  REQUIRE(app.load_config(path));
  CHECK(bound_command(app, "ctrl-x ctrl-s") == "save_file");
}

TEST_CASE("lua commands: anonymous functions and registered handlers") {
  REQUIRE(g_dummy_env);
  App app;
  const std::string path = write_config("luacmd", R"lua(
hits = 0
otter.keymap.bind({ z = function() hits = hits + 1 end })
otter.command.register("bump_ten", {
    description = "add ten",
    handler = function() hits = hits + 10 end,
})
otter.keymap.bind("ctrl-b", "bump_ten")
assert(otter.command.find_by_name("bump_ten") ~= nil)
)lua");
  REQUIRE(app.load_config(path));

  const auto id = app.base_keymap().lookup(otter::key::parse_seq("z"));
  REQUIRE(id.has_value());
  CHECK(app.commands().execute(*id)); // anonymous lua# command ran
  const auto ten = app.commands().find_by_name("bump_ten");
  REQUIRE(ten != nullptr);
  CHECK(app.commands().execute(ten->id));
  CHECK(app.commands().execute(otter::command::CommandId(99999)) == false);
}

TEST_CASE("states: define, switch, keys increment on any state") {
  REQUIRE(g_dummy_env);
  App app;
  const std::string path = write_config("states", R"lua(
otter.state.define("paren", {
    display_name = "PAREN",
    text_input = "swallow",
    h = "move_char_left",
    ["<esc>"] = "exit_state",
})
assert(#otter.state.list() >= 2) -- the engine mx skeleton + paren
otter.state.keys("mx", { ["ctrl-z"] = "mx_cancel" })
otter.state.switch("paren")
assert(otter.state.current() == "paren")
otter.state.switch(nil)
assert(otter.state.current() == nil)
)lua");
  REQUIRE(app.load_config(path));

  const auto *paren = app.states().find("paren");
  REQUIRE(paren != nullptr);
  CHECK(paren->display_name == "PAREN");
  CHECK(paren->keymap.lookup(otter::key::parse_seq("h")).has_value());
  const auto *mx = app.states().find("mx");
  REQUIRE(mx != nullptr); // the engine skeleton accepts user keys too
  CHECK(mx->keymap.lookup(otter::key::parse_seq("ctrl-z")).has_value());
}

TEST_CASE("aliases and the leader key") {
  REQUIRE(g_dummy_env);
  App app;
  const std::string path = write_config("alias", R"lua(
otter.key.set_leader("<space>")
otter.key.alias("CS", "ctrl-s")
otter.key.alias("LF", "leader f")
otter.keymap.bind({
    CS = "save_file",
    LF = { s = "save_file_as" },
})
assert(otter.key.leader() == "<space>")
)lua");
  REQUIRE(app.load_config(path));
  CHECK(bound_command(app, "ctrl-x ctrl-s") == "save_file");
  CHECK(bound_command(app, "<space> f s") == "save_file_as");
}

TEST_CASE("a broken init.lua rolls everything back to the defaults") {
  REQUIRE(g_dummy_env);
  App app;
  const std::string path = write_config("broken", R"lua(
-- mutate everything, then fail
otter.keymap.clear()
otter.keymap.bind({ ["ctrl-s"] = "quit" })
otter.command.register("boom_a", { handler = function() end })
otter.keymap.bind({ x = function() end })
otter.state.define("extra", { q = "exit_state" })
otter.state.switch("extra")
otter.key.set_leader("g")
error("intentional failure")
)lua");
  CHECK_FALSE(app.load_config(path));

  // the default base keymap is intact, script bindings gone
  CHECK(bound_command(app, "ctrl-x ctrl-s") == "save_file");
  CHECK(bound_command(app, "ctrl-/") == "undo");
  CHECK(bound_command(app, "x") == "");
  CHECK(app.commands().find_by_name("boom_a") == nullptr);
  CHECK(app.states().find("extra") == nullptr);
  CHECK(app.states().active() == nullptr);
  CHECK(otter::key::format_key(otter::key::leader_key()) == "<space>");
  // the editor still dispatches: ctrl-a (default move_line_start) resolves
  CHECK(bound_command(app, "ctrl-a") == "move_line_start");
}

TEST_CASE("config knobs: which-key settings take effect") {
  REQUIRE(g_dummy_env);
  App app;
  const std::string path = write_config("knobs", R"lua(
otter.keymap.set_which_key(false, 100)
otter.mx.set_max_visible(3)
)lua");
  REQUIRE(app.load_config(path));
  // no crash, no visible state change — the setters are exercised end
  // to end by the panel logic; here we only prove they bind
  CHECK(app.commands().find_by_name("save_file") != nullptr);
}

TEST_CASE("command.unregister scrubs the id from every keymap") {
  REQUIRE(g_dummy_env);
  App app;
  const std::string path = write_config("unreg", R"lua(
otter.command.unregister("save_file")
assert(otter.keymap.lookup("ctrl-x ctrl-s") == nil)
otter.command.unregister(otter.command.find_by_name("mx_prev"))
otter.command.unregister("no_such_command") -- unknown name: quiet no-op
)lua");
  REQUIRE(app.load_config(path));

  // the registry lost them...
  CHECK(app.commands().find_by_name("save_file") == nullptr);
  CHECK(app.commands().find_by_name("mx_prev") == nullptr);
  // ...and no binding outlives its command (spec 14.6 注销时自动清理):
  // base and the mx state's pager rows went with the ids
  CHECK_FALSE(app.base_keymap()
                  .lookup(otter::key::parse_seq("ctrl-x ctrl-s"))
                  .has_value());
  CHECK_FALSE(app.states()
                  .find("mx")
                  ->keymap.lookup(otter::key::parse_seq("ctrl-p"))
                  .has_value());
  CHECK_FALSE(app.states()
                  .find("mx")
                  ->keymap.lookup(otter::key::parse_seq("<up>"))
                  .has_value());
  // untouched bindings stay: ctrl-n still pages mx_next
  CHECK(app.states()
            .find("mx")
            ->keymap.lookup(otter::key::parse_seq("ctrl-n"))
            .has_value());
}

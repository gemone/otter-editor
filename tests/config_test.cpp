// The Lua configuration layer: table flattening, command registration,
// state definition, aliases — and the rollback that keeps the default
// keymap alive when an init.lua is broken.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "app/app.h"
#include "env_helper.h"
#include "key/key.h"
#include "key_helpers.h"
#include "sdl/sdl.h"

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
  const auto id = app.base_keymap().lookup(otter::test::seq_of(seq));
  if (!id)
    return "";
  const auto *cmd = app.commands().get(*id);
  return cmd ? cmd->name : "?";
}

// macOS composes Option chords into text (Option+x emits "≈"): mirror the
// platform so the app's swallow flag eats the right event.
void push_alt_x() {
  otter::sdl::push_raw_key('x', false, false, /*alt=*/true);
  if (otter::sdl::composes_alt())
    otter::sdl::push_text_input("≈");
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

  const auto id = app.base_keymap().lookup(otter::test::seq_of("z"));
  REQUIRE(id.has_value());
  CHECK(app.commands().execute(*id)); // anonymous lua# command ran
  const auto ten = app.commands().find_by_name("bump_ten");
  REQUIRE(ten != nullptr);
  CHECK(app.commands().execute(ten->id));
  const auto unknown = app.commands().execute(otter::command::CommandId(99999));
  CHECK_FALSE(unknown);
  CHECK(unknown.error().code == otter::command::Error_code::unknown_command);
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
  CHECK(paren->keymap.lookup(otter::test::seq_of("h")).has_value());
  const auto *mx = app.states().find("mx");
  REQUIRE(mx != nullptr); // the engine skeleton accepts user keys too
  CHECK(mx->keymap.lookup(otter::test::seq_of("ctrl-z")).has_value());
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

TEST_CASE("rollback survives the active state being removed") {
  REQUIRE(g_dummy_env);
  App app;
  // any active state works; a self-defined one keeps this test free of
  // the plugin file the app tests ship next to their binary
  const std::string setup = write_config("state_setup", R"lua(
otter.state.define("rollback_target", { q = "exit_state" })
otter.state.switch("rollback_target")
)lua");
  REQUIRE(app.load_config(setup));
  REQUIRE(app.states().active_name() == "rollback_target");

  const std::string path = write_config("state_removed", R"lua(
otter.state.remove("rollback_target")
error("intentional failure")
)lua");
  const auto loaded = app.load_config(path);
  CHECK_FALSE(loaded);
  // the removal stands (rollback restores bindings, not deletions), and
  // the registry must be consistent: no active state may dangle
  CHECK(app.states().find("rollback_target") == nullptr);
  CHECK(app.states().active() == nullptr);
}

TEST_CASE("rollback survives an on_exit hook that throws") {
  REQUIRE(g_dummy_env);
  App app;
  const std::string path = write_config("hook_errors", R"lua(
otter.state.define("fragile", {
  on_exit = function() error("exit boom") end,
})
otter.state.switch("fragile")
error("intentional failure")
)lua");
  const auto loaded = app.load_config(path);
  CHECK_FALSE(loaded);
  // the rest of the rollback still ran: the script-added state is gone
  CHECK(app.states().find("fragile") == nullptr);
  CHECK(app.states().active() == nullptr);
}

TEST_CASE("command settings: visible_in_which_key is stored") {
  REQUIRE(g_dummy_env);
  App app;
  const std::string path = write_config("which_key_hidden", R"lua(
otter.command.register("hidden_helper", {
    description = "prefix helper",
    visible_in_which_key = false,
    handler = function() end,
})
otter.command.register("shown_helper", { handler = function() end })
otter.keymap.bind({ ["ctrl-g"] = {
    h = "hidden_helper",
    s = "shown_helper",
} })
)lua");
  REQUIRE(app.load_config(path));

  const auto *hidden = app.commands().find_by_name("hidden_helper");
  REQUIRE(hidden != nullptr);
  CHECK_FALSE(hidden->visible_in_which_key);
  const auto *shown = app.commands().find_by_name("shown_helper");
  REQUIRE(shown != nullptr);
  CHECK(shown->visible_in_which_key);
  // both keys are bound under the shared prefix; the panel filters at draw
  CHECK(app.base_keymap().lookup(otter::test::seq_of("ctrl-g h")).has_value());
  CHECK(app.base_keymap().lookup(otter::test::seq_of("ctrl-g s")).has_value());
}

TEST_CASE("mx filter: an empty table is a real empty result") {
  REQUIRE(g_dummy_env);
  App app;
  const std::string path = write_config("mx_empty", R"lua(
otter.command.register("aaa_first", {
    handler = function() otter.command.unregister("save_file") end,
})
otter.mx.set_filter(function(query, all) return {} end)
)lua");
  REQUIRE(app.load_config(path));

  // With the old all-fallback, Enter would run the first command of the
  // full list ("aaa_first" sorts first) and its side effect would fire.
  push_alt_x();
  otter::sdl::push_text_input("anything");
  otter::sdl::push_key(otter::sdl::Key::enter);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  CHECK(app.commands().find_by_name("save_file") != nullptr);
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
                  .lookup(otter::test::seq_of("ctrl-x ctrl-s"))
                  .has_value());
  CHECK_FALSE(app.states()
                  .find("mx")
                  ->keymap.lookup(otter::test::seq_of("ctrl-p"))
                  .has_value());
  CHECK_FALSE(app.states()
                  .find("mx")
                  ->keymap.lookup(otter::test::seq_of("<up>"))
                  .has_value());
  // untouched bindings stay: ctrl-n still pages mx_next
  CHECK(app.states()
            .find("mx")
            ->keymap.lookup(otter::test::seq_of("ctrl-n"))
            .has_value());
}

TEST_CASE("otter.lsp exposes servers and diagnostics; otter.event.on accepts "
          "handlers") {
  REQUIRE(g_dummy_env);
  App app;
  const std::string path = write_config("lsp", R"lua(
assert(otter.lsp.client_for("a.cpp") == "clangd")
assert(otter.lsp.client_for("a.txt") == nil)
assert(otter.lsp.error_count("a.cpp") == 0)
assert(otter.lsp.warning_count("a.cpp") == 0)
assert(#otter.lsp.diagnostics("a.cpp") == 0)
otter.event.on("on_diagnostics_changed", function(uri, diagnostics)
  -- handler body is never reached without a live server
end)
otter.lsp.register_server("mycpp", {
  language_id = "cpp",
  extensions = {".foo"},
  command = "clangd",
  args = {"--background-index"},
})
assert(otter.lsp.client_for("x.foo") == "mycpp")
assert(otter.lsp.client_for("x.cpp") == "clangd")
)lua");
  REQUIRE(app.load_config(path));
  CHECK(app.lsp().server_for_path("x.foo") == "mycpp");
  CHECK(app.lsp().server_for_path("x.cpp") == "clangd");
  CHECK(app.lsp().server_for_path("x.txt").empty());
}

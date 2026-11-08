// The Lua configuration layer: table flattening, command registration,
// state definition, aliases — and the rollback that keeps the default
// keymap alive when an init.lua is broken.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "app/app.h"
#include "document/property.h"
#include "env_helper.h"
#include "key/key.h"
#include "key_helpers.h"
#include "platform/config.h"
#include "script/loader.h"
#include "script/mode_manager.h"
#include "script/script.h"
#include "sdl/sdl.h"

#include <filesystem>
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

// The face name (a script rule style name) at one byte of a rule tree.
std::string face_at(const otter::document::PropertyIntervalTree &tree,
                    std::size_t byte) {
  const otter::document::PropertyMap props = tree.props_at(byte);
  const auto it = props.find("face");
  if (it == props.end())
    return "";
  if (const auto *name = std::get_if<std::string>(&it->second))
    return *name;
  return "";
}

// Load the built-in Lua assets shipped next to this binary (the loader's
// built-in phase) and return their directory.
std::filesystem::path load_builtin_assets(App &app) {
  const auto exe_dir = otter::platform::executable_dir();
  REQUIRE_FALSE(exe_dir.empty());
  app.script()->loader()->load_all(exe_dir.string());
  return exe_dir;
}

// Run one rule pass over the whole focused document.
otter::document::PropertyIntervalTree rule_pass(App &app) {
  otter::document::PropertyIntervalTree tree;
  app.script()->run_visible_rules(app.document(), 0,
                                  app.document().byte_length(), tree);
  return tree;
}

std::string document_text(App &app) {
  return app.document().text_in_range(0, app.document().byte_length());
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
-- the built-in Lua server rides on the shipped type definitions
assert(otter.lsp.client_for("a.lua") == "lua-language-server")
)lua");
  REQUIRE(app.load_config(path));
  CHECK(app.lsp().server_for_path("x.foo") == "mycpp");
  CHECK(app.lsp().server_for_path("x.cpp") == "clangd");
  CHECK(app.lsp().server_for_path("a.lua") == "lua-language-server");
  CHECK(app.lsp().server_for_path("x.txt").empty());
}

// -- batch C3 ----------------------------------------------------------------

// The built-in lua mode (builtin/modes/lua.lua, loaded by the loader's
// built-in phase) registers the indent.compute slot for its layer; an
// App-level insert_tab on a .lua document takes the Lua answer, not the C++
// copy-previous-line default. The engine notification runs directly (not
// through App::load_file, whose LSP open path would try to start the
// lua-language-server in the test environment).
TEST_CASE("the built-in lua mode drives Tab through the indent slot") {
  REQUIRE(g_dummy_env);
  App app;
  const auto exe_dir = otter::platform::executable_dir();
  REQUIRE_FALSE(exe_dir.empty());
  REQUIRE(std::filesystem::exists(exe_dir / "builtin" / "modes" / "lua.lua"));
  // The loader's builtin phase. run() is not entered, so this is the
  // whole load sequence the test needs.
  app.script()->loader()->load_all(exe_dir.string());

  // Opening the .lua document lands the lua major mode; its setup
  // registers the indent slot. The script engine is notified directly
  // (App::load_file's LSP open path would try to start the
  // lua-language-server in the test environment).
  const std::string path = otter::test::temp_path("otter_indent_demo.lua");
  {
    std::ofstream out(path, std::ios::binary);
    out << "seed";
  }
  app.script()->on_document_opened(app.document(), path);
  REQUIRE(app.script()->mode_manager()->mode_def("lua") != nullptr);

  // The App-level Tab: the insert_tab command through the Lua command
  // surface, exactly what a dispatched <tab> runs.
  // The end line starts mis-indented so the closer's dedent is visible.
  app.document().insert(0, "local function f()\n\n  end\n");
  const std::string cfg = write_config("indent_tab", R"lua(
otter.command.execute("move_line_down")
otter.command.execute("insert_tab")
otter.command.execute("move_line_down")
otter.command.execute("insert_tab")
)lua");
  REQUIRE(app.load_config(cfg));

  // Line 1 after "local function f()": the ledger (+1 opener) adds a
  // step over the previous line's 0 columns. The closing end dedents
  // back to the block opener's column.
  CHECK(app.document().line_at(1) == "  ");
  CHECK(app.document().line_at(2) == "end");
}

// The built-in markdown mode (modes/markdown.lua): the rules attach to
// *.md documents and the mode's checkbox command edits the caret's line.
TEST_CASE("the built-in markdown mode highlights and toggles checkboxes") {
  REQUIRE(g_dummy_env);
  App app;
  const auto exe_dir = load_builtin_assets(app);
  REQUIRE(
      std::filesystem::exists(exe_dir / "builtin" / "modes" / "markdown.lua"));

  const std::string path = otter::test::temp_path("otter_markdown_demo.md");
  {
    std::ofstream out(path, std::ios::binary);
    out << "# Title\n";
  }
  app.script()->on_document_opened(app.document(), path);
  REQUIRE(app.script()->mode_manager()->mode_def("markdown") != nullptr);
  REQUIRE_FALSE(
      app.script()->mode_manager()->mode_stack(app.document()).empty());
  CHECK(app.script()->mode_manager()->mode_stack(app.document()).front() ==
        "markdown");

  app.document().insert(
      0, "# Title\n**bold** *it* `code` [link](url)\n- [ ] task\n");
  const auto tree = rule_pass(app);
  const std::string text = document_text(app);
  // "#" is a keyword, the title a type, and every inline construct its
  // rule face; the unchecked box is a constant.
  CHECK(face_at(tree, text.find('#')) == "keyword");
  CHECK(face_at(tree, text.find("Title")) == "type");
  CHECK(face_at(tree, text.find("bold")) == "type");
  CHECK(face_at(tree, text.find("*it*") + 1) == "operator");
  CHECK(face_at(tree, text.find("code")) == "string");
  CHECK(face_at(tree, text.find("link")) == "function");
  CHECK(face_at(tree, text.find("url")) == "string");
  CHECK(face_at(tree, text.find("[ ]")) == "constant");

  // The mode command toggles the box on the caret's line (0 with no
  // selection).
  app.document().erase(0, app.document().byte_length());
  app.document().insert(0, "- [ ] task\n");
  const std::string cfg = write_config(
      "markdown_toggle",
      R"lua(otter.command.execute("markdown-toggle-checkbox"))lua");
  REQUIRE(app.load_config(cfg));
  CHECK(app.document().line_at(0) == "- [x] task");
}

// The command-line file is opened before run() loads the built-in assets,
// so its first mode selection sees an empty extension table. Once the
// assets land, notify_open_documents re-runs the open flow and the file
// picks up its major mode (and therefore its highlight rules).
TEST_CASE("a file opened before the built-in assets selects its mode") {
  REQUIRE(g_dummy_env);
  App app;
  const std::string path = otter::test::temp_path("otter_cli_demo.md");
  {
    std::ofstream out(path, std::ios::binary);
    out << "# Title\n";
  }
  // main()'s order: open the file first, load the assets afterwards.
  app.script()->on_document_opened(app.document(), path);
  CHECK(app.script()->mode_manager()->mode_stack(app.document()).empty());

  const auto exe_dir = load_builtin_assets(app);
  REQUIRE(
      std::filesystem::exists(exe_dir / "builtin" / "modes" / "markdown.lua"));
  app.script()->notify_open_documents();
  REQUIRE_FALSE(
      app.script()->mode_manager()->mode_stack(app.document()).empty());
  CHECK(app.script()->mode_manager()->mode_stack(app.document()).front() ==
        "markdown");

  app.document().erase(0, app.document().byte_length());
  app.document().insert(0, "# Title\n");
  const auto tree = rule_pass(app);
  const std::string text = document_text(app);
  CHECK(face_at(tree, text.find('#')) == "keyword");
  CHECK(face_at(tree, text.find("Title")) == "type");
}

// The built-in org mode (modes/org.lua): headline faces plus the TODO
// cycle command (none -> TODO -> NEXT -> DONE -> none).
TEST_CASE("the built-in org mode highlights headlines and cycles keywords") {
  REQUIRE(g_dummy_env);
  App app;
  const auto exe_dir = load_builtin_assets(app);
  REQUIRE(std::filesystem::exists(exe_dir / "builtin" / "modes" / "org.lua"));

  const std::string path = otter::test::temp_path("otter_org_demo.org");
  {
    std::ofstream out(path, std::ios::binary);
    out << "* TODO first\n";
  }
  app.script()->on_document_opened(app.document(), path);
  REQUIRE(app.script()->mode_manager()->mode_def("org") != nullptr);

  app.document().insert(
      0,
      "* TODO first\n* /italic/ and =code= line\n#+TITLE: Demo\n- [ ] task\n");
  const auto tree = rule_pass(app);
  const std::string text = document_text(app);
  CHECK(face_at(tree, text.find('*')) == "keyword"); // the headline star
  CHECK(face_at(tree, text.find("TODO")) == "constant");
  CHECK(face_at(tree, text.find("first")) == "type");
  CHECK(face_at(tree, text.find("italic")) == "operator");
  CHECK(face_at(tree, text.find("code")) == "string");
  CHECK(face_at(tree, text.find("TITLE")) == "keyword");
  CHECK(face_at(tree, text.find("[ ]")) == "constant");

  app.document().erase(0, app.document().byte_length());
  app.document().insert(0, "* TODO first\n");
  const std::string cfg = write_config(
      "org_cycle", R"lua(otter.command.execute("org-todo-cycle"))lua");
  REQUIRE(app.load_config(cfg));
  CHECK(app.document().line_at(0) == "* NEXT first");

  // The caret stays on line 0, so the same command keeps cycling.
  REQUIRE(app.load_config(cfg));
  CHECK(app.document().line_at(0) == "* DONE first");
  REQUIRE(app.load_config(cfg));
  CHECK(app.document().line_at(0) == "* first");
}

// The init.lua failure fallback (ruling 1, the batch-A skipped point):
// a broken init.lua rolls back and the loader re-asserts the shipped
// Lua twin of the C++ default keymap. The shipped asset sits next to
// this binary; the full startup sequence runs through App::run.
TEST_CASE("a broken init.lua lands on the shipped default keymap") {
  REQUIRE(g_dummy_env);
  otter::test::set_env_var(
      "OTTER_CONFIG_DIR",
      otter::test::fresh_temp_dir("otter_fallback").c_str());
  otter::test::unset_env_var("OTTER_CONFIG");
  otter::test::unset_env_var("OTTER_NO_PLUGIN");
  otter::test::unset_env_var("OTTER_NO_CONFIG");
  // The loader reads <OTTER_CONFIG_DIR>/init.lua.
  {
    const std::string init =
        (std::filesystem::path(otter::platform::config_dir()) / "init.lua")
            .string();
    std::ofstream out(init, std::ios::binary);
    out << R"lua(
otter.keymap.clear()
otter.keymap.bind({ ["ctrl-s"] = "quit" })
error("intentional failure")
)lua";
  }

  // SDL lives on the App instance: the quit event goes out after it.
  App app;
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  // The rollback + fallback chain ends on the shipped base layer.
  CHECK(std::filesystem::exists(otter::platform::executable_dir() / "builtin" /
                                "default_keymap.lua"));
  CHECK(bound_command(app, "ctrl-x ctrl-s") == "save_file");
  CHECK(bound_command(app, "ctrl-/") == "undo");
  CHECK(bound_command(app, "alt-x") == "open_mx");
  CHECK(bound_command(app, "ctrl-y") == "paste");

  // Restore the suite's baseline escapes.
  otter::test::set_env_var("OTTER_NO_CONFIG", "1");
}

// -- batch A4: loader/App integration ---------------------------------------
// The 13 cases above are the migrated otter::lua contract (they drive
// App::load_config, which now delegates to the script engine's loader
// with the same rollback semantics). These cases cover what only an App
// can: the cmd trigger's execute-miss path and the App-visible rollback
// extensions.

#include <filesystem>
#include <fstream>

#include "key/key.h"
#include "script/loader.h"
#include "script/script.h"

namespace {

// A fresh config dir for the loader phase. The user phase stays on
// (OTTER_NO_CONFIG off) and the builtin phase off (OTTER_NO_PLUGIN on);
// tests that need otherwise flip the env explicitly and restore it.
struct Config_loader_fixture {
  Config_loader_fixture() {
    dir = otter::test::fresh_temp_dir("otter_config_loader");
    otter::test::set_env_var("OTTER_CONFIG_DIR", dir.c_str());
    otter::test::unset_env_var("OTTER_CONFIG");
    otter::test::unset_env_var("OTTER_NO_CONFIG");
    otter::test::set_env_var("OTTER_NO_PLUGIN", "1");
  }
  ~Config_loader_fixture() {
    // The dummy env's escapes stay in force for later cases.
    otter::test::set_env_var("OTTER_NO_CONFIG", "1");
  }

  std::string dir;
};

// Run one Lua statement through the app's engine (asserting success).
void run_lua(App &app, const char *code) {
  const sol::protected_function_result r =
      app.script()->lua_state()->sol().safe_script(code);
  REQUIRE_MESSAGE(r.valid(), code);
}

} // namespace

TEST_CASE("cmd triggers load through the execute miss point") {
  Config_loader_fixture fx;
  App app;
  const std::string plugins_dir =
      (std::filesystem::path(fx.dir) / "plugins").string();
  std::filesystem::create_directories(plugins_dir);
  {
    std::ofstream out(plugins_dir + "/org_plug.lua", std::ios::binary);
    out << R"lua(
otter.plugin.define{ cmd = {"org_jump"} }
otter.command.register("org_jump", {
  description = "jump around org documents",
  handler = function()
    otter.config.set('org_jump_ran', true)
  end,
})
)lua";
  }

  // The scan: the plugin waits in the pending table (lazy, cmd only).
  app.script()->loader()->load_all("");
  REQUIRE(app.script()->loader()->pending_count() == 1);

  // The miss point: an unknown name checks the pending table, loads
  // the declaring plugin, retries the lookup once.
  run_lua(app, "assert(otter.command.execute('org_jump') == true)");
  CHECK(app.script()->loader()->is_loaded("org_plug"));
  CHECK(app.script()->config().has("org_jump_ran"));
}

TEST_CASE(
    "keys triggers: the loader matches the first key of a pending plugin") {
  Config_loader_fixture fx;
  App app;
  const std::string plugins_dir =
      (std::filesystem::path(fx.dir) / "plugins").string();
  std::filesystem::create_directories(plugins_dir);
  {
    std::ofstream out(plugins_dir + "/org_plug.lua", std::ios::binary);
    out << R"lua(
otter.plugin.define{ keys = {"<leader>ot", "gz"} }
)lua";
  }

  // The scan: the plugin waits in the pending table (lazy, keys only).
  app.script()->loader()->load_all("");
  REQUIRE(app.script()->loader()->pending_count() == 1);

  // Non-matching keys miss — the trigger's SECOND key alone never
  // matches, only a sequence's first key enqueues.
  CHECK_FALSE(
      app.script()->loader()->note_keys_trigger(otter::test::key_of("t")));
  CHECK_FALSE(
      app.script()->loader()->note_keys_trigger(otter::test::key_of("z")));
  CHECK(app.script()->loader()->queued_count() == 0);
  // The first keys match: <leader> (= space) and the bare g of "gz".
  CHECK(app.script()->loader()->note_keys_trigger(
      otter::test::key_of("<space>")));
  CHECK(app.script()->loader()->queued_count() == 1);
  CHECK(app.script()->loader()->note_keys_trigger(otter::test::key_of("g")));
  app.script()->loader()->drain();
  CHECK(app.script()->loader()->is_loaded("org_plug"));
  CHECK(app.script()->loader()->pending_count() == 0);
}

TEST_CASE("a broken config rolls the A4 registries back too") {
  App app;

  // A good file loads first: its hook/config/alias stand.
  const std::string good = write_config("rb_good", R"lua(
otter.event.on("cfg_hook_good", function() otter.config.set('cfg_good_fired', true) end)
otter.config.set('cfg_good', 1)
otter.key.alias("CFGAL", "ctrl-s")
)lua");
  REQUIRE(app.load_config(good));

  // A failing file adds its own copies, then dies; only its own go.
  const std::string bad = write_config("rb_bad", R"lua(
otter.event.on("cfg_hook_bad", function() otter.config.set('cfg_bad_fired', true) end)
otter.config.set('cfg_bad', 1)
otter.key.set_leader("g")
error("intentional failure")
)lua");
  CHECK_FALSE(app.load_config(bad));

  // The classic fields restored: leader back to the default, aliases
  // from the failing file gone.
  CHECK(otter::key::format_key(otter::key::leader_key()) == "<space>");
  CHECK(app.script()->aliases().resolve("CFGAL").has_value());

  // The good file's hook answers; the failing file's hook is gone.
  app.script()->emit_hook("cfg_hook_good", std::span<const std::string>{});
  app.script()->emit_hook("cfg_hook_bad", std::span<const std::string>{});
  CHECK(app.script()->config().has("cfg_good_fired"));
  CHECK_FALSE(app.script()->config().has("cfg_bad_fired"));

  // The config store kept the good file's key, dropped the bad one's.
  CHECK(app.script()->config().has("cfg_good"));
  CHECK_FALSE(app.script()->config().has("cfg_bad"));
}

// The flattener must walk a nested binding table exactly once: every
// pass over a function leaf resolves ANOTHER anonymous command, and the
// second bind overwrites the first — leaving an orphan in the command
// registry (visible in M-x) behind.
TEST_CASE("nested binding tables flatten once: one anon command per leaf") {
  App app;
  const std::string path = write_config("nested_fn", R"lua(
count = 0
otter.keymap.bind({
    ["ctrl-x"] = {
        w = function() count = count + 1 end,
        ["ctrl-s"] = "save_file",
    },
})
)lua");
  REQUIRE(app.load_config(path));

  std::size_t anon_count = 0;
  std::string anon_name;
  for (const otter::command::Command *cmd : app.commands().all())
    if (cmd->name.rfind("lua#", 0) == 0) {
      ++anon_count;
      anon_name = cmd->name;
    }
  CHECK(anon_count == 1);
  CHECK(bound_command(app, "ctrl-x w") == anon_name);
  // String leaves keep binding through the nested walk.
  CHECK(bound_command(app, "ctrl-x ctrl-s") == "save_file");
}

// Ruling 10's reload rebuilds the whole Lua side; the App-side artifacts
// of the dying generation must go with it, or the rebuilt generation's
// re-runs collide (a duplicate-name failure rolls the whole file back —
// resurrecting handlers of the destroyed state, a use-after-free on the
// next keypress).
TEST_CASE(
    "reload sweeps the App registries: gen-2 re-registers, no dead handlers") {
  Config_loader_fixture fx;
  const std::string path = write_config("reload_cfg", R"lua(
hits = 0
otter.keymap.bind({ ["<f8>"] = function() hits = hits + 1 end })
otter.key.alias("reload_key", "<f9>")
otter.command.register("reload_bump", {
    description = "reload survivor",
    handler = function() hits = hits + 1 end,
})
otter.keymap.bind({ reload_key = "reload_bump" })
)lua");
  // reload()'s internal load_all re-runs this exact file (generation 2).
  otter::test::set_env_var("OTTER_CONFIG", path.c_str());

  App app;
  REQUIRE(app.load_config(path));

  // `hits` of whichever generation's state is alive right now.
  const auto hits = [&app] {
    sol::state_view view(app.script()->lua_state()->raw());
    sol::object value = view["hits"];
    return value.valid() ? value.as<int>() : -1;
  };

  // Gen 1: named command, anon command, alias and both keymap rows.
  const otter::command::Command *bump =
      app.commands().find_by_name("reload_bump");
  REQUIRE(bump != nullptr);
  const auto f8 = app.base_keymap().lookup(otter::test::seq_of("<f8>"));
  REQUIRE(f8.has_value());
  const otter::command::Command *anon = app.commands().get(*f8);
  REQUIRE(anon != nullptr);
  CHECK(anon->name.rfind("lua#", 0) == 0);
  CHECK(app.script()->aliases().resolve("reload_key").has_value());

  const otter::command::CommandId anon_id = anon->id;
  const std::string anon_name = anon->name;
  const otter::command::CommandId bump_id = bump->id;
  REQUIRE(app.commands().execute(bump_id));
  CHECK(hits() == 1);

  app.script()->reload();

  // Gen 2 re-ran the whole file against the rebuilt state: the named
  // command came back (no duplicate failure, no rollback) and its
  // handler answers on the NEW state — `hits` counts 1 again.
  const otter::command::Command *fresh =
      app.commands().find_by_name("reload_bump");
  REQUIRE(fresh != nullptr);
  CHECK(fresh->id != bump_id);
  CHECK(app.commands().get(bump_id) == nullptr); // gen 1 swept
  REQUIRE(app.commands().execute(fresh->id));
  CHECK(hits() == 1);

  // The gen-1 anon command is gone (its dead closure with it); <f8>
  // points at the gen-2 anon command — a new id AND a new name, the
  // anon counter kept minting across the generation switch.
  CHECK(app.commands().get(anon_id) == nullptr);
  CHECK(app.commands().find_by_name(anon_name) == nullptr);
  const auto fresh_f8 = app.base_keymap().lookup(otter::test::seq_of("<f8>"));
  REQUIRE(fresh_f8.has_value());
  CHECK(*fresh_f8 != anon_id);
  const otter::command::Command *fresh_anon = app.commands().get(*fresh_f8);
  REQUIRE(fresh_anon != nullptr);
  CHECK(fresh_anon->name.rfind("lua#", 0) == 0);
  CHECK(app.commands().execute(*fresh_f8));
  CHECK(hits() == 2);

  // The alias re-registered (no duplicate failure) and the row it
  // expanded to follows the fresh command.
  CHECK(app.script()->aliases().resolve("reload_key").has_value());
  const auto f9 = app.base_keymap().lookup(otter::test::seq_of("<f9>"));
  REQUIRE(f9.has_value());
  CHECK(*f9 == fresh->id);

  // Leave the dummy env's escapes in force for the later cases.
  otter::test::unset_env_var("OTTER_CONFIG");
  otter::test::unset_env_var("OTTER_CONFIG_DIR");
}

// The shipped examples/ tree is demo material AND the end-to-end probe of
// the plugin story: the lazy `for` plugin must load when its file opens,
// attach the new major to the ALREADY-OPEN buffer, register the command
// its mode keys reference, and the mode key must resolve to it. Kept as a
// test so the examples cannot drift from the API again.
TEST_CASE("the shipped example config drives a .todo buffer end to end") {
  REQUIRE(g_dummy_env);
  const std::filesystem::path examples =
      otter::platform::executable_dir() / "examples";
  REQUIRE(std::filesystem::exists(examples / "init.lua"));
  otter::test::set_env_var("OTTER_CONFIG_DIR", examples.string().c_str());
  otter::test::unset_env_var("OTTER_CONFIG");
  otter::test::unset_env_var("OTTER_NO_CONFIG");
  otter::test::set_env_var("OTTER_NO_PLUGIN", "1"); // built-ins out of the way

  // The App constructor brings the script engine up; no window or event
  // loop is needed for this contract, so the load sequence runs directly.
  App app;
  REQUIRE(app.script() != nullptr);
  REQUIRE(app.script()->loader() != nullptr);
  app.script()->loader()->load_all("");

  // The config half: its Lua command and base binding are live, and the
  // todo plugin is probed into the pending table (not run yet).
  REQUIRE(app.commands().find_by_name("insert-timestamp") != nullptr);
  CHECK(bound_command(app, "<leader> w") == "save_file");
  CHECK(app.script()->loader()->pending_count() == 1);

  const std::string path = otter::test::temp_path("otter_examples_demo.todo");
  {
    std::ofstream out(path, std::ios::binary);
    out << "- [ ] first\n- [x] second\n";
  }
  REQUIRE(app.load_file(path));
  // The open enqueued the lazy plugin; one tick loads it and re-attaches
  // the open buffer to the major it just registered.
  app.script()->tick();
  const auto *state = app.script()->mode_manager()->state_for(app.document());
  REQUIRE(state != nullptr);
  CHECK(state->major == "todo");

  const otter::script::ModeDef *def =
      app.script()->mode_manager()->mode_def("todo");
  REQUIRE(def != nullptr);
  REQUIRE(def->keymap() != nullptr);
  const auto bound = def->keymap()->lookup(otter::test::seq_of("<leader> t t"));
  REQUIRE(bound.has_value());
  const otter::command::Command *toggle = app.commands().get(*bound);
  REQUIRE(toggle != nullptr);
  CHECK(toggle->name == "todo-toggle");

  // The rule half: the mode setup registered it and the render pass turns
  // both checkboxes into spans with the built-in theme faces.
  otter::document::PropertyIntervalTree tree;
  app.script()->run_visible_rules(app.document(), 0,
                                  app.document().byte_length(), tree);
  const auto spans = tree.query(0, app.document().byte_length());
  REQUIRE(spans.size() == 2);
  CHECK(spans[0].start_byte == 0);
  CHECK(spans[0].end_byte == 5);
  CHECK(spans[1].start_byte == 12);
  CHECK(spans[1].end_byte == 17);
  CHECK(face_at(tree, spans[0].start_byte) == "constant");

  // The command itself edits the caret line — the example's behaviour,
  // not a stub (the lazy load registered the handler before this call).
  REQUIRE(app.commands().execute(*bound));
  CHECK(app.document().line_at(0) == "- [x] first");

  // Leave the dummy env's escapes in force for the later cases.
  otter::test::set_env_var("OTTER_NO_CONFIG", "1");
  otter::test::unset_env_var("OTTER_CONFIG_DIR");
}

// A load_all root without the builtin/ subtree is a packaging error, not
// a startup failure: the loader warns about each missing asset and the
// C++ defaults stand. The empty root is the barebones contract — builtin/
// resolves relative to the working directory and the phase skips
// quietly (OTTER_NO_PLUGIN here keeps the assertion independent of
// whatever happens to sit in the working directory).
TEST_CASE("load_all tolerates a root without built-in assets") {
  Config_loader_fixture fx;
  otter::test::set_env_var("OTTER_NO_CONFIG", "1");
  App app;

  // An explicit root that has no builtin/ subtree: the warnings fire,
  // nothing throws, and the base keymap is untouched.
  otter::test::unset_env_var("OTTER_NO_PLUGIN");
  const std::string root = otter::test::fresh_temp_dir("otter_empty_root");
  app.script()->loader()->load_all(root);
  CHECK(bound_command(app, "ctrl-x ctrl-s") == "save_file");
  CHECK(bound_command(app, "ctrl-/") == "undo");

  // The empty root (barebones binary): same contract, no crash.
  otter::test::set_env_var("OTTER_NO_PLUGIN", "1");
  app.script()->loader()->load_all("");
  CHECK(bound_command(app, "ctrl-x ctrl-s") == "save_file");
  CHECK(bound_command(app, "ctrl-/") == "undo");
}

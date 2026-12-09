// The Lua configuration layer: table flattening, command registration,
// state definition, aliases — and the rollback that keeps the default
// keymap alive when an init.lua is broken.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "app/app.h"
#include "app_helper.h"
#include "document/property.h"
#include "env_helper.h"
#include "key/key.h"
#include "key_helpers.h"
#include "platform/config.h"
#include "script/loader.h"
#include "script/mode_manager.h"
#include "script/script.h"
#include "sdl/sdl.h"
#include "ui/editor_view.h"
#include "ui/file_tree_view.h"
#include "ui/output_view.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <thread>

using otter::app::App;
using otter::test::push_alt_x;

namespace {

const bool g_dummy_env = [] {
  otter::test::set_env_var("SDL_VIDEODRIVER", "dummy");
  otter::test::set_env_var("SDL_AUDIODRIVER", "dummy");
  otter::test::set_env_var("OTTER_NO_CONFIG", "1");
  // No git lanes or discovery processes: these cases construct Apps to test
  // config, not repository state.
  otter::test::set_env_var("OTTER_NO_GIT", "1");
  // The session knob stays ON (two cases assert the session file), but its
  // writes land in a private config dir: this suite used to restore and
  // save the DEVELOPER's real workspace session, which is how a test
  // fixture tab showed up on the next real launch.
  otter::test::set_env_var("OTTER_CONFIG_DIR",
      otter::test::fresh_temp_dir("otter_config_test_config").c_str());
  // These cases assume a full-width editor and assert the sidebar starts
  // hidden/focusable-on-demand (otter.panel.visible("files") == false). Each
  // case calls otter::test::hide_files_panel right after constructing the App;
  // production no longer has an env escape for the sidebar default.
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
  otter::test::hide_files_panel(app);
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
  otter::test::hide_files_panel(app);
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
  otter::test::hide_files_panel(app);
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
  otter::test::hide_files_panel(app);
  const std::string path = write_config("states", R"lua(
otter.state.define("paren", {
    display_name = "PAREN",
    text_input = "swallow",
    h = "move_char_left",
    ["<esc>"] = "exit_state",
})
assert(#otter.state.list() >= 2) -- the engine mx skeleton + paren
otter.state.keys("mx", { ["ctrl-z"] = "panel_cancel" })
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
  otter::test::hide_files_panel(app);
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
  otter::test::hide_files_panel(app);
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
  otter::test::hide_files_panel(app);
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
  otter::test::hide_files_panel(app);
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
  otter::test::hide_files_panel(app);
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
  otter::test::hide_files_panel(app);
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
  otter::test::hide_files_panel(app);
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
  otter::test::hide_files_panel(app);
  // Production arms the mx rows from builtin/default_keys.lua; this test
  // runs without the builtin load, so bind the rows it asserts against.
  auto *mx = app.states().find("mx");
  REQUIRE(mx != nullptr);
  const auto *panel_next = app.commands().find_by_name("panel_next");
  const auto *panel_prev = app.commands().find_by_name("panel_prev");
  REQUIRE(panel_next != nullptr);
  REQUIRE(panel_prev != nullptr);
  REQUIRE(app.states().find("mx") != nullptr);
  REQUIRE(mx->keymap.bind(otter::test::seq_of("ctrl-n"), panel_next->id)
              .has_value());
  REQUIRE(mx->keymap.bind(otter::test::seq_of("ctrl-p"), panel_prev->id)
              .has_value());
  REQUIRE(
      mx->keymap.bind(otter::test::seq_of("<up>"), panel_prev->id).has_value());

  const std::string path = write_config("unreg", R"lua(
otter.command.unregister("save_file")
assert(otter.keymap.lookup("ctrl-x ctrl-s") == nil)
otter.command.unregister(otter.command.find_by_name("panel_prev"))
otter.command.unregister("no_such_command") -- unknown name: quiet no-op
)lua");
  REQUIRE(app.load_config(path));

  // the registry lost them...
  CHECK(app.commands().find_by_name("save_file") == nullptr);
  CHECK(app.commands().find_by_name("panel_prev") == nullptr);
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
  otter::test::hide_files_panel(app);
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
  otter::test::hide_files_panel(app);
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
  otter::test::hide_files_panel(app);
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
  otter::test::hide_files_panel(app);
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
  otter::test::hide_files_panel(app);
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
  otter::test::hide_files_panel(app);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  // The rollback + fallback chain ends on the shipped base layer.
  CHECK(std::filesystem::exists(otter::platform::executable_dir() / "builtin" /
                                "default_keymap.lua"));
  CHECK(bound_command(app, "ctrl-x ctrl-s") == "save_file");
  CHECK(bound_command(app, "ctrl-/") == "undo");
  CHECK(bound_command(app, "alt-x") == "open_mx");
  CHECK(bound_command(app, "ctrl-y") == "paste");
  // The Lua mirror carries the same output toggle chord as the C++ base.
  CHECK(bound_command(app, "ctrl-shift-o") == "toggle_output_panel");
  // ... and the same tab, panel-focus and scrollbar-gesture rows (the
  // mirror drifted from the C++ base once these were added there only).
  CHECK(bound_command(app, "ctrl-<tab>") == "tab_next");
  CHECK(bound_command(app, "ctrl-9") == "tab_last");
  CHECK(bound_command(app, "ctrl-t") == "tab_new");
  CHECK(bound_command(app, "ctrl-shift-t") == "tab_reopen");
  CHECK(bound_command(app, "ctrl-x k") == "tab_close");
  CHECK(bound_command(app, "<f6>") == "focus_next_panel");
  CHECK(bound_command(app, "<scrollbar-drag>") == "scrollbar_drag");
  // The vim g-chords ride the normal state: gd definition, grr references
  // (gr itself is a pure prefix now), gR the contextual replace (LSP
  // rename when the server supports it, the search flow otherwise).
  const auto state_cmd = [&app](const char *seq) -> std::string {
    const auto *st = app.states().find("normal");
    if (st == nullptr)
      return {};
    const auto id = st->keymap.lookup(otter::test::seq_of(seq));
    if (!id)
      return {};
    const auto *cmd = app.commands().get(*id);
    return cmd ? cmd->name : std::string{};
  };
  CHECK(state_cmd("g d") == "lsp_goto_definition");
  CHECK(state_cmd("g r r") == "lsp_find_references");
  CHECK(state_cmd("g R") == "replace_smart");
  CHECK(state_cmd("g r") == ""); // a pure prefix: no leaf command
  // The references band's own rows (grr's list navigation).
  const auto refs_state_cmd = [&app](const char *seq) -> std::string {
    const auto *st = app.states().find("references");
    if (st == nullptr)
      return {};
    const auto id = st->keymap.lookup(otter::test::seq_of(seq));
    if (!id)
      return {};
    const auto *cmd = app.commands().get(*id);
    return cmd ? cmd->name : std::string{};
  };
  CHECK(refs_state_cmd("<down>") == "references_next");
  CHECK(refs_state_cmd("<ret>") == "references_accept");
  CHECK(refs_state_cmd("<esc>") == "references_cancel");
  CHECK(refs_state_cmd("<mouse-left>") == "references_click");
  CHECK(refs_state_cmd("<mouse-double>") == "references_accept");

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
  otter::test::hide_files_panel(app);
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
  otter::test::hide_files_panel(app);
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
  otter::test::hide_files_panel(app);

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
  otter::test::hide_files_panel(app);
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
  otter::test::hide_files_panel(app);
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
  otter::test::hide_files_panel(app);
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
  otter::test::hide_files_panel(app);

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

// -- asset-ownership B: the plugin manifest and the two-root scan ----------
// The manifest is optional (a bare <name>/init.lua keeps working); an
// invalid one skips only its plugin, pre-probe, with one warning. The
// built-in root (<resource_root>/plugins) probes before the user's;
// OTTER_RESOURCE_DIR moves the built-in root. Cases that exercise the
// built-in root flip OTTER_NO_PLUGIN off and restore the fixture
// default afterward; OTTER_RESOURCE_DIR is set/unset symmetrically.

TEST_CASE("a bare plugin directory (no manifest) loads its init.lua") {
  Config_loader_fixture fx;
  App app;
  otter::test::hide_files_panel(app);
  const std::string dir =
      (std::filesystem::path(fx.dir) / "plugins" / "dropin").string();
  std::filesystem::create_directories(dir);
  {
    std::ofstream out(dir + "/init.lua", std::ios::binary);
    out << "otter.config.set('dropin_v1', true)\n";
  }

  app.script()->loader()->load_all("");
  CHECK(app.script()->loader()->is_loaded("dropin"));
  CHECK(app.script()->config().has("dropin_v1"));
}

TEST_CASE("a manifest entry override loads <dir>/<entry>") {
  Config_loader_fixture fx;
  App app;
  otter::test::hide_files_panel(app);
  const std::string dir =
      (std::filesystem::path(fx.dir) / "plugins" / "entry_demo").string();
  std::filesystem::create_directories(dir);
  {
    std::ofstream out(dir + "/manifest.json", std::ios::binary);
    out << R"json({"name": "entry_demo", "version": "1.0",
                    "description": "entry override demo", "entry": "main.lua"})json";
  }
  {
    std::ofstream out(dir + "/main.lua", std::ios::binary);
    out << "otter.config.set('entry_v1', true)\n";
  }

  app.script()->loader()->load_all("");
  CHECK(app.script()->loader()->is_loaded("entry_demo"));
  CHECK(app.script()->config().has("entry_v1"));
}

TEST_CASE("invalid manifests skip only their plugin; a sibling still loads") {
  Config_loader_fixture fx;
  App app;
  otter::test::hide_files_panel(app);
  const std::string plugins =
      (std::filesystem::path(fx.dir) / "plugins").string();

  // Five plugin directories: four invalid manifests + one valid sibling.
  // Each invalid one also ships an init.lua (its marker key proves the
  // file never ran — the skip happened before any probe).
  const auto make_plugin = [&](const char *name, const char *manifest) {
    const std::string dir = plugins + "/" + name;
    std::filesystem::create_directories(dir);
    {
      std::ofstream out(dir + "/manifest.json", std::ios::binary);
      out << manifest;
    }
    {
      std::ofstream out(dir + "/init.lua", std::ios::binary);
      out << "otter.config.set('" + std::string(name) + "_ran', true)\n";
    }
  };

  make_plugin("bad_json", "{oops");
  make_plugin("wrong_type", "{\"name\": 42}");
  make_plugin("name_mismatch", R"json({"name": "elsewhere"})json");
  make_plugin("escape",
              R"json({"name": "escape", "entry": "../../payload.lua"})json");
  make_plugin("good", R"json({"name": "good", "version": "2.1"})json");
  // An invalid manifest with NO loadable entry (init.lua removed): inert
  // either way, but the scan must still warn and skip it cleanly.
  make_plugin("inert_bad", "{\"name\": 42}");
  std::filesystem::remove(plugins + "/inert_bad/init.lua");
  // The escape target really exists: only the entry validation stops it.
  {
    std::ofstream out((std::filesystem::path(fx.dir) / "payload.lua").string(),
                      std::ios::binary);
    out << "otter.config.set('payload_ran', true)\n";
  }

  app.script()->loader()->load_all("");
  // The sibling (valid manifest, default entry) loads normally.
  CHECK(app.script()->loader()->is_loaded("good"));
  CHECK(app.script()->config().has("good_ran"));
  // The four invalid ones never load and their init.lua never ran.
  CHECK_FALSE(app.script()->loader()->is_loaded("bad_json"));
  CHECK_FALSE(app.script()->loader()->is_loaded("wrong_type"));
  CHECK_FALSE(app.script()->loader()->is_loaded("name_mismatch"));
  CHECK_FALSE(app.script()->loader()->is_loaded("escape"));
  CHECK_FALSE(app.script()->loader()->is_loaded("inert_bad"));
  CHECK_FALSE(app.script()->config().has("bad_json_ran"));
  CHECK_FALSE(app.script()->config().has("wrong_type_ran"));
  CHECK_FALSE(app.script()->config().has("name_mismatch_ran"));
  CHECK_FALSE(app.script()->config().has("escape_ran"));
  // The escape target never executed.
  CHECK_FALSE(app.script()->config().has("payload_ran"));
}

TEST_CASE("OTTER_RESOURCE_DIR moves the built-in plugins root") {
  Config_loader_fixture fx;
  App app;
  otter::test::hide_files_panel(app);
  otter::test::unset_env_var("OTTER_NO_PLUGIN");
  otter::test::unset_env_var("OTTER_RESOURCE_DIR");

  // Set: a fresh resource root's plugins/ is the built-in scan root.
  const std::string res = otter::test::fresh_temp_dir("otter_resource_root");
  const std::string from_res = res + "/plugins/from_res";
  std::filesystem::create_directories(from_res);
  {
    std::ofstream out(from_res + "/init.lua", std::ios::binary);
    out << "otter.config.set('resource_ran', true)\n";
  }
  otter::test::set_env_var("OTTER_RESOURCE_DIR", res.c_str());
  app.script()->loader()->load_all("");
  CHECK(app.script()->loader()->is_loaded("from_res"));
  CHECK(app.script()->config().has("resource_ran"));

  // Unset: the fallback is builtin_dir_ — load_all's argument.
  const std::string fallback =
      (std::filesystem::path(fx.dir) / "fallback_root").string();
  const std::string from_fallback = fallback + "/plugins/from_res";
  std::filesystem::create_directories(from_fallback);
  {
    std::ofstream out(from_fallback + "/init.lua", std::ios::binary);
    out << "otter.config.set('fallback_ran', true)\n";
  }
  otter::test::unset_env_var("OTTER_RESOURCE_DIR");
  app.script()->loader()->load_all(fallback);
  CHECK(app.script()->loader()->is_loaded("from_res"));
  CHECK(app.script()->config().has("fallback_ran"));

  // Restore the fixture default so later cases stay quiet.
  otter::test::set_env_var("OTTER_NO_PLUGIN", "1");
  otter::test::unset_env_var("OTTER_RESOURCE_DIR");
}

TEST_CASE("a broken built-in plugin skips alone; its sibling loads") {
  Config_loader_fixture fx;
  App app;
  otter::test::hide_files_panel(app);
  otter::test::unset_env_var("OTTER_NO_PLUGIN");

  // Two built-in plugins under the resource root: the first one's
  // init.lua errors (the probe logs the failure and rolls it back), the
  // sibling still loads — the same isolation the user root has.
  const std::string res =
      (std::filesystem::path(fx.dir) / "builtin_root").string();
  const std::string broken = res + "/plugins/aaa_broken";
  std::filesystem::create_directories(broken);
  {
    std::ofstream out(broken + "/init.lua", std::ios::binary);
    out << "error('intentional failure')\n";
  }
  const std::string fine = res + "/plugins/zzz_fine";
  std::filesystem::create_directories(fine);
  {
    std::ofstream out(fine + "/init.lua", std::ios::binary);
    out << "otter.config.set('zzz_ran', true)\n";
  }

  app.script()->loader()->load_all(res);
  CHECK(app.script()->loader()->is_loaded("zzz_fine"));
  CHECK(app.script()->config().has("zzz_ran"));
  CHECK_FALSE(app.script()->loader()->is_loaded("aaa_broken"));

  // Restore the fixture default so later cases stay quiet.
  otter::test::set_env_var("OTTER_NO_PLUGIN", "1");
}

// -- view-control bindings (panel/layout/editor wrap) -------------------------

namespace {

const otter::ui::Rect *rect_for(const std::vector<otter::ui::Panel_rect> &rects,
                                std::string_view id) {
  for (const otter::ui::Panel_rect &entry : rects)
    if (entry.id == id)
      return &entry.rect;
  return nullptr;
}

bool same_rects(const std::vector<otter::ui::Panel_rect> &a,
                const std::vector<otter::ui::Panel_rect> &b) {
  if (a.size() != b.size())
    return false;
  for (std::size_t i = 0; i < a.size(); ++i) {
    if (a[i].id != b[i].id || a[i].rect.x != b[i].rect.x ||
        a[i].rect.y != b[i].rect.y || a[i].rect.w != b[i].rect.w ||
        a[i].rect.h != b[i].rect.h)
      return false;
  }
  return true;
}

// Pin the file-tree root to an empty temp dir: the view cases must not scan
// (or depend on) the developer's working directory.
struct View_root_fixture {
  View_root_fixture() {
    root = otter::test::fresh_temp_dir("otter_view_root");
    otter::test::set_env_var("OTTER_ROOT", root.c_str());
  }
  ~View_root_fixture() { otter::test::unset_env_var("OTTER_ROOT"); }

  std::string root;
};

} // namespace

TEST_CASE("view bindings: panel focus, list, kind and visibility round-trip") {
  REQUIRE(g_dummy_env);
  View_root_fixture root;
  App app;
  otter::test::hide_files_panel(app);
  const std::string path = write_config("view_panel_roundtrip", R"lua(
-- Registration order IS the focus-cycle order.
local ids = otter.panel.list()
assert(#ids == 4)
assert(ids[1] == "files" and ids[2] == "editor" and ids[3] == "output"
       and ids[4] == "terminal")

assert(otter.panel.focused() == "editor")
assert(otter.panel.kind("files") == "filetree")
assert(otter.panel.kind("editor") == "editor")
assert(otter.panel.kind("output") == "output")
assert(otter.panel.kind("terminal") == "terminal")
assert(otter.panel.kind("missing") == "")

-- The sidebar starts hidden: it refuses focus without raising.
assert(otter.panel.visible("files") == false)
assert(otter.panel.focus("files") == false)
assert(otter.panel.focused() == "editor")

assert(otter.panel.show("files") == true)
assert(otter.panel.visible("files") == true)
assert(otter.panel.focus("files") == true)
assert(otter.panel.focused() == "files")

-- Hiding the focused panel hands focus to the next visible one.
assert(otter.panel.hide("files") == true)
assert(otter.panel.visible("files") == false)
assert(otter.panel.focused() ~= "files")

-- Unknown ids are values, never script errors.
assert(otter.panel.focus("missing") == false)
assert(otter.panel.show("missing") == false)
assert(otter.panel.hide("missing") == false)
assert(otter.panel.visible("missing") == false)
)lua");
  REQUIRE(app.load_config(path));
}

TEST_CASE("view bindings: panel.bind rejects a bad table without changing "
          "the layer") {
  REQUIRE(g_dummy_env);
  View_root_fixture root;
  App app;
  otter::test::hide_files_panel(app);
  // A pre-existing row (installed from C++, as a plugin's own defaults
  // would be): the rollback must restore it, not merely drop the new rows.
  auto *files = app.focus_manager().find("files");
  REQUIRE(files != nullptr);
  REQUIRE(files->key_layer() != nullptr);
  const otter::command::Command *original =
      app.commands().find_by_name("move_char_left");
  REQUIRE(original != nullptr);
  const otter::command::CommandId original_id = original->id;
  const auto pre =
      files->key_layer()->bind(otter::test::seq_of("<f9>"), original_id);
  REQUIRE(pre.has_value());
  const std::size_t commands_before = app.commands().size();

  const std::string path = write_config("view_panel_bind_bad", R"lua(
assert(otter.panel.bind("files", {
  ["<f9>"] = "move_char_left",
  ["ctrl-"] = "move_char_left",          -- dangling modifier
}) == false)
-- A good row followed by a bad one: the anonymous command it minted must
-- be unregistered and the prior <f9> row restored (not left minted).
assert(otter.panel.bind("files", {
  ["<f9>"] = function() end,
  ["ctrl-"] = "move_char_left",
}) == false)
assert(otter.panel.bind("files", {
  ["<f10>"] = "no_such_command",
}) == false)
-- A panel without a key layer and an unknown panel are refusals too.
assert(otter.panel.bind("editor", { ["<f9>"] = "move_char_left" }) == false)
assert(otter.panel.bind("missing", { ["<f9>"] = "move_char_left" }) == false)
assert(otter.panel.bind("files", 42) == false)
-- The single-row {seq, command} form is accepted like otter.keymap.bind's.
assert(otter.panel.bind("files",
  { seq = "<f11>", command = "move_char_left" }) == true)
)lua");
  REQUIRE(app.load_config(path));

  REQUIRE(files->key_layer() != nullptr);
  // The rejected tables left no partial row behind and changed nothing:
  // <f9> still resolves to the original command and no command was minted.
  const auto restored = files->key_layer()->lookup(otter::test::seq_of("<f9>"));
  REQUIRE(restored.has_value());
  CHECK(*restored == original_id);
  CHECK_FALSE(
      files->key_layer()->lookup(otter::test::seq_of("<f10>")).has_value());
  // The accepted single-row form landed on the layer.
  CHECK(files->key_layer()->lookup(otter::test::seq_of("<f11>")).has_value());
  CHECK(app.commands().size() == commands_before);
}

TEST_CASE("view bindings: layout.set accepts the default tree and rejects "
          "bad specs") {
  REQUIRE(g_dummy_env);
  View_root_fixture root;
  App app;
  otter::test::hide_files_panel(app);
  // Snapshot the C++ default tree's rects BEFORE any Lua runs: the config
  // below re-applies the same shape, and that must not move a single edge.
  // (The constructor has not run a geometry pass yet, so force one from the
  // current — default — tree.)
  app.set_panel_layout(app.panel_layout());
  const auto defaults = app.panel_rects();

  const std::string path = write_config("view_layout_set", R"lua(
assert(otter.layout.set({
  split = "row",
  children = {
    { panel = "files", kind = "filetree", weight = 1 },
    { split = "column", weight = 4, children = {
        { panel = "editor", kind = "editor", weight = 3 },
        { panel = "output", kind = "output", weight = 1 },
    } },
  },
}) == true)
)lua");
  REQUIRE(app.load_config(path));

  // Hidden side panels: the editor fills the whole content area. The
  // headless App derives the rects from the nominal shell size.
  const auto first = app.panel_rects();
  const otter::ui::Rect *editor = rect_for(first, "editor");
  REQUIRE(editor != nullptr);
  CHECK(editor->x == 0.0f);
  CHECK(editor->y == 0.0f);
  CHECK(editor->w == static_cast<float>(otter::app::kWindowWidth));
  CHECK(editor->h == static_cast<float>(otter::app::kWindowHeight) -
                         otter::app::kStatusBarHeight);
  // The default-equivalent tree produced exactly the C++ default rects.
  CHECK(same_rects(defaults, first));

  // Re-applying the identical tree keeps every rect where it was, and every
  // rejected spec leaves the tree untouched.
  const auto rejected = app.script()->lua_state()->sol().safe_script(R"lua(
assert(otter.layout.set({
  split = "row",
  children = {
    { panel = "files", kind = "filetree", weight = 1 },
    { split = "column", weight = 4, children = {
        { panel = "editor", kind = "editor", weight = 3 },
        { panel = "output", kind = "output", weight = 1 },
    } },
  },
}) == true)
-- Malformed shapes: an unknown id, a wrong kind, a bad split, a non-table
-- child, a split without children, a non-table spec, a duplicate leaf, a
-- non-finite weight, and a cyclic spec all fail without touching the tree.
assert(otter.layout.set({ split = "row",
  children = { { panel = "nope", kind = "editor" } } }) == false)
assert(otter.layout.set({ split = "row",
  children = { { panel = "editor", kind = "filetree" } } }) == false)
assert(otter.layout.set({ split = "sideways",
  children = { { panel = "editor", kind = "editor" } } }) == false)
assert(otter.layout.set({ split = "row", children = { 42 } }) == false)
assert(otter.layout.set({ split = "row" }) == false)
assert(otter.layout.set(42) == false)
assert(otter.layout.set({ split = "row", children = {
  { panel = "editor", kind = "editor" },
  { panel = "editor", kind = "editor" },
} }) == false)
assert(otter.layout.set({ split = "row", children = {
  { panel = "editor", kind = "editor", weight = math.huge },
} }) == false)
local cyclic = { split = "row" }
cyclic.children = { cyclic }
assert(otter.layout.set(cyclic) == false)
)lua");
  REQUIRE(rejected.valid());
  CHECK(same_rects(first, app.panel_rects()));
}

TEST_CASE("view bindings: layout.resize changes the split through "
          "layout.panels") {
  REQUIRE(g_dummy_env);
  View_root_fixture root;
  App app;
  otter::test::hide_files_panel(app);
  const std::string path = write_config("view_layout_resize", R"lua(
assert(otter.layout.show("files") == true)
local shown = otter.layout.panels()
assert(#shown == 4)
assert(shown[1].id == "files")
assert(shown[1].w == 256)      -- default 1/(1+4) of 1280, integer edges
assert(shown[2].x == 256)
assert(shown[4].id == "terminal")
assert(shown[4].w == 0)        -- hidden: reserves no space

assert(otter.layout.resize("files", 0.5) == true)
local split = otter.layout.panels()
assert(split[1].w == 640)      -- 0.5 of 1280
assert(split[2].x == 640)
assert(split[2].w == 640)

-- Rejected resizes leave the split untouched.
assert(otter.layout.resize("nope", 0.5) == false)
assert(otter.layout.resize("files", 0.99) == false)
assert(otter.layout.resize("files", 0.01) == false)
assert(otter.layout.resize("files", "half") == false)
assert(otter.layout.panels()[1].w == 640)

assert(otter.layout.toggle("output") == true)
assert(otter.panel.visible("output") == true)
assert(otter.layout.toggle("output") == true)
assert(otter.panel.visible("output") == false)
assert(otter.layout.hide("files") == true)
assert(otter.panel.visible("files") == false)
)lua");
  REQUIRE(app.load_config(path));
}

// -- workspace bindings (filetree/file/output/fuzzy) -------------------------

namespace {

// A Lua long-bracket literal: paths are injected verbatim (no escapes).
std::string lua_path(const std::string &path) { return "[[" + path + "]]"; }

// A real temp tree the App roots itself in. The App reads OTTER_ROOT at
// construction, so cases create their files BEFORE constructing it.
struct Workspace_root_fixture {
  explicit Workspace_root_fixture(const std::string &name)
      : root(otter::test::fresh_temp_dir("otter_ws_" + name)) {
    std::error_code ec;
    std::filesystem::create_directories(root, ec);
    otter::test::set_env_var("OTTER_ROOT", root.c_str());
  }
  ~Workspace_root_fixture() {
    otter::test::unset_env_var("OTTER_ROOT");
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
  }
  void file(const std::string &name, const std::string &text = "") const {
    const std::filesystem::path path = std::filesystem::path(root) / name;
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::binary);
    out << text;
  }
  void dir(const std::string &name) const {
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(root) / name, ec);
  }
  std::string root;
};

otter::ui::File_tree_view *panel_of(App &app) { return app.file_tree_panel(); }

} // namespace

TEST_CASE("workspace bindings: filetree set_root/reveal/selected/open") {
  REQUIRE(g_dummy_env);
  Workspace_root_fixture fx("root");
  fx.file("a.txt", "A contents\n");
  fx.dir("sub");
  fx.file("sub/b.txt", "B contents\n");
  App app;
  otter::test::hide_files_panel(app);

  run_lua(app,
          ("assert(otter.filetree.set_root(" + lua_path(fx.root) + ") == true)")
              .c_str());
  CHECK(app.file_tree().root() == std::filesystem::path(fx.root));
  run_lua(app, "assert(otter.filetree.selected() == '')");

  // reveal materializes the nested path (ancestors open) and selects it.
  run_lua(app, "assert(otter.filetree.reveal('sub/b.txt') == true)");
  CHECK(app.file_tree().selected().filename() == "b.txt");
  REQUIRE(app.file_tree().selected_index().has_value());
  run_lua(app, "assert(otter.filetree.selected() ~= '')");

  // open goes through the session and hands focus to the editor.
  run_lua(app, "assert(otter.filetree.open('a.txt') == true)");
  CHECK(document_text(app) == "A contents\n");
  CHECK_FALSE(app.session_path().empty());
  run_lua(app, "assert(otter.file.current_path() ~= '')");
  REQUIRE(app.focus_manager().focus() != nullptr);
  CHECK(app.focus_manager().focus()->id() == "editor");
  run_lua(app, "assert(otter.filetree.refresh() == true)");
}

TEST_CASE("workspace bindings: expand/collapse change selection reachability") {
  REQUIRE(g_dummy_env);
  Workspace_root_fixture fx("expand");
  fx.dir("sub");
  fx.file("sub/deep.txt", "D\n");
  fx.file("top.txt", "T\n");
  App app;
  otter::test::hide_files_panel(app);
  run_lua(app,
          ("assert(otter.filetree.set_root(" + lua_path(fx.root) + ") == true)")
              .c_str());

  // Collapsed: "sub" and "top.txt". Expanding reveals its one child.
  CHECK(app.file_tree().visible().size() == 2);
  run_lua(app, "assert(otter.filetree.expand('sub') == true)");
  CHECK(app.file_tree().visible().size() == 3);
  run_lua(app, "assert(otter.filetree.collapse('sub') == true)");
  CHECK(app.file_tree().visible().size() == 2);

  // A selection under a collapsed ancestor is not reachable; reveal opens it.
  app.file_tree().select(std::filesystem::path(fx.root) / "sub/deep.txt");
  CHECK_FALSE(app.file_tree().selected_index().has_value());
  run_lua(app, "assert(otter.filetree.reveal('sub/deep.txt') == true)");
  CHECK(app.file_tree().selected_index().has_value());

  // Missing paths and file "collapse" are refusals, not crashes.
  run_lua(app, "assert(otter.filetree.expand('sub/missing.txt') == false)");
  run_lua(app, "assert(otter.filetree.collapse('top.txt') == false)");
}

TEST_CASE("workspace bindings: set_icons merges atomically") {
  REQUIRE(g_dummy_env);
  Workspace_root_fixture fx("icons");
  fx.file("a.txt", "A\n");
  App app;
  otter::test::hide_files_panel(app);
  run_lua(app,
          ("assert(otter.filetree.set_root(" + lua_path(fx.root) + ") == true)")
              .c_str());
  auto *files = panel_of(app);
  REQUIRE(files != nullptr);
  REQUIRE_FALSE(files->icon_for("Makefile").glyph.empty());

  run_lua(app, R"lua(
assert(otter.filetree.set_icons({
  Makefile = 'X',                              -- exact name, glyph only
  ['.txt'] = { glyph = 'Y', style = 'icon.doc' },
}) == true)
)lua");
  // The exact-name override wins for that name and inherits its built-in
  // config style; the extension override covers every other .txt file.
  CHECK(files->icon_for("Makefile").glyph == "X");
  CHECK(files->icon_for("Makefile").style == "icon.config");
  CHECK(files->icon_for("b.txt").glyph == "Y");
  CHECK(files->icon_for("b.txt").style == "icon.doc");

  // One malformed row rejects the whole table: Makefile stays X, not Z.
  run_lua(app, R"lua(
assert(otter.filetree.set_icons({
  Makefile = 'Z',
  ['bad/name'] = 'Q',
}) == false)
assert(otter.filetree.set_icons({ ['x'] = {} }) == false)
assert(otter.filetree.set_icons({ [1] = 'Q' }) == false)
assert(otter.filetree.set_icons(42) == false)
)lua");
  CHECK(files->icon_for("Makefile").glyph == "X");
  CHECK(files->icon_for("b.txt").glyph == "Y");
}

TEST_CASE("workspace bindings: file operations succeed and refresh the tree") {
  REQUIRE(g_dummy_env);
  Workspace_root_fixture fx("ops");
  App app;
  otter::test::hide_files_panel(app);
  run_lua(app,
          ("assert(otter.filetree.set_root(" + lua_path(fx.root) + ") == true)")
              .c_str());

  run_lua(app, R"lua(
assert(otter.file.new('one.txt') == true)
)lua");
  CHECK(std::filesystem::is_regular_file(std::filesystem::path(fx.root) /
                                         "one.txt"));
  CHECK(app.file_tree().selected().filename() == "one.txt");

  run_lua(app, R"lua(
assert(otter.file.copy('one.txt', 'two.txt') == true)
assert(otter.file.rename('two.txt', 'three.txt') == true)
assert(otter.file.move('three.txt', 'four.txt') == true)
)lua");
  CHECK(std::filesystem::exists(std::filesystem::path(fx.root) / "one.txt"));
  CHECK_FALSE(
      std::filesystem::exists(std::filesystem::path(fx.root) / "two.txt"));
  CHECK_FALSE(
      std::filesystem::exists(std::filesystem::path(fx.root) / "three.txt"));
  CHECK(std::filesystem::exists(std::filesystem::path(fx.root) / "four.txt"));
  CHECK(app.file_tree().selected().filename() == "four.txt");

  // Failure paths land the operation's message in the status notice.
  run_lua(app, R"lua(
assert(otter.file.delete('four.txt') == true)
assert(otter.file.new('one.txt') == false)       -- already exists
assert(otter.file.copy('missing.txt', 'x.txt') == false)
assert(otter.file.rename('missing.txt', 'y.txt') == false)
assert(otter.file.move('missing.txt', 'z.txt') == false)
assert(otter.file.delete('missing.txt') == false)
)lua");
  CHECK_FALSE(
      std::filesystem::exists(std::filesystem::path(fx.root) / "four.txt"));
  CHECK_FALSE(
      std::filesystem::exists(std::filesystem::path(fx.root) / "x.txt"));
  CHECK_FALSE(app.status_notice().empty());

  // A directory source is refused by copy_file (not_a_file contract).
  fx.dir("dir");
  run_lua(app, "assert(otter.file.copy('dir', 'dircopy') == false)");
  CHECK_FALSE(
      std::filesystem::exists(std::filesystem::path(fx.root) / "dircopy"));
  CHECK_FALSE(app.status_notice().empty());
}

TEST_CASE("workspace bindings: renaming/deleting the open document follows "
          "the session and watcher") {
  REQUIRE(g_dummy_env);
  Workspace_root_fixture fx("open_doc");
  fx.file("doc.txt", "hello\n");
  App app;
  otter::test::hide_files_panel(app);
  run_lua(app,
          ("assert(otter.filetree.set_root(" + lua_path(fx.root) + ") == true)")
              .c_str());
  run_lua(app, "assert(otter.filetree.open('doc.txt') == true)");
  REQUIRE_FALSE(app.session_path().empty());
  CHECK(
      std::filesystem::equivalent(std::filesystem::path(app.session_path()),
                                  std::filesystem::path(fx.root) / "doc.txt"));
  // The watcher can be unavailable on some platforms; only assert the
  // retarget transition when it registered.
  const bool watching = !app.watched_path().empty();

  run_lua(app, "assert(otter.file.rename('doc.txt', 'renamed.txt') == true)");
  CHECK(std::filesystem::equivalent(std::filesystem::path(app.session_path()),
                                    std::filesystem::path(fx.root) /
                                        "renamed.txt"));
  run_lua(app, "assert(otter.file.current_path() ~= '')");
  if (watching)
    CHECK(std::string_view(app.watched_path()).ends_with("renamed.txt"));

  run_lua(app, "assert(otter.file.delete('renamed.txt') == true)");
  CHECK(app.session_path().empty());
  CHECK(app.watched_path().empty());
  run_lua(app, "assert(otter.file.current_path() == '')");
}

TEST_CASE("workspace bindings: otter.output appends, clears and scrolls") {
  REQUIRE(g_dummy_env);
  Workspace_root_fixture fx("output");
  App app;
  otter::test::hide_files_panel(app);

  // The first append reveals the log without stealing focus.
  run_lua(app, "assert(otter.output.append('first') == true)");
  CHECK(app.focus_manager().find("output")->visible());
  REQUIRE(app.focus_manager().focus() != nullptr);
  CHECK(app.focus_manager().focus()->id() == "editor");
  run_lua(app, "assert(otter.output.append('second') == true)");
  REQUIRE(app.output_panel().lines().size() == 2);
  CHECK(app.output_panel().lines()[0] == "first");

  run_lua(app, "assert(otter.output.clear() == true)");
  CHECK(app.output_panel().lines().empty());

  // More lines than the one-row fallback viewport: top detaches following,
  // bottom re-attaches it.
  run_lua(app, "for i = 1, 100 do "
               "assert(otter.output.append('line ' .. i) == true) end");
  CHECK(app.output_panel().lines().size() == 100);
  run_lua(app, "assert(otter.output.scroll_to_top() == true)");
  CHECK_FALSE(app.output_panel().following());
  run_lua(app, "assert(otter.output.scroll_to_bottom() == true)");
  CHECK(app.output_panel().following());
}

TEST_CASE("workspace bindings: fuzzy rebuild publishes and search finds") {
  REQUIRE(g_dummy_env);
  Workspace_root_fixture fx("fuzzy");
  fx.file("needle_file.txt", "N\n");
  fx.file("other.txt", "O\n");
  App app;
  otter::test::hide_files_panel(app);
  run_lua(app,
          ("assert(otter.filetree.set_root(" + lua_path(fx.root) + ") == true)")
              .c_str());

  // Before any rebuild: deterministic empty/unready answers, never a block.
  run_lua(app, "assert(otter.fuzzy.ready() == false)");
  run_lua(app, "local r = otter.fuzzy.search('needle'); assert(#r == 0)");

  const std::uint64_t before = app.fuzzy_finder().index_ready();
  run_lua(app, "assert(otter.fuzzy.rebuild() == true)");
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (app.fuzzy_finder().index_ready() <= before &&
         std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  REQUIRE(app.fuzzy_finder().index_ready() > before);

  run_lua(app, R"lua(
assert(otter.fuzzy.ready() == true)
local hits = otter.fuzzy.search('needle')
assert(#hits >= 1)
assert(type(hits[1].path) == 'string')
assert(type(hits[1].score) == 'number')
assert(hits[1].path:sub(-#'needle_file.txt') == 'needle_file.txt')
-- Default/cap arithmetic: an empty query lists at most max_results, and a
-- negative limit is a value (empty table), not an error.
local capped = otter.fuzzy.search('', 2)
assert(#capped <= 2)
local bad = otter.fuzzy.search('needle', -1)
assert(#bad == 0)
)lua");

  // A root change is not rebuilt implicitly: the stale index is not served.
  fx.dir("other_root");
  app.set_file_tree_root(std::filesystem::path(fx.root) / "other_root");
  run_lua(app, "assert(otter.fuzzy.ready() == false)");
  run_lua(app, "local r = otter.fuzzy.search('needle'); assert(#r == 0)");
}

TEST_CASE("workspace bindings: every entry point returns a value for misuse") {
  REQUIRE(g_dummy_env);
  Workspace_root_fixture fx("misuse");
  App app;
  otter::test::hide_files_panel(app);
  run_lua(app,
          ("assert(otter.filetree.set_root(" + lua_path(fx.root) + ") == true)")
              .c_str());

  const auto *bad_args = R"lua(
local values = {
  otter.filetree.set_root(nil),
  otter.filetree.refresh(),
  otter.filetree.selected(),
  otter.filetree.reveal(42),
  otter.filetree.open({}),
  otter.filetree.expand(nil),
  otter.filetree.collapse(true),
  otter.filetree.set_icons(42),
  otter.file.new(nil),
  otter.file.rename(1, 2),
  otter.file.delete({}),
  otter.file.copy(nil, nil),
  otter.file.move({}, {}),
  otter.file.current_path(),
  otter.output.append(42),
  otter.output.clear(),
  otter.output.scroll_to_top(),
  otter.output.scroll_to_bottom(),
  otter.fuzzy.search(42),
  otter.fuzzy.ready(),
  otter.fuzzy.rebuild(),
}
assert(#values == 21)
for i = 1, #values do assert(values[i] ~= nil) end
)lua";
  run_lua(app, bad_args);

  // A bad set_root must leave the live root alone.
  const std::string missing = otter::test::fresh_temp_dir("otter_ws_missing");
  const auto root_before = app.file_tree().root();
  run_lua(app, ("assert(otter.filetree.set_root(" + lua_path(missing) +
                ") == false)")
                   .c_str());
  CHECK(app.file_tree().root() == root_before);

  // The same table against an empty tree still returns values.
  app.set_file_tree_root(missing);
  run_lua(app, bad_args);
  run_lua(app, "assert(otter.filetree.selected() == '')");
  run_lua(app, "assert(otter.file.current_path() == '')");
}

TEST_CASE("editor caret style is configured from Lua") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  run_lua(app, R"lua(
assert(otter.editor.caret_style() == "bar")
assert(otter.editor.set_caret("block") == true)
assert(otter.editor.caret_style() == "block")
assert(otter.editor.set_caret("nonsense") == false)
assert(otter.editor.caret_style() == "block")
assert(otter.editor.set_caret("underline") == true)
)lua");
  CHECK(app.editor_panel().caret_style() ==
        otter::ui::Editor_view::Caret_style::underline);
}

TEST_CASE("workspace bindings: root and set_root drive one validated state") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string root = otter::test::fresh_temp_dir("otter_ws_bindings");
  std::error_code ec;
  std::filesystem::create_directories(std::filesystem::path(root) / "sub", ec);
  REQUIRE(app.set_workspace(root));

  run_lua(app, R"lua(
assert(otter.workspace.root() ~= "")
local before = otter.workspace.root()
assert(otter.workspace.set_root(before .. "/sub") == true)
local after = otter.workspace.root()
assert(after ~= before)
-- A bad target is rejected and the previous workspace stays.
assert(otter.workspace.set_root(before .. "/no-such-dir") == false)
assert(otter.workspace.root() == after)
-- The chooser opens the same redirect surface as C-x C-p.
assert(otter.workspace.switch() == true)
)lua");
  CHECK(app.workspace_root_string() ==
        (std::filesystem::path(root) / "sub").lexically_normal().string());
  CHECK(app.file_tree().root() ==
        (std::filesystem::path(root) / "sub").lexically_normal());
  CHECK(app.browser_popup_open());
  CHECK(app.states().active_name() == "browser");
}

TEST_CASE("editor whitespace bindings: blank by default, validated markers") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  run_lua(app, R"lua(
assert(otter.editor.whitespace() == false)
assert(otter.editor.set_whitespace(true) == true)
local ws = otter.editor.whitespace()
assert(type(ws) == "table")
assert(ws.tab == "→" and ws.trail == "·" and ws.eol == "$")
assert(otter.editor.set_whitespace({ tab = "»", trail = false }) == true)
ws = otter.editor.whitespace()
assert(ws.tab == "»" and ws.trail == nil and ws.eol == nil)
-- A marker is exactly one display column; unknown keys and bad shapes are
-- rejected whole, leaving the previous config in place.
assert(otter.editor.set_whitespace({ tab = "ab" }) == false)
assert(otter.editor.set_whitespace({ tab = "界" }) == false)
assert(otter.editor.set_whitespace({ nope = "x" }) == false)
assert(otter.editor.set_whitespace(42) == false)
assert(otter.editor.whitespace().tab == "»")
assert(otter.editor.set_whitespace(false) == true)
assert(otter.editor.whitespace() == false)

assert(otter.editor.tab_width() == 4)
assert(otter.editor.set_tab_width(8) == true)
assert(otter.editor.tab_width() == 8)
assert(otter.editor.set_tab_width(0) == false)
assert(otter.editor.set_tab_width(33) == false)
assert(otter.editor.set_tab_width(2.5) == false)
assert(otter.editor.tab_width() == 8)
)lua");
  CHECK(app.editor_panel().tab_width() == 8);
  CHECK(app.editor_panel().whitespace().off());
}

TEST_CASE("otter.lsp: filenames claim a file ahead of its extension") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  run_lua(app, R"lua(
otter.lsp.register_server("xmake-lua", {
  language_id = "lua",
  filenames = { "xmake.lua" },
  command = "lua-language-server",
  args = { "--configpath=/tmp/xmake-luals.lua" },
})
assert(otter.lsp.client_for("/p/xmake.lua") == "xmake-lua")
assert(otter.lsp.client_for("/p/XMAKE.LUA") == "xmake-lua")
assert(otter.lsp.client_for("/p/init.lua") == "lua-language-server")
)lua");
  CHECK(app.lsp().server_for_path("/p/xmake.lua") == "xmake-lua");
  CHECK(app.lsp().server_for_path("/p/init.lua") == "lua-language-server");
}
TEST_CASE("default_keys.lua arms the panel key layers") {
  REQUIRE(g_dummy_env);
  View_root_fixture root;
  App app;
  const auto assets = load_builtin_assets(app);
  REQUIRE(!assets.empty());
  // The map-form tables must reach the binding walker and arm the files
  // and output layers; an array-shaped table is refused wholesale and
  // leaves the layer empty (the regression this pins).
  auto *files = app.focus_manager().find("files");
  REQUIRE(files != nullptr);
  REQUIRE(files->key_layer() != nullptr);
  CHECK(files->key_layer()->lookup(otter::test::seq_of("j")).has_value());
  CHECK(files->key_layer()->lookup(otter::test::seq_of("<ret>")).has_value());
  CHECK(files->key_layer()->lookup(otter::test::seq_of("a")).has_value());
  // The context-menu gesture (item 8's Lua-side pin: default_keys.lua is
  // the mirror of the C++ bind_default_keys row).
  CHECK(files->key_layer()
            ->lookup(otter::test::seq_of("<mouse-right>"))
            .has_value());
  auto *output = app.focus_manager().find("output");
  REQUIRE(output != nullptr);
  REQUIRE(output->key_layer() != nullptr);
  CHECK(output->key_layer()->lookup(otter::test::seq_of("g g")).has_value());
}

TEST_CASE("a config-registered server reattaches every open document") {
  REQUIRE(g_dummy_env);
  // OTTER_CONFIG names the file directly: the directory form resolves
  // through a path cache and other cases may have pinned it already.
  const std::string init =
      otter::test::temp_path("otter_lsp_reattach_init.lua");
  otter::test::set_env_var("OTTER_CONFIG", init.c_str());
  otter::test::unset_env_var("OTTER_NO_PLUGIN");
  otter::test::unset_env_var("OTTER_NO_CONFIG");
  {
    std::ofstream out(init, std::ios::binary);
    // A registration makes run()'s post-load restart fire; the command
    // need not work — the attach (session creation) is what the bug lost.
    // Replacing the built-in clangd name is what bumps the config
    // generation (a same-name replacement changed the launch args), so
    // run()'s post-load restart really fires.
#ifdef _WIN32
    // cmd /c exit: the portable no-op process (cmd has no `true`).
    out << R"lua(
otter.lsp.register_server("clangd", {
  language_id = "cpp",
  command = "cmd",
  args = { "/c", "exit" },
  extensions = { ".cpp" },
})
)lua";
#else
    out << R"lua(
otter.lsp.register_server("clangd", {
  language_id = "cpp",
  command = "true",
  extensions = { ".cpp" },
})
)lua";
#endif
  }
  const std::string a = otter::test::temp_path("otter_lsp_reattach_a.cpp");
  const std::string b = otter::test::temp_path("otter_lsp_reattach_b.cpp");
  {
    std::ofstream out(a, std::ios::binary);
    out << "int a() { return 1; }\n";
  }
  {
    std::ofstream out(b, std::ios::binary);
    out << "int b() { return 2; }\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(a));
  REQUIRE(app.load_file(b));
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  // Both documents were opened BEFORE init.lua ran; the restart must have
  // re-attached both (the bug re-attached only the startup tab, leaving
  // every other tab without a server for the whole session).
  otter::app::Tab *const ta = app.find_tab_by_path(a);
  otter::app::Tab *const tb = app.find_tab_by_path(b);
  REQUIRE(ta != nullptr);
  REQUIRE(tb != nullptr);
  CHECK(app.lsp().client_for(ta->doc) != nullptr);
  CHECK(app.lsp().client_for(tb->doc) != nullptr);

  otter::test::set_env_var("OTTER_NO_CONFIG", "1");
}

// ---------------------------------------------------------------------------
// git plugin (G-L1): the lazy skeleton, its read-only commands and key rows
// ---------------------------------------------------------------------------

TEST_CASE("git plugin: the cmd trigger loads git and degrades without git") {
  REQUIRE(g_dummy_env);
  otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  otter::test::Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  otter::test::Scoped_env_var no_res("OTTER_RESOURCE_DIR", nullptr);
  otter::test::Leader_guard leader("<space>");

  App app;
  otter::test::hide_files_panel(app);
  // Config-suite Apps scan their Lua assets through run(); these cases use
  // the established explicit path (§4) so the probe runs without an app loop.
  (void)load_builtin_assets(app);
  auto *loader = app.script()->loader();
  REQUIRE(loader != nullptr);

  // The scan probes the shipped file but the body never runs.
  REQUIRE(loader->pending_count() == 1);
  CHECK_FALSE(loader->is_loaded("git"));
  CHECK(app.commands().find_by_name("git") == nullptr);

  // The execute miss point drains the pending plugin and retries.
  run_lua(app, "assert(otter.command.execute('git') == true)");
  CHECK(loader->is_loaded("git"));
  CHECK(loader->pending_count() == 0);
  CHECK(app.commands().find_by_name("git") != nullptr);

  const auto &history = app.notifications().history();
  REQUIRE_FALSE(history.empty());
  CHECK(history.front().text == "git: no repository status available");
  CHECK(history.front().source == "git");
}

TEST_CASE("git plugin: the keys trigger loads and arms the rows") {
  REQUIRE(g_dummy_env);
  otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  otter::test::Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  otter::test::Scoped_env_var no_res("OTTER_RESOURCE_DIR", nullptr);
  otter::test::Leader_guard leader("<space>");

  App app;
  otter::test::hide_files_panel(app);
  (void)load_builtin_assets(app);
  auto *loader = app.script()->loader();
  REQUIRE(loader != nullptr);
  REQUIRE(loader->pending_count() == 1);

  // Only a sequence's FIRST key matches: `g` alone is not the trigger.
  CHECK_FALSE(loader->note_keys_trigger(otter::test::key_of("g")));
  CHECK(loader->note_keys_trigger(otter::test::key_of("<space>")));
  CHECK(loader->queued_count() == 1);
  (void)loader->drain();
  CHECK(loader->is_loaded("git"));
  CHECK(loader->pending_count() == 0);

  CHECK(bound_command(app, "<space> g s") == "git");
  CHECK(bound_command(app, "<space> g f") == "git_files");
}

TEST_CASE("git plugin: reload clears the plugin, commands and rows") {
  REQUIRE(g_dummy_env);
  otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  otter::test::Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  otter::test::Scoped_env_var no_res("OTTER_RESOURCE_DIR", nullptr);
  otter::test::Leader_guard leader("<space>");

  App app;
  otter::test::hide_files_panel(app);
  (void)load_builtin_assets(app);
  auto *loader = app.script()->loader();
  REQUIRE(loader != nullptr);

  run_lua(app, "assert(otter.command.execute('git') == true)");
  REQUIRE(loader->is_loaded("git"));

  // Never hold a state_view across reload (sol2 v3.5 registry hazard): the
  // run_lua helper re-fetches the engine's state on every call.
  app.script()->reload();
  loader = app.script()->loader();
  REQUIRE(loader != nullptr);
  CHECK_FALSE(loader->is_loaded("git"));
  CHECK(loader->pending_count() == 1);
  CHECK(app.commands().find_by_name("git") == nullptr);
  CHECK_FALSE(
      app.base_keymap().lookup(otter::test::seq_of("<space> g s")).has_value());

  // The second `cmd` name pins the fresh generation too.
  run_lua(app, "assert(otter.command.execute('git_files') == true)");
  CHECK(loader->is_loaded("git"));
  CHECK(app.commands().find_by_name("git_files") != nullptr);
  const auto &history = app.notifications().history();
  REQUIRE_FALSE(history.empty());
  CHECK(history.front().text == "git: no repository status available");
  CHECK(history.front().source == "git");
}

TEST_CASE("git plugin: hook payload shape and state keeping") {
  REQUIRE(g_dummy_env);
  otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  otter::test::Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  otter::test::Scoped_env_var no_res("OTTER_RESOURCE_DIR", nullptr);
  otter::test::Leader_guard leader("<space>");

  App app;
  otter::test::hide_files_panel(app);
  (void)load_builtin_assets(app);
  auto *loader = app.script()->loader();
  REQUIRE(loader != nullptr);
  run_lua(app, "assert(otter.command.execute('git') == true)");
  REQUIRE(loader->is_loaded("git"));

  // No kernel snapshot exists under OTTER_NO_GIT: the command answers from
  // this hook payload alone (§七 shape).
  run_lua(app, R"lua(
otter.hook.emit("on_git_status", {
  branch = { head = "synthetic", detached = false, oid = "abcdef0",
             upstream = "origin/synthetic", ahead = 3, behind = 2,
             merging = false, rebasing = false, cherry_picking = false },
  files = {
    { path = "staged.txt",   index = "M", worktree = " ", unmerged = false },
    { path = "work.txt",     index = " ", worktree = "M", unmerged = false },
    { path = "new.txt",      index = " ", worktree = "?", unmerged = false },
    { path = "conflict.txt", index = "U", worktree = "U", unmerged = true  },
  },
})
)lua");

  run_lua(app, "assert(otter.command.execute('git') == true)");
  const auto &history = app.notifications().history();
  REQUIRE_FALSE(history.empty());
  CHECK(history.front().text ==
        "git: synthetic | upstream origin/synthetic | ahead 3 behind 2 | "
        "staged 1 unstaged 1 untracked 1 conflicts 1");

  run_lua(app, "assert(otter.command.execute('git_files') == true)");
  const auto &lines = app.output_panel().lines();
  REQUIRE(lines.size() == 5);
  CHECK(lines[0] == "git files (4):");
  CHECK(lines[1] == "UU conflict.txt");
  CHECK(lines[2] == " ? new.txt");
  CHECK(lines[3] == "M  staged.txt");
  CHECK(lines[4] == " M work.txt");
}

TEST_CASE("git plugin: git_files caps the list, marks renames, never clears") {
  REQUIRE(g_dummy_env);
  otter::test::Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  otter::test::Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  otter::test::Scoped_env_var no_res("OTTER_RESOURCE_DIR", nullptr);
  otter::test::Leader_guard leader("<space>");

  App app;
  otter::test::hide_files_panel(app);
  (void)load_builtin_assets(app);
  auto *loader = app.script()->loader();
  REQUIRE(loader != nullptr);
  run_lua(app, "assert(otter.command.execute('git') == true)");
  REQUIRE(loader->is_loaded("git"));

  // The panel already holds foreign output: the handler may only append.
  run_lua(app, "assert(otter.output.append('MARKER'))");
  // 203 rows: one rename (sorts first, the 'R' + " <- " spelling) and 202
  // plain modifications. The cap keeps the first 200 and counts the rest.
  run_lua(app, R"lua(
local files = {
  { path = "a_renamed.txt", index = "R", worktree = " ", unmerged = false,
    orig_path = "old.txt" },
}
for i = 1, 202 do
  files[#files + 1] = { path = string.format("f%03d.txt", i), index = "M",
                        worktree = " ", unmerged = false }
end
otter.hook.emit("on_git_status", {
  branch = { head = "cap", detached = false, oid = "abcdef0", upstream = "",
             ahead = 0, behind = 0, merging = false, rebasing = false,
             cherry_picking = false },
  files = files,
})
assert(otter.command.execute('git_files') == true)
)lua");

  const auto &lines = app.output_panel().lines();
  REQUIRE(lines.size() == 203); // marker + header + 200 rows + tail
  CHECK(lines[0] == "MARKER"); // the handler never cleared the panel
  CHECK(lines[1] == "git files (203):");
  CHECK(lines[2] == "R  a_renamed.txt <- old.txt");
  CHECK(lines[3] == "M  f001.txt");
  CHECK(lines[201] == "M  f199.txt"); // the 200th row: rows 2..201
  CHECK(lines[202] == "... 3 more");
}

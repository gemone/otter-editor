// Headless integration test: drive App's event loop with synthetic SDL
// events (SDL_VIDEODRIVER=dummy, no desktop interaction) and check that
// keyboard/IME input lands in the document and the run loop exits cleanly.
//
// Seed layout (from App::run): 4 lines —
//   0: "Otter — an SDL3 code editor in the making."
//   1: "编辑器: type to edit, arrows move, Esc quits."
//   2: ""
//   3: ""

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "app/app.h"
#include "app/progress.h"
#include "app/session.h"
#include "app_helper.h"
#include "document/document.h"
#include "document_helpers.h"
#include "env_helper.h"
#include "mapped_blob.h"
#include "file/file.h"
#include "git/cache.h"
#include "git/client.h"
#include "git/command.h"
#include "git/log_cache.h"
#include "git/merge_markers.h"
#include "history/paths.h"
#include "history/transaction.h"
#include "key/key.h"
#include "key_helpers.h"
#include "platform/file_lock.h"
#include "platform/file_stat.h"
#include "platform/path.h"
#include "platform/uri.h"
#include "render/render.h"
#include "ui/tab_bar.h"
#include "script/loader.h"
#include "script/mode_manager.h"
#include "script/rollback.h"
#include "sdl/sdl.h"
#include "string_shadow.h"
#include "ui/editor_view.h"
#include "ui/file_tree_view.h"
#include "ui/git_view.h"
#include "ui/output_view.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <thread>

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

using otter::app::App;
using otter::sdl::Key;
using otter::test::Scoped_env_var;
using otter::test::run_command;
using otter::test::push_alt;
using otter::test::push_alt_x;
using otter::test::push_forget;
using otter::test::push_quit_cmd;
using otter::test::text_of;

namespace {

// SDL is initialized once (App owns the Instance); doctest runs cases
// sequentially in one process, so set the dummy drivers before any of it.
// The file sidebar is visible by default (20% of the content width). This
// suite predates that flip: its pixel presses assume the editor starts at
// x=0 with the full window, so each case hides the sidebar through
// otter::test::hide_files_panel right after constructing the App. The
// dedicated "default panels" cases skip that call to assert the real
// production default.
const bool g_dummy_env = otter::test::headless_app_env("otter_app_test_data");

// Emacs-chord seams: each helper pushes the events of one binding. The
// Option-chord composition quirk (and quit_forget) live in app_helper.h.
void push_save() {
  otter::sdl::push_ctrl_key('x');
  otter::sdl::push_ctrl_key('s');
}
void push_undo() { otter::sdl::push_ctrl_key('/'); }
void push_redo() { otter::sdl::push_raw_key('/', true, true); }
void push_copy() { push_alt('w', "∑"); }
void push_cut() { otter::sdl::push_ctrl_key('w'); }
void push_paste() { otter::sdl::push_ctrl_key('y'); }

// Build one action row (the struct has constructors, so no designated init).
otter::app::Popup_action
action_row(std::string label, std::function<void()> run, std::string key = {}) {
  otter::app::Popup_action row;
  row.label = std::move(label);
  row.key = std::move(key);
  row.run = std::move(run);
  return row;
}

// The modal plugin ships beside this binary (tests.lua after_build).
const char *plugin_path() {
  // dummy-driver tests always have a base path; a failure would surface
  // as the plugin load REQUIRE below failing
  static std::string path = *otter::sdl::base_path() + "builtin/modal_vim.lua";
  return path.c_str();
}

// A 16 MiB "a\n" document with the search for "a" just submitted: the
// background scan is still running, so a replace-all submitted now QUEUES
// behind it (the supersede tests below all start from that state).
void open_scanning_hits(App &app, const char *name) {
  const std::string path = otter::test::temp_path(name);
  {
    std::ofstream out(path, std::ios::binary);
    for (int i = 0; i < 8'000'000; ++i)
      out << "a\n";
  }
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));
  otter::sdl::push_raw_key('/');
  otter::sdl::push_text_input("a");
  otter::sdl::push_key(Key::enter);
}

// Replace every "a" with "b": queued behind the running scan.
void push_queued_replace_all() {
  push_alt_x();
  otter::sdl::push_text_input("replace_all");
  otter::sdl::push_key(Key::enter);
  otter::sdl::push_text_input("b");
  otter::sdl::push_key(Key::enter);
}

// One loop iteration per unbound key: lets the service tick advance jobs.
void pump_frames(int frames) {
  for (int i = 0; i < frames; ++i)
    otter::sdl::push_raw_key(0x0FFFFF);
}

// A disposable directory the App roots its file tree in. Without this the
// tree would list the developer's cwd, and a sidebar click could open an
// arbitrary repository file; a fresh (often empty) root makes every click's
// row deterministic. Removed recursively on scope exit.
struct Temp_tree {
  explicit Temp_tree(const std::string &name)
      : root(otter::test::fresh_temp_dir(name)) {
    std::error_code ec;
    std::filesystem::create_directories(root, ec);
  }
  ~Temp_tree() {
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
  }
  Temp_tree(const Temp_tree &) = delete;
  Temp_tree &operator=(const Temp_tree &) = delete;

  std::filesystem::path operator/(const std::string &name) const {
    return root / name;
  }
  void dir(const std::string &name) const {
    std::error_code ec;
    std::filesystem::create_directories(root / name, ec);
  }
  void file(const std::string &name, const std::string &text) const {
    std::ofstream out(root / name, std::ios::binary);
    out << text;
  }

  std::filesystem::path root;
};

// Show the sidebar and put the keyboard on it (the list commands and the
// panel key layer both require that focus). Cases hide the sidebar through
// otter::test::hide_files_panel right after construction, so this toggle
// genuinely SHOWS it; the dedicated default-panel cases assert the production
// visible default.
void show_files_panel(App &app) {
  const auto *toggle = app.commands().find_by_name("toggle_files_panel");
  REQUIRE(toggle != nullptr);
  REQUIRE(app.commands().execute(toggle->id).has_value());
  REQUIRE(app.focus_manager().focus() != nullptr);
  REQUIRE(app.focus_manager().focus()->id() == "files");
}

otter::ui::File_tree_view *file_tree_panel(App &app) {
  // No REQUIRE here: doctest's no-exception mode makes it a `return`, which
  // a non-void helper cannot use. Callers assert non-null themselves.
  return app.file_tree_panel();
}

// The container slot for an id: rect, visibility and focus are slot concerns,
// not content methods on the hosted view.
otter::ui::Panel *panel_of(App &app, const char *id) {
  return app.focus_manager().find(id);
}

// Open the finder through its command, wait for the background index, then
// dismiss it: the popup's own open path is exercised, and the subsequent
// ctrl-shift-p presses during run() already have a snapshot to score.
void warm_fuzzy_index(App &app) {
  const auto *open = app.commands().find_by_name("fuzzy_find");
  REQUIRE(open != nullptr);
  REQUIRE(app.commands().execute(open->id).has_value());
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (app.fuzzy_finder().index_ready() == 0 &&
         std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  REQUIRE(app.fuzzy_finder().index_ready() != 0);
  (void)app.states().switch_to_none();
}

// Push the file finder chord and type a query; the events are drained by
// app.run() (the popup is left open unless the caller closes it).
void push_fuzzy_open() {
  otter::sdl::push_raw_key('p', /*shift=*/true, /*ctrl=*/true);
}

// The default content width every layout assertion below splits at (1280).
constexpr float kContentWidth = static_cast<float>(otter::app::kWindowWidth);

// The default sidebar/editor split: a contiguous integer-edged 20/80 cut of
// `width` with no gap or overlap, both panels sharing the full content
// height. Shared by the "showing files" and "default shows" cases so the two
// cannot drift apart.
void check_files_split(const otter::ui::Rect &files,
                       const otter::ui::Rect &editor, float width) {
  CHECK(files.x == 0.0f);
  CHECK(files.w == width * 0.2f);       // 1.0 / (1.0 + 4.0) of 1280 = 256
  CHECK(editor.x == files.x + files.w); // contiguous: no 1px gap or overlap
  CHECK(editor.w == width * 0.8f);      // 1024
  CHECK(editor.x + editor.w == width);
  CHECK(files.y == editor.y);
  CHECK(files.h == editor.h); // both share the full content height
}

} // namespace

// -- progress badges (pure sampler) -----------------------------------------

namespace {
// The y of the editor body's FIRST text row, derived from the real chrome
// (tab strip + the editor's current top padding) instead of a magic number:
// these coordinate-based tests must keep meaning "row 0" when the padding is
// retuned.
float first_row_y(otter::app::App &app) {
  return otter::ui::kTabBarHeight + app.editor_panel().padding().top + 5.0f;
}
} // namespace

TEST_CASE("progress badges: each job alone, and the 1 MiB paste suffix") {
  using otter::app::Progress_readings;
  CHECK(otter::app::progress_badges(Progress_readings{}).empty());

  Progress_readings r;
  r.saving = true;
  r.save_percent = 7;
  CHECK(otter::app::progress_badges(r) ==
        std::vector<std::string>{"Saving... 7%"});
  r = {};
  r.cutting = true;
  r.cut_percent = 100;
  CHECK(otter::app::progress_badges(r) ==
        std::vector<std::string>{"Cutting... 100%"});
  r = {};
  r.replaying = true;
  r.replay_percent = 42;
  CHECK(otter::app::progress_badges(r) ==
        std::vector<std::string>{"Undoing... 42%"});
  r.replay_redo = true;
  CHECK(otter::app::progress_badges(r) ==
        std::vector<std::string>{"Redoing... 42%"});

  // The backlog suffix appears exactly at 1 MiB (bytes, not decimals).
  r = {};
  r.pasting = true;
  r.paste_percent = 3;
  r.paste_pending = (1u << 20) - 1;
  CHECK(otter::app::progress_badges(r) ==
        std::vector<std::string>{"Pasting... 3%"});
  r.paste_pending = 1u << 20;
  CHECK(otter::app::progress_badges(r) ==
        std::vector<std::string>{"Pasting... 3% (1 MiB queued)"});
  r.paste_pending = 3u << 20;
  CHECK(otter::app::progress_badges(r) ==
        std::vector<std::string>{"Pasting... 3% (3 MiB queued)"});
}

TEST_CASE("format_size: KiB below 1 MiB, whole MiB above") {
  CHECK(otter::app::format_size(0) == "0 KiB");
  CHECK(otter::app::format_size(1023) == "1 KiB");
  CHECK(otter::app::format_size(1u << 20) == "1 MiB");
  CHECK(otter::app::format_size(8u << 20) == "8 MiB");
}

TEST_CASE("progress badges: the draw order is save, cut, replay, paste") {
  otter::app::Progress_readings r;
  r.saving = true;
  r.save_percent = 10;
  r.cutting = true;
  r.cut_percent = 20;
  r.replaying = true;
  r.replay_percent = 30;
  r.pasting = true;
  r.paste_percent = 40;
  r.paste_pending = 2u << 20;
  CHECK(otter::app::progress_badges(r) ==
        std::vector<std::string>{"Saving... 10%", "Cutting... 20%",
                                 "Undoing... 30%",
                                 "Pasting... 40% (2 MiB queued)"});
}

TEST_CASE("typed input drives the document through the event loop") {
  REQUIRE(g_dummy_env);
  // file-backed so the close guard's save-then-quit flow works headless
  const std::string path = otter::test::temp_path("otter_typed_test.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "Otter — an SDL3 code editor in the making.\n"
        << "\xe7\xbc\x96\xe8\xbe\x91\xe5\x99\xa8: "
        << "type to edit, arrows move, Esc quits.\n\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));

  // typing starts at the cursor's initial position (0,0): before "Otter"
  for (int i = 0; i < 3; ++i)
    otter::sdl::push_text_input("hi ");
  otter::sdl::push_text_input("世界");
  // backspace right after typing removes the last typed character (界)
  otter::sdl::push_key(Key::backspace);
  otter::sdl::push_key(Key::end);
  otter::sdl::push_key(Key::enter);
  otter::sdl::push_text_input("tail");
  push_save(); // chord C-x C-s // save: the close guard then lets quit through
  otter::sdl::push_quit();

  REQUIRE(app.run() == 0);

  const auto &doc = app.document();
  const std::string text = text_of(doc);

  CHECK(text.find("hi hi hi ") == 0); // typed at line start
  CHECK(text.find("Otter — an SDL3") != std::string::npos); // seed intact
  CHECK(text.find("世") != std::string::npos);              // CJK landed
  CHECK(text.find("界") == std::string::npos); // backspace removed 界
  // enter split line 0 after the (edited) head; "tail" opens line 1
  CHECK(text.find("\ntail") != std::string::npos);
  CHECK(doc.line_count() == 5); // 4 seed lines + 1 split
  CHECK(app.editor().cursor().line(app.document()) == 1);
}

TEST_CASE("a UTF-8 file name opens and saves through the app seam") {
  REQUIRE(g_dummy_env);
  // The internal path seam is UTF-8 on every platform (platform::path_to_utf8
  // / path_from_utf8). On Windows the old ANSI-code-page round trip named a
  // different file (or failed outright), so this case is the regression pin
  // for non-ASCII names on all three platforms.
  const std::string dir = otter::test::fresh_temp_dir("otter_app_utf8_name");
  std::filesystem::create_directories(dir);
  // "目录 文档.txt" as UTF-8 bytes.
  const std::string path =
      dir + "/\xE7\x9B\xAE\xE5\xBD\x95 \xE6\x96\x87\xE6\xA1\xA3.txt";
  {
    std::ofstream out(otter::platform::path_from_utf8(path), std::ios::binary);
    REQUIRE(out.good());
    out << "one\n";
  }

  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  CHECK(app.session_path() == path);

  otter::sdl::push_text_input("two");
  otter::sdl::push_key(Key::enter);
  push_save();
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  const auto saved = otter::file::read_all(path);
  REQUIRE(saved);
  CHECK(*saved == "two\none\n");
}

TEST_CASE("backspace at column zero joins lines") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_join_test.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "Otter — an SDL3 code editor in the making.\n"
        << "\xe7\xbc\x96\xe8\xbe\x91\xe5\x99\xa8: "
        << "type to edit, arrows move, Esc quits.\n\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));

  otter::sdl::push_key(Key::down);      // (0,0) -> (1,0): column kept
  otter::sdl::push_key(Key::backspace); // join line 1 into line 0
  push_save(); // chord C-x C-s // save: the close guard then lets quit through
  otter::sdl::push_quit();

  REQUIRE(app.run() == 0);

  const auto &doc = app.document();
  CHECK(doc.line_count() == 3); // 4 seed lines - 1 join
  CHECK(text_of(doc).find("making.编辑器") != std::string::npos);
  CHECK(app.editor().cursor().line(app.document()) ==
        0); // caret at the junction
}

TEST_CASE("ctrl-alt-down adds a cursor below") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_multicursor_test.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "abc\ndef\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));

  otter::sdl::push_raw_key(otter::key::kDown, false, true, /*alt=*/true);
  otter::sdl::push_text_input("Q");
  push_save();
  otter::sdl::push_quit();

  REQUIRE(app.run() == 0);
  CHECK(text_of(app.document()) == "Qabc\nQdef\n");
  CHECK(app.editor().cursor_count() == 2);
}

TEST_CASE("ctrl-shift-d selects the next occurrence") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_wordnext_test.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo bar foo\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));

  otter::sdl::push_raw_key('d', true, /*ctrl=*/true); // select first "foo"
  otter::sdl::push_raw_key('d', true, true);          // add the second
  otter::sdl::push_text_input("X");
  push_save();
  otter::sdl::push_quit();

  REQUIRE(app.run() == 0);
  CHECK(text_of(app.document()) == "X bar X\n");
  CHECK(app.editor().cursor_count() == 2);
}

TEST_CASE("mouse wheel scrolls without editing") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_wheel_test.txt");
  {
    std::ofstream out(path, std::ios::binary);
    for (int i = 0; i < 400; ++i)
      out << "wheel line " << i << "\n";
  }

  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  const std::size_t before_bytes = app.document().byte_length();

  // fractional trackpad motion: 0.4 * 3 lines/unit accumulates; after two
  // events 2.4 -> 2 whole lines down (wheel_y<0 = view later content)
  otter::sdl::push_wheel(-0.4f);
  otter::sdl::push_wheel(-0.4f);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK(app.viewport().first_line() == 2);
  CHECK(app.document().byte_length() == before_bytes); // no edits

  // FLIPPED normalization: raw +1 flipped behaves like -1 normal
  // (natural scrolling: flick "up" views later content) -> 3 lines down
  App app2;
  otter::test::hide_files_panel(app2);
  REQUIRE(app2.load_file(path));
  otter::sdl::push_wheel(1.0f, true);
  otter::sdl::push_quit();
  REQUIRE(app2.run() == 0);
  CHECK(app2.viewport().first_line() == 3);

  // ...and flipped -1 scrolls up, clamping at the top
  App app4;
  otter::test::hide_files_panel(app4);
  REQUIRE(app4.load_file(path));
  otter::sdl::push_wheel(-1.0f, true);
  otter::sdl::push_quit();
  REQUIRE(app4.run() == 0);
  CHECK(app4.viewport().first_line() == 0);

  // huge single scroll clamps at line_count - rows
  App app3;
  otter::test::hide_files_panel(app3);
  REQUIRE(app3.load_file(path));
  otter::sdl::push_wheel(-1000.0f);
  otter::sdl::push_quit();
  REQUIRE(app3.run() == 0);
  const std::size_t rows = app3.viewport().visible_rows();
  CHECK(app3.viewport().first_line() == app3.document().line_count() - rows);
  CHECK(app3.editor().cursor().line(app3.document()) ==
        0); // caret untouched by wheel

  // after browsing past the caret, the next caret move snaps the view back
  App app6;
  otter::test::hide_files_panel(app6);
  REQUIRE(app6.load_file(path));
  otter::sdl::push_wheel(-1000.0f);
  otter::sdl::push_key(Key::down);
  otter::sdl::push_quit();
  REQUIRE(app6.run() == 0);
  CHECK(app6.editor().cursor().line(app6.document()) == 1);
  CHECK(app6.viewport().first_line() <= 1);
}

TEST_CASE("mouse click places the caret in the scrolled view") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_click_test.txt");
  {
    std::ofstream out(path, std::ios::binary);
    for (int i = 0; i < 400; ++i)
      out << "wheel line " << i << "\n";
  }

  // scroll away, then click the first visible row in the left margin: the
  // caret must land on first_line + 0, not absolute row 0
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  otter::sdl::push_wheel(-10.5f); // 10.5 units * 3 lines = 31.5 -> 31 down
  otter::sdl::push_mouse_button(35.0f, first_row_y(app));
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  CHECK(app.viewport().first_line() == 31);
  CHECK(app.editor().cursor().line(app.document()) == 31);
  CHECK(app.editor().cursor().char_col(app.document()) == 0);

  // far right: the caret sits at end-of-line (13 chars)
  App app2;
  otter::test::hide_files_panel(app2);
  REQUIRE(app2.load_file(path));
  otter::sdl::push_wheel(-10.5f);
  otter::sdl::push_mouse_button(2000.0f, first_row_y(app2));
  otter::sdl::push_quit();
  REQUIRE(app2.run() == 0);
  CHECK(app2.editor().cursor().line(app2.document()) == 31);
  CHECK(app2.editor().cursor().char_col(app2.document()) == 13);

  // bottom-margin click on a short doc clamps onto the last line (y=690 is
  // still inside the content area; the status bar starts at 720-24=696, and
  // a press there must not move the caret)
  const std::string short_path =
      otter::test::temp_path("otter_click_short.txt");
  {
    std::ofstream out(short_path, std::ios::binary);
    out << "alpha\n第二行\nomega\n";
  }
  App app3;
  otter::test::hide_files_panel(app3);
  REQUIRE(app3.load_file(short_path));
  otter::sdl::push_mouse_button(100.0f, 690.0f);
  otter::sdl::push_quit();
  REQUIRE(app3.run() == 0);
  CHECK(app3.editor().cursor().line(app3.document()) ==
        3); // implied empty last line
  CHECK(app3.editor().cursor().char_col(app3.document()) == 0);
}

TEST_CASE("mouse selection: drag, double click, triple click, shift keys") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_sel_test.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo bar baz\nsecond line\n";
  }

  // drag across line 0: press at column 0, drag to the far right, release
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  const std::size_t before = app.document().byte_length();
  otter::sdl::push_mouse_button(35.0f, first_row_y(app));
  otter::sdl::push_mouse_motion(2000.0f, first_row_y(app));
  otter::sdl::push_mouse_button(35.0f, first_row_y(app), 1, false);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  CHECK(app.editor().selection_range().first == 0);
  CHECK(app.editor().selection_range().second == 11); // "foo bar baz"
  CHECK(app.document().byte_length() == before);      // no edits

  // triple click grabs line 0 including its newline
  App app2;
  otter::test::hide_files_panel(app2);
  REQUIRE(app2.load_file(path));
  otter::sdl::push_mouse_button(2000.0f, first_row_y(app2), 3);
  otter::sdl::push_quit();
  REQUIRE(app2.run() == 0);
  CHECK(app2.editor().selection_range().first == 0);
  CHECK(app2.editor().selection_range().second == 12);

  // double click at the far right picks the last word run
  App app3;
  otter::test::hide_files_panel(app3);
  REQUIRE(app3.load_file(path));
  otter::sdl::push_mouse_button(2000.0f, first_row_y(app3), 2);
  otter::sdl::push_quit();
  REQUIRE(app3.run() == 0);
  CHECK(app3.editor().selection_range().first == 8); // "baz"
  CHECK(app3.editor().selection_range().second == 11);

  // shift+down extends from the click anchor, then typing replaces
  App app4;
  otter::test::hide_files_panel(app4);
  REQUIRE(app4.load_file(path));
  otter::sdl::push_mouse_button(35.0f, first_row_y(app4)); // caret (0,0)
  otter::sdl::push_key(Key::down, /*shift=*/true);
  otter::sdl::push_quit();
  REQUIRE(app4.run() == 0);
  CHECK(app4.editor().selection_range().first == 0);
  CHECK(app4.editor().selection_range().second == 12); // (1,0)

  App app5;
  otter::test::hide_files_panel(app5);
  REQUIRE(app5.load_file(path));
  otter::sdl::push_mouse_button(35.0f, 45.0f);
  otter::sdl::push_key(Key::down, /*shift=*/true);
  otter::sdl::push_text_input("Z");
  push_save(); // chord C-x C-s // save: the close guard then lets quit through
  otter::sdl::push_quit();
  REQUIRE(app5.run() == 0);
  CHECK(app5.editor().has_selection() == false);
  CHECK(text_of(app5.document()) == "Zsecond line\n");
}

TEST_CASE("block selection: alt-shift drag materializes per-line selections") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_block_sel.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "alpha\nsecond line\nthird\nfourth\n";
  }
  // Column-precision drag endpoints without hard-coding font metrics:
  // place the caret at a byte before run(); the pre-loop draw paints the
  // caret bar and caret_rect() reports its pixel, which byte_at maps back
  // to the same boundary (the half-glyph rule). Every probe finishes
  // BEFORE a gesture App opens the same file: a second App opening the
  // path while one holds its undo-history lock corrupts that session's
  // quit path (the lock is per-process), so probes come first.
  const auto caret_pixel = [](const std::string &file, std::size_t byte) {
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.load_file(file));
    REQUIRE(app.editor().on_click(byte));
    otter::sdl::push_quit();
    REQUIRE(app.run() == 0);
    const std::optional<otter::ui::Rect> &bar = app.editor_panel().caret_rect();
    REQUIRE(bar.has_value());
    return std::pair{bar->x, bar->y};
  };

  // Plain rect over rows 1..3: anchor at line 1 column 4, far-right drag
  // ends at "fourth"'s EOL column (6). Lines clip to the rect columns; the
  // short "third" reaches its line end.
  const auto [ax, ay] = caret_pixel(path, 10); // line 1, column 4
  const auto [mx, my] = caret_pixel(path, 28); // line 3, column 4: row y
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  otter::sdl::push_mouse_button(ax, ay, 1, true,
                                otter::key::mod_alt | otter::key::mod_shift);
  otter::sdl::push_mouse_motion(2000.0f, my);
  otter::sdl::push_mouse_button(ax, ay, 1, false);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  REQUIRE(app.editor().cursor_count() == 3);
  CHECK(app.editor().selections()[0].range(app.document()) ==
        std::pair{std::size_t{10}, std::size_t{12}});
  CHECK(app.editor().selections()[1].range(app.document()) ==
        std::pair{std::size_t{22}, std::size_t{23}});
  CHECK(app.editor().selections()[2].range(app.document()) ==
        std::pair{std::size_t{28}, std::size_t{30}});
  // The block copy joins the per-line parts with '\n' (charwise).
  CHECK(app.editor().copy_selection() ==
        std::optional<std::string>("nd\nd\nth"));

  // Release without a drag: the zero-size block collapses to the alt+click
  // cursor contract: an extra caret at the pressed byte.
  App app2;
  otter::test::hide_files_panel(app2);
  REQUIRE(app2.load_file(path));
  otter::sdl::push_mouse_button(ax, ay, 1, true,
                                otter::key::mod_alt | otter::key::mod_shift);
  otter::sdl::push_mouse_button(ax, ay, 1, false);
  otter::sdl::push_quit();
  REQUIRE(app2.run() == 0);
  CHECK(app2.editor().cursor_count() == 2);
  CHECK(app2.editor().selections()[1].caret.byte() == 10);

  // Esc mid-drag: the preview drops and nothing was recorded (the block
  // gesture is not an edit, so no undo step exists to replay).
  App app3;
  otter::test::hide_files_panel(app3);
  REQUIRE(app3.load_file(path));
  otter::sdl::push_mouse_button(ax, ay, 1, true,
                                otter::key::mod_alt | otter::key::mod_shift);
  otter::sdl::push_mouse_motion(2000.0f, my);
  otter::sdl::push_raw_key(otter::key::kEsc);
  otter::sdl::push_quit();
  REQUIRE(app3.run() == 0);
  CHECK_FALSE(app3.editor().has_selection());
  CHECK_FALSE(app3.editor().undo());
  CHECK(text_of(app3.document()) == "alpha\nsecond line\nthird\nfourth\n");

  // Block cut: the delete lands in the small register charwise (each part
  // stays inside its line) and the unnamed register mirrors it.
  App app4;
  otter::test::hide_files_panel(app4);
  REQUIRE(app4.load_file(path));
  otter::sdl::push_mouse_button(ax, ay, 1, true,
                                otter::key::mod_alt | otter::key::mod_shift);
  otter::sdl::push_mouse_motion(2000.0f, my);
  push_cut();
  push_save(); // chord C-x C-s: the close guard then lets quit through
  otter::sdl::push_quit();
  REQUIRE(app4.run() == 0);
  // The register keeps the per-line PARTS raw (the newlines belong to the
  // document, not the fragments), so the join reads back without '\n'.
  CHECK(app4.editor().register_text(11) == "nddth");
  CHECK_FALSE(app4.editor().unnamed_register().linewise);
  CHECK(text_of(app4.document()) == "alpha\nseco line\nthir\nfour\n");

  // app4 saved its cut, so the fixture is re-seeded for this session; the
  // extras go through the event stream (M-x), so the paste lands at the
  // primary lane only and reads back the register's parts verbatim.
  {
    std::ofstream out(path, std::ios::binary);
    out << "alpha\nsecond line\nthird\nfourth\n";
  }
  App app5;
  otter::test::hide_files_panel(app5);
  REQUIRE(app5.load_file(path));
  otter::sdl::push_mouse_button(ax, ay, 1, true,
                                otter::key::mod_alt | otter::key::mod_shift);
  otter::sdl::push_mouse_motion(2000.0f, my);
  push_cut();
  push_alt_x();
  otter::sdl::push_text_input("clear_extra_cursors");
  otter::sdl::push_key(Key::enter);
  push_paste();
  push_save();
  otter::sdl::push_quit();
  REQUIRE(app5.run() == 0);
  CHECK(text_of(app5.document()) == "alpha\nseconddth line\nthir\nfour\n");

  // A line ending at/before the rect's left column contributes nothing.
  const std::string path2 = otter::test::temp_path("otter_block_skip.txt");
  {
    std::ofstream out(path2, std::ios::binary);
    out << "longest line\nmid\nthird\n";
  }
  const auto [ax6, ay6] = caret_pixel(path2, 4);  // line 0, column 4
  const auto [mx6, my6] = caret_pixel(path2, 21); // line 2, column 4: row y
  App app6;
  otter::test::hide_files_panel(app6);
  REQUIRE(app6.load_file(path2));
  otter::sdl::push_mouse_button(ax6, ay6, 1, true,
                                otter::key::mod_alt | otter::key::mod_shift);
  otter::sdl::push_mouse_motion(2000.0f, my6);
  otter::sdl::push_mouse_button(ax6, ay6, 1, false);
  otter::sdl::push_quit();
  REQUIRE(app6.run() == 0);
  REQUIRE(app6.editor().cursor_count() == 2); // "mid" is skipped
  CHECK(app6.editor().selections()[0].range(app6.document()) ==
        std::pair{std::size_t{4}, std::size_t{5}});
  CHECK(app6.editor().selections()[1].range(app6.document()) ==
        std::pair{std::size_t{21}, std::size_t{22}});

  // A rect over tab-indented lines starts at the tab byte (stop-aligned)
  // and keeps each line's column window in the expanded model.
  const std::string path3 = otter::test::temp_path("otter_block_tab.txt");
  {
    std::ofstream out(path3, std::ios::binary);
    out << "ab\tcd\nef\tgh\n";
  }
  const auto [ax7, ay7] = caret_pixel(path3, 2);  // line 0: the tab byte
  const auto [mx7, my7] = caret_pixel(path3, 10); // line 1: column 5
  App app7;
  otter::test::hide_files_panel(app7);
  REQUIRE(app7.load_file(path3));
  otter::sdl::push_mouse_button(ax7, ay7, 1, true,
                                otter::key::mod_alt | otter::key::mod_shift);
  otter::sdl::push_mouse_motion(mx7, my7);
  otter::sdl::push_mouse_button(ax7, ay7, 1, false);
  otter::sdl::push_quit();
  REQUIRE(app7.run() == 0);
  REQUIRE(app7.editor().cursor_count() == 2);
  CHECK(app7.editor().selections()[0].range(app7.document()) ==
        std::pair{std::size_t{2}, std::size_t{4}});
  CHECK(app7.editor().selections()[1].range(app7.document()) ==
        std::pair{std::size_t{8}, std::size_t{10}});
  CHECK(app7.editor().copy_selection() ==
        std::optional<std::string>("\tc\n\tg"));
}

TEST_CASE("clipboard: copy, cut and paste through the event loop") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_clip_test.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo bar baz\nsecond line\n";
  }

  // copy the dragged selection: it lands in the registers; the system
  // clipboard only mirrors when clipboard_sync is on (default off)
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  otter::sdl::push_mouse_button(35.0f, 45.0f);
  otter::sdl::push_mouse_motion(2000.0f, 45.0f);
  push_copy();
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  CHECK(app.editor().register_text(0) == "foo bar baz");
  CHECK(app.editor().register_text(1) == "foo bar baz"); // the yank reg
  CHECK(otter::sdl::clipboard_text().empty());           // sync off by default

  // cut the double-clicked word run: the register carries the deleted
  // text, and clipboard_sync on mirrors it to the system clipboard
  App app2;
  otter::test::hide_files_panel(app2);
  REQUIRE(app2.load_file(path));
  app2.set_clipboard_sync(true);
  otter::sdl::push_mouse_button(2000.0f, 45.0f, 2); // "baz"
  push_cut();
  push_save(); // chord C-x C-s // save: the close guard then lets quit through
  otter::sdl::push_quit();
  REQUIRE(app2.run() == 0);
  CHECK(app2.editor().register_text(0) == "baz"); // unnamed mirrors it
  CHECK(otter::sdl::clipboard_text() == "baz");
  CHECK(text_of(app2.document()) == "foo bar \nsecond line\n");

  // paste reads the unnamed register, not the clipboard: a fresh session
  // starts empty, so this paste is a no-op (the register dies with app2).
  // Re-seed first: app2 saved its cut back to the shared file.
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo bar baz\nsecond line\n";
  }
  App app3;
  otter::test::hide_files_panel(app3);
  REQUIRE(app3.load_file(path));
  push_paste(); // caret (0,0): empty register, nothing pasted
  push_save();  // chord C-x C-s
  otter::sdl::push_quit();
  REQUIRE(app3.run() == 0);
  CHECK(text_of(app3.document()) == "foo bar baz\nsecond line\n");

  // the register roundtrip inside one session: cut the first word, paste
  // it back (the register is session state — no system clipboard needed)
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo bar baz\nsecond line\n";
  }
  App app4;
  otter::test::hide_files_panel(app4);
  REQUIRE(app4.load_file(path));
  otter::sdl::push_mouse_button(35.0f, 45.0f, 2); // "foo"
  push_cut();
  push_paste();
  push_save(); // the cut+paste pair still marks the buffer dirty
  otter::sdl::push_quit();
  REQUIRE(app4.run() == 0);
  CHECK(text_of(app4.document()) == "foo bar baz\nsecond line\n");
}

TEST_CASE("undo/redo through the event loop") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_undo_test.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo bar baz\nsecond line\n";
  }

  // Each App owns the file's undo journal while it lives; scopes keep the
  // sessions sequential (a real app opens one file at a time).
  {
    // cut the dragged line, then undo restores it
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.load_file(path));
    otter::sdl::push_mouse_button(35.0f, 45.0f);
    otter::sdl::push_mouse_motion(2000.0f, 45.0f);
    push_cut();
    push_undo();
    push_save(); // chord C-x C-s // save: the close guard then lets quit
    otter::sdl::push_quit();
    REQUIRE(app.run() == 0);
    CHECK(text_of(app.document()) == "foo bar baz\nsecond line\n");
  }

  {
    // ...and ctrl+shift+z (redo) removes it again
    App app2;
    otter::test::hide_files_panel(app2);
    REQUIRE(app2.load_file(path));
    otter::sdl::push_mouse_button(35.0f, 45.0f);
    otter::sdl::push_mouse_motion(2000.0f, 45.0f);
    push_cut();
    push_undo();
    push_redo();
    push_save(); // chord C-x C-s // save: the close guard then lets quit
    otter::sdl::push_quit();
    REQUIRE(app2.run() == 0);
    CHECK(text_of(app2.document()) == "\nsecond line\n");
  }

  // redo on a fresh document is a no-op (re-seed: app2 saved over it)
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo bar baz\nsecond line\n";
  }
  {
    App app3;
    otter::test::hide_files_panel(app3);
    REQUIRE(app3.load_file(path));
    push_redo();
    otter::sdl::push_quit();
    REQUIRE(app3.run() == 0);
    CHECK(text_of(app3.document()) == "foo bar baz\nsecond line\n");
  }
}

TEST_CASE("load_file replaces the document and skips the demo seed") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_load_test.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "alpha\n第二行\nomega\n";
  }

  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  const auto &doc = app.document();
  CHECK(doc.line_count() == 4); // 3 lines + implied last
  CHECK(text_of(doc).find("第二行") != std::string::npos);
  CHECK(text_of(doc).find("Otter — an SDL3") ==
        std::string::npos); // demo seed suppressed

  // a missing file leaves the document untouched
  App app2;
  otter::test::hide_files_panel(app2);
  CHECK_FALSE(
      app2.load_file(otter::test::temp_path("otter_no_such_file_zz.txt")));
}

TEST_CASE("an empty file loaded before run is not seeded with the demo text") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_empty_seed.txt");
  {
    std::ofstream out(path, std::ios::binary);
  }

  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path)); // main.cpp adopted an empty file
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK(app.document().byte_length() == 0);
  CHECK_FALSE(app.document().modified());
}

TEST_CASE("load_file opens a new tab beside a dirty buffer") {
  REQUIRE(g_dummy_env);
  const std::string path_a =
      otter::test::write_file("otter_dirty_load_a.txt", "alpha\n");
  const std::string path_b =
      otter::test::write_file("otter_dirty_load_b.txt", "beta\n");

  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path_a));
  // pushed events are not processed until run(), so dirty the buffer
  // through the editor directly to probe the tab list now
  REQUIRE(app.editor().on_text_input("X"));
  CHECK(text_of(app.document()) == "Xalpha\n");
  REQUIRE(app.load_file(path_b)); // a NEW tab takes the file...
  CHECK(app.tab_count() == 2);
  CHECK(text_of(app.document()) == "beta\n"); // ...and becomes active
  REQUIRE(app.switch_tab(0)); // the dirty buffer is untouched behind it
  CHECK(text_of(app.document()) == "Xalpha\n");
  CHECK_FALSE(app.close_tab(0)); // dirty: the close card replaces the refusal
  CHECK(app.popup_count() == 1);
  app.popup_run_action(2); // Cancel: the tab keeps its edits
  CHECK(app.tab_count() == 2);

  push_forget(); // leave, discarding the edit
  REQUIRE(app.run() == 0);
  CHECK(app.tab_document(0).modified()); // the buffer bytes are untouched
}

#ifndef _WIN32
TEST_CASE("a failed save keeps the document dirty and the file intact") {
  REQUIRE(g_dummy_env);
  if (::geteuid() == 0)
    return; // root ignores the directory mode: the write cannot fail

  otter::test::Scoped_unwritable_dir guard("otter_save_fail_dir");

  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(guard.file()));
  guard.block_writes();

  otter::sdl::push_text_input("X"); // dirty
  push_save();                      // C-x C-s: the write fails
  push_forget();                    // the failed write re-asks, not quits
  // Once the save has failed the guard re-asks; a quit_forget with no save
  // in flight then discards the edit and exits.
  std::atomic<bool> done{false};
  std::thread reissue = otter::test::keep_offering_forget(done);
  const int rc = app.run();
  done = true;
  reissue.join();
  REQUIRE(rc == 0);

  CHECK(app.document().modified());
  std::string on_disk;
  {
    std::ifstream in(guard.file(), std::ios::binary);
    std::getline(in, on_disk);
  }
  CHECK(on_disk == "original");
  bool temp_left = false;
  for (const auto &entry : std::filesystem::directory_iterator(guard.dir()))
    if (entry.path().filename().string().find(otter::file::kTemp_infix) !=
        std::string::npos)
      temp_left = true;
  CHECK_FALSE(temp_left);
}

TEST_CASE("a failed save offers a retry action that dismisses the error and "
          "re-runs the save") {
  REQUIRE(g_dummy_env);
  if (::geteuid() == 0)
    return; // root ignores the directory mode: the write cannot fail

  otter::test::Scoped_unwritable_dir guard("otter_save_retry_dir");

  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(guard.file()));
  guard.block_writes();

  otter::sdl::push_text_input("X"); // dirty
  push_save();                      // C-x C-s: the write fails
  // The failure is asynchronous: once the error is posted the action card
  // joins the surface. Unlock the directory, answer it with "1" (Retry
  // save), wait for the retried write, then quit (the buffer is clean now).
  std::atomic<bool> done{false};
  std::thread retry([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    guard.make_writable();
    if (!done.load(std::memory_order_relaxed))
      otter::sdl::push_raw_key('1');
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    if (!done.load(std::memory_order_relaxed))
      push_quit_cmd();
  });
  const int rc = app.run();
  done = true;
  retry.join();
  REQUIRE(rc == 0);

  // The retry dismissed the sticky failure it answered; the completed write
  // then posted its own success toast.
  const otter::app::Message *toast = app.notifications().current();
  REQUIRE(toast != nullptr);
  CHECK(toast->text == "Saved");
  CHECK(toast->severity == otter::app::Severity::success);
  // ...and the card is gone (answering closes it).
  CHECK(app.popup_count() == 0);
  // The retried write landed the snapshot.
  CHECK_FALSE(app.document().modified());
  std::string on_disk;
  {
    std::ifstream in(guard.file(), std::ios::binary);
    std::getline(in, on_disk);
  }
  CHECK(on_disk == "Xoriginal");
}
#endif

TEST_CASE("a save snapshots the buffer; later edits stay unsaved") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_snapshot_save.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "original\n";
  }

  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  otter::sdl::push_text_input("X"); // part of the snapshot
  push_save();                      // starts the background write
  otter::sdl::push_text_input("Y"); // lands after the snapshot
  push_forget();                    // re-asks: the buffer is not the snapshot
  // Once the save lands the guard re-asks, so keep issuing quit_forget
  // until one arrives with no save in flight (the loop is busy until then).
  std::atomic<bool> done{false};
  std::thread reissue = otter::test::keep_offering_forget(done);
  const int rc = app.run();
  done = true;
  reissue.join();
  REQUIRE(rc == 0);

  // the buffer kept the later edit; the file holds only the snapshot
  CHECK(text_of(app.document()) == "XYoriginal\n");
  CHECK(app.document().modified());
  std::string on_disk;
  {
    std::ifstream in(path, std::ios::binary);
    std::getline(in, on_disk);
  }
  CHECK(on_disk == "Xoriginal");

  { // reopening shows the snapshot bytes, not the later edit
    App reopened;
    otter::test::hide_files_panel(reopened);
    REQUIRE(reopened.load_file(path));
    CHECK(text_of(reopened.document()) == "Xoriginal\n");
  }
}

TEST_CASE("an edit made after quit_forget is saved, not lost with the race") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_forget_race.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "base\n";
  }

  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  otter::sdl::push_text_input("A"); // part of the sealed snapshot
  push_save();                      // the background write starts here
  push_forget();                    // quit_forget names that snapshot
  // Queued behind the chord above, so it lands while the write is still in
  // flight: the snapshot cannot carry it. The app must not exit when the
  // write lands (that would silently lose this edit), so reissue the save
  // until it carries the edit; the quit then exits once that save is clean.
  otter::sdl::push_text_input("B");
  std::atomic<bool> done{false};
  std::thread reissue([&] {
    while (!done.load(std::memory_order_relaxed)) {
      std::this_thread::sleep_for(std::chrono::milliseconds(25));
      if (done.load(std::memory_order_relaxed))
        break;
      push_save();     // C-x C-s: refused while the previous write runs
      push_quit_cmd(); // C-x C-c: exits after the reissued save completes
    }
  });
  REQUIRE(app.run() == 0);
  done = true;
  reissue.join();

  CHECK(text_of(app.document()) == "ABbase\n");
  CHECK_FALSE(app.document().modified());
  std::string on_disk;
  {
    std::ifstream in(path, std::ios::binary);
    std::getline(in, on_disk);
  }
  // pre-fix the app quit at the first save's completion: disk held "Abase"
  CHECK(on_disk == "ABbase");
}

TEST_CASE("close guard blocks unsaved changes; ctrl+s saves to disk") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_guard_test.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "original\n";
  }

  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  otter::sdl::push_text_input("X"); // dirty
  otter::sdl::push_quit();          // refused by the close guard
  push_save();                      // saves to the session's path
  otter::sdl::push_quit();          // clean now: exits
  REQUIRE(app.run() == 0);
  // if the guard were broken, the FIRST quit would exit before the save
  // ran and the disk would still hold the original content
  std::string on_disk;
  {
    std::ifstream in(path, std::ios::binary);
    std::getline(in, on_disk);
  }
  CHECK(on_disk == "Xoriginal");
  CHECK_FALSE(app.document().modified());
}

// -- keymap dispatch ---------------------------------------------------------

TEST_CASE("default bindings load: base and mx wiring; modal keys are plugin "
          "territory") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  const auto bound = [&](const char *seq) {
    return app.base_keymap().lookup(otter::test::seq_of(seq));
  };
  const auto named = [&](const char *n) {
    const auto *cmd = app.commands().find_by_name(n);
    REQUIRE(cmd != nullptr);
    return cmd->id;
  };
  // Emacs-first base survives the plugin split
  CHECK(bound("ctrl-x ctrl-s").value() == named("save_file"));
  CHECK(bound("ctrl-w").value() == named("cut_selection"));
  CHECK(bound("ctrl-/").value() == named("undo"));
  CHECK(bound("<esc>").value() == named("cancel"));
  CHECK(bound("alt-x").value() == named("open_mx"));
  // the engine adds the selection-shape and mode-return primitives
  CHECK(app.commands().find_by_name("select_line") != nullptr);
  CHECK(app.commands().find_by_name("select_charwise") != nullptr);
  CHECK(app.commands().find_by_name("switch_back") != nullptr);
  // vim-specialized combos are GONE from the engine
  CHECK(app.commands().find_by_name("open_line_below") == nullptr);
  CHECK(app.commands().find_by_name("append_and_exit") == nullptr);
  CHECK(app.commands().find_by_name("change_selection") == nullptr);
  CHECK(app.commands().find_by_name("yank_selection") == nullptr);
  // the mx echo line keeps its vocabulary (engine mechanism)
  const auto *mx = app.states().find("mx");
  REQUIRE(mx != nullptr);
  CHECK(mx->keymap.lookup(otter::test::seq_of("ctrl-n")).value() ==
        named("panel_next"));
  // no modal states without the plugin: zero states is the baseline
  CHECK(app.states().find("normal") == nullptr);
  CHECK(app.states().find("insert") == nullptr);
  CHECK(app.states().active() == nullptr);
}

// The built-in command catalog is a data table: setup_keymap turns one
// table into the registry rows (D2 command table). This pin freezes the
// table's content — name/category/description, sorted by name — so a
// conversion that loses, renames, re-classifies or re-describes a row
// fails here first. The base keymap chords themselves are pinned by the
// case above; handler behaviour is pinned by the dispatch suites.
// The window focus state reaches every pane view: an unfocused window
// flags its views, and the caret's hollow rule reads the flag (the paint
// itself is pixel-level; the flag is the contract the paint consumes).
TEST_CASE("built-in command catalog matches the golden") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);

  std::string dump;
  for (const otter::command::Command *cmd : app.commands().all()) {
    // Every row must carry a handler: a row that lost its closure would
    // bind fine and no-op at the key.
    REQUIRE_MESSAGE(static_cast<bool>(cmd->handler), "no handler: ",
                    cmd->name);
    dump += cmd->name;
    dump += '\t';
    dump += cmd->category;
    dump += '\t';
    dump += cmd->description;
    dump += '\n';
  }
  static constexpr std::string_view golden = R"GOLD(add_cursor_above	edit	Add a cursor on the line above
add_cursor_below	edit	Add a cursor on the line below
browser_accept	browser	File manager: enter the directory / open the file
browser_backspace	browser	File manager: erase the filter (or go up)
browser_choose	browser	Workspace chooser: use the viewed directory
browser_up	browser	File manager: go to the parent directory
cancel	app	Esc: clear extra cursors, selection or notice
clear_extra_cursors	edit	Drop every cursor but the primary
clear_selection	edit	Drop the selection, keep the caret
copy_selection	clipboard	Copy the selection to the clipboard
cut_selection	clipboard	Cut the selection to the register
dashboard_activate	dashboard	Dashboard: run the selected row
dashboard_next	dashboard	Dashboard: select the next row
dashboard_prev	dashboard	Dashboard: select the previous row
delete_char_back	edit	Delete the character before the caret
delete_char_fwd	edit	Delete the character at the caret
delete_line	edit	Delete the current line
delete_selection	edit	Delete the selection
delete_to_line_end	edit	Delete to end of line (join at end of line)
delete_word_forward	edit	Delete to the next word start
dismiss_message_card	app	Message card: close
exit_state	app	Leave the active mode (back to typing)
extend_char_left	edit	Extend selection left
extend_char_right	edit	Extend selection right
extend_doc_end	edit	Extend selection to the document end
extend_doc_start	edit	Extend selection to the document start
extend_line_down	edit	Extend selection down
extend_line_end	edit	Extend selection to end of line
extend_line_smart_start	edit	Extend selection to the line's first non-blank
extend_line_start	edit	Extend selection to start of line
extend_line_up	edit	Extend selection up
extend_word_backward	edit	Extend selection to the previous word start
extend_word_end	edit	Extend selection to the word end
extend_word_end_inclusive	edit	Extend selection through the word's last character
extend_word_forward	edit	Extend selection to the next word start
file_copy	panel	Copy the selected file
file_delete	panel	Delete the selected file (with confirmation)
file_move	panel	Move or rename the selected file
file_new	panel	Create a file next to the selection
file_new_dir	panel	Create a directory next to the selection
file_rename	panel	Rename the selected file or directory
filetree_menu	mouse	Open the context menu for the row under the pointer
focus_editor	panel	Focus the editor body
focus_files	panel	Focus the file tree
focus_next_panel	panel	Focus the next visible panel
focus_prev_panel	panel	Focus the previous visible panel
fuzzy_find	fuzzy	Find a file by fuzzy name (Ctrl-Shift-P)
git_menu	mouse	Open the git panel context menu for the row under the pointer
git_panel_next_tab	panel	Git panel: activate the next tab
git_panel_open	panel	Git panel: open the selected row
git_panel_prev_tab	panel	Git panel: activate the previous tab
git_panel_toggle	panel	Show or hide the git panel
insert_newline	edit	Insert a newline
insert_tab	edit	Insert a tab (spaces)
join_lines	edit	Join the next line into this one
list_activate	list	Activate the selected row
list_collapse	list	Collapse the selected directory, or jump to its parent
list_expand	list	Expand the selected directory
list_next	list	Select the next row
list_parent	list	Select the parent directory
list_prev	list	Select the previous row
list_scroll_down	list	Scroll the list down one row
list_scroll_up	list	Scroll the list up one row
lsp_code_action	lsp	Show the code actions at the cursor (LSP)
lsp_completion	lsp	Language server completion (Ctrl-Space)
lsp_find_references	lsp	Find references (grr)
lsp_format	lsp	Format the document or the selected range (LSP)
lsp_goto_definition	lsp	Jump to the definition (F12)
lsp_hover	lsp	Show hover information
lsp_hover_or_diagnostic	lsp	Show the diagnostic at the cursor, else hover (K)
lsp_nav_back	lsp	Return to the previous jump position
lsp_rename	lsp	Rename the symbol (LSP)
lsp_signature_help	lsp	Show signature help (LSP)
macro_play_last	macro	Play the last recorded macro (@)
macro_repeat_last	macro	Replay the last macro
macro_toggle_recording	macro	Start or stop recording a macro (q)
merge_accept_both	app	Merge: keep both sides
merge_accept_ours	app	Merge: take our side of the conflict
merge_accept_theirs	app	Merge: take their side
messages	app	Messages: show the recent message history
mouse_add_cursor	mouse	Add a cursor at the pointer
mouse_block_select	mouse	Begin a block (rect) selection at the pointer
mouse_click	mouse	Place the caret at the pointer
mouse_extend_selection	mouse	Extend the selection to the pointer
mouse_select_line	mouse	Select the line at the pointer
mouse_select_word	mouse	Select the word at the pointer
move_char_left	edit	Move left one character
move_char_right	edit	Move right one character
move_doc_end	edit	Move to the end of the document
move_doc_start	edit	Move to the start of the document
move_line_down	edit	Move down one line
move_line_end	edit	Move to end of line
move_line_smart_start	edit	Move to the line's first non-blank
move_line_start	edit	Move to start of line
move_line_up	edit	Move up one line
move_word_backward	edit	Move to the previous word start
move_word_end	edit	Move to the end of the word
move_word_forward	edit	Move to the next word start
nav_back	nav	Return to the previous jump position
nav_forward	nav	Move forward to the next jump position
open_directory	file	Open the current directory
open_file	file	Open a file starting from the workspace
open_file_dialog	file	Open a file (system dialog)
open_mx	app	Execute a command by name (M-x)
open_recent	file	Switch to the most recent other file
output_clear	list	Clear the output panel
output_scroll_bottom	list	Scroll the output panel to the tail
output_scroll_down	list	Scroll the output panel down one row
output_scroll_top	list	Scroll the output panel to the top
output_scroll_up	list	Scroll the output panel up one row
panel_accept	app	Panel: run the highlighted row
panel_backspace	app	Panel: erase the character before the caret
panel_cancel	app	Panel: dismiss
panel_delete	app	Panel: erase the character at the caret
panel_end	app	Panel: query caret to end
panel_home	app	Panel: query caret to start
panel_kill_to_end	app	Panel: erase to the end of the query
panel_left	app	Panel: move the query caret left
panel_next	app	Panel: select the next row
panel_prev	app	Panel: select the previous row
panel_right	app	Panel: move the query caret right
paste	clipboard	Paste the unnamed register at the caret
paste_after	clipboard	Paste the unnamed register at/after the caret (line-wise below)
paste_before	clipboard	Paste before the caret / a line above
plugin_activate	plugins	Plugins: toggle the selected plugin
plugin_install	plugins	Plugins: install a plugin from a local path
plugin_manager	plugins	Plugins: manage installed plugins
plugin_manager_close	plugins	Plugins: close the manager
plugin_next	plugins	Plugins: select the next row
plugin_prev	plugins	Plugins: select the previous row
plugin_reload	plugins	Plugins: reload every plugin
plugin_remove	plugins	Plugins: remove the installed copy
popup_accept	app	detail::Popup: choose the default answer
popup_action_1	app	detail::Popup: choose action 1
popup_action_2	app	detail::Popup: choose action 2
popup_action_3	app	detail::Popup: choose action 3
popup_action_4	app	detail::Popup: choose action 4
popup_action_5	app	detail::Popup: choose action 5
popup_action_6	app	detail::Popup: choose action 6
popup_action_7	app	detail::Popup: choose action 7
popup_action_8	app	detail::Popup: choose action 8
popup_action_9	app	detail::Popup: choose action 9
popup_action_next	app	detail::Popup: select the next action
popup_action_prev	app	detail::Popup: select the previous action
popup_no	app	detail::Popup: decline
popup_yes	app	detail::Popup: accept
prompt_backspace	app	detail::Prompt: erase the character before the caret
prompt_cancel	app	detail::Prompt: dismiss without submitting
prompt_delete	app	detail::Prompt: erase the character at the caret
prompt_end	app	detail::Prompt: caret to end
prompt_history_next	app	detail::Prompt: recall the next entry
prompt_history_prev	app	detail::Prompt: recall the previous entry
prompt_home	app	detail::Prompt: caret to start
prompt_kill_to_end	app	detail::Prompt: erase from the caret to the end
prompt_left	app	detail::Prompt: move the caret left
prompt_right	app	detail::Prompt: move the caret right
prompt_submit	app	detail::Prompt: submit the edited text
quit	app	Quit (unsaved changes block)
quit_forget	app	Quit now, discarding unsaved changes
redo	history	Redo the undone edit
references_accept	references	References: open the selected hit (rename mode applies)
references_cancel	references	References: dismiss the list
references_click	references	References: select the row under the pointer
references_next	references	References: select the next hit
references_prev	references	References: select the previous hit
remove_last_cursor	edit	Retract the most recently added cursor
rename_apply	references	Rename: apply the rename to every listed occurrence
rename_cancel	references	Rename: dismiss without changing anything
replace	search	Replace the current match
replace_all	search	Replace every match
replace_smart	lsp	Replace: LSP rename when the server supports it
save_file	file	Save the current file
save_file_as	file	Save to a chosen path
save_session	file	Save the session file now
scroll_half_down	view	Scroll the view half a page down
scroll_half_up	view	Scroll the view half a page up
scroll_left	view	Scroll left one column (no wrap)
scroll_line_down	view	Scroll the view down one line
scroll_line_up	view	Scroll the view up one line
scroll_right	view	Scroll right one column (no wrap)
scroll_to_left	view	Scroll back to column 0 (no wrap)
scrollbar_drag	view	Drag the active scrollbar thumb
scrollbar_press_horizontal	view	Jump the horizontal bar thumb to the pointer
scrollbar_press_vertical	view	Jump the vertical bar thumb to the pointer
scrollbar_release	view	End a scrollbar drag
search	search	Search in the document
search_clear	search	Clear the active search
search_next	search	Select the next search match
search_prev	search	Select the previous search match
search_regex	search	Toggle regex (PCRE2) search
search_select_all	search	Select every search match
search_whole_word	search	Toggle whole-word search
select_all	edit	Select the whole document
select_char_backward	edit	Mark the character before the caret
select_char_forward	edit	Mark the character at the caret
select_charwise	edit	Mark by characters (v)
select_line	edit	Mark whole lines from the cursor line (V)
select_word_next	edit	Select the word / add its next occurrence (Ctrl+Shift+D)
switch_back	app	Return to the previous mode
tab_close	tabs	Close the active tab
tab_last	tabs	Switch to the last tab
tab_new	tabs	Open a fresh untitled tab
tab_next	tabs	Switch to the next tab (wraps)
tab_prev	tabs	Switch to the previous tab (wraps)
tab_reopen	tabs	Reopen the most recently closed tab
tab_switch:0	tabs	Switch to tab 1
tab_switch:1	tabs	Switch to tab 2
tab_switch:2	tabs	Switch to tab 3
tab_switch:3	tabs	Switch to tab 4
tab_switch:4	tabs	Switch to tab 5
tab_switch:5	tabs	Switch to tab 6
tab_switch:6	tabs	Switch to tab 7
tab_switch:7	tabs	Switch to tab 8
terminal_close	panel	Terminate the shell and hide the terminal
terminal_copy	list	Copy the terminal selection
terminal_open	panel	Open, focus and start the terminal
terminal_paste	list	Paste the clipboard into the terminal
terminal_restart	panel	Restart the terminal's shell
terminal_scroll_down	list	Scroll the terminal view down
terminal_scroll_page_down	list	Scroll the terminal view a page down
terminal_scroll_page_up	list	Scroll the terminal view a page up
terminal_scroll_up	list	Scroll the terminal view up
toggle_files_panel	panel	Show or hide the file tree
toggle_output_panel	panel	Show or hide the output panel
toggle_terminal_panel	panel	Show or hide the terminal panel
toggle_wrap	view	Toggle soft wrap
undo	history	Undo the last edit
view_center	view	Keep the cursor line centered in the view
viewport_sync_toggle	view	Synchronize scrolling across panes of the same buffer
window_close	panel	Close the focused editor pane
window_focus_down	panel	Focus the editor pane below
window_focus_left	panel	Focus the editor pane to the left
window_focus_right	panel	Focus the editor pane to the right
window_focus_up	panel	Focus the editor pane above
window_next	panel	Focus the next editor pane
window_split_down	panel	Split the focused editor pane stacked
window_split_left	panel	Split the focused editor pane, new pane on the left
window_split_right	panel	Split the focused editor pane side by side
window_split_up	panel	Split the focused editor pane, new pane above
workspace_switch	file	Switch the workspace to another directory
yank_line	clipboard	Copy the current line to the clipboard
)GOLD";
  REQUIRE_MESSAGE(dump == golden, "command catalog changed; current dump:\n",
                  dump);
}

// The redirect surfaces are mutually exclusive: opening one lands its
// state, drops the other surfaces' storage and routes an outgoing
// prompt's cancel exactly once. Pinned seam-level (no event loop) before
// the supersede bodies unify into one body (D3 slice 2).

// The redirect surfaces are mutually exclusive: opening one lands its
// state and drops the other surfaces' storage. Pinned through the
// commands (the layer keys and M-x speak) before the supersede bodies
// unify into one body (D3 slice 2).

// The redirect surfaces are mutually exclusive: opening one lands its
// state and drops the other surfaces' storage. Pinned through the
// commands (the layer keys and M-x speak) before the supersede bodies
// unify into one body (D3 slice 2). M-x is exercised by the config
// suite's run-loop cases: the palette measures name widths, which needs
// the backend a no-run App does not have.
TEST_CASE("redirect surfaces supersede each other predictably") {
  REQUIRE(g_dummy_env);
  Temp_tree tree("otter_redirect_matrix");
  tree.file("alpha.txt", "ALPHA\n");
  App app;
  otter::test::hide_files_panel(app);
  app.set_file_tree_root(tree.root);
  warm_fuzzy_index(app);

  otter::test::run_command(app, "fuzzy_find");
  CHECK(app.states().active_name() == "fuzzy");
  CHECK(app.fuzzy_popup_open());

  otter::test::run_command(app, "search");
  CHECK(app.states().active_name() == "prompt");
  CHECK_FALSE(app.fuzzy_popup_open());

  otter::test::run_command(app, "fuzzy_find");
  CHECK(app.states().active_name() == "fuzzy");

  otter::test::run_command(app, "open_file");
  CHECK(app.states().active_name() == "browser");
  CHECK(app.browser_popup_open());
  CHECK_FALSE(app.fuzzy_popup_open());

  otter::test::run_command(app, "search");
  CHECK(app.states().active_name() == "prompt");
  CHECK_FALSE(app.browser_popup_open());

  otter::test::run_command(app, "open_file");
  CHECK(app.states().active_name() == "browser");

  otter::test::run_command(app, "fuzzy_find");
  CHECK(app.states().active_name() == "fuzzy");
  CHECK_FALSE(app.browser_popup_open());
}




TEST_CASE("open_text_prompt seeds the line and routes submit/cancel") {
  REQUIRE(g_dummy_env);
  {
    App app;
    otter::test::hide_files_panel(app);
    std::string submitted;
    int submits = 0;
    int cancels = 0;
    app.open_text_prompt(
        "Message", "draft",
        [&](const std::string &text) {
          submitted = text;
          ++submits;
        },
        [&] { ++cancels; });
    CHECK(app.prompt_title() == "Message");
    CHECK(app.states().active_name() == "prompt");

    // The seeded text is the starting line; typing appends at its caret and
    // Enter delivers the whole line.
    otter::sdl::push_text_input(" more");
    otter::sdl::push_key(Key::enter);
    otter::sdl::push_quit();
    REQUIRE(app.run() == 0);
    CHECK(submits == 1);
    CHECK(cancels == 0);
    CHECK(submitted == "draft more");
  }
  {
    App app;
    otter::test::hide_files_panel(app);
    int submits = 0;
    int cancels = 0;
    app.open_text_prompt(
        "Message", "draft", [&](const std::string &) { ++submits; },
        [&] { ++cancels; });
    otter::sdl::push_key(Key::escape);
    otter::sdl::push_quit();
    REQUIRE(app.run() == 0);
    CHECK(submits == 0);
    CHECK(cancels == 1);
  }
}

TEST_CASE("open_text_prompt from a cancel hook opens after the switch") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  std::string second_text;
  int second_submits = 0;
  app.open_text_prompt("First", "one", [](const std::string &) {},
                       [&] {
                         // Opening a prompt inside the cancel hook runs
                         // inside the state switch that is exiting the
                         // first one. A direct open would be stamped over
                         // by the outer switch (prompt data under "base");
                         // the request parks and the tick shows it.
                         app.open_text_prompt(
                             "Second", "b",
                             [&](const std::string &text) {
                               second_text = text;
                               ++second_submits;
                             });
                       });
  otter::sdl::push_key(Key::escape);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  app.pump_frame_for_test(); // the service tick drains the queued prompt

  CHECK(app.states().active_name() == "prompt");
  CHECK(app.prompt_title() == "Second");

  // The queued prompt is fully usable: typing reaches it and Enter submits.
  otter::sdl::push_text_input("!");
  otter::sdl::push_key(otter::sdl::Key::enter);
  app.pump_frame_for_test();
  CHECK(app.states().active_name() != "prompt");
  CHECK(second_submits == 1);
  CHECK(second_text == "b!");
}

TEST_CASE("modal plugin: hjkl move and i enters insert") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_normal_test.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  // NORMAL stops SDL text input, so its keys produce no text events
  otter::sdl::push_raw_key('l');
  otter::sdl::push_raw_key('l');
  otter::sdl::push_raw_key('j');
  otter::sdl::push_raw_key('i');
  otter::sdl::push_text_input("X");
  push_save();
  push_quit_cmd();
  REQUIRE(app.run() == 0);

  CHECK(text_of(app.document()) == "one\ntwXo\nthree\n");
  CHECK(app.editor().cursor().char_col(app.document()) == 3);
  CHECK(app.editor().cursor().line(app.document()) == 1);
}

TEST_CASE("modal plugin: G and g g jump through the document") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_seq_test.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('g', /*shift=*/true); // G -> doc end
  otter::sdl::push_raw_key('g');                 // g -> pending
  otter::sdl::push_raw_key('g');                 // g -> move_doc_start
  push_save();
  push_quit_cmd();
  REQUIRE(app.run() == 0);

  CHECK(app.editor().cursor().line(app.document()) == 0);
  CHECK(app.editor().cursor().char_col(app.document()) == 0);
}

TEST_CASE("modal plugin: esc cancels a pending g-sequence without quitting") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_esc_pending.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('g');     // pending [g]
  otter::sdl::push_key(Key::escape); // cancels; must NOT quit
  otter::sdl::push_raw_key('j');     // plain move again: (0,0) -> (1,0)
  push_save();
  push_quit_cmd();
  REQUIRE(app.run() == 0); // reached: esc did not exit

  CHECK(app.editor().cursor().line(app.document()) == 1);
  CHECK(app.editor().cursor().char_col(app.document()) == 0);
  CHECK(text_of(app.document()) == "one\ntwo\nthree\n"); // unedited
}

TEST_CASE("M-x: filter by name, enter runs, esc dismisses") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_mx_test.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));

  // open, type a non-matching query, dismiss with esc: still running
  push_alt_x();
  otter::sdl::push_text_input("zzz_no_such");
  otter::sdl::push_key(Key::escape); // mx_cancel -> back to no state
  // insert must work again (redirect policy gone with the state)
  otter::sdl::push_text_input("Z");
  // and a real query that selects and runs "move_doc_end"
  push_alt_x();
  otter::sdl::push_text_input("move_doc_end");
  otter::sdl::push_key(Key::enter);
  push_save();
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK(text_of(app.document()) == "Zone\ntwo\nthree\n");
  // "one\ntwo\nthree\n" has a trailing empty line 3 — doc end sits there
  CHECK(app.editor().cursor().line(app.document()) == 3);
  CHECK(app.editor().cursor().char_col(app.document()) == 0);
  CHECK(app.states().active() == nullptr);
}

// -- the esc ladder
// ------------------------------------------------------------

TEST_CASE("esc clears a selection before it could ever quit") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_esc_selection.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one two three\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));

  otter::sdl::push_key(Key::right, /*shift=*/true); // select "o"
  otter::sdl::push_key(Key::right, /*shift=*/true); // .. "on"
  otter::sdl::push_key(Key::escape);                // clears the selection
  // the app must STILL be running here; the queued quit proves it ran on
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK_FALSE(app.editor().has_selection()); // dropped by esc, not by quit
  CHECK(app.editor().cursor().char_col(app.document()) == 2);
  CHECK(text_of(app.document()) == "one two three\n"); // unedited
}

TEST_CASE("esc dismisses a status notice; quitting is C-x C-c, never esc") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  // a failed open leaves a clean document plus the warning notice
  REQUIRE_FALSE(
      app.load_file(otter::test::temp_path("otter_no_such_file_esc.txt")));

  otter::sdl::push_key(Key::escape); // dismisses the notice, must NOT quit
  otter::sdl::push_key(Key::escape); // nothing left to cancel: a no-op
  push_quit_cmd();                   // the keyboard quit path
  REQUIRE(app.run() == 0);
}

TEST_CASE("C-x C-c runs the close guard like the window X") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_ctrlq_guard.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "original\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  otter::sdl::push_text_input("X"); // dirty
  push_quit_cmd();                  // blocked: notice, still running
  push_save();                      // save
  push_quit_cmd();                  // clean: exits
  REQUIRE(app.run() == 0);
  CHECK_FALSE(app.document().modified());
}

TEST_CASE("modal plugin: normal esc never falls through to quit") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_esc_normal.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_key(Key::escape); // clear_selection no-op
  otter::sdl::push_key(Key::escape);
  otter::sdl::push_quit(); // the window X still exits
  REQUIRE(app.run() == 0);
  CHECK(app.states().active_name() == "normal");
}

// -- M-x owns the keyboard (redirect states never fall through) ---------------

TEST_CASE("mx: backspace edits the query, never the document") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_mx_own.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "hello\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));

  push_alt_x(); // open M-x
  otter::sdl::push_text_input("mo");
  otter::sdl::push_key(Key::backspace); // erases the 'o', not the doc
  otter::sdl::push_key(Key::escape);    // mx_cancel back to normal
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK(text_of(app.document()) == "hello\n"); // body untouched by bspc
  CHECK(app.states().active() == nullptr);     // esc returned to base
}

TEST_CASE("mx: base chords do not fire under the echo line") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_mx_chords.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "body\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  otter::sdl::push_text_input("X"); // dirty the document first

  push_alt_x();
  push_save();                     // must NOT save while mx is up
  otter::sdl::push_key(Key::left); // must NOT move the body caret
  otter::sdl::push_key(Key::escape);
  otter::sdl::push_quit(); // still dirty: refused by the guard
  push_save();
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK(app.document().modified() == false); // only the last ctrl+s saved
  CHECK(app.editor().cursor().char_col(app.document()) ==
        1); // caret after the typed X
}

TEST_CASE("mx: backspace refilters, CJK query erases whole characters") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  push_alt_x();
  otter::sdl::push_text_input("mo\xc3\xb8"); // "mo" + a 2-byte char
  // two backspaces: one drops the 2-byte char, one drops 'o' -> "m"
  otter::sdl::push_key(Key::backspace);
  otter::sdl::push_key(Key::backspace);
  otter::sdl::push_text_input("ove");
  otter::sdl::push_key(Key::enter);  // "move..." matches plenty; runs #1
  otter::sdl::push_key(Key::escape); // ensure any leftover mode clears
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  // the query never reached the document (no file: demo seed, still clean)
  CHECK_FALSE(app.document().modified());
  CHECK(app.states().active() == nullptr);
}

// -- dirty tracking: undo restores the save point; discard quits --------

TEST_CASE("undoing back to the saved content unblocks quitting") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_undo_quit.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "original\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));

  otter::sdl::push_text_input("XXX"); // dirty
  push_quit_cmd();                    // blocked by the guard (notice)
  push_undo();                        // undo: content equals disk again
  push_quit_cmd();                    // exits WITHOUT any save
  REQUIRE(app.run() == 0);

  std::string on_disk;
  {
    std::ifstream in(path, std::ios::binary);
    std::getline(in, on_disk);
  }
  CHECK(on_disk == "original"); // never saved over
}

TEST_CASE("M-x quit_forget discards unsaved changes and exits at once") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_forget_quit.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "keep me\n";
  }
  {
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.load_file(path));
    // type and save (base > 0, the checkpoint rotates the WAL), then leave
    // one closed unsaved burst: "junk\n" is in the journal at exit
    REQUIRE(app.editor().on_text_input("A"));
    push_save();
    otter::sdl::push_text_input("junk");
    otter::sdl::push_key(Key::enter); // closes the burst
    push_forget(); // M-x quit_forget: re-asks, the burst is past the snapshot
    // Once the save lands the guard re-asks, so keep issuing quit_forget
    // until one arrives with no save in flight (the loop is busy until then).
    std::atomic<bool> done{false};
    std::thread reissue = otter::test::keep_offering_forget(done);
    const int rc = app.run();
    done = true;
    reissue.join();
    REQUIRE(rc == 0);
  }

  std::string on_disk;
  {
    std::ifstream in(path, std::ios::binary);
    std::getline(in, on_disk);
  }
  CHECK(on_disk == "Akeep me"); // never saved over

  { // reopening must not resurrect the discarded burst
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.load_file(path));
    CHECK(text_of(app.document()) == "Akeep me\n");
    push_undo(); // the pre-save history survives: back to the loaded bytes
    push_forget();
    REQUIRE(app.run() == 0);
    CHECK(text_of(app.document()) == "keep me\n");
    CHECK(text_of(app.document()).find("junk") == std::string::npos);
  }
}

// -- real-keyboard event patterns
// ------------------------------------------------ Real SDL delivers a key_down
// AND a text_input for every printable press; the seams above push text alone.
// These cases push BOTH, like a desktop.

TEST_CASE("real events: mx query takes each character exactly once") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_real_mx.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));

  push_alt_x();
  // type "move_doc_end" the way a real keyboard does: key + text pairs
  for (const char c : std::string("move_doc_end")) {
    otter::sdl::push_raw_key(static_cast<unsigned char>(c));
    otter::sdl::push_text_input(std::string(1, c));
  }
  otter::sdl::push_key(Key::enter); // run the filtered match
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  // with the old double-feed the query read "mmoonnee..." and matched
  // nothing; only a clean query runs move_doc_end
  CHECK(app.editor().cursor().line(app.document()) ==
        1); // doc end: past "one\n"
  CHECK(text_of(app.document()) == "one\n");
}

TEST_CASE("real events: edit, save, re-edit, undo back — quit without saving") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_real_dirty.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "base\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));

  for (const char c : std::string("hi ")) { // first edit
    otter::sdl::push_raw_key(static_cast<unsigned char>(c));
    otter::sdl::push_text_input(std::string(1, c));
  }
  push_save();                            // save: disk now "hi base\n"
  for (const char c : std::string("X")) { // second edit
    otter::sdl::push_raw_key('X');
    otter::sdl::push_text_input("X");
  }
  push_undo();     // undo the second edit only
  push_quit_cmd(); // content == disk: must exit, no save
  REQUIRE(app.run() == 0);

  std::string on_disk;
  {
    std::ifstream in(path, std::ios::binary);
    std::getline(in, on_disk);
  }
  CHECK(on_disk == "hi base"); // neither the X nor a second save landed
}

TEST_CASE("a body click pulls focus out of the M-x line") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_click_defocus.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "alpha\nbeta\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));

  push_alt_x();                                 // M-x up
  otter::sdl::push_mouse_button(300.0f, 45.0f); // click body
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK(app.states().active() == nullptr); // the echo line yielded
  CHECK(text_of(app.document()) == "alpha\nbeta\n");
}

TEST_CASE("mx exits: C-g works, the wheel pages candidates not the body") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_mx_surface.txt");
  {
    std::ofstream out(path, std::ios::binary);
    for (int i = 0; i < 200; ++i)
      out << "line " << i << "\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));

  push_alt_x(); // M-x
  // the wheel under the echo line pages candidates: the BODY must not
  // scroll even though the caret sits on line 0
  otter::sdl::push_wheel(3.0f);
  otter::sdl::push_wheel(-2.0f);
  // C-g leaves (Emacs minibuffer exit), back to where we came from
  otter::sdl::push_ctrl_key('g');
  push_quit_cmd();
  REQUIRE(app.run() == 0);

  CHECK(app.states().active() == nullptr);
  CHECK(app.viewport().first_line() == 0); // the body never moved
}

TEST_CASE("mx speaks the base vocabulary: C-n/C-p drive the candidates") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_mx_vocab.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "abc\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));

  // caret to (0,2): C-f twice, then open the palette
  otter::sdl::push_ctrl_key('f');
  otter::sdl::push_ctrl_key('f');
  push_alt_x();
  otter::sdl::push_text_input("delete_char"); // [delete_char_back, _fwd]
  otter::sdl::push_ctrl_key('n');             // select _FWD (index 1)
  otter::sdl::push_key(Key::enter);           // run it (dirties the doc)
  push_save(); // the close guard then lets quit through
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  // _fwd removes the 'c' UNDER the caret; the list's first entry
  // (delete_char_back) would have removed 'b' leaving "ac"
  CHECK(text_of(app.document()) == "ab\n");
  CHECK(app.editor().cursor().char_col(app.document()) == 2);
}

// -- a consumed key's text dies with it
// ------------------------------------------------ Real SDL pairs every
// printable key_down with a text_input. When the keymap layer consumes the
// key (a sequence that matched or died, a bound bare printable), that text
// must never reach the document on top of what the command did.

TEST_CASE("real events: a matched base sequence types nothing after itself") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_seq_leak_test.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  // defaults keep their multi-key bindings on ctrl chords; bind a bare
  // sequence in base the way a user config would
  const auto *cmd = app.commands().find_by_name("move_doc_start");
  REQUIRE(cmd != nullptr);
  REQUIRE(app.base_keymap().bind(otter::test::seq_of("g g"), cmd->id));
  // move the caret off the start so the command has a visible effect
  otter::sdl::push_key(Key::down);
  otter::sdl::push_key(Key::end);

  // g, g as key+text pairs: the command runs, the trailing 'g' must not
  for (int i = 0; i < 2; ++i) {
    otter::sdl::push_raw_key('g');
    otter::sdl::push_text_input("g");
  }
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK(app.editor().cursor().line(app.document()) == 0); // move_doc_start ran
  CHECK(app.editor().cursor().char_col(app.document()) == 0);
  CHECK(text_of(app.document()) == "one\ntwo\nthree\n"); // no 'g' typed
}

TEST_CASE("real events: a stray key ending a sequence types nothing") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_seq_stray_test.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  const auto *cmd = app.commands().find_by_name("move_doc_start");
  REQUIRE(cmd != nullptr);
  REQUIRE(app.base_keymap().bind(otter::test::seq_of("g g"), cmd->id));

  // 'g' opens the sequence (its text swallowed by the pending rule), then
  // a paired 'z' that continues nothing: both the key and its text die
  otter::sdl::push_raw_key('g');
  otter::sdl::push_text_input("g");
  otter::sdl::push_raw_key('z');
  otter::sdl::push_text_input("z");
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK(text_of(app.document()) == "one\ntwo\nthree\n"); // no 'z' typed
  CHECK(app.editor().cursor().line(app.document()) ==
        0); // nothing ran, nothing moved
}

TEST_CASE("real events: a bound bare key runs without typing its letter") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_bare_leak_test.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  const auto *cmd = app.commands().find_by_name("move_doc_end");
  REQUIRE(cmd != nullptr);
  REQUIRE(app.base_keymap().bind(otter::test::seq_of("q"), cmd->id));
  otter::sdl::push_key(Key::down); // (0,0) -> (1,0): the effect is visible

  otter::sdl::push_raw_key('q');
  otter::sdl::push_text_input("q");
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK(app.editor().cursor().line(app.document()) == 3); // move_doc_end ran
  CHECK(text_of(app.document()) == "one\ntwo\nthree\n");  // no 'q' typed
}

TEST_CASE("wheel under M-x skips missing pager commands, never crashes") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_mx_unreg_wheel.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\n";
  }
  // a config that unregisters both wheel pagers used to null-deref on the
  // next wheel tick under the echo line
  const std::string cfg = otter::test::temp_path("otter_mx_unreg_wheel.lua");
  {
    std::ofstream out(cfg, std::ios::binary);
    out << "otter.command.unregister(\"mx_prev\")\n"
           "otter.command.unregister(\"mx_next\")\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_config(cfg));

  push_alt_x();                      // M-x up
  otter::sdl::push_wheel(3.0f);      // up: mx_prev is gone — skipped
  otter::sdl::push_wheel(-2.0f);     // down: mx_next is gone — skipped
  otter::sdl::push_key(Key::escape); // leave the echo line
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0); // the old lookup->id deref crashed the process

  CHECK(text_of(app.document()) == "one\ntwo\n");
  CHECK(app.viewport().first_line() == 0); // the body never scrolled
}

// -- modal plugin (loads builtin/modal_vim.lua shipped beside this binary) --

TEST_CASE("modal plugin: normal is the default state with the full vim face") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_modal_basic.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  REQUIRE(app.states().find("normal") != nullptr);
  REQUIRE(app.states().find("insert") != nullptr);
  REQUIRE(app.states().find("visual") != nullptr);
  CHECK(app.states().active_name() == "normal"); // the plugin's tail switch

  // typed letters are swallowed in normal; i enters insert; text lands
  otter::sdl::push_text_input("x"); // swallowed by the state policy
  otter::sdl::push_raw_key('i');
  otter::sdl::push_text_input("X");  // inserted
  otter::sdl::push_key(Key::escape); // back to normal
  push_save();
  push_quit_cmd();
  REQUIRE(app.run() == 0);

  CHECK(text_of(app.document()) == "Xone\ntwo\nthree\n");
  CHECK(app.states().active_name() == "normal");
}

TEST_CASE(
    "modal plugin: a non-modal message card owns Esc, keys fall through") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_modal_card_focus.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));
  REQUIRE(app.states().active_name() == "normal");
  const std::size_t start_line = app.editor().cursor().line(app.document());

  app.open_nonmodal_popup("detail", "long text");
  CHECK(app.popup_count() == 1);
  // The card is a focus level, not a keyboard grab: an unbound key still
  // reaches the vim mode underneath...
  otter::sdl::push_raw_key('j');
  // ...while Esc belongs to the card's own key layer, not to normal mode
  // (which would otherwise stay put and leave the card up).
  otter::sdl::push_key(Key::escape);
  push_quit_cmd();
  REQUIRE(app.run() == 0);

  CHECK(app.editor().cursor().line(app.document()) == start_line + 1);
  CHECK(app.popup_count() == 0);
  CHECK(app.states().active_name() == "normal"); // Esc did not leave the mode
}

TEST_CASE("modal plugin: Ctrl-g closes a non-modal card from normal") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_modal_cg_card.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));
  REQUIRE(app.states().active_name() == "normal");
  app.open_nonmodal_popup("detail", "long text");
  CHECK(app.popup_count() == 1);
  otter::sdl::push_ctrl_key('g');
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  CHECK(app.popup_count() == 0);
  CHECK(app.states().active_name() == "normal");
}

TEST_CASE("modal plugin: ctrl-d and ctrl-u carry the caret with the page") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_half_page.txt");
  {
    std::ofstream out(path, std::ios::binary);
    for (int i = 0; i < 400; ++i)
      out << "line " << i << "\n";
  }

  // <C-d>: the caret travels half a page AND the window scrolls the same
  // rows, so the caret keeps its screen row instead of being left behind.
  {
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.load_file(path));
    REQUIRE(app.load_plugin(plugin_path()));
    for (int i = 0; i < 5; ++i)
      otter::sdl::push_raw_key('j'); // NORMAL: start at line 5
    otter::sdl::push_ctrl_key('d');
    push_quit_cmd();
    REQUIRE(app.run() == 0);

    const std::size_t rows = app.viewport().visible_rows();
    REQUIRE(rows > 8); // the assertions below assume the caret starts inside
    const std::size_t half = rows / 2;
    CHECK(app.editor().cursor().line(app.document()) == 5 + half);
    CHECK(app.viewport().first_line() == half);
  }

  // <C-u> mirrors it: two half pages down then one up land on the same
  // (caret line, first line) pair as a single <C-d>.
  {
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.load_file(path));
    REQUIRE(app.load_plugin(plugin_path()));
    for (int i = 0; i < 5; ++i)
      otter::sdl::push_raw_key('j');
    otter::sdl::push_ctrl_key('d');
    otter::sdl::push_ctrl_key('d');
    otter::sdl::push_ctrl_key('u');
    push_quit_cmd();
    REQUIRE(app.run() == 0);

    const std::size_t rows = app.viewport().visible_rows();
    REQUIRE(rows > 8);
    const std::size_t half = rows / 2;
    CHECK(app.editor().cursor().line(app.document()) == 5 + half);
    CHECK(app.viewport().first_line() == half);
  }
}

TEST_CASE("modal plugin: half-page edges and off-screen carets") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_half_page.txt");
  {
    std::ofstream out(path, std::ios::binary);
    for (int i = 0; i < 400; ++i)
      out << "line " << i << "\n";
  }

  // C-d with the caret already at EOF: the motion stops immediately and
  // the window is clamped at the last page, so nothing may move at all.
  {
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.load_file(path));
    REQUIRE(app.load_plugin(plugin_path()));

    otter::sdl::push_raw_key('g', true); // G: the last line, window clamped
    push_quit_cmd();
    REQUIRE(app.run() == 0);
    const std::size_t eof_line = app.editor().cursor().line(app.document());
    const std::size_t eof_first = app.viewport().first_line();

    App again;
    otter::test::hide_files_panel(again);
    REQUIRE(again.load_file(path));
    REQUIRE(again.load_plugin(plugin_path()));
    otter::sdl::push_raw_key('g', true); // G
    otter::sdl::push_ctrl_key('d');
    push_quit_cmd();
    REQUIRE(again.run() == 0);
    CHECK(again.editor().cursor().line(again.document()) == eof_line);
    CHECK(again.viewport().first_line() == eof_first);
  }

  // A caret scrolled out ABOVE the window (wheel/ctrl-e browsing) and then
  // C-d: vim keeps the cursor visible — the motion's own ensure-visible
  // pulls bring it back, nothing is scrolled on top of them. The landing
  // is deterministic: the first move parks the caret at the window top
  // (anchor = caret, retreat rows-1), the rest walk inside it.
  {
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.load_file(path));
    REQUIRE(app.load_plugin(plugin_path()));
    for (int i = 0; i < 5; ++i)
      otter::sdl::push_raw_key('j'); // caret line 5
    for (int i = 0; i < 40; ++i)
      otter::sdl::push_ctrl_key('e'); // the view browses 40 rows away
    otter::sdl::push_ctrl_key('d');
    push_quit_cmd();
    REQUIRE(app.run() == 0);

    const std::size_t rows = app.viewport().visible_rows();
    const std::size_t half = rows / 2;
    const std::size_t caret = 5 + half;
    // one pull runs AFTER the whole half page (otter.command.execute
    // bypasses App::execute's per-command pull): an above-window caret
    // lands at the window TOP row, anchor = caret
    CHECK(app.editor().cursor().line(app.document()) == caret);
    CHECK(app.viewport().first_line() == caret); // the caret at the top row
  }

  // The mirrored C-u: caret below the window (the view scrolled up away
  // from it), the motion pulls it back into view, no over-scroll. The
  // first move parks the caret at the window BOTTOM row, then the rest
  // walk up inside the window.
  {
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.load_file(path));
    REQUIRE(app.load_plugin(plugin_path()));
    for (int i = 0; i < 60; ++i)
      otter::sdl::push_raw_key('j'); // the caret drags the view down with it
    for (int i = 0; i < 20; ++i)
      otter::sdl::push_ctrl_key('y'); // the view browses up, caret now below
    otter::sdl::push_ctrl_key('u');
    push_quit_cmd();
    REQUIRE(app.run() == 0);

    const std::size_t rows = app.viewport().visible_rows();
    const std::size_t half = rows / 2;
    const std::size_t caret = 60 - half;
    // one pull runs AFTER the whole half page: a below-window caret lands
    // at the window BOTTOM row (anchor = caret, retreat rows-1)
    CHECK(app.editor().cursor().line(app.document()) == caret);
    CHECK(app.viewport().first_line() == caret - (rows - 1)); // bottom row
  }
}

TEST_CASE("modal plugin: o opens a line below and A appends at line end") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_modal_open.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('o'); // new line below, insert
  otter::sdl::push_text_input("deep");
  otter::sdl::push_key(Key::escape);
  otter::sdl::push_raw_key('g'); // gg: doc start
  otter::sdl::push_raw_key('g');
  otter::sdl::push_raw_key('$');       // end of "one"
  otter::sdl::push_raw_key('a', true); // A: append at line end
  otter::sdl::push_text_input("!");
  otter::sdl::push_key(Key::escape);
  push_save();
  push_quit_cmd();
  REQUIRE(app.run() == 0);

  CHECK(text_of(app.document()) == "one!\ndeep\n");
}

TEST_CASE("modal plugin: V marks lines; visual d cuts them whole") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_modal_visual.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "alpha\nbeta\ngamma\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('j');                 // line 1 (beta)
  otter::sdl::push_raw_key('v', /*shift=*/true); // V: mark beta
  otter::sdl::push_raw_key('j');                 // extend to gamma
  otter::sdl::push_raw_key('d'); // visual d: cut both lines + newlines
  otter::sdl::push_raw_key('p'); // the cut rides the register: paste it back
  push_save();
  push_quit_cmd();
  REQUIRE(app.run() == 0);

  CHECK(app.editor().register_text(0) == "beta\ngamma\n"); // the cut carried
  CHECK(text_of(app.document()) == "alpha\nbeta\ngamma\n");
  CHECK(app.states().active_name() == "normal"); // esc-less exit stays normal
}

TEST_CASE("modal plugin: visual d cuts charwise and p restores it") {
  REQUIRE(g_dummy_env);
  const std::string path =
      otter::test::temp_path("otter_modal_visual_char.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  // v marks FROM the cursor (empty at first, like vim): ll covers "on"
  otter::sdl::push_raw_key('v');
  otter::sdl::push_raw_key('l');
  otter::sdl::push_raw_key('l');
  otter::sdl::push_raw_key('d'); // cut "on" into the register
  otter::sdl::push_raw_key('p'); // the cut rides the register: paste it back
  push_save();
  push_quit_cmd();
  REQUIRE(app.run() == 0);

  CHECK(app.editor().register_text(0) == "on");   // the cut carried
  CHECK(text_of(app.document()) == "one\ntwo\n"); // p restored the cut
  CHECK(app.states().active_name() == "normal");
}

TEST_CASE("modal plugin: visual c cuts, types over, register keeps the cut") {
  REQUIRE(g_dummy_env);
  const std::string path =
      otter::test::temp_path("otter_modal_visual_change.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('v');
  otter::sdl::push_raw_key('l');
  otter::sdl::push_raw_key('l');     // cover "on"
  otter::sdl::push_raw_key('c');     // cut + insert
  otter::sdl::push_text_input("X");  // typed over the cut
  otter::sdl::push_key(Key::escape); // insert exits to normal, not visual
  otter::sdl::push_raw_key('p');     // the register still holds "on"
  push_save();
  push_quit_cmd();
  REQUIRE(app.run() == 0);

  CHECK(text_of(app.document()) == "Xone\ntwo\n");
  CHECK(app.states().active_name() == "normal"); // esc lands in normal
}

TEST_CASE("modal plugin: insert exits via esc, ctrl-c and ctrl-[") {
  REQUIRE(g_dummy_env);
  const std::string path =
      otter::test::temp_path("otter_modal_insert_exit.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "x\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  // esc, C-c, C-[ — three exits, one loop of i/type/exit rounds
  otter::sdl::push_raw_key('i');
  otter::sdl::push_text_input("a");
  otter::sdl::push_key(Key::escape);
  otter::sdl::push_raw_key('i');
  otter::sdl::push_text_input("b");
  otter::sdl::push_ctrl_key('c');
  otter::sdl::push_raw_key('i');
  otter::sdl::push_text_input("c");
  otter::sdl::push_raw_key('[', false, /*ctrl=*/true);
  push_save();
  push_quit_cmd();
  REQUIRE(app.run() == 0);

  CHECK(text_of(app.document()) == "abcx\n");
}

TEST_CASE("modal plugin: A and o enter insert with no stray text") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_modal_leak.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "tail\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  // NORMAL stops text input, so A/o produce no text of their own; only the
  // genuine typing that follows may land.
  otter::sdl::push_raw_key('a', /*shift=*/true);
  otter::sdl::push_text_input("hi");
  otter::sdl::push_key(Key::escape); // back to NORMAL first
  otter::sdl::push_raw_key('o');     // o opens a line below (normal semantics)
  otter::sdl::push_text_input("second");
  push_save();
  push_quit_cmd();
  REQUIRE(app.run() == 0);

  CHECK(text_of(app.document()) == "tailhi\nsecond\n");
}

TEST_CASE("holding ctrl mid-sequence never kills the pending") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_modkey.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "ok\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));

  // C-x starts a sequence; the user then HOLDS ctrl — SDL delivers a
  // key_down for the modifier itself (the LCTRL scancode) — and only
  // then presses c. The chord must survive the modifier press and run
  // the quit command (saved first: the close guard would block it).
  push_save();
  otter::sdl::push_ctrl_key('x');       // C-x -> pending
  otter::sdl::push_raw_key(0x400000E0); // holding ctrl (LCTRL key_down)
  otter::sdl::push_ctrl_key('c');       // the real key: quit
  REQUIRE(app.run() == 0);
}

TEST_CASE("modal plugin: insert C-h and C-w edit before the caret") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_insert_rw.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "seed\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('o'); // open a line, insert mode
  otter::sdl::push_text_input("ne two");
  otter::sdl::push_ctrl_key('w'); // kill "two"
  otter::sdl::push_text_input("x");
  otter::sdl::push_ctrl_key('h'); // kill the x
  otter::sdl::push_text_input("!");
  push_save();
  push_quit_cmd();
  REQUIRE(app.run() == 0);

  CHECK(text_of(app.document()) == "seed\nne !\n");
}

TEST_CASE("mouse bindings are rebindable like any chord") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_mouse_rebind.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo bar\nsecond line\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));

  // replace the default click (place caret) with word selection
  auto seq = otter::key::parse_seq("<mouse-left>");
  REQUIRE(seq);
  const otter::command::Command *cmd =
      app.commands().find_by_name("mouse_select_word");
  REQUIRE(cmd != nullptr);
  REQUIRE(app.base_keymap().bind(*seq, cmd->id));

  otter::sdl::push_mouse_button(35.0f, 45.0f); // column 0
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  const auto text = app.editor().copy_selection();
  REQUIRE(text);
  CHECK(*text == "foo");
}

TEST_CASE("wheel bindings are rebindable like any chord") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_wheel_rebind.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));

  auto seq = otter::key::parse_seq("<wheel-down>");
  REQUIRE(seq);
  const otter::command::Command *cmd =
      app.commands().find_by_name("select_all");
  REQUIRE(cmd != nullptr);
  REQUIRE(app.base_keymap().bind(*seq, cmd->id));

  otter::sdl::push_wheel(-1.0f); // three notches, each -> select_all
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  const auto text = app.editor().copy_selection();
  REQUIRE(text);
  CHECK(*text == "one\ntwo\nthree\n");
  CHECK(app.viewport().first_line() == 0); // the default scroll is gone
}

TEST_CASE("ctrl-alt-up retracts the cursor below") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_cursor_pop.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "abc\ndef\nghi\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));

  otter::sdl::push_raw_key(otter::key::kDown, false, true, /*alt=*/true);
  otter::sdl::push_raw_key(otter::key::kDown, false, true, true);
  otter::sdl::push_raw_key(otter::key::kUp, false, true, true); // retract
  otter::sdl::push_text_input("Q");
  push_save();
  otter::sdl::push_quit();

  REQUIRE(app.run() == 0);
  CHECK(text_of(app.document()) == "Qabc\nQdef\nghi\n");
  CHECK(app.editor().cursor_count() == 2);
}

TEST_CASE("modal plugin: ctrl-shift-d selections survive i and replace") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_modal_wordnext.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo bar foo\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path())); // NORMAL is the active state

  otter::sdl::push_raw_key('d', true, /*ctrl=*/true); // select first "foo"
  otter::sdl::push_raw_key('d', true, true);          // add the second
  otter::sdl::push_raw_key('i');                      // normal -> insert
  otter::sdl::push_text_input("BAR");
  otter::sdl::push_key(Key::escape);
  push_save();
  otter::sdl::push_quit();

  REQUIRE(app.run() == 0);
  CHECK(text_of(app.document()) == "BAR bar BAR\n");
}

TEST_CASE("edits at the middle and end of a file save correctly") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_mid_end_test.txt");
  std::string text;
  for (int i = 0; i < 500; ++i)
    text += "row " + std::to_string(i) + " abcdefghij\n";
  {
    std::ofstream out(path, std::ios::binary);
    out << text;
  }

  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  const std::size_t mid = shadow::line_start(text, 250) + 4; // inside "row N"
  const std::size_t end = text.size(); // after the final newline
  app.editor().on_click(mid);
  REQUIRE(app.editor().add_cursor_at(end));
  otter::sdl::push_text_input("ZZ");
  push_save();
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  std::string want = text;
  std::size_t delta = 0;
  for (std::size_t pos : {mid, end}) {
    want.insert(pos + delta, "ZZ");
    delta += 2;
  }
  CHECK(text_of(app.document()) == want);
  std::ifstream in(path, std::ios::binary);
  const std::string on_disk((std::istreambuf_iterator<char>(in)),
                            std::istreambuf_iterator<char>());
  CHECK(on_disk == want);
}

TEST_CASE("emoji typed through the event loop save intact") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_emoji_test.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "a\n";
  }

  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  otter::sdl::push_text_input("😀🚀");
  otter::sdl::push_key(Key::backspace); // deletes the whole 4-byte 🚀
  otter::sdl::push_text_input("🎉");
  push_save();
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK(text_of(app.document()) == "😀🎉a\n");
  std::ifstream in(path, std::ios::binary);
  const std::string on_disk((std::istreambuf_iterator<char>(in)),
                            std::istreambuf_iterator<char>());
  CHECK(on_disk == "😀🎉a\n");
}

TEST_CASE("modal plugin: a multi-byte IME commit undoes and redoes once") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_ime_commit.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "seed\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('i');         // enter insert
  otter::sdl::push_text_input("你哈哦"); // one IME commit (3 code points)
  otter::sdl::push_key(Key::escape);     // back to normal
  otter::sdl::push_raw_key('u');         // one undo step
  otter::sdl::push_ctrl_key('r');        // redo (plugin normal: ctrl-r)
  push_save();
  push_quit_cmd();
  REQUIRE(app.run() == 0);

  CHECK(text_of(app.document()) == "你哈哦seed\n");
}

TEST_CASE("modal plugin: a mode switch ends the typing undo run") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_mode_undo.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "seed\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('i');
  otter::sdl::push_text_input("ab");
  otter::sdl::push_key(Key::escape);
  otter::sdl::push_raw_key('i');
  otter::sdl::push_text_input("cd");
  otter::sdl::push_key(Key::escape);
  otter::sdl::push_raw_key('u'); // undo only the second burst
  push_save();
  push_quit_cmd();
  REQUIRE(app.run() == 0);

  CHECK(text_of(app.document()) == "abseed\n");
}

TEST_CASE("IME preedit draws at the caret and never edits the document") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_preedit.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "seed\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));

  // no state active: insert policy keeps the composition for drawing.
  // SDL reports offsets in CHARACTERS: one "你" char in = 3 bytes.
  otter::sdl::push_text_editing("你a", 1, 1);
  otter::sdl::push_quit(); // a clean buffer lets the window X through
  REQUIRE(app.run() == 0);

  CHECK(app.preedit() == "你a"); // still held when the loop exited
  CHECK(app.preedit_cursor() == 3);
  CHECK(text_of(app.document()) == "seed\n");
}

TEST_CASE("modal plugin: a commit ends the composition; esc cancels it") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_preedit_commit.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "seed\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('i');
  otter::sdl::push_text_editing("nihc", 4, 0);
  otter::sdl::push_text_input("你"); // commit: the preedit goes away
  otter::sdl::push_text_editing("hao", 3, 0);
  otter::sdl::push_key(Key::escape); // esc cancels the live composition
  push_save();
  push_quit_cmd();
  REQUIRE(app.run() == 0);

  CHECK(text_of(app.document()) == "你seed\n");
  CHECK(app.preedit().empty());
}

TEST_CASE("modal plugin: normal ignores IME composition updates") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_preedit_normal.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "seed\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  // normal swallows text input, so its composition must not be drawn
  otter::sdl::push_text_editing("nihao", 5, 0);
  push_quit_cmd();
  REQUIRE(app.run() == 0);

  CHECK(app.preedit().empty());
  CHECK(text_of(app.document()) == "seed\n");
}

TEST_CASE("the default stream threshold is 1 MiB") {
  REQUIRE(g_dummy_env);
  const std::string small = otter::test::temp_path("otter_threshold_small.txt");
  const std::string big = otter::test::temp_path("otter_threshold_big.txt");
  {
    std::ofstream out(small, std::ios::binary | std::ios::trunc);
    out << std::string(512 * 1024, 'a');
  }
  {
    std::ofstream out(big, std::ios::binary | std::ios::trunc);
    out << std::string(1024 * 1024, 'a');
  }
  {
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.load_file(small));
    CHECK_FALSE(app.document().streaming());
  }
  {
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.load_file(big));
    CHECK(app.document().streaming()); // >= 1 MiB maps
  }
  std::filesystem::remove(small);
  std::filesystem::remove(big);
}

TEST_CASE("streamed files edit, save and reopen through the app") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_stream_app.txt");
  std::string text;
  for (int i = 0; i < 400; ++i) {
    text += "line ";
    text += std::to_string(i);
    text += " 中文\n";
  }
  {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << text;
  }

  {
    App app;
    otter::test::hide_files_panel(app);
    app.set_stream_threshold(0); // force the mmap path for this fixture
    REQUIRE(app.load_file(path));
    REQUIRE(app.document().streaming());

    otter::sdl::push_text_input("X");
    push_save();
    push_quit_cmd();
    REQUIRE(app.run() == 0);
  }
  {
    std::ifstream in(path, std::ios::binary);
    const std::string saved((std::istreambuf_iterator<char>(in)), {});
    CHECK(saved == "X" + text);
  }

  // Reopen: streaming again, content exact, and the journal attached on the
  // first save carries the typing step. The previous App is gone, so the
  // journal lock and the old mapping are released.
  {
    App app2;
    otter::test::hide_files_panel(app2);
    app2.set_stream_threshold(0);
    REQUIRE(app2.load_file(path));
    CHECK(app2.document().streaming());
    CHECK(text_of(app2.document()) == "X" + text);

    push_undo();
    push_save();
    push_quit_cmd();
    REQUIRE(app2.run() == 0);
  }
  {
    std::ifstream in(path, std::ios::binary);
    const std::string undone((std::istreambuf_iterator<char>(in)), {});
    CHECK(undone == text);
  }
  std::filesystem::remove(path);
}

TEST_CASE("cpp documents are synced to a language server") {
  REQUIRE(g_dummy_env);
  if (std::getenv("OTTER_LSP") == nullptr)
    return; // opt-in: needs clangd and a working subprocess environment

  const std::string path = otter::test::temp_path("otter_lsp_app.cpp");
  {
    // binary: Windows text mode would turn the LF into CRLF and shift every
    // byte offset the assertions below compute from `text`.
    std::ofstream out(path, std::ios::binary);
    out << "int main() { int x = ; return 0; }\n";
  }

  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  CHECK(app.lsp().has_client_for(app.document()));

  const std::string uri = otter::platform::path_to_uri(path);
  for (int i = 0; i < 200 && app.lsp().diagnostics().error_count(uri) == 0;
       ++i) {
    app.lsp().tick();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  CHECK(app.lsp().diagnostics().error_count(uri) > 0);
  std::filesystem::remove(path);
}

TEST_CASE("completion, goto and hover work against clangd") {
  REQUIRE(g_dummy_env);
  if (std::getenv("OTTER_LSP") == nullptr)
    return; // opt-in: needs clangd and a working subprocess environment

  const std::string path = otter::test::temp_path("otter_lsp_features.cpp");
  const std::string text = "int add(int a, int b) { return a + b; }\n"
                           "struct Point { int x; int y; };\n"
                           "int main() {\n"
                           "  Point p;\n"
                           "  int sum = add(1, 2);\n"
                           "  p.\n"
                           "  return sum;\n"
                           "}\n";
  {
    // binary: Windows text mode would turn the LF into CRLF and shift every
    // byte offset the assertions below compute from `text`.
    std::ofstream out(path, std::ios::binary);
    out << text;
  }

  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  auto pump = [&app](auto done) {
    for (int i = 0; i < 400 && !done(); ++i) {
      app.lsp().tick();
      std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
  };
  pump([&app] {
    auto *client = app.lsp().client_for(app.document());
    return client != nullptr &&
           client->state() == otter::lsp::LspClient::State::initialized;
  });
  auto *client = app.lsp().client_for(app.document());
  REQUIRE(client != nullptr);
  REQUIRE(client->state() == otter::lsp::LspClient::State::initialized);

  // Completion after "p." offers the members x and y.
  const std::size_t after_dot = text.find("  p.\n") + 4;
  app.editor().select_range(after_dot, after_dot);
  auto *completion = app.commands().find_by_name("lsp_completion");
  REQUIRE(completion != nullptr);
  CHECK(app.commands().execute(completion->id).has_value());
  pump([&app] { return app.completion_popup_open(); });
  REQUIRE(app.completion_popup_open());
  CHECK(app.completion_popup_size() > 0);
  CHECK(app.completion_has_item("x"));
  CHECK(app.completion_has_item("y"));

  // Definition: from the call site to the function name.
  const std::size_t call = text.find("add(1, 2)");
  const std::size_t definition = text.find("int add") + 4;
  app.editor().select_range(call, call);
  auto *goto_command = app.commands().find_by_name("lsp_goto_definition");
  REQUIRE(goto_command != nullptr);
  CHECK(app.commands().execute(goto_command->id).has_value());
  pump([&app, call] { return app.editor().cursor().byte() != call; });
  const std::size_t landed = app.editor().cursor().byte();
  CHECK(landed >= definition);
  CHECK(landed <= definition + 3); // the "add" token

  // Hover on the call names the function.
  app.editor().select_range(call, call);
  auto *hover = app.commands().find_by_name("lsp_hover");
  REQUIRE(hover != nullptr);
  CHECK(app.commands().execute(hover->id).has_value());
  pump([&app] { return app.hover_popup_open(); });
  REQUIRE(app.hover_popup_open());
  CHECK(app.hover_popup_text().find("add") != std::string::npos);
  std::filesystem::remove(path);
}

TEST_CASE("render hooks fire around every draw") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.script() != nullptr);
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"(
    BEFORE, AFTER = 0, 0
    otter.event.on("on_before_render", function() BEFORE = BEFORE + 1 end)
    otter.event.on("on_after_render", function() AFTER = AFTER + 1 end)
  )");
  // quit arrives a few frames in, so several draws happen
  std::atomic<bool> done{false};
  std::thread reissue([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    otter::sdl::push_quit();
  });
  REQUIRE(app.run() == 0);
  done.store(true);
  reissue.join();
  const int before = view["BEFORE"].get<int>();
  const int after = view["AFTER"].get<int>();
  CHECK(before >= 1);
  CHECK(before == after); // every draw runs both, in order
}

TEST_CASE("mergeable hooks fire once per frame, without arguments") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_hooks_file.txt");
  {
    std::ofstream out(path, std::ios::binary);
    for (int i = 0; i < 400; ++i)
      out << "hook line " << i << "\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"(
    TEXT, CURSOR, SEL, VIS = 0, 0, 0, 0
    otter.event.on("on_text_change", function(...) TEXT = TEXT + 1 end)
    otter.event.on("on_cursor_move", function(...) CURSOR = CURSOR + 1 end)
    otter.event.on("on_selection_change", function(...) SEL = SEL + 1 end)
    otter.event.on("on_visible_range_changed", function(...) VIS = VIS + 1 end)
  )");
  otter::sdl::push_text_input("a"); // one-frame batch of two edits
  otter::sdl::push_text_input("b");
  otter::sdl::push_wheel(-2.0f);   // the visible window moves
  otter::sdl::push_key(Key::down); // the caret moves
  push_save(); // the close guard lets quit through once the bytes land
  // The quit arrives a few frames in: the mergeable set needs one
  // service_timers pass between the event batch and the exit.
  std::atomic<bool> done{false};
  std::thread reissue([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    otter::sdl::push_quit();
  });
  REQUIRE(app.run() == 0);
  done.store(true);
  reissue.join();
  const int text_count = view["TEXT"].get<int>();
  const int cursor_count = view["CURSOR"].get<int>();
  const int sel_count = view["SEL"].get<int>();
  const int vis_count = view["VIS"].get<int>();
  // Both edits landed in one frame: the hook queued twice, fired once.
  CHECK(text_count == 1);
  CHECK(cursor_count >= 1);
  CHECK(sel_count >= 1);
  CHECK(vis_count >= 1);
}

TEST_CASE("load_file turns old doc objects inert and re-opens the engine") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_lifecycle.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "alpha\nbeta\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.script() != nullptr);
  sol::state_view view(app.script()->lua_state()->raw());
  // The handle is captured BEFORE run() seeds the demo text; the same
  // object must see the seed and then die at the buffer swap.
  view.safe_script("D = otter._internal.focused_doc()");
  otter::sdl::push_quit(); // the seed buffer is clean: quit passes
  REQUIRE(app.run() == 0);
  sol::protected_function_result seeded = view.safe_script("return D:line(0)");
  REQUIRE(seeded.valid());
  CHECK(seeded.get<std::string>().find("Otter") == 0);
  REQUIRE(app.load_file(path));
  // The pre-open object is inert; a fresh sugar call answers again.
  sol::protected_function_result dead =
      view.safe_script("return D:line(0)", sol::script_pass_on_error);
  REQUIRE_FALSE(dead.valid());
  // Copy-initialize the error (MSVC rejects the functional cast: the
  // result converts to several sol::error constructors).
  const sol::error dead_error = dead;
  CHECK(std::string(dead_error.what()).find("doc object has no document") !=
        std::string::npos);
  sol::protected_function_result fresh =
      view.safe_script("return otter.buffer.line_count()");
  REQUIRE(fresh.valid());
  CHECK(fresh.get<int>() == 3); // "alpha\nbeta\n" = two newlines, 3 lines
  CHECK(app.script()->path_of(&app.document()) == path);
}

TEST_CASE("dispatch order: state beats mode layers, mode layers beat base") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_b2_mode_dispatch.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    STATE_Z = 0
    otter.mode.define("probe", {
      extensions = {".txt"},
      keys = { z = "move_doc_end" },
    })
    otter.keymap.bind({ z = "move_doc_start" })
    otter.state.define("shadow", {
      z = function() STATE_Z = STATE_Z + 1 end,
      ["<esc>"] = "exit_state",
    })
    otter.keymap.bind({
      ["ctrl-q"] = function() otter.state.switch("shadow") end,
    })
  )lua");
  REQUIRE(view["STATE_Z"].get_or(0) == 0);
  REQUIRE(app.load_file(path)); // the major mode attaches to the .txt path
  const std::size_t end_line = app.document().line_count() - 1;

  // 1. no state: the mode layer answers, base's z never fires
  otter::sdl::push_raw_key('z');
  // 2. switch to the shadow state, press z: the STATE's binding answers
  //    (bare ctrl-q — the anon base binding switches the state)
  otter::sdl::push_raw_key('q', false, true);
  otter::sdl::push_raw_key('z');
  // 3. esc leaves the state (its binding)
  otter::sdl::push_key(Key::escape);
  push_save();
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK(app.editor().cursor().line(app.document()) ==
        end_line);                        // mode layer beat base
  CHECK(view["STATE_Z"].get<int>() == 1); // the state beat the mode
}

TEST_CASE("pending owner: a mode-layer sequence feeds only its owner") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_b2_owner_seq.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    BASE_G = 0
    otter.mode.define("probe", {
      extensions = {".txt"},
      keys = { g = { g = "move_doc_start" } },
    })
    otter.keymap.bind({ g = function() BASE_G = BASE_G + 1 end })
  )lua");
  REQUIRE(app.load_file(path));

  otter::sdl::push_raw_key('g');
  otter::sdl::push_raw_key('g'); // the continuation feeds the owner only
  push_save();
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  // "g g" completed through the mode layer (doc start), and base's g —
  // the lower layer that would have matched the first key — never saw
  // either key: the owner memory kept the sequence in its layer.
  CHECK(app.editor().cursor().line(app.document()) == 0);
  CHECK(view["BASE_G"].get<int>() == 0);
}

TEST_CASE("pending owner: the which-key panel reads the owner layer") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_b2_owner_panel.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    otter.mode.define("probe", {
      extensions = {".txt"},
      keys = { g = { g = "move_doc_start" } },
    })
  )lua");
  REQUIRE(app.load_file(path));

  push_save();                   // clean the loaded buffer so the quit passes
  otter::sdl::push_raw_key('g'); // the sequence starts in the mode layer
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  // The pending lives in the mode layer, and the owner pointer — the
  // same source the which-key panel draws from — says so.
  const otter::keymap::Keymap *owner = app.pending_owner();
  REQUIRE(owner != nullptr);
  CHECK(owner == app.script()->mode_manager()->keymap_for_mode("probe"));
  CHECK(owner->has_pending());
  CHECK(owner->pending() == otter::test::seq_of("g"));
}

TEST_CASE("pending owner: removing the owning state drops the memory") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_b2_owner_state.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    GONE = false
    otter.state.define("probe", {
      g = {
        g = "move_doc_start",
        ["ctrl-r"] = function()
          otter.state.remove("probe")
          GONE = otter.state.current() == nil
        end,
      },
    })
    otter.keymap.bind({ g = "move_doc_end", ["ctrl-q"] = function()
      otter.state.switch("probe")
    end })
  )lua");
  REQUIRE(app.load_file(path));

  // Arm a pending in the probe state's keymap, then remove the state out
  // from under it: the owner memory must drop by NAME (the State and its
  // by-value Keymap died), or the next loop iteration dereferences freed
  // memory (see pending_keymap's state guard).
  otter::sdl::push_raw_key('q', false, true); // ctrl-q -> the probe state
  otter::sdl::push_raw_key('g');              // "g" arms the pending there
  // "g ctrl-r" matches IN the owner layer: the command erases the state
  // (the active one exits first, then the State object is destroyed)
  otter::sdl::push_raw_key('r', false, true);
  // the memory dropped: this fresh key dispatches from the chain top
  otter::sdl::push_raw_key('g'); // base's g -> move_doc_end
  push_save();
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK(view["GONE"].get<bool>());       // the removal ran and exited it
  CHECK(app.pending_owner() == nullptr); // the stale memory did not survive
  CHECK(app.editor().cursor().line(app.document()) ==
        app.document().line_count() - 1); // the trailing g reached base
}

TEST_CASE(
    "keys trigger: the first press loads the plugin and replays the key") {
  REQUIRE(g_dummy_env);
  const std::string config_dir =
      otter::test::fresh_temp_dir("otter_b2_keys_trigger");
  otter::test::set_env_var("OTTER_CONFIG_DIR", config_dir.c_str());
  otter::test::unset_env_var(
      "OTTER_NO_CONFIG"); // the scan lives behind this escape
  const std::string plugins_dir =
      (std::filesystem::path(config_dir) / "plugins").string();
  std::filesystem::create_directories(plugins_dir);
  {
    std::ofstream out(plugins_dir + "/trigger_plug.lua", std::ios::binary);
    out << R"lua(
-- @permissions: ui_control
otter.plugin.define{ keys = {"z"} }
otter.keymap.bind({ z = "move_doc_end" })
)lua";
  }
  const std::string path = otter::test::temp_path("otter_b2_keys_trigger.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));

  // The first press misses every keymap layer: the keys trigger loads
  // the plugin, and the SAME key re-dispatches so its fresh binding
  // answers the very press that loaded it.
  otter::sdl::push_raw_key('z');
  push_save();
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK(app.script()->loader()->is_loaded("trigger_plug"));
  CHECK(app.script()->loader()->pending_count() == 0);
  CHECK(app.editor().cursor().line(app.document()) ==
        app.document().line_count() - 1); // the replayed key moved the caret
  otter::test::unset_env_var("OTTER_CONFIG_DIR");
  otter::test::set_env_var("OTTER_NO_CONFIG", "1");
}

TEST_CASE("on_key_press returning false swallows the key") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_b2_key_press.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    PRESSED, RAN = 0, 0
    otter.event.on("on_key_press", function()
      PRESSED = PRESSED + 1
      if PRESSED == 1 then return false end
    end)
    otter.keymap.bind({ z = function() RAN = RAN + 1 end })
  )lua");

  otter::sdl::push_raw_key('z');
  otter::sdl::push_raw_key('z');
  push_save();
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK(view["PRESSED"].get<int>() == 4);
  CHECK(view["RAN"].get<int>() == 1);
}

TEST_CASE(
    "on_key_unhandled fires when no layer and no policy handled the key") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_b2_unhandled.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    UNHANDLED = 0
    otter.event.on("on_key_unhandled", function() UNHANDLED = UNHANDLED + 1 end)
  )lua");

  // Two bare <f5> presses: bound nowhere, they are unhandled. The save
  // chord (C-x C-s) is bound, and ctrl-a is bound — neither counts.
  otter::sdl::push_raw_key(otter::key::f_key(5));
  otter::sdl::push_raw_key(otter::key::f_key(5));
  otter::sdl::push_raw_key('a', false, true);
  push_save();
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK(view["UNHANDLED"].get<int>() == 2);
}

TEST_CASE("on_undo and on_redo fire from their commands") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_b2_undo_redo.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    UNDO, REDO = 0, 0
    otter.event.on("on_undo", function() UNDO = UNDO + 1 end)
    otter.event.on("on_redo", function() REDO = REDO + 1 end)
  )lua");

  app.editor().on_text_input("X"); // one edit to undo
  const auto *undo = app.commands().find_by_name("undo");
  const auto *redo = app.commands().find_by_name("redo");
  REQUIRE(undo != nullptr);
  REQUIRE(redo != nullptr);
  REQUIRE(app.commands().execute(undo->id).has_value());
  CHECK(view["UNDO"].get<int>() == 1);
  REQUIRE(app.commands().execute(redo->id).has_value());
  CHECK(view["REDO"].get<int>() == 1);
  CHECK(text_of(app.document()) == "Xone\ntwo\nthree\n"); // redo restored
}

TEST_CASE("on_open and on_load fire on a successful load_file, with the path") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_b2_open_load.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OPEN, LOAD = "", ""
    otter.event.on("on_open", function(p) OPEN = p end)
    otter.event.on("on_load", function(p) LOAD = p end)
  )lua");
  REQUIRE(app.load_file(path));

  CHECK(view["OPEN"].get<std::string>() == path);
  CHECK(view["LOAD"].get<std::string>() == path);
}

TEST_CASE("on_before_save vetoes once; on_save/on_after_save carry the path") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_b2_save_hooks.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    VETO, SAVED, AFTER = 0, 0, 0
    SAVED_PATH, AFTER_PATH = "", ""
    otter.event.on("on_before_save", function(p)
      VETO = VETO + 1
      if VETO == 1 then return false end
    end)
    otter.event.on("on_save", function(p)
      SAVED = SAVED + 1
      SAVED_PATH = p
    end)
    otter.event.on("on_after_save", function(p)
      AFTER = AFTER + 1
      AFTER_PATH = p
    end)
  )lua");

  otter::sdl::push_text_input("X"); // one edit: the buffer is dirty
  push_save();                      // vetoed: no write, notice, dirty stays
  push_save();                      // allowed: the write lands
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK(view["VETO"].get<int>() == 2);
  CHECK(view["SAVED"].get<int>() == 1);
  CHECK(view["SAVED_PATH"].get<std::string>() == path);
  CHECK(view["AFTER"].get<int>() == 1);
  CHECK(view["AFTER_PATH"].get<std::string>() == path);
  std::ifstream in(path, std::ios::binary);
  std::string on_disk((std::istreambuf_iterator<char>(in)),
                      std::istreambuf_iterator<char>());
  CHECK(on_disk == "Xone\ntwo\nthree\n");
}

TEST_CASE("on_theme_changed fires on re-application") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    THEME = 0
    otter.event.on("on_theme_changed", function() THEME = THEME + 1 end)
  )lua");
  app.apply_theme();
  CHECK(view["THEME"].get<int>() == 1);
}

// -- batch B3: the four ask-points (indent / format / statusline / hover) --

TEST_CASE("indent slot drives Tab and Enter; one undo step per action") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_b3_indent.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "    deep\nflat\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  // Count-budget mode (script_test's Engine_fixture rationale): the ask
  // budgets here must spend instructions, not wall-clock.
  app.script()->memory_guard().set_count_budget_mode(true);
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    otter.slots.register("indent.compute", function(line, prev_line, doc)
      return 3
    end)
  )lua");

  // Tab on "flat" (line 1, byte 9): the slot's 3 columns replace the
  // 0-blank run; the caret follows the new blanks.
  app.editor().select_range(9, 9);
  otter::sdl::push_key(Key::tab);
  otter::sdl::push_key(Key::enter);
  push_undo();
  push_save(); // the close guard lets quit through once the bytes land
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  // the enter landed as "\n" + the slot's three blanks and undoes as one
  // step, leaving the tab's re-indent in place
  CHECK(text_of(app.document()) == "    deep\n   flat\n");
}

TEST_CASE("a nil indent slot falls to the built-in default") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_b3_indent_nil.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "  one\nflat\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  // Count-budget mode (script_test's Engine_fixture rationale).
  app.script()->memory_guard().set_count_budget_mode(true);
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    otter.slots.register("indent.compute", function()
      return nil
    end)
  )lua");

  // the default copies the previous line's blanks: "flat" gains the two
  app.editor().select_range(6, 6);
  otter::sdl::push_key(Key::tab);
  push_save(); // the close guard lets quit through once the bytes land
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  CHECK(text_of(app.document()) == "  one\n  flat\n");
}

TEST_CASE("format.before_save applies as one undo step and writes formatted") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_b3_format.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "alpha\nbeta\ngamma\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  // Count-budget mode (script_test's Engine_fixture rationale).
  app.script()->memory_guard().set_count_budget_mode(true);
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    otter.slots.register("format.before_save", function(doc)
      local s = doc:text_in_range(0, doc:byte_length())
      local i = s:find("beta")
      return { { start = i - 1, finish = i - 1 + 4, text = "BETA" } }
    end)
  )lua");

  otter::sdl::push_text_input("X"); // dirty the buffer
  push_save();                      // the slot rewrites "beta" pre-snapshot
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  std::ifstream in(path, std::ios::binary);
  std::string on_disk((std::istreambuf_iterator<char>(in)),
                      std::istreambuf_iterator<char>());
  CHECK(on_disk == "Xalpha\nBETA\ngamma\n"); // the snapshot carried the format

  // the whole format batch is ONE undo step (the typing before it is the
  // second), verified directly on the exited app
  REQUIRE(app.editor().undo());
  CHECK(text_of(app.document()) == "Xalpha\nbeta\ngamma\n");
  REQUIRE(app.editor().undo());
  CHECK(text_of(app.document()) == "alpha\nbeta\ngamma\n");
}

TEST_CASE("a failing or nil format slot still saves the file unchanged") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_b3_format_err.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "alpha\nbeta\n";
  }
  {
    App app; // the slot raises: the save must proceed unformatted
    otter::test::hide_files_panel(app);
    REQUIRE(app.load_file(path));
    // Count-budget mode (script_test's Engine_fixture rationale).
    app.script()->memory_guard().set_count_budget_mode(true);
    sol::state_view view(app.script()->lua_state()->raw());
    view.safe_script(R"lua(
      otter.slots.register("format.before_save", function(doc)
        error("boom")
      end)
    )lua");
    otter::sdl::push_text_input("X");
    push_save();
    otter::sdl::push_quit();
    REQUIRE(app.run() == 0);
  }
  {
    App app2; // a nil answer skips the same way
    otter::test::hide_files_panel(app2);
    REQUIRE(app2.load_file(path));
    // Count-budget mode (script_test's Engine_fixture rationale).
    app2.script()->memory_guard().set_count_budget_mode(true);
    sol::state_view view2(app2.script()->lua_state()->raw());
    view2.safe_script(R"lua(
      otter.slots.register("format.before_save", function(doc)
        return nil
      end)
    )lua");
    otter::sdl::push_text_input("Y");
    push_save();
    otter::sdl::push_quit();
    REQUIRE(app2.run() == 0);
  }
  std::ifstream in(path, std::ios::binary);
  std::string on_disk((std::istreambuf_iterator<char>(in)),
                      std::istreambuf_iterator<char>());
  CHECK(on_disk == "YXalpha\nbeta\n"); // both saves landed, neither formatted
}

TEST_CASE("statusline slot feeds every draw and errors fall back") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_b3_statusline.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\n";
  }
  {
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.load_file(path));
    // Count-budget mode (script_test's Engine_fixture rationale).
    app.script()->memory_guard().set_count_budget_mode(true);
    sol::state_view view(app.script()->lua_state()->raw());
    view.safe_script(R"lua(
    SEEN_BADGE, SEEN_DIRTY, CALLS = "", nil, 0
    otter.slots.register("statusline.render", function(ed)
      CALLS = CALLS + 1
      SEEN_BADGE = ed.mode_badge
      SEEN_DIRTY = ed.dirty
      -- a whole-window powerline bar (ruling 9's target user): the frame
      -- must FIT it, never draw it raw off-window
      return string.rep("SL", 2000) .. " " .. ed.line .. ":" .. ed.col
    end)
  )lua");
    std::atomic<bool> done{false};
    std::thread reissue([&] {
      std::this_thread::sleep_for(std::chrono::milliseconds(30));
      otter::sdl::push_quit();
    });
    REQUIRE(app.run() == 0);
    done.store(true);
    reissue.join();
    const int calls = view["CALLS"].get<int>();
    CHECK(calls >= 1); // the draw path asked the slot
    // ruling 9's truncation contract: the drawn string is the FITTED
    // answer (bounded by the window width, ellipsized), never the raw
    // whole-window bar
    const std::string &drawn = app.drawn_statusline();
    CHECK_FALSE(drawn.empty());
    CHECK(drawn.size() < 4004); // truncated: the slot returned 4004 chars
    CHECK(drawn.compare(drawn.size() - 3, 3, "...") == 0); // ellipsized
  }
  {
    // an erroring slot degrades to the built-in bar: the frame survives
    App app2;
    otter::test::hide_files_panel(app2);
    REQUIRE(app2.load_file(path));
    // Count-budget mode (script_test's Engine_fixture rationale).
    app2.script()->memory_guard().set_count_budget_mode(true);
    sol::state_view view2(app2.script()->lua_state()->raw());
    view2.safe_script(R"lua(
      CALLS = 0
      otter.slots.register("statusline.render", function(ed)
        CALLS = CALLS + 1
        error("boom")
      end)
    )lua");
    std::atomic<bool> done2{false};
    std::thread reissue2([&] {
      std::this_thread::sleep_for(std::chrono::milliseconds(30));
      otter::sdl::push_quit();
    });
    REQUIRE(app2.run() == 0);
    done2.store(true);
    reissue2.join();
    CHECK(view2["CALLS"].get<int>() >= 1);  // still consulted, still safe
    CHECK(app2.drawn_statusline().empty()); // the built-in bar drew
  }
}

TEST_CASE("hover.content answers before the LSP pipeline") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_b3_hover.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "hover me\n";
  }
  {
    App app; // the slot's string takes the existing hover panel
    otter::test::hide_files_panel(app);
    REQUIRE(app.load_file(path));
    // Count-budget mode (script_test's Engine_fixture rationale).
    app.script()->memory_guard().set_count_budget_mode(true);
    sol::state_view view(app.script()->lua_state()->raw());
    view.safe_script(R"lua(
      otter.slots.register("hover.content", function(doc, byte)
        return "lua hover " .. byte
      end)
    )lua");
    auto *hover = app.commands().find_by_name("lsp_hover");
    REQUIRE(hover != nullptr);
    CHECK(app.commands().execute(hover->id).has_value());
    REQUIRE(app.hover_popup_open());
    CHECK(app.hover_popup_text().find("lua hover") != std::string::npos);
  }
  {
    App app2; // nil falls through to LSP: no server for .txt, no panel
    otter::test::hide_files_panel(app2);
    REQUIRE(app2.load_file(path));
    // Count-budget mode (script_test's Engine_fixture rationale).
    app2.script()->memory_guard().set_count_budget_mode(true);
    sol::state_view view2(app2.script()->lua_state()->raw());
    view2.safe_script(R"lua(
      otter.slots.register("hover.content", function(doc, byte)
        return nil
      end)
    )lua");
    auto *hover2 = app2.commands().find_by_name("lsp_hover");
    REQUIRE(hover2 != nullptr);
    CHECK(app2.commands().execute(hover2->id).has_value());
    CHECK_FALSE(app2.hover_popup_open());
  }
}

TEST_CASE("clicking the vertical scrollbar scrolls by byte position") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_scrollbar_test.txt");
  {
    std::ofstream out(path, std::ios::binary);
    for (int i = 0; i < 200; ++i)
      out << "line " << i << " of the scrollbar fixture\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  // The vertical strip is the rightmost pixels of the editor panel. Derive
  // the pointer from the shared window width so a resize cannot silently
  // miss the bar. The bar jump is a view command, so the caret must not move.
  const float x = static_cast<float>(otter::app::kWindowWidth) - 2.0f;
  const float y = static_cast<float>(otter::app::kWindowHeight) / 2.0f;
  otter::sdl::push_mouse_button(x, y);
  otter::sdl::push_mouse_button(x, y, 1, /*down=*/false);
  otter::sdl::push_quit();

  REQUIRE(app.run() == 0);

  CHECK(app.viewport().first_line() > 0);
  CHECK(app.editor().cursor().line(app.document()) == 0);
}

TEST_CASE("a one-line document hides the vertical scrollbar") {
  REQUIRE(g_dummy_env);
  const std::string path =
      otter::test::temp_path("otter_scrollbar_oneline.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "only one line\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  auto &panel = app.editor_panel();
  const otter::ui::Rect r = panel_of(app, "editor")->rect();
  // Nothing to scroll: the right strip at mid-height is not a bar.
  CHECK(panel.scrollbar_hit(r.x + r.w - 2.0f, r.y + r.h / 2.0f) ==
        otter::ui::Scroll_axis::none);
}

TEST_CASE("the horizontal scrollbar exists only with soft wrap off") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_scrollbar_wide.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << std::string(400, 'x') << "\n"; // wider than any panel columns
  }
  // Wrap on (default): the wide line wraps, so the bottom strip is not a bar.
  {
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.load_file(path));
    otter::sdl::push_quit();
    REQUIRE(app.run() == 0);
    auto &panel = app.editor_panel();
    const otter::ui::Rect r = panel_of(app, "editor")->rect();
    CHECK(panel.scrollbar_hit(r.x + r.w / 2.0f, r.y + r.h - 2.0f) ==
          otter::ui::Scroll_axis::none);
  }
  // Wrap off: the same line overflows, so the bottom strip is horizontal.
  {
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.load_file(path));
    auto *toggle = app.commands().find_by_name("toggle_wrap");
    REQUIRE(toggle != nullptr);
    REQUIRE(app.commands().execute(toggle->id).has_value());
    otter::sdl::push_quit();
    REQUIRE(app.run() == 0);
    auto &panel = app.editor_panel();
    const otter::ui::Rect r = panel_of(app, "editor")->rect();
    CHECK(panel.scrollbar_hit(r.x + r.w / 2.0f, r.y + r.h - 2.0f) ==
          otter::ui::Scroll_axis::horizontal);
  }
}

// -- panel focus routing ------------------------------------------------------

TEST_CASE(
    "panel focus: editor is the startup focus; hidden panels are skipped") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  auto &focus = app.focus_manager();
  REQUIRE(focus.focus() != nullptr);
  CHECK(focus.focus()->id() == "editor");
  auto *files = focus.find("files");
  REQUIRE(files != nullptr);
  CHECK(files->kind() == otter::ui::Widget_kind::filetree);
  // Hidden by the suite helper (otter::test::hide_files_panel): cycling has
  // only the editor to land on. (The production default is visible — see the
  // "default panels" cases.)
  CHECK_FALSE(files->visible());
  CHECK(focus.focus_next());
  REQUIRE(focus.focus() != nullptr);
  CHECK(focus.focus()->id() == "editor");
}

TEST_CASE("panel focus: cycling to a shown file tree preserves editor state") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_focus_state.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));

  // Put the editor in a non-default position: cursor on line 1.
  const auto *move = app.commands().find_by_name("move_line_down");
  REQUIRE(move != nullptr);
  REQUIRE(app.commands().execute(move->id).has_value());
  const std::size_t cursor_line = app.editor().cursor().line(app.document());
  const std::size_t first_line = app.viewport().first_line();
  const std::size_t selection_count = app.editor().selections().size();

  auto &focus = app.focus_manager();
  REQUIRE(focus.find("files") != nullptr);
  REQUIRE(app.set_panel_visible("files", true));
  CHECK(focus.focus_next());
  CHECK(focus.focus()->id() == "files");

  // Focus is not a modal state: nothing about the body moved.
  CHECK(app.editor().cursor().line(app.document()) == cursor_line);
  CHECK(app.viewport().first_line() == first_line);
  CHECK(app.editor().selections().size() == selection_count);

  // focus_editor hands the keyboard back.
  const auto *focus_editor = app.commands().find_by_name("focus_editor");
  REQUIRE(focus_editor != nullptr);
  REQUIRE(app.commands().execute(focus_editor->id).has_value());
  CHECK(focus.focus()->id() == "editor");
}

TEST_CASE("panel focus: a panel-local binding runs only while focused") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_panel_binding.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }

  // Editor focused: the chord bound only in the file tree layer does
  // nothing (base never sees a definition either).
  {
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.load_file(path));
    const std::string original = text_of(app.document());
    int hits = 0;
    otter::command::Command probe;
    probe.name = "probe_panel_layer";
    probe.category = "panel";
    probe.handler = [&hits]() -> otter::command::Result<void> {
      ++hits;
      return {};
    };
    auto id = app.commands().register_command(std::move(probe));
    REQUIRE(id);
    auto *files = app.focus_manager().find("files");
    REQUIRE(files != nullptr);
    REQUIRE(files->key_layer() != nullptr);
    REQUIRE(files->key_layer()->bind(otter::test::seq_of("ctrl-shift-j"), *id));

    otter::sdl::push_raw_key('j', /*shift=*/true, /*ctrl=*/true);
    otter::sdl::push_quit();
    REQUIRE(app.run() == 0);

    CHECK(hits == 0);
    CHECK(text_of(app.document()) == original);
  }

  // File tree focused: the same chord runs the command.
  {
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.load_file(path));
    int hits = 0;
    otter::command::Command probe;
    probe.name = "probe_panel_layer";
    probe.category = "panel";
    probe.handler = [&hits]() -> otter::command::Result<void> {
      ++hits;
      return {};
    };
    auto id = app.commands().register_command(std::move(probe));
    REQUIRE(id);
    auto &focus = app.focus_manager();
    auto *files = focus.find("files");
    REQUIRE(files != nullptr);
    REQUIRE(app.set_panel_visible("files", true));
    REQUIRE(files->key_layer()->bind(otter::test::seq_of("ctrl-shift-j"), *id));
    CHECK(focus.focus_next());
    CHECK(focus.focus()->id() == "files");

    otter::sdl::push_raw_key('j', /*shift=*/true, /*ctrl=*/true);
    otter::sdl::push_quit();
    REQUIRE(app.run() == 0);

    CHECK(hits == 1);
  }
}

TEST_CASE("panel focus: a printable never reaches the document") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_panel_printable.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  const std::string original = text_of(app.document());

  auto &focus = app.focus_manager();
  REQUIRE(focus.find("files") != nullptr);
  REQUIRE(app.set_panel_visible("files", true));
  CHECK(focus.focus_next());
  CHECK(focus.focus()->id() == "files");

  // A bare commit (no key_down) is gated directly; a printable key dies at
  // the panel and its paired text dies with it.
  otter::sdl::push_text_input("hi");
  otter::sdl::push_raw_key('x');
  otter::sdl::push_text_input("x");
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK(text_of(app.document()) == original);
  CHECK(app.focus_manager().focus()->id() == "files");
}

TEST_CASE("panel focus: focus_editor restores the active mode's keys") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_panel_modal.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));
  REQUIRE(app.states().active_name() == "normal");

  auto &focus = app.focus_manager();
  REQUIRE(focus.find("files") != nullptr);
  REQUIRE(app.set_panel_visible("files", true));
  CHECK(focus.focus_next());
  CHECK(focus.focus()->id() == "files");
  // The active state is untouched by the focus move.
  CHECK(app.states().active_name() == "normal");

  const auto *focus_editor = app.commands().find_by_name("focus_editor");
  REQUIRE(focus_editor != nullptr);
  REQUIRE(app.commands().execute(focus_editor->id).has_value());
  CHECK(focus.focus()->id() == "editor");

  // NORMAL owns the keyboard again: j is the vim down motion, not text.
  otter::sdl::push_raw_key('j');
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK(app.editor().cursor().line(app.document()) == 1);
  CHECK(app.states().active_name() == "normal");
  CHECK(text_of(app.document()) == "one\ntwo\nthree\n");
}

TEST_CASE(
    "panel focus: a body click while a panel is focused leaves the caret") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_panel_click.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  // An empty sidebar root: the click must not activate a row (its job here
  // is only the focus move); the click semantics are covered separately.
  Temp_tree tree("otter_panel_click_tree");
  App app;
  otter::test::hide_files_panel(app);
  app.set_file_tree_root(tree.root);
  REQUIRE(app.load_file(path));
  // Park the caret off the click target: (35, 73) maps to line 0.
  const auto *move = app.commands().find_by_name("move_line_down");
  REQUIRE(move != nullptr);
  REQUIRE(app.commands().execute(move->id).has_value());
  const std::size_t cursor_line = app.editor().cursor().line(app.document());
  REQUIRE(cursor_line == 1);

  auto &focus = app.focus_manager();
  REQUIRE(app.set_panel_visible("files", true));
  CHECK(focus.focus_next());
  REQUIRE(focus.focus() != nullptr);
  CHECK(focus.focus()->id() == "files");

  // The focused panel owns the pointer: the press must not move the body.
  otter::sdl::push_mouse_button(35.0f, first_row_y(app));
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK(app.editor().cursor().line(app.document()) == cursor_line);
  CHECK(focus.focus()->id() == "files");
}

TEST_CASE("panel focus: set_panel_visible keeps focus off a hidden panel") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  auto &focus = app.focus_manager();
  REQUIRE(app.set_panel_visible("files", true));
  CHECK(focus.focus_next());
  REQUIRE(focus.focus() != nullptr);
  CHECK(focus.focus()->id() == "files");

  // Hiding the focused panel moves focus to the next visible one in one step.
  REQUIRE(app.set_panel_visible("files", false));
  REQUIRE(focus.focus() != nullptr);
  CHECK(focus.focus()->id() == "editor");
  CHECK_FALSE(app.set_panel_visible("missing", true));
}

TEST_CASE("panel focus: <f6>/<shift-f6> parse and dispatch") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_panel_f6.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  {
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.load_file(path));
    const auto *next = app.commands().find_by_name("focus_next_panel");
    const auto *prev = app.commands().find_by_name("focus_prev_panel");
    REQUIRE(next != nullptr);
    REQUIRE(prev != nullptr);
    const auto f6 = otter::key::parse_seq("<f6>");
    const auto shift_f6 = otter::key::parse_seq("shift-<f6>");
    REQUIRE(f6);
    REQUIRE(shift_f6);
    const auto bound_next = app.base_keymap().lookup(*f6);
    const auto bound_prev = app.base_keymap().lookup(*shift_f6);
    REQUIRE(bound_next);
    REQUIRE(bound_prev);
    CHECK(*bound_next == next->id);
    CHECK(*bound_prev == prev->id);

    // Editor focused + shown file tree: F6 moves focus to the panel.
    auto &focus = app.focus_manager();
    REQUIRE(focus.find("files") != nullptr);
    REQUIRE(app.set_panel_visible("files", true));
    otter::sdl::push_raw_key(otter::key::f_key(6));
    otter::sdl::push_quit();
    REQUIRE(app.run() == 0);
    REQUIRE(focus.focus() != nullptr);
    CHECK(focus.focus()->id() == "files");
  }
  {
    // File tree focused: Shift+F6 walks focus back to the editor.
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.load_file(path));
    auto &focus = app.focus_manager();
    REQUIRE(focus.find("files") != nullptr);
    REQUIRE(app.set_panel_visible("files", true));
    CHECK(focus.focus_next());
    CHECK(focus.focus()->id() == "files");
    otter::sdl::push_raw_key(otter::key::f_key(6), /*shift=*/true);
    otter::sdl::push_quit();
    REQUIRE(app.run() == 0);
    REQUIRE(focus.focus() != nullptr);
    CHECK(focus.focus()->id() == "editor");
  }
}

// -- layout integration -------------------------------------------------------

TEST_CASE(
    "layout: hiding the files panel through the API gives the editor the full "
    "content width") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  const otter::ui::Rect editor = panel_of(app, "editor")->rect();
  CHECK(editor.x == 0.0f);
  CHECK(editor.y == 0.0f);
  CHECK(editor.w == static_cast<float>(otter::app::kWindowWidth));
  CHECK(editor.h > 0.0f);
  CHECK(editor.h < static_cast<float>(otter::app::kWindowHeight));

  // The hidden leaf reserves no space and gets an empty rect (so a click
  // can never land inside an invisible panel).
  auto *files = app.focus_manager().find("files");
  REQUIRE(files != nullptr);
  CHECK_FALSE(files->visible());
  CHECK(files->rect().empty());
}

TEST_CASE("layout: showing files splits 20/80 with contiguous integer edges") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.set_panel_visible("files", true));
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  auto *files = app.focus_manager().find("files");
  REQUIRE(files != nullptr);
  const otter::ui::Rect f = files->rect();
  const otter::ui::Rect e = panel_of(app, "editor")->rect();
  check_files_split(f, e, kContentWidth);
}

namespace {
// The PRODUCTION default, as opposed to the suite helper: the sidebar is
// visible and the App is rooted in a temp tree it can list. Both knobs are
// read in the App constructor / panel registration, so this fixture must be
// constructed BEFORE the App. The two cases using it skip the suite-wide
// hide_files_panel call.
struct Default_panels_env {
  explicit Default_panels_env(const Temp_tree &tree) {
    otter::test::set_env_var("OTTER_ROOT", tree.root.string().c_str());
  }
  ~Default_panels_env() { otter::test::unset_env_var("OTTER_ROOT"); }
};
} // namespace

TEST_CASE(
    "layout: default shows the files sidebar at 20% and focuses the editor") {
  REQUIRE(g_dummy_env);
  Temp_tree tree("otter_default_panels");
  tree.file("root_entry.txt", "one\n");
  Default_panels_env env(tree);
  App app;

  auto &focus = app.focus_manager();
  auto *files = focus.find("files");
  REQUIRE(files != nullptr);
  auto *output = focus.find("output");
  REQUIRE(output != nullptr);
  // Focus is the editor even though "files" registers first AND is visible:
  // startup focus is explicit, never first-visible auto-focus.
  REQUIRE(focus.focus() != nullptr);
  CHECK(focus.focus()->id() == "editor");
  CHECK(files->visible());
  CHECK_FALSE(output->visible());
  // The sidebar lists the PINNED root's entries before any render runs. Assert
  // the entry by name (and count): a non-empty list alone would also pass if
  // OTTER_ROOT were ignored and the tree listed the (non-empty) cwd instead.
  const auto &entries = app.file_tree().visible();
  REQUIRE_FALSE(entries.empty());
  CHECK(entries.size() == 1);
  CHECK(entries.front()->name == "root_entry.txt");

  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  // The event loop must not re-focus the first visible panel on startup; the
  // focus stays on the editor even with a visible sidebar registered first.
  REQUIRE(focus.focus() != nullptr);
  CHECK(focus.focus()->id() == "editor");

  const otter::ui::Rect f = files->rect();
  const otter::ui::Rect e = panel_of(app, "editor")->rect();
  // 20% of 1280 is exactly 256, so the integer split is contiguous: the
  // editor starts where the sidebar ends, with no gap or overlap.
  check_files_split(f, e, kContentWidth);
  CHECK(output->rect().empty());

  // otter.layout.panels() (App::panel_rects) reports every registered panel
  // in paint order; the hidden output and terminal carry empty rects.
  const auto rects = app.panel_rects();
  REQUIRE(rects.size() == 4);
  CHECK(rects[0].id == "files");
  CHECK(rects[0].rect.x == f.x);
  CHECK(rects[0].rect.w == f.w);
  CHECK(rects[1].id == "editor");
  CHECK(rects[1].rect.x == e.x);
  CHECK(rects[1].rect.w == e.w);
  CHECK(rects[2].id == "output");
  CHECK(rects[2].rect.empty());
}

TEST_CASE("layout: default ctrl-shift-b hides files and restores the editor "
          "width") {
  REQUIRE(g_dummy_env);
  Temp_tree tree("otter_default_panels_toggle");
  Default_panels_env env(tree);
  App app;

  // Push the real chord (not the command) to prove the default binding still
  // toggles the now-visible sidebar.
  otter::sdl::push_raw_key('b', /*shift=*/true, /*ctrl=*/true);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  auto *files = app.focus_manager().find("files");
  REQUIRE(files != nullptr);
  CHECK_FALSE(files->visible());
  CHECK(files->rect().empty());
  const otter::ui::Rect e = panel_of(app, "editor")->rect();
  CHECK(e.x == 0.0f);
  CHECK(e.w == static_cast<float>(otter::app::kWindowWidth));
  REQUIRE(app.focus_manager().focus() != nullptr);
  CHECK(app.focus_manager().focus()->id() == "editor");
}

TEST_CASE("layout: files and output split the main column 20/80 by 75/25") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.set_panel_visible("files", true));
  app.append_output("hello");
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  auto *files = app.focus_manager().find("files");
  auto *output = app.focus_manager().find("output");
  REQUIRE(files != nullptr);
  REQUIRE(output != nullptr);
  REQUIRE(output->visible());
  const otter::ui::Rect f = files->rect();
  const otter::ui::Rect e = panel_of(app, "editor")->rect();
  const otter::ui::Rect o = output->rect();
  const float width = kContentWidth;

  // Outer row still 1:4, so the sidebar is 20% and the main column 80%.
  CHECK(f.w == width * 0.2f);
  CHECK(e.x == f.x + f.w);
  CHECK(e.w == width * 0.8f);
  // Inside the main column the editor/output stack is 3:1 (75/25 of height),
  // and the log shares the editor's horizontal slot.
  CHECK(o.x == e.x);
  CHECK(o.w == e.w);
  const float content = e.h + o.h;
  CHECK(content == 696.0f);
  CHECK(e.h == content * 0.75f);
  CHECK(o.h == content * 0.25f);
  CHECK(o.y == e.y + e.h);
}

TEST_CASE(
    "layout: clicking the files panel focuses it without touching the body") {
  REQUIRE(g_dummy_env);
  const std::string path =
      otter::test::temp_path("otter_layout_click_files.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  // Empty sidebar root: the click lands on no row, so this case tests the
  // focus move only (row activation has its own case).
  Temp_tree tree("otter_layout_click_files_tree");
  App app;
  otter::test::hide_files_panel(app);
  app.set_file_tree_root(tree.root);
  REQUIRE(app.load_file(path));
  const std::string original = text_of(app.document());

  // Park the caret on line 1 so a stray click would be observable.
  const auto *move = app.commands().find_by_name("move_line_down");
  REQUIRE(move != nullptr);
  REQUIRE(app.commands().execute(move->id).has_value());
  const std::size_t cursor_line = app.editor().cursor().line(app.document());
  const std::size_t first_line = app.viewport().first_line();
  const std::size_t selection_count = app.editor().selections().size();
  REQUIRE(cursor_line == 1);

  REQUIRE(app.set_panel_visible("files", true));
  // 0..256x0..content is the files panel; (100, 50) is well inside it.
  otter::sdl::push_mouse_button(100.0f, 50.0f);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  auto &focus = app.focus_manager();
  REQUIRE(focus.focus() != nullptr);
  CHECK(focus.focus()->id() == "files");
  // Focus is not a modal state: the document, caret and scroll are untouched.
  CHECK(app.editor().cursor().line(app.document()) == cursor_line);
  CHECK(app.viewport().first_line() == first_line);
  CHECK(app.editor().selections().size() == selection_count);
  CHECK(text_of(app.document()) == original);
  std::filesystem::remove(path);
}

TEST_CASE(
    "layout: clicking the editor after files focuses it and places the caret") {
  REQUIRE(g_dummy_env);
  const std::string path =
      otter::test::temp_path("otter_layout_click_editor.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  // Empty sidebar root: the first press only moves focus (no row to open).
  Temp_tree tree("otter_layout_click_editor_tree");
  App app;
  otter::test::hide_files_panel(app);
  app.set_file_tree_root(tree.root);
  REQUIRE(app.load_file(path));
  const std::string original = text_of(app.document());

  const auto *move = app.commands().find_by_name("move_line_down");
  REQUIRE(move != nullptr);
  REQUIRE(app.commands().execute(move->id).has_value());
  REQUIRE(app.editor().cursor().line(app.document()) == 1);

  REQUIRE(app.set_panel_visible("files", true));
  // First press focuses files (no caret move), second (560 >= 256) focuses
  // the editor and places the caret exactly as a body click always has.
  otter::sdl::push_mouse_button(100.0f, 50.0f);
  otter::sdl::push_mouse_button(560.0f, first_row_y(app));
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  auto &focus = app.focus_manager();
  REQUIRE(focus.focus() != nullptr);
  CHECK(focus.focus()->id() == "editor");
  CHECK(app.editor().cursor().line(app.document()) ==
        0); // y=73 maps to the first line
  CHECK(text_of(app.document()) == original);
  std::filesystem::remove(path);
}

TEST_CASE("layout: focus_next with nothing focused picks the first visible") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  auto &focus = app.focus_manager();
  REQUIRE(focus.focus() != nullptr);
  REQUIRE(focus.focus()->id() == "editor");

  // Hide every panel: the focused editor leaves focus on nothing.
  REQUIRE(app.set_panel_visible("editor", false));
  REQUIRE(focus.focus() == nullptr);
  // Showing a panel does not steal focus...
  REQUIRE(app.set_panel_visible("editor", true));
  REQUIRE(app.set_panel_visible("files", true));
  REQUIRE(focus.focus() == nullptr);
  // ...so the cycle must start at the FIRST visible panel in registration
  // (layout pre-order) order — "files" — rather than skipping to the next
  // one. Showing "files" too means a skip-the-first bug would land on the
  // editor instead, so this assertion actually distinguishes the fix.
  REQUIRE(focus.focus_next());
  REQUIRE(focus.focus() != nullptr);
  CHECK(focus.focus()->id() == "files");
}

TEST_CASE("layout: a status-bar click does not move the caret") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_status_click.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  const auto *move = app.commands().find_by_name("move_line_down");
  REQUIRE(move != nullptr);
  REQUIRE(app.commands().execute(move->id).has_value());
  REQUIRE(app.editor().cursor().line(app.document()) == 1);
  const std::string original = text_of(app.document());

  // The content area ends at 720-24=696; y=700 is in the status bar. A press
  // there must not reach byte_at (which would clamp onto the last line).
  otter::sdl::push_mouse_button(100.0f, 700.0f);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK(app.editor().cursor().line(app.document()) == 1);
  CHECK(text_of(app.document()) == original);
  std::filesystem::remove(path);
}

TEST_CASE("layout: hiding the focused files panel restores the editor width") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  auto &focus = app.focus_manager();
  REQUIRE(app.set_panel_visible("files", true));
  REQUIRE(focus.set_focus("files"));
  REQUIRE(focus.focus() != nullptr);
  CHECK(focus.focus()->id() == "files");

  REQUIRE(app.set_panel_visible("files", false));
  REQUIRE(focus.focus() != nullptr);
  CHECK(focus.focus()->id() == "editor");

  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  const otter::ui::Rect editor = panel_of(app, "editor")->rect();
  CHECK(editor.x == 0.0f);
  CHECK(editor.w == static_cast<float>(otter::app::kWindowWidth));
}

// -- output panel -------------------------------------------------------------

namespace {
otter::ui::Output_view *output_panel(App &app) { return &app.output_panel(); }
} // namespace

TEST_CASE(
    "output: the first append shows the panel and splits the main column") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  auto *output = panel_of(app, "output");
  REQUIRE(output != nullptr);
  CHECK_FALSE(output->visible());

  // The first append reveals the panel WITHOUT stealing focus.
  app.append_output("hello");
  CHECK(output->visible());
  REQUIRE(app.focus_manager().focus() != nullptr);
  CHECK(app.focus_manager().focus()->id() == "editor");

  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  const otter::ui::Rect editor = panel_of(app, "editor")->rect();
  const otter::ui::Rect out = output->rect();
  const float width = static_cast<float>(otter::app::kWindowWidth);
  // Files hidden: the main column owns the full width.
  CHECK(editor.x == 0.0f);
  CHECK(editor.w == width);
  CHECK(out.x == 0.0f);
  CHECK(out.w == width);
  // The column stacks editor 3 / output 1: 75/25 of the 696px content area.
  const float content = editor.h + out.h;
  CHECK(content == 696.0f);
  CHECK(editor.h == content * 0.75f);
  CHECK(out.h == content * 0.25f);
  CHECK(out.y == editor.y + editor.h);
}

TEST_CASE("output: a second append never steals focus") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  auto *output = output_panel(app);
  REQUIRE(output != nullptr);

  app.append_output("one");
  auto *focused = app.focus_manager().focus();
  REQUIRE(focused != nullptr);
  REQUIRE(focused->id() == "editor");
  app.append_output("two");
  CHECK(app.focus_manager().focus() == focused);
  CHECK(app.focus_manager().focus()->id() == "editor");
  REQUIRE(output->lines().size() == 2);
}

TEST_CASE("output: toggle shows and focuses, hides, and geometry follows") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  auto *output = panel_of(app, "output");
  REQUIRE(output != nullptr);
  CHECK_FALSE(output->visible());

  const auto *toggle = app.commands().find_by_name("toggle_output_panel");
  REQUIRE(toggle != nullptr);

  // Showing focuses the log, like the files toggle.
  REQUIRE(app.commands().execute(toggle->id).has_value());
  CHECK(output->visible());
  REQUIRE(app.focus_manager().focus() != nullptr);
  CHECK(app.focus_manager().focus()->id() == "output");

  // Hiding hands focus back to the editor in one step.
  REQUIRE(app.commands().execute(toggle->id).has_value());
  CHECK_FALSE(output->visible());
  REQUIRE(app.focus_manager().focus() != nullptr);
  CHECK(app.focus_manager().focus()->id() == "editor");

  // With the log hidden the editor keeps the whole main column.
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  const otter::ui::Rect editor = panel_of(app, "editor")->rect();
  CHECK(editor.x == 0.0f);
  CHECK(editor.w == static_cast<float>(otter::app::kWindowWidth));
  CHECK(editor.h == 696.0f);
}

TEST_CASE("output: ctrl-shift-o toggles the panel through the base keymap") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  const auto *toggle = app.commands().find_by_name("toggle_output_panel");
  REQUIRE(toggle != nullptr);
  const auto bound =
      app.base_keymap().lookup(otter::test::seq_of("ctrl-shift-o"));
  REQUIRE(bound.has_value());
  CHECK(*bound == toggle->id);

  // The chord reveals and focuses the log.
  otter::sdl::push_raw_key('o', /*shift=*/true, /*ctrl=*/true);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  auto *output = panel_of(app, "output");
  REQUIRE(output != nullptr);
  CHECK(output->visible());
  REQUIRE(app.focus_manager().focus() != nullptr);
  CHECK(app.focus_manager().focus()->id() == "output");
  // The editor gives up a quarter of its height to the log.
  const otter::ui::Rect with_log = panel_of(app, "editor")->rect();
  CHECK(with_log.h > 0.0f);
  CHECK(with_log.h < 696.0f);

  // The same toggle hides it and hands focus back to the editor. App::run is
  // one-shot (a second call returns at once with quit_requested_ set), so the
  // command is driven directly: it recomputes the layout synchronously.
  REQUIRE(app.commands().execute(toggle->id).has_value());
  CHECK_FALSE(output->visible());
  REQUIRE(app.focus_manager().focus() != nullptr);
  CHECK(app.focus_manager().focus()->id() == "editor");
  CHECK(panel_of(app, "editor")->rect().h == 696.0f);
}

TEST_CASE("output: scroll commands move the log view, not the editor") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  for (int i = 0; i < 100; ++i)
    app.append_output("line " + std::to_string(i));
  auto *output = output_panel(app);
  auto *output_slot = panel_of(app, "output");
  REQUIRE(output != nullptr);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  REQUIRE(output_slot->visible());
  REQUIRE(output->following());
  const std::size_t bottom = output->first_row();
  const std::size_t editor_first = app.viewport().first_line();

  const auto *up = app.commands().find_by_name("output_scroll_up");
  REQUIRE(up != nullptr);
  REQUIRE(app.commands().execute(up->id).has_value());
  CHECK_FALSE(output->following());
  CHECK(output->first_row() + 1 == bottom);
  // The body never moved.
  CHECK(app.viewport().first_line() == editor_first);

  const auto *down = app.commands().find_by_name("output_scroll_down");
  REQUIRE(down != nullptr);
  REQUIRE(app.commands().execute(down->id).has_value());
  CHECK(output->following());
  CHECK(output->first_row() == bottom);

  const auto *top = app.commands().find_by_name("output_scroll_top");
  REQUIRE(top != nullptr);
  REQUIRE(app.commands().execute(top->id).has_value());
  CHECK_FALSE(output->following());
  CHECK(output->first_row() == 0);
  CHECK(app.viewport().first_line() == editor_first);

  const auto *bottom_cmd = app.commands().find_by_name("output_scroll_bottom");
  REQUIRE(bottom_cmd != nullptr);
  REQUIRE(app.commands().execute(bottom_cmd->id).has_value());
  CHECK(output->following());
  CHECK(output->first_row() == bottom);
}

TEST_CASE("output: focus_next reaches a visible output panel") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  app.append_output("hello");
  auto &focus = app.focus_manager();
  REQUIRE(focus.focus() != nullptr);
  CHECK(focus.focus()->id() == "editor");
  CHECK(focus.focus_next());
  REQUIRE(focus.focus() != nullptr);
  CHECK(focus.focus()->id() == "output");
}

TEST_CASE("output: the panel key layer scrolls the log") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  for (int i = 0; i < 60; ++i)
    app.append_output("l" + std::to_string(i));
  auto *output = output_panel(app);
  REQUIRE(output != nullptr);
  auto *layer = panel_of(app, "output")->key_layer();
  REQUIRE(layer != nullptr);

  // Default bindings are present and point at the output commands.
  const auto *down = app.commands().find_by_name("output_scroll_down");
  const auto *up = app.commands().find_by_name("output_scroll_up");
  REQUIRE(down != nullptr);
  REQUIRE(up != nullptr);
  for (const char *seq : {"j", "<down>", "<wheel-down>"}) {
    const auto bound = layer->lookup(otter::test::seq_of(seq));
    REQUIRE(bound.has_value());
    CHECK(*bound == down->id);
  }
  for (const char *seq : {"k", "<up>", "<wheel-up>"}) {
    const auto bound = layer->lookup(otter::test::seq_of(seq));
    REQUIRE(bound.has_value());
    CHECK(*bound == up->id);
  }
  const auto *top = app.commands().find_by_name("output_scroll_top");
  REQUIRE(top != nullptr);
  const auto gg = layer->lookup(otter::test::seq_of("g g"));
  REQUIRE(gg.has_value());
  CHECK(*gg == top->id);
  const auto *bottom = app.commands().find_by_name("output_scroll_bottom");
  REQUIRE(bottom != nullptr);
  const auto cap_g = layer->lookup(otter::test::seq_of("G"));
  REQUIRE(cap_g.has_value());
  CHECK(*cap_g == bottom->id);

  // Drive one scroll through the event loop: the focused panel consumes 'k'.
  REQUIRE(app.focus_manager().set_focus("output"));
  otter::sdl::push_raw_key('k');
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  REQUIRE(app.focus_manager().focus() != nullptr);
  CHECK(app.focus_manager().focus()->id() == "output");
  CHECK_FALSE(output->following());
}

// -- file tree panel ----------------------------------------------------------

TEST_CASE("file tree: toggle_files_panel shows the left 20% and focuses it") {
  REQUIRE(g_dummy_env);
  Temp_tree tree("otter_ft_show");
  tree.file("one.txt", "one\n");
  App app;
  otter::test::hide_files_panel(app);
  app.set_file_tree_root(tree.root);

  auto *toggle = app.commands().find_by_name("toggle_files_panel");
  REQUIRE(toggle != nullptr);
  // Ctrl-Shift-B is the toggle's default chord (Ctrl-B stays backward-char).
  const auto chord = otter::test::seq_of("ctrl-shift-b");
  const auto bound = app.base_keymap().lookup(chord);
  REQUIRE(bound.has_value());
  CHECK(*bound == toggle->id);

  REQUIRE(app.commands().execute(toggle->id).has_value());
  auto *files = file_tree_panel(app);
  REQUIRE(files != nullptr);
  CHECK(files->kind() == otter::ui::Widget_kind::filetree);
  CHECK(panel_of(app, "files")->visible());
  REQUIRE(app.focus_manager().focus() != nullptr);
  CHECK(app.focus_manager().focus()->id() == "files");

  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  const otter::ui::Rect rect = panel_of(app, "files")->rect();
  const float width = static_cast<float>(otter::app::kWindowWidth);
  CHECK(rect.x == 0.0f);
  CHECK(rect.w == width * 0.2f); // 1.0 / (1.0 + 4.0) of 1280
  CHECK(rect.h > 0.0f);

  // Hiding it hands focus back to the editor in one step.
  REQUIRE(app.commands().execute(toggle->id).has_value());
  CHECK_FALSE(panel_of(app, "files")->visible());
  REQUIRE(app.focus_manager().focus() != nullptr);
  CHECK(app.focus_manager().focus()->id() == "editor");
}

TEST_CASE("file tree: list_next/list_prev move selection and scroll") {
  REQUIRE(g_dummy_env);
  Temp_tree tree("otter_ft_scroll");
  for (int i = 0; i < 200; ++i)
    tree.file("f" + std::to_string(1000 + i) + ".txt", "x");
  App app;
  otter::test::hide_files_panel(app);
  app.set_file_tree_root(tree.root);
  show_files_panel(app);

  // One hundred steps down: the selection walks past the first page, so the
  // panel scrolls too.
  for (int i = 0; i < 100; ++i)
    otter::sdl::push_raw_key('j');
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  auto *files = file_tree_panel(app);
  REQUIRE(files != nullptr);
  REQUIRE(app.file_tree().visible().size() == 200);
  REQUIRE(app.file_tree().selected_index().has_value());
  CHECK(*app.file_tree().selected_index() == 99);
  const std::size_t after_next = files->first_row();
  const std::size_t vp = files->viewport_rows();
  REQUIRE(vp > 0);
  CHECK(after_next > 0);
  // The selected row is inside the drawn window.
  CHECK(*app.file_tree().selected_index() >= after_next);
  CHECK(*app.file_tree().selected_index() < after_next + vp);

  // Walk back past the top of the window: the offset follows upward.
  const auto *prev = app.commands().find_by_name("list_prev");
  REQUIRE(prev != nullptr);
  for (std::size_t i = 0; i < vp + 5; ++i)
    REQUIRE(app.commands().execute(prev->id).has_value());
  CHECK(*app.file_tree().selected_index() == 99 - (vp + 5));
  CHECK(files->first_row() == *app.file_tree().selected_index());
  CHECK(files->first_row() < after_next);
}

TEST_CASE("file tree: list_expand/list_collapse change the visible rows") {
  REQUIRE(g_dummy_env);
  Temp_tree tree("otter_ft_expand");
  tree.dir("sub");
  tree.file("sub/a.txt", "a");
  tree.file("sub/b.txt", "b");
  tree.file("sub/c.txt", "c");
  tree.file("root.txt", "r");
  App app;
  otter::test::hide_files_panel(app);
  app.set_file_tree_root(tree.root);
  show_files_panel(app);

  // dirs_first: "sub" (collapsed) then "root.txt".
  const std::size_t collapsed = app.file_tree().visible().size();
  CHECK(collapsed == 2);
  REQUIRE(app.file_tree().select_path(tree / "sub"));
  REQUIRE(app.file_tree().selected_index().has_value());
  CHECK(*app.file_tree().selected_index() == 0);

  const auto *expand = app.commands().find_by_name("list_expand");
  const auto *collapse = app.commands().find_by_name("list_collapse");
  REQUIRE(expand != nullptr);
  REQUIRE(collapse != nullptr);
  REQUIRE(app.commands().execute(expand->id).has_value());
  CHECK(app.file_tree().visible().size() == collapsed + 3);
  // The directory stays selected and the selection follows the expansion.
  CHECK(app.file_tree().selected().filename() == "sub");

  REQUIRE(app.commands().execute(collapse->id).has_value());
  CHECK(app.file_tree().visible().size() == collapsed);
  CHECK(app.file_tree().selected().filename() == "sub");

  // list_activate on a directory IS the toggle (the single-click path).
  const auto *activate = app.commands().find_by_name("list_activate");
  REQUIRE(activate != nullptr);
  REQUIRE(app.commands().execute(activate->id).has_value());
  CHECK(app.file_tree().visible().size() == collapsed + 3);
  REQUIRE(app.commands().execute(activate->id).has_value());
  CHECK(app.file_tree().visible().size() == collapsed);
}

// -- file tree context menu ---------------------------------------------------

static void push_right_press(float x, float y, int clicks = 1) {
  otter::sdl::push_mouse_button(x, y, clicks, /*down=*/true, /*mods=*/0,
                                otter::sdl::Mouse_button::right);
}

// The suite's headless env sets OTTER_NO_PLUGIN, so the built-in
// filetree_menu.lua never loads here; every menu case registers the rows it
// asserts against (the same registration path the built-in uses).
static void register_menu_rows(App &app) {
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    otter.filetree.action("Open", function(info)
      return otter.filetree.open(info.path)
    end, {["for"] = "dir"})
    otter.filetree.action("Mark", function(info)
      CAPTURE = info.path
    end, {["for"] = "any"})
  )lua");
}

TEST_CASE("file tree: right-click opens the context menu at the pointer") {
  REQUIRE(g_dummy_env);
  Temp_tree tree("otter_ft_menu");
  tree.dir("sub");
  tree.file("sub/inner.txt", "i");
  tree.file("alpha.txt", "a");
  tree.file("beta.lua", "x=1");
  App app;
  otter::test::hide_files_panel(app);
  app.set_file_tree_root(tree.root);
  show_files_panel(app);
  register_menu_rows(app);

  // Right-press row 0 = "sub" (dirs first). The card anchors at the pointer
  // captured at open (not the configured message anchor) and carries the
  // row's name.
  push_right_press(5.0f, 2.0f);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  REQUIRE(app.popup_count() == 1);
  CHECK(app.popup_modal_active());
  CHECK(app.popup_front_anchor() == otter::app::Popup_anchor::pointer);
  CHECK(app.popup_front_title() == "sub");
  // The registered rows: Open (dir) + Mark (any); nothing else matches.
  CHECK(app.popup_action_count() == 2);

  // Run slot 0 ("Open"): the directory toggles (visible rows grow by one).
  const std::size_t before = app.file_tree().visible().size();
  app.popup_run_action(0);
  CHECK(app.popup_count() == 0);
  CHECK(app.file_tree().visible().size() == before + 1);
}

TEST_CASE(
    "file tree: Esc dismisses the context menu; a right release is a no-op") {
  REQUIRE(g_dummy_env);
  Temp_tree tree("otter_ft_menu2");
  tree.dir("sub");
  tree.file("alpha.txt", "a");
  App app;
  otter::test::hide_files_panel(app);
  app.set_file_tree_root(tree.root);
  show_files_panel(app);
  register_menu_rows(app);

  // Esc dismisses the card (the popup state owns the keyboard).
  push_right_press(5.0f, 2.0f);
  otter::sdl::push_key(Key::escape);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  CHECK(app.popup_count() == 0);
}

// The card from a right press survives its own release: the release is
// dropped before the gesture layer (no <mouse-right-up> exists).
TEST_CASE("file tree: the right release never closes the menu") {
  REQUIRE(g_dummy_env);
  Temp_tree tree("otter_ft_menu2b");
  tree.dir("sub");
  tree.file("alpha.txt", "a");
  App app;
  otter::test::hide_files_panel(app);
  app.set_file_tree_root(tree.root);
  show_files_panel(app);
  register_menu_rows(app);
  push_right_press(5.0f, 2.0f);
  otter::sdl::push_mouse_button(5.0f, 2.0f, 1, /*down=*/false, /*mods=*/0,
                                otter::sdl::Mouse_button::right);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  CHECK(app.popup_count() == 1);
}

// A clicks=2 right press still opens exactly one card (clicks are a left
// gesture concept).
TEST_CASE("file tree: a double right press still opens one card") {
  REQUIRE(g_dummy_env);
  Temp_tree tree("otter_ft_menu2c");
  tree.dir("sub");
  tree.file("alpha.txt", "a");
  App app;
  otter::test::hide_files_panel(app);
  app.set_file_tree_root(tree.root);
  show_files_panel(app);
  register_menu_rows(app);
  push_right_press(5.0f, 2.0f, /*clicks=*/2);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  CHECK(app.popup_count() == 1);
}

TEST_CASE("file tree: clicking away dismisses the menu without fall-through") {
  REQUIRE(g_dummy_env);
  Temp_tree tree("otter_ft_menu3");
  tree.dir("sub");
  tree.file("alpha.txt", "a");
  App app;
  otter::test::hide_files_panel(app);
  app.set_file_tree_root(tree.root);
  show_files_panel(app);
  register_menu_rows(app);
  push_right_press(5.0f, 2.0f);
  otter::sdl::push_mouse_button(600.0f, 300.0f); // left press in the editor
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  CHECK(app.popup_count() == 0);
  // The dismissal press never fell through to the body: the caret stays.
  CHECK(app.editor().cursor().line(app.document()) == 0);
  CHECK(app.editor().cursor().char_col(app.document()) == 0);
}

TEST_CASE("file tree: <mouse-right> rebinds like every panel row") {
  REQUIRE(g_dummy_env);
  Temp_tree tree("otter_ft_menu4");
  tree.dir("sub");
  tree.file("alpha.txt", "a");
  App app;
  otter::test::hide_files_panel(app);
  app.set_file_tree_root(tree.root);
  show_files_panel(app);
  register_menu_rows(app);
  // otter.panel.bind overrides the default row: the bare press now walks
  // the list and the chord'd variant takes the menu binding.
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    otter.panel.bind("files", {
      ["<mouse-right>"] = "list_next",
      ["ctrl-<mouse-right>"] = "filetree_menu",
    })
  )lua");
  // Bare right-press runs list_next: the tree starts on row 0 ("sub"), so
  // the step walks to row 1 ("alpha.txt"); no card opens.
  REQUIRE(app.file_tree().select_path(tree / "sub"));
  otter::sdl::push_mouse_button(5.0f, 2.0f, 1, true, 0,
                                otter::sdl::Mouse_button::right);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  CHECK(app.popup_count() == 0);
  REQUIRE(app.file_tree().selected_index().has_value());
  CHECK(*app.file_tree().selected_index() == 1);
}

// The ctrl- chord rides the same rebind: it still opens the menu (the
// rebind took both rows).
TEST_CASE("file tree: ctrl-<mouse-right> still opens the menu") {
  REQUIRE(g_dummy_env);
  Temp_tree tree("otter_ft_menu4b");
  tree.dir("sub");
  tree.file("alpha.txt", "a");
  App app;
  otter::test::hide_files_panel(app);
  app.set_file_tree_root(tree.root);
  show_files_panel(app);
  register_menu_rows(app);
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    otter.panel.bind("files", {
      ["<mouse-right>"] = "list_next",
      ["ctrl-<mouse-right>"] = "filetree_menu",
    })
  )lua");
  otter::sdl::push_mouse_button(5.0f, 2.0f, /*clicks=*/1, /*down=*/true,
                                otter::key::mod_ctrl,
                                otter::sdl::Mouse_button::right);
  otter::sdl::push_quit(); // the chord dies while the card owns the keyboard
  REQUIRE(app.run() == 0);
  CHECK(app.popup_count() == 1);
  CHECK(app.popup_front_title() == "sub");
}

// The blocker's pin: the card anchors at the pointer CAPTURED at open — a
// pointer move after open must not move the card. The click targets the
// row rect the card was DRAWN at (computed from the anchor point + the
// backend's line height); with the live-pointer anchor the motion would
// re-anchor the card and the click would land above the moved band and
// dismiss instead of running the row.
TEST_CASE("file tree: the menu stays anchored after a pointer move") {
  REQUIRE(g_dummy_env);
  Temp_tree tree("otter_ft_menu5");
  tree.dir("sub");
  tree.file("sub/inner.txt", "i");
  tree.file("alpha.txt", "a");
  App app;
  otter::test::hide_files_panel(app);
  app.set_file_tree_root(tree.root);
  show_files_panel(app);
  register_menu_rows(app);
  push_right_press(5.0f, 2.0f);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);   // startup + open; the quit-latched draw is skipped
  app.pump_frame_for_test(); // the card's frame: popup_rect_ armed as drawn
  // The backend lives once run() started: compute the drawn band here
  // (the anchor (5, 2 → kOverlayTop 12): title at +6, one body line, rows
  // at +12+2*line_h).
  const float h = app.line_height();
  REQUIRE(h > 0.0f);
  const float row0_y = 24.0f + 2.0f * h + h / 2.0f;
  otter::sdl::push_mouse_motion(5.0f, 60.0f); // the cursor, not the card
  app.pump_frame_for_test(); // the motion drains in its own frame
  otter::sdl::push_mouse_button(100.0f, row0_y); // the recorded row rect
  app.pump_frame_for_test(); // the click drains in the next frame
  // The row ran where the card was drawn: "Open" toggled the directory
  // (the collapsed tree lists sub + alpha.txt; expanding sub adds its child).
  CHECK(app.popup_count() == 0);
  CHECK(app.file_tree().visible().size() == 3);
}

// The row-hit path needs a drawn frame: the click lands inside the drawn
// card, popup_row_at executes and runs the hit row (the frame-between
// pattern the first round's tests lacked).
TEST_CASE("file tree: a frame between open and click runs the hit row") {
  REQUIRE(g_dummy_env);
  Temp_tree tree("otter_ft_menu6");
  tree.dir("sub");
  tree.file("sub/inner.txt", "i");
  tree.file("alpha.txt", "a");
  App app;
  otter::test::hide_files_panel(app);
  app.set_file_tree_root(tree.root);
  show_files_panel(app);
  register_menu_rows(app);
  push_right_press(5.0f, 2.0f);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);   // startup + open; the quit-latched draw is skipped
  app.pump_frame_for_test(); // the card's frame: popup_rect_ armed as drawn
  // The backend lives once run() started: compute the drawn row here.
  const float h = app.line_height();
  REQUIRE(h > 0.0f);
  const float row0_y = 24.0f + 2.0f * h + h / 2.0f; // row 0, as drawn
  otter::sdl::push_mouse_button(100.0f, row0_y);
  app.pump_frame_for_test(); // the click drains in its own frame
  CHECK(app.popup_count() == 0);
  CHECK(app.file_tree().visible().size() == 3); // "Open" ran
}

// The dismissal pins (title-band press and the second right press): a press
// on the card above the rows dismisses without running anything, and a
// right press while the menu is live dismisses WITHOUT reopening (the
// context-menu convention; the same consuming press can never reopen).
TEST_CASE("file tree: title-band and repeat-right presses dismiss") {
  REQUIRE(g_dummy_env);
  Temp_tree tree("otter_ft_menu7");
  tree.dir("sub");
  tree.file("alpha.txt", "a");
  App app;
  otter::test::hide_files_panel(app);
  app.set_file_tree_root(tree.root);
  show_files_panel(app);
  register_menu_rows(app);
  sol::state_view view(app.script()->lua_state()->raw());
  push_right_press(5.0f, 2.0f);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);   // startup + open; the quit-latched draw is skipped
  app.pump_frame_for_test(); // the card's frame: popup_rect_ armed as drawn
  // (1) A left press on the title band: above the rows — dismisses,
  // nothing runs.
  otter::sdl::push_mouse_button(100.0f, 16.0f);
  app.pump_frame_for_test();
  CHECK(app.popup_count() == 0);
  // (2) The same right press that just dismissed reopens (the menu is a
  // press gesture: open again on the tree row).
  push_right_press(5.0f, 2.0f);
  app.pump_frame_for_test(); // opens AND draws (the end-of-batch draw)
  REQUIRE(app.popup_count() == 1);
  // (3) A second right press while the menu is live dismisses WITHOUT
  // reopening (Gap A: the consuming press returns before the focus move
  // and the dispatch).
  push_right_press(600.0f, 300.0f);
  app.pump_frame_for_test();
  CHECK(app.popup_count() == 0);
  // No row ever ran: the tree is unchanged and "Mark" never captured.
  CHECK(app.file_tree().visible().size() == 2);
  CHECK_FALSE(view["CAPTURE"].valid()); // "Mark" never ran
}

// The wrong-target pin (MAJOR 1): a right press over the EDITOR while the
// tree is focused focuses the editor (the shared press-to-focus move) and
// <mouse-right> reaches the editor's key layer — no menu can open from a
// stale tree focus, and filetree_menu's panel hit test would refuse anyway.
TEST_CASE("file tree: a right press over the editor focuses the editor") {
  REQUIRE(g_dummy_env);
  Temp_tree tree("otter_ft_menu8");
  tree.dir("sub");
  tree.file("alpha.txt", "a");
  App app;
  otter::test::hide_files_panel(app);
  app.set_file_tree_root(tree.root);
  show_files_panel(app);
  register_menu_rows(app);
  sol::state_view view(app.script()->lua_state()->raw());
  push_right_press(600.0f, 100.0f); // over the editor (tree spans x < 256)
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  CHECK(app.popup_count() == 0);
  REQUIRE(app.focus_manager().focus() != nullptr);
  CHECK(app.focus_manager().focus()->id() == "editor");
  CHECK_FALSE(view["CAPTURE"].valid()); // "Mark" never ran
}

// The edge clamp (MINOR 8's pointer-clamp pin): a right press near the
// bottom of the content band opens the card clamped INSIDE the band — the
// click at the clamped card's row rect runs the row (an unclamped card
// would sit past the status bar and the click would miss).
TEST_CASE("file tree: the menu clamps inside the band near the screen edge") {
  REQUIRE(g_dummy_env);
  Temp_tree tree("otter_ft_menu9");
  // Enough rows that the bottom-edge press (y=690) sits ON a drawn row:
  // zero-padded names keep the case-insensitive sort contiguous.
  for (int i = 0; i < 45; ++i) {
    const std::string name = "w" + (i < 10 ? std::string("0") : std::string()) +
                             std::to_string(i) + ".txt";
    tree.file(name, "x");
  }
  App app;
  otter::test::hide_files_panel(app);
  app.set_file_tree_root(tree.root);
  show_files_panel(app);
  register_menu_rows(app);
  // The last FULLY drawn row's band ends at 31*h = 682 (the 32nd row is
  // the blank partial strip), so press at y=675: row 30, near the bottom.
  push_right_press(5.0f, 675.0f);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);   // startup + open; the quit-latched draw is skipped
  app.pump_frame_for_test(); // the clamped card's frame: rect armed as drawn
  // The backend lives once run() started: compute the clamped geometry
  // here (panel_h = 5*line_h + 14: one body line + 2 modal rows + 1
  // action; the clamp keeps the card top at status_top - panel_h - 4).
  const float h = app.line_height();
  REQUIRE(h > 0.0f);
  // clamped_y = 678 - 4h (status_top 696 - panel_h - 4); band_top adds
  // the 12px pad + the title/body lines (2h); row 0 is one half-line in.
  const float row0_y = 678.0f - 4.0f * h + 12.0f + 2.0f * h + h / 2.0f;
  otter::sdl::push_mouse_button(100.0f, row0_y);
  app.pump_frame_for_test(); // the click drains in its own frame
  // The clamped card's row 0 ran "Mark" on the pressed row: the captured
  // path names the row under the ORIGINAL press (w30 at h=22).
  CHECK(app.popup_count() == 0);
  sol::state_view view(app.script()->lua_state()->raw());
  REQUIRE(view["CAPTURE"].valid());
  const std::string captured = view["CAPTURE"].get<std::string>();
  const int pressed = static_cast<int>(675.0f / app.line_height());
  CHECK(captured.ends_with("w" + std::to_string(pressed) + ".txt"));
  CHECK(app.file_tree().visible().size() == 45); // nothing toggled
}

// The one-shot contract behind erase_menu_rows: the card's wrapped refs are
// live in the ActionRegistry while the menu is up, and they go with the
// card at BOTH leave points — dismissing without invoking prunes them
// (popup_dismiss), and invoking a row prunes the whole card's rows after the
// run (popup_run_action). size() is the existing seam (script_test uses it).
TEST_CASE("file tree: menu rows are one-shot in the ActionRegistry") {
  REQUIRE(g_dummy_env);
  Temp_tree tree("otter_ft_menu_erase");
  tree.dir("prune");
  tree.file("alpha.txt", "a");
  App app;
  otter::test::hide_files_panel(app);
  app.set_file_tree_root(tree.root);
  show_files_panel(app);
  register_menu_rows(app);

  const std::size_t baseline = app.script()->actions().size();
  push_right_press(5.0f, 2.0f);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  REQUIRE(app.popup_count() == 1);
  // Both rows are live refs while the card is up.
  CHECK(app.script()->actions().size() == baseline + 2);

  // Dismiss WITHOUT invoking: Esc pops the card and prunes every row it
  // carried (the card-leave erase in dismiss_top_popup/popup_dismiss).
  otter::sdl::push_key(Key::escape);
  app.pump_frame_for_test();
  CHECK(app.popup_count() == 0);
  CHECK(app.script()->actions().size() == baseline);

  // Invoke instead (the second card rides the pump seam — a second run()
  // never works: quit_requested_ never resets). popup_run_action runs the
  // row and THEN erases the whole card's rows.
  push_right_press(5.0f, 2.0f);
  app.pump_frame_for_test();
  REQUIRE(app.popup_count() == 1);
  CHECK(app.script()->actions().size() == baseline + 2);
  app.popup_run_action(1); // "Mark" — captures the path, tree untouched
  CHECK(app.popup_count() == 0);
  CHECK(app.script()->actions().size() == baseline);
  sol::state_view view(app.script()->lua_state()->raw());
  REQUIRE(view["CAPTURE"].valid());
  CHECK(view["CAPTURE"].get<std::string>() == tree / "prune");
}

// The drawn-output check (output_view_test precedent): width == byte
// length, and the backend captures what draw_text paints so the slot
// answer can be read straight off the rendered frame.
namespace {

class Slot_draw_backend final : public otter::render::Backend {
public:
  void clear(otter::render::Color) override {}
  void draw_rect(float, float, float, float, otter::render::Color) override {}
  void draw_text(float, float, std::string_view text,
                 otter::render::Color) override {
    texts.push_back(std::string(text));
  }
  void present() override {}
  float line_height() const override { return 10.0f; }
  float text_ascent() const override { return 0.0f; }
  float measure_text(std::string_view text) const override {
    return static_cast<float>(text.size());
  }
  std::vector<std::string> texts;
};

} // namespace

TEST_CASE(
    "filetree.render drives the App chain and the created-panel instance") {
  REQUIRE(g_dummy_env);
  Temp_tree tree("otter_ft_slot_draw");
  tree.file("one.txt", "one\n");
  App app;
  otter::test::hide_files_panel(app);
  app.set_file_tree_root(tree.root);
  REQUIRE(app.script() != nullptr);
  // Count-budget mode (script_test's Engine_fixture rationale).
  app.script()->memory_guard().set_count_budget_mode(true);
  sol::state_view view(app.script()->lua_state()->raw());
  auto *files = file_tree_panel(app);
  REQUIRE(files != nullptr);
  const otter::ui::Rect rect{0.0f, 0.0f, 300.0f, 100.0f};
  const otter::ui::Chrome chrome;
  Slot_draw_backend backend;
  const auto has_text = [&](const std::string &needle) {
    for (const std::string &run : backend.texts)
      if (run == needle)
        return true;
    return false;
  };
  const auto has_prefix = [&](const std::string &prefix) {
    for (const std::string &run : backend.texts)
      if (run.rfind(prefix, 0) == 0)
        return true;
    return false;
  };

  // Registered: the answer replaces the drawn name through the App's
  // closure chain — the end-to-end drawn-output proof (script_test owns
  // the row shape, the fallbacks and the abort path).
  view.safe_script(R"lua(
    otter.slot.register("filetree.render", function(info)
      return "SLOT:" .. info.name
    end)
  )lua");
  backend.texts.clear();
  files->render(backend, rect, chrome);
  CHECK(has_text("SLOT:one.txt"));
  CHECK_FALSE(has_text("one.txt"));

  // The otter.panel.create-built File_tree_view asks through the SAME
  // chain: the installer arms both construction sites.
  REQUIRE(app.create_panel("ft2", "filetree"));
  auto *created = app.focus_manager().find("ft2");
  REQUIRE(created != nullptr);
  backend.texts.clear();
  created->render(backend, rect, chrome);
  CHECK(has_text("SLOT:one.txt"));

  // Unregister: the built-in name returns wholesale on both instances.
  view.safe_script(R"lua(otter.slot.unregister("filetree.render"))lua");
  backend.texts.clear();
  files->render(backend, rect, chrome);
  CHECK(has_text("one.txt"));
  CHECK_FALSE(has_prefix("SLOT:"));
  backend.texts.clear();
  created->render(backend, rect, chrome);
  CHECK(has_text("one.txt"));
  CHECK_FALSE(has_prefix("SLOT:"));
}

TEST_CASE("file tree: list_activate opens a file and keeps the tree focused") {
  REQUIRE(g_dummy_env);
  Temp_tree tree("otter_ft_open");
  tree.file("open_me.txt", "opened through the tree\n");
  App app;
  otter::test::hide_files_panel(app);
  app.set_file_tree_root(tree.root);
  show_files_panel(app);

  REQUIRE(app.file_tree().select_path(tree / "open_me.txt"));
  const auto *activate = app.commands().find_by_name("list_activate");
  REQUIRE(activate != nullptr);
  REQUIRE(app.commands().execute(activate->id).has_value());

  CHECK(text_of(app.document()) == "opened through the tree\n");
  REQUIRE(app.focus_manager().focus() != nullptr);
  CHECK(app.focus_manager().focus()->id() == "files");
}

TEST_CASE("file tree: a click selects the row and opens the file") {
  REQUIRE(g_dummy_env);
  Temp_tree tree("otter_ft_click");
  tree.file("click_target.txt", "clicked open\n");
  App app;
  otter::test::hide_files_panel(app);
  app.set_file_tree_root(tree.root);
  show_files_panel(app);

  // Row 0 (the only file) starts at the rect top; y=1 is inside it whatever
  // the line height is.
  otter::sdl::push_mouse_button(100.0f, 1.0f);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  REQUIRE(app.file_tree().selected_index().has_value());
  CHECK(*app.file_tree().selected_index() == 0);
  CHECK(app.file_tree().selected().filename() == "click_target.txt");
  CHECK(text_of(app.document()) == "clicked open\n");
  REQUIRE(app.focus_manager().focus() != nullptr);
  CHECK(app.focus_manager().focus()->id() == "files");

  // A press below the last row only takes focus; the selection survives.
  App app2;
  otter::test::hide_files_panel(app2);
  app2.set_file_tree_root(tree.root);
  show_files_panel(app2);
  REQUIRE(app2.file_tree().select_path(tree / "click_target.txt"));
  otter::sdl::push_mouse_button(100.0f, 400.0f);
  otter::sdl::push_quit();
  REQUIRE(app2.run() == 0);
  CHECK(app2.file_tree().selected().filename() == "click_target.txt");
  REQUIRE(app2.focus_manager().focus() != nullptr);
  CHECK(app2.focus_manager().focus()->id() == "files");
}

TEST_CASE("file tree: the wheel scrolls the list, not the editor") {
  REQUIRE(g_dummy_env);
  Temp_tree tree("otter_ft_wheel");
  for (int i = 0; i < 200; ++i)
    tree.file("w" + std::to_string(1000 + i) + ".txt", "x");
  const std::string path = otter::test::temp_path("otter_ft_wheel_doc.txt");
  {
    std::ofstream out(path, std::ios::binary);
    for (int i = 0; i < 400; ++i)
      out << "line " << i << "\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  app.set_file_tree_root(tree.root);
  REQUIRE(app.load_file(path));
  show_files_panel(app);

  // Five notches: one row each in a panel, never three body lines.
  otter::sdl::push_wheel(-5.0f);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  auto *files = file_tree_panel(app);
  REQUIRE(files != nullptr);
  CHECK(files->first_row() == 5);
  CHECK_FALSE(app.file_tree().selected_index().has_value());
  CHECK(app.viewport().first_line() == 0);
  std::filesystem::remove(path);
}

// -- file operations and dialogs ---------------------------------------------

TEST_CASE("file operations: a opens the prompt and creates the file in the "
          "tree root") {
  REQUIRE(g_dummy_env);
  Temp_tree tree("otter_ft_new");
  App app;
  otter::test::hide_files_panel(app);
  app.set_file_tree_root(tree.root);
  show_files_panel(app);

  // 'a' is the panel-layer binding. With the sidebar focused SDL text input
  // is off, so no paired text event follows the chord; the typed name lands
  // in the prompt (which turns text input back on).
  otter::sdl::push_raw_key('a');
  otter::sdl::push_text_input("new.txt");
  otter::sdl::push_key(Key::enter);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK(std::filesystem::is_regular_file(tree / "new.txt"));
  // The tree refreshed and selected what the operation produced.
  bool listed = false;
  for (const otter::file::TreeNode *node : app.file_tree().visible())
    listed = listed || node->name == "new.txt";
  CHECK(listed);
  CHECK(app.file_tree().selected().filename() == "new.txt");
  CHECK(app.focus_manager().focus()->id() == "files");
}

TEST_CASE("file operations: Esc cancels the prompt and creates nothing") {
  REQUIRE(g_dummy_env);
  Temp_tree tree("otter_ft_new_cancel");
  App app;
  otter::test::hide_files_panel(app);
  app.set_file_tree_root(tree.root);
  show_files_panel(app);

  otter::sdl::push_raw_key('a');
  otter::sdl::push_text_input("canceled.txt"); // typed into the dialog
  otter::sdl::push_key(Key::escape);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK_FALSE(std::filesystem::exists(tree / "canceled.txt"));
  CHECK(app.states().active_name().empty());
  // Prompt text never reached the document (the seed text is intact).
  CHECK(text_of(app.document()).find("canceled.txt") == std::string::npos);
}

TEST_CASE("file operations: delete needs confirmation; n keeps, y removes") {
  REQUIRE(g_dummy_env);
  Temp_tree tree("otter_ft_delete");
  tree.file("victim.txt", "keep me\n");

  {
    App app;
    otter::test::hide_files_panel(app);
    app.set_file_tree_root(tree.root);
    show_files_panel(app);
    REQUIRE(app.file_tree().select_path(tree / "victim.txt"));
    const auto *cmd = app.commands().find_by_name("file_delete");
    REQUIRE(cmd != nullptr);
    REQUIRE(app.commands().execute(cmd->id).has_value());

    // "n" declines; the file must survive.
    otter::sdl::push_raw_key('n');
    otter::sdl::push_quit();
    REQUIRE(app.run() == 0);
    CHECK(std::filesystem::exists(tree / "victim.txt"));
    CHECK(app.states().active_name().empty());
  }

  {
    App app;
    otter::test::hide_files_panel(app);
    app.set_file_tree_root(tree.root);
    show_files_panel(app);
    REQUIRE(app.file_tree().select_path(tree / "victim.txt"));
    const auto *cmd = app.commands().find_by_name("file_delete");
    REQUIRE(cmd != nullptr);
    REQUIRE(app.commands().execute(cmd->id).has_value());

    // "y" accepts; the default is no, so Enter would have declined.
    otter::sdl::push_raw_key('y');
    otter::sdl::push_quit();
    REQUIRE(app.run() == 0);
    CHECK_FALSE(std::filesystem::exists(tree / "victim.txt"));
  }
}

TEST_CASE("file operations: delete declines on Enter and Esc") {
  REQUIRE(g_dummy_env);
  Temp_tree tree("otter_ft_delete_default");
  for (const auto decline_key : {Key::enter, Key::escape}) {
    tree.file("victim.txt", "keep me\n");
    App app;
    otter::test::hide_files_panel(app);
    app.set_file_tree_root(tree.root);
    show_files_panel(app);
    REQUIRE(app.file_tree().select_path(tree / "victim.txt"));
    const auto *cmd = app.commands().find_by_name("file_delete");
    REQUIRE(cmd != nullptr);
    REQUIRE(app.commands().execute(cmd->id).has_value());
    otter::sdl::push_key(decline_key); // [y/N]: Enter and Esc both decline
    otter::sdl::push_quit();
    REQUIRE(app.run() == 0);
    CHECK(std::filesystem::exists(tree / "victim.txt"));
  }
}

TEST_CASE("a toast does not expire while a modal popup is up") {
  REQUIRE(g_dummy_env);
  App app;
  app.post_message(otter::app::Severity::info, "toast",
                   otter::app::Message_options{.duration_ms = 300});
  app.open_modal_popup("Held", "body", false, nullptr, nullptr);
  std::atomic<bool> done{false};
  std::thread release([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    if (!done.load(std::memory_order_relaxed)) {
      otter::sdl::push_key(Key::escape); // declines the popup
      push_quit_cmd();
    }
  });
  REQUIRE(app.run() == 0);
  done = true;
  release.join();
  // 700 ms passed with the popup up: the countdown was frozen, so the toast
  // is still visible when the popup closes.
  CHECK(app.notifications().current() != nullptr);
}

TEST_CASE("modal popup: a queued popup waits for the live one; each answer "
          "runs once") {
  REQUIRE(g_dummy_env);
  App app;

  int yes_count = 0;
  int no_count = 0;
  int second_yes = 0;
  int second_no = 0;
  app.open_modal_popup(
      "First", "first body", false, [&] { ++yes_count; }, [&] { ++no_count; });
  CHECK(app.popup_modal_active());
  CHECK(app.states().active_name() == "popup");

  // The second modal does not supersede the first: it queues behind it and
  // the first stays live.
  app.open_modal_popup(
      "Second", "second body", false, [&] { ++second_yes; },
      [&] { ++second_no; });
  CHECK(app.popup_count() == 2);
  CHECK(app.popup_modal_active());

  // Enter takes the visible default: [y/N] declines, and the queued popup
  // becomes live.
  const auto *accept = app.commands().find_by_name("popup_accept");
  REQUIRE(accept != nullptr);
  REQUIRE(app.commands().execute(accept->id).has_value());
  CHECK(yes_count == 0);
  CHECK(no_count == 1);
  CHECK(app.popup_count() == 1);
  CHECK(app.popup_modal_active());
  CHECK(app.states().active_name() == "popup");

  // Accepting the second runs its yes exactly once and leaves no state.
  app.popup_dismiss(true);
  CHECK(second_yes == 1);
  CHECK(second_no == 0);
  CHECK(app.popup_count() == 0);
  CHECK_FALSE(app.popup_modal_active());
  CHECK(app.states().active_name().empty());
  // The first popup's callbacks were never duplicated by the second one.
  CHECK(yes_count == 0);
  CHECK(no_count == 1);
}

TEST_CASE("Esc on the live popup promotes the next queued one") {
  REQUIRE(g_dummy_env);
  App app;
  int first_no = 0;
  int second_no = 0;
  app.open_modal_popup("First", "body", false, nullptr, [&] { ++first_no; });
  app.open_modal_popup("Second", "body", false, nullptr, [&] { ++second_no; });
  otter::sdl::push_key(Key::escape);  // declines the first
  otter::sdl::push_raw_key(0x0FFFFF); // one frame: the promotion tick
  otter::sdl::push_key(Key::escape);  // declines the promoted second
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  CHECK(first_no == 1);
  CHECK(second_no == 1);
  CHECK(app.popup_count() == 0);
  CHECK_FALSE(app.popup_modal_active());
  CHECK(app.states().active_name().empty());
}

TEST_CASE("opening the command line discards queued popups") {
  REQUIRE(g_dummy_env);
  App app;
  int declined = 0;
  app.open_modal_popup("First", "body", false, nullptr, [&] { ++declined; });
  app.open_modal_popup("Second", "body", false, nullptr, [&] { ++declined; });
  const auto *search = app.commands().find_by_name("search");
  REQUIRE(search != nullptr);
  REQUIRE(app.commands().execute(search->id).has_value());
  CHECK(declined == 2); // every dropped card still ran its decline once
  CHECK(app.popup_count() == 0);
  CHECK_FALSE(app.popup_modal_active());
  CHECK(app.states().active_name() == "prompt");
}

TEST_CASE("non-modal popup: no state switch, stays until Esc") {
  REQUIRE(g_dummy_env);
  App app;
  app.open_nonmodal_popup("detail", "long text", otter::app::Severity::error);
  CHECK(app.popup_count() == 1);
  CHECK_FALSE(app.popup_modal_active());
  // It owns no keyboard: no redirect state, no focus grab.
  CHECK(app.states().active_name().empty());

  otter::sdl::push_key(Key::escape); // closes the non-modal card
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  CHECK(app.popup_count() == 0);
  CHECK(app.states().active_name().empty());
}

TEST_CASE("messages overlay: newest first, markers, dedup and sources") {
  using otter::app::Message_options;
  otter::app::Notifications centre;
  const auto t0 = otter::app::Notifications::Clock::now();
  centre.tick(t0, false); // open the burst window

  centre.post(otter::app::Severity::info, "first");
  centre.post(otter::app::Severity::warn, "second",
              Message_options{.source = "file"});
  centre.post(otter::app::Severity::info, "same");
  centre.post(otter::app::Severity::info, "same"); // dedups into ×2
  centre.post(otter::app::Severity::error, "third");

  const auto card = otter::app::history_card(centre.history());
  CHECK(card.title == "Messages (4)");
  CHECK(card.body == "\xE2\x9C\x95 third\n"
                     "\xE2\x93\x98 same \xC3\x97"
                     "2\n"
                     "\xE2\x9A\xA0 second [file]\n"
                     "\xE2\x93\x98 first");

  otter::app::Notifications none;
  const auto empty = otter::app::history_card(none.history());
  CHECK(empty.title == "Messages");
  CHECK(empty.body == "No messages");
}

TEST_CASE("messages overlay: caps the body and says how much it shows") {
  const auto make_history = [](int n) {
    std::deque<otter::app::Message> history;
    for (int i = 0; i < n; ++i) {
      otter::app::Message message;
      message.text = "m" + std::to_string(i);
      history.push_front(message); // newest first
    }
    return history;
  };

  const auto capped = otter::app::history_card(make_history(25));
  CHECK(capped.title == "Messages (20 of 25)");
  CHECK(shadow::lines(capped.body) == 20u);
  CHECK(capped.body.rfind("\xE2\x93\x98 m24", 0) == 0); // newest kept
  CHECK(capped.body.find("\xE2\x93\x98 m4\n") == std::string::npos);

  const auto full = otter::app::history_card(make_history(7));
  CHECK(full.title == "Messages (7)");

  // Exactly the cap is not "truncated": the title states the count only.
  const auto exact = otter::app::history_card(make_history(20));
  CHECK(exact.title == "Messages (20)");
}

TEST_CASE("a message's text is flattened to one card row") {
  otter::app::Notifications centre;
  centre.tick(otter::app::Notifications::Clock::now(), false);
  centre.post(otter::app::Severity::info, "two\nlines");
  const auto card = otter::app::history_card(centre.history());
  CHECK(card.body == "\xE2\x93\x98 two lines");
}

TEST_CASE("M-x messages raises one non-modal card that frees the keyboard") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_messages_card.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "abc\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  app.post_message(otter::app::Severity::info, "hello");

  const auto *cmd = app.commands().find_by_name("messages");
  REQUIRE(cmd != nullptr);
  REQUIRE(app.commands().execute(cmd->id).has_value());
  CHECK(app.popup_count() == 1);

  // The card owns no keyboard: a printable key still lands in the document.
  // A modal card would swallow it, so this also pins the non-modal shape.
  otter::sdl::push_text_input("Z");
  push_save(); // the typed key dirtied the buffer; quit would want a confirm
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  CHECK(text_of(app.document()) == "Zabc\n");
}

TEST_CASE("a modal queued behind a non-modal takes the keyboard after Esc") {
  REQUIRE(g_dummy_env);
  App app;
  int yes = 0;
  int no = 0;
  app.open_nonmodal_popup("detail", "long text");
  app.open_modal_popup("Confirm", "body", true, [&] { ++yes; }, [&] { ++no; });
  CHECK(app.popup_count() == 2);
  // The non-modal front keeps the slot, so the modal does not grab the
  // keyboard yet.
  CHECK_FALSE(app.popup_modal_active());
  CHECK(app.states().active_name().empty());

  otter::sdl::push_key(Key::escape); // closes the non-modal, promotes the modal
  otter::sdl::push_raw_key('y');     // answers the now-live modal
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  CHECK(yes == 1);
  CHECK(no == 0);
  CHECK(app.popup_count() == 0);
  CHECK(app.states().active_name().empty());
}

TEST_CASE("clicking a toast with a detail opens a non-modal card") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_toast_click.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "x\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  app.post_message(otter::app::Severity::warn, "boom",
                   otter::app::Message_options{.detail = "stack trace"});
  // The toast lane sits in the status row; the first frame of run() stores
  // its rect, then this press hits it.
  otter::sdl::push_mouse_button(600.0f, 705.0f);
  push_quit_cmd();
  REQUIRE(app.run() == 0);

  CHECK(app.notifications().current() == nullptr); // toast dismissed
  CHECK(app.popup_count() == 1);                   // detail card queued
  CHECK_FALSE(app.popup_modal_active());           // it is non-modal
  CHECK(app.states().active_name().empty());       // and took no keyboard
}

TEST_CASE("promoting a queued modal waits for a live command line") {
  REQUIRE(g_dummy_env);
  App app;
  int yes = 0;
  int no = 0;
  const auto *search = app.commands().find_by_name("search");
  REQUIRE(search != nullptr);
  REQUIRE(app.commands().execute(search->id).has_value());
  REQUIRE(app.states().active_name() == "prompt");
  app.open_nonmodal_popup("detail", "long text");
  app.open_modal_popup("Confirm", "body", true, [&] { ++yes; }, [&] { ++no; });
  // Dropping the front card must not steal the prompt: switching to the card
  // would run the prompt's on_exit and record it as the return target, so
  // closing the card would land in an empty command line.
  app.popup_dismiss(false);
  CHECK(app.popup_count() == 1);
  CHECK(app.popup_modal_active());
  CHECK(app.states().active_name() == "prompt");

  // Closing the prompt lets the next key promote the modal, which answers on
  // the key that follows.
  otter::sdl::push_key(Key::escape); // closes the prompt
  otter::sdl::push_raw_key('y');     // answers the now-live modal
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  CHECK(yes == 1);
  CHECK(no == 0);
  CHECK(app.popup_count() == 0);
}

TEST_CASE("a toast click raises no card while the command line is open") {
  REQUIRE(g_dummy_env);
  App app;
  app.post_message(otter::app::Severity::warn, "boom",
                   otter::app::Message_options{.detail = "stack trace"});
  pump_frames(1);                // a frame arms the toast's drawn rect
  otter::sdl::push_raw_key('/'); // opens the search prompt
  otter::sdl::push_mouse_button(600.0f, 705.0f); // the toast lane, hidden
  otter::sdl::push_key(Key::escape);             // closes the prompt
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  CHECK(app.popup_count() == 0); // no detail card was raised over the prompt
}

TEST_CASE("a toast click raises no card while the palette is open") {
  REQUIRE(g_dummy_env);
  App app;
  app.post_message(otter::app::Severity::warn, "boom",
                   otter::app::Message_options{.detail = "stack trace"});
  pump_frames(1); // a frame arms the toast's drawn rect
  push_alt_x();   // opens M-x
  otter::sdl::push_mouse_button(600.0f, 705.0f); // the toast lane
  otter::sdl::push_key(Key::escape);             // mx_cancel
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  CHECK(app.popup_count() == 0); // the palette was not covered by a card
}

TEST_CASE("a toast click opens its card while the tree has focus") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  show_files_panel(app); // a focused tree is not a keyboard surface
  app.post_message(otter::app::Severity::warn, "boom",
                   otter::app::Message_options{.detail = "stack trace"});
  pump_frames(1);                                // arms the toast's drawn rect
  otter::sdl::push_mouse_button(600.0f, 705.0f); // the toast lane
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  CHECK(app.popup_count() == 1); // the detail card is still reachable
}

TEST_CASE("action card: modal, owns the popup state, plain cards have none") {
  REQUIRE(g_dummy_env);
  App app;
  app.open_action_popup("Save failed", "disk full", {{"Retry save", [] {}}},
                        otter::app::Severity::error);
  CHECK(app.popup_modal_active());
  CHECK(app.states().active_name() == "popup");
  CHECK(app.popup_action_count() == 1);
  // Esc/decline drops the card without running an action.
  app.popup_dismiss(false);
  CHECK(app.popup_count() == 0);
  CHECK(app.states().active_name().empty());

  // A confirm card keeps today's shape: modal, no action slots.
  app.open_modal_popup("Confirm", "body", false, nullptr, nullptr);
  CHECK(app.popup_modal_active());
  CHECK(app.popup_action_count() == 0);
  app.popup_dismiss(false);
}

TEST_CASE(
    "action slots 1..9 run once and close; Esc runs none; Enter/y run the "
    "highlighted row") {
  REQUIRE(g_dummy_env);
  App app;
  const auto named = [&](const char *n) {
    const auto *cmd = app.commands().find_by_name(n);
    REQUIRE(cmd != nullptr);
    return cmd->id;
  };
  const auto *popup_state = app.states().find("popup");
  REQUIRE(popup_state != nullptr);
  for (std::size_t slot = 1; slot <= otter::app::kPopupActionSlots; ++slot) {
    const std::string name = "popup_action_" + std::to_string(slot);
    CHECK(popup_state->keymap.lookup(otter::test::seq_of(std::to_string(slot)))
              .value() == named(name.c_str()));
  }

  std::array<int, otter::app::kPopupActionSlots> runs{};
  const auto open = [&] {
    std::vector<otter::app::Popup_action> actions;
    for (std::size_t i = 0; i < runs.size(); ++i)
      actions.push_back(
          otter::app::Popup_action{std::string(1, static_cast<char>('A' + i)),
                                   [&runs, i] { ++runs[i]; }});
    app.open_action_popup("Pick", "body", std::move(actions));
    REQUIRE(app.popup_action_count() == otter::app::kPopupActionSlots);
  };

  // Each slot runs exactly once and the card closes (state left too). Slot 4
  // and slot 9 are asserted explicitly: the capacity lift, not a prefix.
  for (std::size_t i = 0; i < runs.size(); ++i) {
    runs.fill(0);
    open();
    app.popup_run_action(i);
    for (std::size_t j = 0; j < runs.size(); ++j)
      CHECK(runs[j] == (j == i ? 1 : 0));
    CHECK(app.popup_count() == 0);
    CHECK(app.states().active_name().empty());
  }

  // Esc / popup_no runs no action.
  runs.fill(0);
  open();
  app.popup_dismiss(false);
  for (const int count : runs)
    CHECK(count == 0);
  CHECK(app.popup_count() == 0);

  // Enter (popup_accept) runs the highlighted row; it starts at slot 1.
  runs.fill(0);
  open();
  REQUIRE(app.commands().execute(named("popup_accept")).has_value());
  CHECK(runs[0] == 1);
  for (std::size_t j = 1; j < runs.size(); ++j)
    CHECK(runs[j] == 0);
  CHECK(app.popup_count() == 0);

  // y (popup_yes) is the same accept path.
  runs.fill(0);
  open();
  REQUIRE(app.commands().execute(named("popup_yes")).has_value());
  CHECK(runs[0] == 1);
  CHECK(app.popup_count() == 0);
}

TEST_CASE("an out-of-range action slot leaves the card live") {
  REQUIRE(g_dummy_env);
  App app;
  int runs = 0;
  app.open_action_popup("Pick", "body", {{"Only", [&] { ++runs; }}});
  app.popup_run_action(1); // no second slot
  CHECK(runs == 0);
  CHECK(app.popup_count() == 1);
  CHECK(app.popup_modal_active());
  CHECK(app.states().active_name() == "popup");

  app.popup_run_action(0);
  CHECK(runs == 1);
  CHECK(app.popup_count() == 0);
}

TEST_CASE("a tenth action is dropped; only the first nine slots exist") {
  REQUIRE(g_dummy_env);
  App app;
  std::array<int, 10> runs{};
  std::vector<otter::app::Popup_action> actions;
  for (std::size_t i = 0; i < runs.size(); ++i)
    actions.push_back(otter::app::Popup_action{
        std::string(1, static_cast<char>('A' + i)), [&runs, i] { ++runs[i]; }});
  app.open_action_popup("Pick", "body", std::move(actions));
  CHECK(app.popup_action_count() == otter::app::kPopupActionSlots);
  app.popup_run_action(9); // truncated: no such slot
  CHECK(runs[9] == 0);
  CHECK(app.popup_count() == 1);
  app.popup_run_action(8); // the last surviving slot still runs
  CHECK(runs[8] == 1);
  CHECK(runs[9] == 0);
  CHECK(app.popup_count() == 0);
}

TEST_CASE("an action card queued behind a confirm promotes after dismissal") {
  REQUIRE(g_dummy_env);
  App app;
  int runs = 0;
  app.open_modal_popup("Confirm", "body", false, nullptr, nullptr);
  app.open_action_popup("Save failed", "why",
                        {{"Retry save", [&] { ++runs; }}});
  CHECK(app.popup_count() == 2);
  CHECK(app.popup_action_count() == 0); // the confirm front has no actions

  app.popup_dismiss(false); // answer the confirm; the action card promotes
  CHECK(app.popup_count() == 1);
  CHECK(app.popup_modal_active());
  CHECK(app.states().active_name() == "popup");
  CHECK(app.popup_action_count() == 1);

  app.popup_run_action(0);
  CHECK(runs == 1);
  CHECK(app.popup_count() == 0);
}

TEST_CASE("an action card waits for a live M-x instead of superseding it") {
  REQUIRE(g_dummy_env);
  App app;
  int runs = 0;
  std::string state_at_open;
  bool card_queued = false;
  // M-x needs the frame's backend to measure candidates, so the card is
  // opened from a command bound inside the live palette (the real async
  // failure path runs on the same UI thread mid-surface).
  otter::command::Command action_cmd;
  action_cmd.name = "test_action_card";
  action_cmd.category = "test";
  action_cmd.handler = [&]() -> otter::command::Result<void> {
    state_at_open = app.states().active_name();
    app.open_action_popup("Save failed", "why",
                          {{"Retry save", [&] { ++runs; }}});
    card_queued = app.states().active_name() == "mx" &&
                  app.popup_count() == 1 && app.popup_modal_active();
    return {};
  };
  auto id = app.commands().register_command(std::move(action_cmd));
  REQUIRE(id.has_value());
  auto *mx_state = app.states().find("mx");
  REQUIRE(mx_state != nullptr);
  REQUIRE(
      mx_state->keymap.bind(otter::test::seq_of("ctrl-t"), *id).has_value());

  push_alt_x();                      // opens M-x
  otter::sdl::push_ctrl_key('t');    // queues the action card mid-palette
  otter::sdl::push_key(Key::escape); // closes M-x
  otter::sdl::push_raw_key('1');     // promotes the card, then runs slot 1
  push_quit_cmd();
  REQUIRE(app.run() == 0);

  CHECK(state_at_open == "mx");
  CHECK(card_queued); // did not steal the palette
  CHECK(runs == 1);
  CHECK(app.popup_count() == 0);
  CHECK(app.states().active_name().empty());
}

TEST_CASE("Lua actions open a modal action card and run exactly once") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.script() != nullptr);
  const std::uint64_t toast =
      app.post_lua_message(otter::app::Severity::info, "toast", {});

  const std::string cfg = otter::test::temp_path("otter_lua_action_card.lua");
  {
    std::ofstream out(cfg, std::ios::binary);
    out << R"lua(
lua_action_runs = 0
lua_action_posted = otter.message.post("warn", "Save failed", {
  detail = "disk full",
  source = "lua",
  actions = {
    { label = "Retry save", run = function()
        lua_action_runs = lua_action_runs + 1
      end },
  },
})
assert(type(lua_action_posted) == "number" and lua_action_posted > 0)
)lua";
  }
  REQUIRE(app.load_config(cfg));

  // One modal card, recorded in the history only: the toast lane is untouched.
  CHECK(app.popup_count() == 1);
  CHECK(app.popup_modal_active());
  CHECK(app.states().active_name() == "popup");
  CHECK(app.popup_action_count() == 1);
  CHECK(app.popup_selected_action() == 0);
  REQUIRE(app.notifications().current() != nullptr);
  CHECK(app.notifications().current()->id == toast);
  CHECK(app.notifications().current()->text == "toast");
  REQUIRE_FALSE(app.notifications().history().empty());
  CHECK(app.notifications().history().front().text == "Save failed");
  CHECK(app.notifications().history().front().detail == "disk full");

  // The absolute slot key runs the row exactly once and closes the card.
  otter::sdl::push_raw_key('1');
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  sol::state_view view(app.script()->lua_state()->raw());
  CHECK(view["lua_action_runs"].get<int>() == 1);
  CHECK(app.popup_count() == 0);
  CHECK(app.states().active_name().empty());

  // A second run of the slot is a no-op: the card left the queue first.
  app.popup_run_action(0);
  CHECK(view["lua_action_runs"].get<int>() == 1);
}

TEST_CASE("a reload prunes live Lua action cards with one warn") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.script() != nullptr);
  const std::string cfg = otter::test::temp_path("otter_lua_action_reload.lua");
  {
    std::ofstream out(cfg, std::ios::binary);
    out << R"lua(
assert(otter.message.post("warn", "Save failed", {
  actions = {
    { label = "Retry save", run = function()
        otter.message.post("info", "ACTION RAN")
      end },
  },
}) > 0)
)lua";
  }
  REQUIRE(app.load_config(cfg));
  REQUIRE(app.popup_count() == 1);
  REQUIRE(app.states().active_name() == "popup");

  app.script()->reload();

  CHECK(app.popup_count() == 0);
  CHECK(app.states().active_name().empty());
  std::size_t pruned = 0;
  std::size_t ran = 0;
  for (const otter::app::Message &message : app.notifications().history()) {
    if (message.text == "Action unavailable — script reloaded")
      ++pruned;
    if (message.text == "ACTION RAN")
      ++ran;
  }
  CHECK(pruned == 1);
  CHECK(ran == 0);
}

TEST_CASE("a failing config's action card is rolled back") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.script() != nullptr);

  const std::string good = otter::test::temp_path("otter_lua_action_good.lua");
  {
    std::ofstream out(good, std::ios::binary);
    out << R"lua(
assert(otter.message.post("warn", "Good card", {
  actions = {
    { label = "Good run", run = function()
        otter.message.post("info", "GOOD RAN")
      end },
  },
}) > 0)
)lua";
  }
  REQUIRE(app.load_config(good));
  REQUIRE(app.popup_count() == 1);
  REQUIRE(app.popup_action_count() == 1);
  REQUIRE(app.states().active_name() == "popup");

  // The bad file queues its card behind the good one, then raises: the
  // per-file rollback must drop only the bad card.
  const std::string bad = otter::test::temp_path("otter_lua_action_bad.lua");
  {
    std::ofstream out(bad, std::ios::binary);
    out << R"lua(
assert(otter.message.post("warn", "Bad card", {
  actions = {
    { label = "Bad run", run = function()
        otter.message.post("info", "BAD RAN")
      end },
  },
}) > 0)
error("boom")
)lua";
  }
  CHECK_FALSE(app.load_config(bad));

  CHECK(app.popup_count() == 1);
  CHECK(app.popup_modal_active());
  CHECK(app.popup_action_count() == 1);
  CHECK(app.states().active_name() == "popup");
  std::size_t removed = 0;
  for (const otter::app::Message &message : app.notifications().history())
    if (message.text == "Action unavailable — script removed it")
      ++removed;
  CHECK(removed == 1);

  // The surviving row is the good file's ref: running it works, and the
  // bad row can never run.
  app.popup_run_action(0);
  bool good_ran = false;
  bool bad_ran = false;
  for (const otter::app::Message &message : app.notifications().history()) {
    if (message.text == "GOOD RAN")
      good_ran = true;
    if (message.text == "BAD RAN")
      bad_ran = true;
  }
  CHECK(good_ran);
  CHECK_FALSE(bad_ran);
  CHECK(app.popup_count() == 0);
  CHECK(app.states().active_name().empty());
}

TEST_CASE("action row and hint bytes are pinned") {
  CHECK(otter::app::popup_action_row(0, "Retry save") == "[1] Retry save");
  CHECK(otter::app::popup_action_row(1, "Discard") == "[2] Discard");
  CHECK(otter::app::popup_action_row(2, "Close") == "[3] Close");
  CHECK(otter::app::popup_action_row(8, "Last") == "[9] Last");
  CHECK(otter::app::popup_action_key_rows("r", "Retry save") ==
        "[r] Retry save");
  CHECK(otter::app::popup_action_hint("Retry save") ==
        "Enter: Retry save  Esc dismiss");
  // One action keeps the old bytes; two or more add the navigation hint.
  CHECK(otter::app::popup_action_hint("Retry save", 1) ==
        "Enter: Retry save  Esc dismiss");
  CHECK(otter::app::popup_action_hint("Save", 2) ==
        "Enter: Save  \xE2\x86\x91\xE2\x86\x93 select  Esc dismiss");
}

TEST_CASE("popup_action_window bytes are pinned") {
  const auto make_actions = [](std::size_t count) {
    std::vector<otter::app::Popup_action> rows;
    for (std::size_t i = 0; i < count; ++i)
      rows.push_back(
          action_row(std::string(1, static_cast<char>('A' + i)), [] {}));
    return rows;
  };
  const std::vector<otter::app::Popup_action> none;
  const otter::app::Action_window empty =
      otter::app::popup_action_window(none, 0);
  CHECK(empty.scroll == 0);
  CHECK(empty.rows.empty());

  // One and three actions fill the window without indicators.
  const auto one = make_actions(1);
  CHECK(otter::app::popup_action_window(one, 0).scroll == 0);
  CHECK(otter::app::popup_action_window(one, 0).rows ==
        std::vector<std::string>{"[1] A"});
  const auto three = make_actions(3);
  CHECK(otter::app::popup_action_window(three, 0).scroll == 0);
  CHECK(otter::app::popup_action_window(three, 2).scroll == 0);
  CHECK(otter::app::popup_action_window(three, 2).rows ==
        std::vector<std::string>{"[1] A", "[2] B", "[3] C"});

  // Four actions: a bottom indicator at the top, a top one at the end.
  const auto four = make_actions(4);
  CHECK(otter::app::popup_action_window(four, 0).scroll == 0);
  CHECK(
      otter::app::popup_action_window(four, 0).rows ==
      std::vector<std::string>{"[1] A", "[2] B", "[3] C", "\xE2\x86\x93 more"});
  CHECK(otter::app::popup_action_window(four, 1).scroll == 0); // middle
  CHECK(otter::app::popup_action_window(four, 3).scroll == 1); // last
  CHECK(
      otter::app::popup_action_window(four, 3).rows ==
      std::vector<std::string>{"\xE2\x86\x91 more", "[2] B", "[3] C", "[4] D"});

  // Nine actions keep the absolute slot numbers while scrolling.
  const auto nine = make_actions(9);
  CHECK(otter::app::popup_action_window(nine, 0).scroll == 0);
  CHECK(otter::app::popup_action_window(nine, 0).visible == 3);
  CHECK_FALSE(otter::app::popup_action_window(nine, 0).more_above);
  CHECK(otter::app::popup_action_window(nine, 0).more_below);
  CHECK(
      otter::app::popup_action_window(nine, 0).rows ==
      std::vector<std::string>{"[1] A", "[2] B", "[3] C", "\xE2\x86\x93 more"});
  CHECK(otter::app::popup_action_window(nine, 4).scroll == 2); // middle
  CHECK(otter::app::popup_action_window(nine, 4).more_above);
  CHECK(otter::app::popup_action_window(nine, 4).more_below);
  CHECK(otter::app::popup_action_window(nine, 4).rows ==
        std::vector<std::string>{"\xE2\x86\x91 more", "[3] C", "[4] D", "[5] E",
                                 "\xE2\x86\x93 more"});
  CHECK(otter::app::popup_action_window(nine, 8).scroll == 6); // last
  CHECK(otter::app::popup_action_window(nine, 8).more_above);
  CHECK_FALSE(otter::app::popup_action_window(nine, 8).more_below);
  CHECK(
      otter::app::popup_action_window(nine, 8).rows ==
      std::vector<std::string>{"\xE2\x86\x91 more", "[7] G", "[8] H", "[9] I"});
}

TEST_CASE("popup anchors round-trip their names and pin the geometry") {
  using otter::app::Popup_anchor;
  const Popup_anchor all[] = {
      Popup_anchor::top_left,     Popup_anchor::top_center,
      Popup_anchor::top_right,    Popup_anchor::center_left,
      Popup_anchor::center,       Popup_anchor::center_right,
      Popup_anchor::bottom_left,  Popup_anchor::bottom_center,
      Popup_anchor::bottom_right,
  };
  for (const Popup_anchor anchor : all) {
    const std::string_view name = otter::app::popup_anchor_name(anchor);
    const auto parsed = otter::app::parse_popup_anchor(name);
    REQUIRE(parsed.has_value());
    CHECK(*parsed == anchor);
  }
  CHECK_FALSE(otter::app::parse_popup_anchor("middle").has_value());
  CHECK_FALSE(otter::app::parse_popup_anchor("").has_value());

  // A 1000-wide window with the status bar at 576 and a 560x200 card.
  const auto at = [](Popup_anchor anchor) {
    return otter::app::popup_origin_at(anchor, 1000.0f, 576.0f, 560.0f, 200.0f);
  };
  CHECK(at(Popup_anchor::top_center).x == 220.0f);
  CHECK(at(Popup_anchor::top_center).y == 12.0f);
  CHECK(at(Popup_anchor::top_right).x == 400.0f);
  CHECK(at(Popup_anchor::top_right).y == 12.0f);
  CHECK(at(Popup_anchor::center_left).x == 40.0f);
  CHECK(at(Popup_anchor::center_left).y == 188.0f);
  CHECK(at(Popup_anchor::center).x == 220.0f);
  CHECK(at(Popup_anchor::center).y == 188.0f);
  CHECK(at(Popup_anchor::center_right).x == 400.0f);
  CHECK(at(Popup_anchor::center_right).y == 188.0f);
  CHECK(at(Popup_anchor::bottom_left).x == 40.0f);
  CHECK(at(Popup_anchor::bottom_left).y == 372.0f);
  CHECK(at(Popup_anchor::bottom_center).x == 220.0f);
  CHECK(at(Popup_anchor::bottom_center).y == 372.0f);
  CHECK(at(Popup_anchor::bottom_right).x == 400.0f);
  CHECK(at(Popup_anchor::bottom_right).y == 372.0f);

  // A card wider than the window clamps to the left edge instead of
  // overflowing it.
  const auto narrow = otter::app::popup_origin_at(
      Popup_anchor::top_right, 200.0f, 100.0f, 560.0f, 50.0f);
  CHECK(narrow.x == 40.0f);
}

TEST_CASE("message cards default to the top-right; confirms stay centred") {
  REQUIRE(g_dummy_env);
  App app;
  CHECK(app.popup_anchor() == otter::app::Popup_anchor::top_right);

  app.open_nonmodal_popup("detail", "body");
  CHECK(app.popup_front_anchor() == otter::app::Popup_anchor::top_right);
  app.popup_dismiss(false);

  // A destructive confirm keeps the centred anchor regardless of the
  // configure setting.
  app.open_modal_popup("Confirm", "body", false, nullptr, nullptr);
  CHECK(app.popup_front_anchor() == otter::app::Popup_anchor::top_center);
  app.popup_dismiss(false);

  app.set_popup_anchor(otter::app::Popup_anchor::bottom_left);
  app.open_action_popup("Pick", "body", {action_row("Go", [] {})});
  CHECK(app.popup_front_anchor() == otter::app::Popup_anchor::bottom_left);
  app.popup_dismiss(false);
}

TEST_CASE("a failing config rolls the popup anchor back") {
  REQUIRE(g_dummy_env);
  const std::string bad = otter::test::temp_path("otter_anchor_bad.lua");
  {
    std::ofstream out(bad, std::ios::binary);
    out << R"lua(
otter.message.configure({ popup_position = "bottom-right" })
error("boom")
)lua";
  }
  App app;
  REQUIRE(app.popup_anchor() == otter::app::Popup_anchor::top_right);
  CHECK_FALSE(app.load_config(bad));
  // The anchor is part of the rollback snapshot: the failing file's change
  // does not survive.
  CHECK(app.popup_anchor() == otter::app::Popup_anchor::top_right);
}

TEST_CASE("action navigation: arrows move the highlight and scroll the 3-row "
          "window") {
  REQUIRE(g_dummy_env);
  App app;
  std::vector<otter::app::Popup_action> five;
  for (std::size_t i = 0; i < 5; ++i)
    five.push_back(
        action_row(std::string(1, static_cast<char>('A' + i)), [] {}));
  app.open_action_popup("Pick", "body", five);
  CHECK(app.popup_selected_action() == 0);
  CHECK(
      otter::app::popup_action_window(five, 0).rows ==
      std::vector<std::string>{"[1] A", "[2] B", "[3] C", "\xE2\x86\x93 more"});
  CHECK(otter::app::popup_action_window(five, 4).scroll == 2);
  CHECK(
      otter::app::popup_action_window(five, 4).rows ==
      std::vector<std::string>{"\xE2\x86\x91 more", "[3] C", "[4] D", "[5] E"});

  const auto id_of = [&](const char *name) {
    const auto *cmd = app.commands().find_by_name(name);
    REQUIRE(cmd != nullptr);
    return cmd->id;
  };
  const auto next = id_of("popup_action_next");
  const auto prev = id_of("popup_action_prev");

  // Down from 0 four times lands on the last row.
  for (int i = 0; i < 4; ++i)
    REQUIRE(app.commands().execute(next).has_value());
  CHECK(app.popup_selected_action() == 4);
  // Down from the last wraps to 0; up from 0 wraps to the last.
  REQUIRE(app.commands().execute(next).has_value());
  CHECK(app.popup_selected_action() == 0);
  REQUIRE(app.commands().execute(prev).has_value());
  CHECK(app.popup_selected_action() == 4);

  // A card with one action has nothing to move.
  app.popup_dismiss(false);
  app.open_action_popup("Pick", "body", {action_row("Only", [] {})});
  REQUIRE(app.commands().execute(next).has_value());
  REQUIRE(app.commands().execute(prev).has_value());
  CHECK(app.popup_selected_action() == 0);
  app.popup_dismiss(false);
}

TEST_CASE("dynamic action keys run their row and beat digits") {
  REQUIRE(g_dummy_env);
  // A non-empty document skips the demo seed, so the baseline is stable.
  const std::string path = otter::test::temp_path("otter_action_dynamic.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "body\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  int first = 0;
  int second = 0;
  int rebound = 0;

  // A user rebinding of the same printable in the popup state must not
  // shadow the card's declared key.
  otter::command::Command rebound_cmd;
  rebound_cmd.name = "test_popup_r_rebind";
  rebound_cmd.category = "test";
  rebound_cmd.handler = [&]() -> otter::command::Result<void> {
    ++rebound;
    return {};
  };
  auto rebound_id = app.commands().register_command(std::move(rebound_cmd));
  REQUIRE(rebound_id.has_value());
  auto *popup_state = app.states().find("popup");
  REQUIRE(popup_state != nullptr);
  REQUIRE(popup_state->keymap.bind(otter::test::seq_of("r"), *rebound_id)
              .has_value());

  const std::size_t before = app.document().byte_length();
  app.open_action_popup("Pick", "body",
                        {action_row(
                             "Dismiss", [&] { ++first; }, "d"),
                         action_row("Retry", [&] { ++second; }, "r")});
  CHECK(app.popup_action_count() == 2);
  otter::sdl::push_raw_key('r');    // row 2's declared key
  otter::sdl::push_text_input("r"); // its text must not land in the document
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  CHECK(second == 1);
  CHECK(first == 0);
  CHECK(rebound == 0);
  CHECK(app.document().byte_length() == before);
  CHECK(app.popup_count() == 0);

  // A card deferred behind M-x does not see the key: it lands in the
  // palette's text and the action never runs.
  int deferred_runs = 0;
  otter::command::Command card_cmd;
  card_cmd.name = "test_dynamic_card_deferred";
  card_cmd.category = "test";
  card_cmd.handler = [&]() -> otter::command::Result<void> {
    app.open_action_popup("Pick", "body",
                          {action_row("Retry", [&] { ++deferred_runs; }, "r")});
    return {};
  };
  auto card_id = app.commands().register_command(std::move(card_cmd));
  REQUIRE(card_id.has_value());
  auto *mx_state = app.states().find("mx");
  REQUIRE(mx_state != nullptr);
  REQUIRE(mx_state->keymap.bind(otter::test::seq_of("ctrl-t"), *card_id)
              .has_value());

  const std::size_t deferred_before = app.document().byte_length();
  push_alt_x();                   // opens M-x
  otter::sdl::push_ctrl_key('t'); // queues the card mid-palette
  otter::sdl::push_raw_key('r');  // goes to the palette, not the card
  otter::sdl::push_text_input("r");
  otter::sdl::push_key(Key::escape); // closes M-x
  otter::sdl::push_key(Key::escape); // declines the promoted card
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  CHECK(deferred_runs == 0);
  CHECK(app.document().byte_length() == deferred_before);
  CHECK(app.popup_count() == 0);
}

TEST_CASE("Enter runs the highlighted row, y is its alias") {
  REQUIRE(g_dummy_env);
  App app;
  int runs[3] = {0, 0, 0};
  const auto open = [&] {
    app.open_action_popup("Pick", "body",
                          {action_row("One", [&] { ++runs[0]; }),
                           action_row("Two", [&] { ++runs[1]; }),
                           action_row("Three", [&] { ++runs[2]; })});
    REQUIRE(app.popup_action_count() == 3);
  };
  const auto id_of = [&](const char *name) {
    const auto *cmd = app.commands().find_by_name(name);
    REQUIRE(cmd != nullptr);
    return cmd->id;
  };

  // Highlight row 2, then Enter runs row 2 (not slot 1).
  runs[0] = runs[1] = runs[2] = 0;
  open();
  REQUIRE(app.commands().execute(id_of("popup_action_next")).has_value());
  REQUIRE(app.commands().execute(id_of("popup_accept")).has_value());
  CHECK(runs[0] == 0);
  CHECK(runs[1] == 1);
  CHECK(runs[2] == 0);
  CHECK(app.popup_count() == 0);

  // y is the same accept path: it runs the highlighted row too.
  runs[0] = runs[1] = runs[2] = 0;
  open();
  REQUIRE(app.commands().execute(id_of("popup_action_next")).has_value());
  REQUIRE(app.commands().execute(id_of("popup_yes")).has_value());
  CHECK(runs[0] == 0);
  CHECK(runs[1] == 1);
  CHECK(runs[2] == 0);
  CHECK(app.popup_count() == 0);
}

TEST_CASE("file operations: rename updates the tree and the selection") {
  REQUIRE(g_dummy_env);
  Temp_tree tree("otter_ft_rename");
  tree.file("rename_me.txt", "data\n");
  App app;
  otter::test::hide_files_panel(app);
  app.set_file_tree_root(tree.root);
  show_files_panel(app);
  REQUIRE(app.file_tree().select_path(tree / "rename_me.txt"));

  const auto *cmd = app.commands().find_by_name("file_rename");
  REQUIRE(cmd != nullptr);
  REQUIRE(app.commands().execute(cmd->id).has_value());

  // The prompt is prefilled with the current name and the caret at its end;
  // C-a then C-k clears it (the prompt's own kill-to-end binding) and the new
  // name is typed.
  otter::sdl::push_ctrl_key('a');
  otter::sdl::push_ctrl_key('k');
  otter::sdl::push_text_input("renamed.txt");
  otter::sdl::push_key(Key::enter);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK_FALSE(std::filesystem::exists(tree / "rename_me.txt"));
  CHECK(std::filesystem::exists(tree / "renamed.txt"));
  CHECK(app.file_tree().selected().filename() == "renamed.txt");
  bool listed = false;
  for (const otter::file::TreeNode *node : app.file_tree().visible())
    listed = listed || node->name == "renamed.txt";
  CHECK(listed);
}

TEST_CASE("file operations: a missing target is a notice, not a crash") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  // An unreadable root and no open document: no base directory to act in.
  // fresh_temp_dir removes any leftover so the path is guaranteed absent.
  app.set_file_tree_root(otter::test::fresh_temp_dir("otter_ft_no_such_root"));

  const auto *cmd = app.commands().find_by_name("file_new");
  REQUIRE(cmd != nullptr);
  REQUIRE(app.commands().execute(cmd->id).has_value());

  CHECK_FALSE(app.status_notice().empty());
  CHECK(app.states().active_name().empty());
}

TEST_CASE("file operations: the panel default key layer carries a/A/d/f2/c/m") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  auto *files = file_tree_panel(app);
  REQUIRE(files != nullptr);
  otter::keymap::Keymap *layer = panel_of(app, "files")->key_layer();
  REQUIRE(layer != nullptr);

  struct Expect {
    const char *seq;
    const char *command;
  };
  static constexpr Expect kRows[] = {
      {"a", "file_new"},       {"A", "file_new_dir"}, {"d", "file_delete"},
      {"<f2>", "file_rename"}, {"c", "file_copy"},    {"m", "file_move"},
  };
  for (const Expect &row : kRows) {
    const auto *cmd = app.commands().find_by_name(row.command);
    REQUIRE(cmd != nullptr);
    const auto bound = layer->lookup(otter::test::seq_of(row.seq));
    REQUIRE(bound.has_value());
    CHECK(*bound == cmd->id);
  }
}

// -- fuzzy file finder --------------------------------------------------------

TEST_CASE("fuzzy: ctrl-shift-p opens the popup and typing narrows it") {
  REQUIRE(g_dummy_env);
  Temp_tree tree("otter_fuzzy_app_open");
  tree.file("alpha.txt", "ALPHA\n");
  tree.file("beta.txt", "BETA\n");
  App app;
  otter::test::hide_files_panel(app);
  app.set_file_tree_root(tree.root);

  // The binding decision is the point: Ctrl-P stays move_line_up and the
  // finder takes Ctrl-Shift-P.
  const auto *find = app.commands().find_by_name("fuzzy_find");
  REQUIRE(find != nullptr);
  const auto bound =
      app.base_keymap().lookup(otter::test::seq_of("ctrl-shift-p"));
  REQUIRE(bound.has_value());
  CHECK(*bound == find->id);

  warm_fuzzy_index(app);
  push_fuzzy_open();
  otter::sdl::push_text_input("alpha");
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  // The quit event does not route through the state, so the popup is still
  // open and its query/result set are observable after run().
  CHECK(app.fuzzy_popup_open());
  CHECK(app.states().active_name() == "fuzzy");
  CHECK(app.fuzzy_popup_query() == "alpha");
  CHECK(app.fuzzy_popup_size() == 1);
  CHECK(app.fuzzy_popup_selected_path() == "alpha.txt");
  CHECK(app.fuzzy_popup_size() <= app.fuzzy_finder().search("", 50).size());
}

TEST_CASE("clicking away from a redirect surface restores the modal state") {
  REQUIRE(g_dummy_env);
  Temp_tree tree("otter_redirect_restore");
  tree.file("a.txt", "A\n");
  App app;
  otter::test::hide_files_panel(app);
  app.set_file_tree_root(tree.root);

  otter::keymap::state::State modal;
  modal.name = "modaltest";
  modal.text_input_policy = otter::keymap::state::Text_input_policy::swallow;
  REQUIRE(app.states().register_state(std::move(modal)).has_value());
  REQUIRE(app.states().switch_to("modaltest").has_value());
  REQUIRE(app.commands()
              .execute(app.commands().find_by_name("fuzzy_find")->id)
              .has_value());
  REQUIRE(app.states().active_name() == "fuzzy");

  // A click in the editor yields the redirect surface; it must return to the
  // modal state the popup was opened from, not drop to plain insert.
  otter::sdl::push_mouse_button(200.0f, 100.0f);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  CHECK(app.states().active_name() == "modaltest");
}

TEST_CASE("C-x C-f opens the file manager at the workspace") {
  REQUIRE(g_dummy_env);
  Temp_tree tree("otter_open_file_workspace");
  tree.file("alpha.txt", "ALPHA\n");
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.set_workspace(tree.root));

  const auto *open = app.commands().find_by_name("open_file");
  REQUIRE(open != nullptr);
  const auto bound =
      app.base_keymap().lookup(otter::test::seq_of("ctrl-x ctrl-f"));
  REQUIRE(bound.has_value());
  CHECK(*bound == open->id);

  // The manager opens without a window (the OS dialog would need one) and
  // starts at the workspace, not the process cwd or the filesystem root.
  REQUIRE(app.commands().execute(open->id).has_value());
  CHECK(app.browser_popup_open());
  CHECK_FALSE(app.fuzzy_popup_open());
  CHECK(app.states().active_name() == "browser");
  CHECK(app.browser_dir() == tree.root.lexically_normal().string());
  CHECK(app.commands().find_by_name("open_file_dialog") != nullptr);
}

TEST_CASE("C-x C-d opens the workspace directory (directories only)") {
  REQUIRE(g_dummy_env);
  Temp_tree tree("otter_open_directory");
  tree.file("alpha.txt", "ALPHA\n");
  tree.dir("src");
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.set_workspace(tree.root));

  const auto *cmd = app.commands().find_by_name("open_directory");
  REQUIRE(cmd != nullptr);
  const auto bound =
      app.base_keymap().lookup(otter::test::seq_of("ctrl-x ctrl-d"));
  REQUIRE(bound.has_value());
  CHECK(*bound == cmd->id);

  REQUIRE(app.commands().execute(cmd->id).has_value());
  CHECK(app.browser_popup_open());
  CHECK(app.states().active_name() == "browser");
  CHECK(app.browser_dir() == tree.root.lexically_normal().string());
  // ".." plus "src": the file is not part of a directory listing.
  CHECK(app.browser_visible_size() == 2);
  CHECK(app.browser_selected() == "..");
}

TEST_CASE("browser: fuzzy filter, Enter opens and restores the state") {
  REQUIRE(g_dummy_env);
  Temp_tree tree("otter_browser_accept");
  tree.file("alpha.txt", "ALPHA\n");
  tree.file("beta.txt", "BETA\n");
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.set_workspace(tree.root));

  const auto *open = app.commands().find_by_name("open_file");
  REQUIRE(open != nullptr);
  REQUIRE(app.commands().execute(open->id).has_value());
  REQUIRE(app.browser_popup_open());

  // "atx" is a fuzzy subsequence of alpha.txt, not a substring: the browser
  // filter is the same scorer the fuzzy finder uses.
  otter::sdl::push_text_input("atx");
  otter::sdl::push_key(Key::enter);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK(text_of(app.document()) == "ALPHA\n");
  CHECK_FALSE(app.browser_popup_open());
  CHECK(app.states().active_name().empty());
  REQUIRE(app.focus_manager().focus() != nullptr);
  CHECK(app.focus_manager().focus()->id() == "editor");
}

TEST_CASE("browser: Enter descends into the selected directory") {
  REQUIRE(g_dummy_env);
  Temp_tree tree("otter_browser_navigate");
  tree.dir("sub");
  tree.file("sub/inner.txt", "INNER\n");
  tree.file("top.txt", "TOP\n");
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.set_workspace(tree.root));

  const auto *cmd = app.commands().find_by_name("open_directory");
  REQUIRE(cmd != nullptr);
  REQUIRE(app.commands().execute(cmd->id).has_value());
  // Directories only: "..", then "sub"; top.txt is not listed.
  REQUIRE(app.browser_visible_size() == 2);
  CHECK(app.browser_selected() == "..");

  otter::sdl::push_key(Key::down);
  otter::sdl::push_key(Key::enter); // descend into "sub"
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  CHECK(app.browser_popup_open());
  CHECK(app.browser_dir() == (tree.root / "sub").lexically_normal().string());
  CHECK(app.browser_selected() == ".."); // reset to the top of the new listing
}

TEST_CASE("browser: Backspace on an empty filter climbs to the parent") {
  REQUIRE(g_dummy_env);
  Temp_tree tree("otter_browser_climb");
  tree.dir("sub");
  tree.file("sub/inner.txt", "INNER\n");
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.set_workspace(tree.root / "sub"));

  const auto *cmd = app.commands().find_by_name("open_directory");
  REQUIRE(cmd != nullptr);
  REQUIRE(app.commands().execute(cmd->id).has_value());
  CHECK(app.browser_dir() == (tree.root / "sub").lexically_normal().string());

  otter::sdl::push_key(Key::backspace);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  CHECK(app.browser_popup_open());
  CHECK(app.browser_dir() == tree.root.lexically_normal().string());
}

TEST_CASE("workspace switch: the chooser commits with Ctrl-Enter") {
  REQUIRE(g_dummy_env);
  Temp_tree tree("otter_workspace_switch");
  tree.dir("a");
  tree.dir("b");
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.set_workspace(tree.root));
  CHECK(app.file_tree().root() == tree.root.lexically_normal());

  const auto *cmd = app.commands().find_by_name("workspace_switch");
  REQUIRE(cmd != nullptr);
  const auto bound =
      app.base_keymap().lookup(otter::test::seq_of("ctrl-x ctrl-p"));
  REQUIRE(bound.has_value());
  CHECK(*bound == cmd->id);

  REQUIRE(app.commands().execute(cmd->id).has_value());
  CHECK(app.states().active_name() == "browser");
  CHECK(app.browser_dir() == tree.root.lexically_normal().string());

  // Listing starts on "..": down selects "a", Enter browses into it, and
  // Ctrl-Enter commits the viewed directory as the new workspace.
  otter::sdl::push_key(Key::down); // ".." -> "a"
  otter::sdl::push_key(Key::enter);
  otter::sdl::push_key(Key::enter, /*shift=*/false, /*ctrl=*/true);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK_FALSE(app.browser_popup_open());
  CHECK(app.states().active_name().empty());
  CHECK(app.workspace_root_string() ==
        (tree.root / "a").lexically_normal().string());
  CHECK(app.file_tree().root() == (tree.root / "a").lexically_normal());
}

TEST_CASE("browser: Esc closes without opening a file") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_browser_esc.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "seed\n";
  }
  Temp_tree tree("otter_browser_esc");
  tree.file("alpha.txt", "ALPHA\n");
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.set_workspace(tree.root));
  REQUIRE(app.load_file(path));

  const auto *open = app.commands().find_by_name("open_file");
  REQUIRE(open != nullptr);
  REQUIRE(app.commands().execute(open->id).has_value());

  otter::sdl::push_key(Key::escape);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK(text_of(app.document()) == "seed\n");
  CHECK_FALSE(app.browser_popup_open());
  CHECK(app.states().active_name().empty());
}

TEST_CASE("fuzzy: Enter opens the selected file and closes the popup") {
  REQUIRE(g_dummy_env);
  Temp_tree tree("otter_fuzzy_app_accept");
  tree.file("alpha.txt", "ALPHA\n");
  tree.file("beta.txt", "BETA\n");
  App app;
  otter::test::hide_files_panel(app);
  app.set_file_tree_root(tree.root);

  warm_fuzzy_index(app);
  push_fuzzy_open();
  otter::sdl::push_text_input("alpha");
  otter::sdl::push_key(Key::enter);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK(text_of(app.document()) == "ALPHA\n");
  CHECK_FALSE(app.fuzzy_popup_open());
  CHECK(app.states().active_name().empty());
  REQUIRE(app.focus_manager().focus() != nullptr);
  CHECK(app.focus_manager().focus()->id() == "editor");
}

TEST_CASE("fuzzy: Esc closes the popup without opening a file") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_fuzzy_esc.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "seed\n";
  }
  Temp_tree tree("otter_fuzzy_app_esc");
  tree.file("alpha.txt", "ALPHA\n");
  App app;
  otter::test::hide_files_panel(app);
  app.set_file_tree_root(tree.root);
  REQUIRE(app.load_file(path));

  warm_fuzzy_index(app);
  push_fuzzy_open();
  otter::sdl::push_text_input("alpha");
  otter::sdl::push_key(Key::escape);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK(text_of(app.document()) == "seed\n");
  CHECK_FALSE(app.fuzzy_popup_open());
  CHECK(app.states().active_name().empty());
}

TEST_CASE("fuzzy: typing reaches the finder while the files panel is focused") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_fuzzy_panel.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "seed\n";
  }
  Temp_tree tree("otter_fuzzy_app_panel");
  tree.file("alpha.txt", "ALPHA\n");
  App app;
  otter::test::hide_files_panel(app);
  app.set_file_tree_root(tree.root);
  REQUIRE(app.load_file(path));
  show_files_panel(app);
  REQUIRE(app.focus_manager().focus() != nullptr);
  REQUIRE(app.focus_manager().focus()->id() == "files");

  warm_fuzzy_index(app);
  // The redirect layer sits ahead of the panel layer: the ctrl-shift-p
  // chord opens the popup through base, and the typing after it is consumed
  // by the finder even though the sidebar still owns focus.
  push_fuzzy_open();
  otter::sdl::push_text_input("alpha");
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK(app.fuzzy_popup_open());
  CHECK(app.fuzzy_popup_query() == "alpha");
  CHECK(text_of(app.document()) == "seed\n"); // never typed into the buffer
  REQUIRE(app.focus_manager().focus() != nullptr);
  CHECK(app.focus_manager().focus()->id() == "files");
}

TEST_CASE("fuzzy: base ctrl-p still moves the editor line up") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_fuzzy_ctrlp.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\nthree\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  const auto *up = app.commands().find_by_name("move_line_up");
  REQUIRE(up != nullptr);
  const auto bound = app.base_keymap().lookup(otter::test::seq_of("ctrl-p"));
  REQUIRE(bound.has_value());
  CHECK(*bound == up->id);

  otter::sdl::push_key(Key::down);
  otter::sdl::push_key(Key::down);
  otter::sdl::push_raw_key('p', /*shift=*/false, /*ctrl=*/true);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK(app.editor().cursor().line(app.document()) == 1u);
  CHECK_FALSE(app.fuzzy_popup_open());
}

// -- open-document watching (policy seam) -----------------------------------

namespace {

otter::file::Watch_event watch_event(otter::file::Watch_kind kind,
                                     const std::string &path) {
  return otter::file::Watch_event{kind, std::filesystem::path(path)};
}

} // namespace

TEST_CASE(
    "watch: a clean reload restores the SAVED BYTE (caret is byte-authority)") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_watch_reload.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "line0\nline1\nline2\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  // caret at line 2, character column 1 (byte 13)
  const std::size_t line2 = app.document().byte_offset_of_line(2);
  REQUIRE(app.editor().select_range(line2 + 1, line2 + 1));
  REQUIRE(app.editor().cursor().line(app.document()) == 2);
  REQUIRE(app.editor().cursor().char_col(app.document()) == 1);

  { // an external writer replaces the content
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << "new0\nnew1\nnew2\n";
  }
  app.handle_watch_event(watch_event(otter::file::Watch_kind::modified, path),
                         1000);
  CHECK_FALSE(app.watch_events_due(1149)); // still inside the debounce
  CHECK(app.watch_events_due(1150));
  CHECK(text_of(app.document()) == "new0\nnew1\nnew2\n");
  // Byte authority: the saved byte 13 clamps against the new length and is
  // restored verbatim — it now names '2' on line 2 (col 3). The (line, col)
  // era re-derived the byte from the stale column instead (col 1).
  CHECK(app.editor().cursor().byte() == 13);
  CHECK(app.editor().cursor().line(app.document()) == 2);
  CHECK(app.editor().cursor().char_col(app.document()) == 3);
}

TEST_CASE(
    "watch: a reload that keeps the bytes above the caret keeps the column") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_watch_bytes.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "αα\ncccc\ndddd\n"; // caret at line 1 col 2 = byte 7
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.editor().select_range(7, 7));
  REQUIRE(app.editor().cursor().line(app.document()) == 1);
  REQUIRE(app.editor().cursor().char_col(app.document()) == 2);

  { // external change entirely at/after the caret byte: exact restore
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << "αα\nccccXX\ndddd\n";
  }
  app.handle_watch_event(watch_event(otter::file::Watch_kind::modified, path),
                         1000);
  CHECK(app.watch_events_due(1150));
  CHECK(text_of(app.document()) == "αα\nccccXX\ndddd\n");
  // the saved byte 7 restores verbatim: same line, same column
  CHECK(app.editor().cursor().byte() == 7);
  CHECK(app.editor().cursor().line(app.document()) == 1);
  CHECK(app.editor().cursor().char_col(app.document()) == 2);

  { // a shrink ABOVE the caret byte clamps to the new end
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << "α\n";
  }
  app.handle_watch_event(watch_event(otter::file::Watch_kind::modified, path),
                         2000);
  CHECK(app.watch_events_due(2150));
  CHECK(text_of(app.document()) == "α\n");
  CHECK(app.editor().cursor().byte() == 3); // clamped to the new length
  CHECK(app.editor().cursor().line(app.document()) == 1);
  CHECK(app.editor().cursor().char_col(app.document()) == 0);
}

TEST_CASE("watch: a dirty buffer keeps its text and warns") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_watch_dirty.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "disk\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.editor().on_text_input("X")); // local edit: dirty
  {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << "external\n";
  }
  app.handle_watch_event(watch_event(otter::file::Watch_kind::modified, path),
                         1000);
  CHECK(app.watch_events_due(1150));
  CHECK(text_of(app.document()) == "Xdisk\n"); // local text survives
  CHECK(app.status_notice() == "file changed on disk");
}

TEST_CASE(
    "watch: a deleted file clears the session path but keeps the buffer") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_watch_deleted.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "still here\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  std::error_code ec;
  std::filesystem::remove(path, ec);
  REQUIRE_FALSE(ec);

  app.handle_watch_event(watch_event(otter::file::Watch_kind::deleted, path),
                         1000);
  CHECK(app.watch_events_due(1150));
  CHECK(app.session_path().empty());
  CHECK(text_of(app.document()) == "still here\n");
  CHECK(app.status_notice() == "file deleted on disk");
}

TEST_CASE("watch: self-writes are suppressed for 500 ms after a save") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_watch_self.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "body\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  app.note_save_for_watch(path, 1000);

  app.handle_watch_event(watch_event(otter::file::Watch_kind::modified, path),
                         1200);
  CHECK_FALSE(app.watch_events_due(1400)); // swallowed as our own write

  app.handle_watch_event(watch_event(otter::file::Watch_kind::modified, path),
                         1600);
  CHECK(app.watch_events_due(1750)); // outside the window: handled
}

TEST_CASE("watch: events inside the debounce collapse to the last one") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_watch_debounce.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "original\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));

  app.handle_watch_event(watch_event(otter::file::Watch_kind::modified, path),
                         1000);
  app.handle_watch_event(watch_event(otter::file::Watch_kind::deleted, path),
                         1100);
  CHECK_FALSE(app.watch_events_due(1249));
  CHECK(app.watch_events_due(1250));
  // Only the later deletion applied: no reload, path cleared, text kept.
  CHECK(app.session_path().empty());
  CHECK(text_of(app.document()) == "original\n");
  CHECK(app.status_notice() == "file deleted on disk");
}

// -- tree watching -----------------------------------------------------------

// True when some visible node names `path`.
bool tree_visible(App &app, const std::filesystem::path &path) {
  for (const otter::file::TreeNode *node : app.file_tree().visible())
    if (node->path == path)
      return true;
  return false;
}

TEST_CASE("tree watch: a child created under an expanded dir appears") {
  REQUIRE(g_dummy_env);
  Temp_tree tree("otter_tree_watch_basic");
  tree.dir("sub");
  tree.file("sub/a.txt", "disk\n");
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file((tree / "sub" / "a.txt").string()));
  app.set_file_tree_root(tree.root);
  REQUIRE(app.file_tree().expand(tree / "sub"));
  app.sync_tree_watches();
  REQUIRE(app.file_tree().select_path(tree / "sub" / "a.txt"));

  // An external writer adds a child and rewrites the open tab's file.
  tree.file("sub/new.txt", "fresh\n");
  {
    std::ofstream out(tree / "sub" / "a.txt",
                      std::ios::binary | std::ios::trunc);
    out << "rewritten\n";
  }
  app.handle_watch_event(watch_event(otter::file::Watch_kind::created,
                                     (tree / "sub" / "new.txt").string()),
                         1000);
  app.handle_watch_event(watch_event(otter::file::Watch_kind::modified,
                                     (tree / "sub" / "a.txt").string()),
                         1000);
  CHECK_FALSE(app.watch_events_due(1149)); // still inside the debounce
  CHECK(app.watch_events_due(1150)); // tree refresh and tab reload both land
  CHECK(tree_visible(app, tree / "sub" / "new.txt"));
  CHECK(tree_visible(app, tree / "sub" / "a.txt")); // sub still expanded
  REQUIRE(app.file_tree().selected_index().has_value());
  CHECK(app.file_tree().selected() == tree / "sub" / "a.txt");
  CHECK(text_of(app.document()) == "rewritten\n"); // the tab path co-applied
}

TEST_CASE("tree watch: works without any open document") {
  REQUIRE(g_dummy_env);
  Temp_tree tree("otter_tree_watch_browse_only");
  tree.dir("sub");
  tree.file("sub/a.txt", "disk\n");
  App app;
  otter::test::hide_files_panel(app);
  // No load_file anywhere: the backend must come from the tree sync.
  app.set_file_tree_root(tree.root);
  REQUIRE(app.file_tree().expand(tree / "sub"));
  app.sync_tree_watches();
  REQUIRE(app.watcher()); // sync_tree_watches created it

  tree.file("sub/new.txt", "fresh\n");
  app.handle_watch_event(watch_event(otter::file::Watch_kind::created,
                                     (tree / "sub" / "new.txt").string()),
                         1000);
  CHECK(app.watch_events_due(1150));
  CHECK(tree_visible(app, tree / "sub" / "new.txt"));
}

TEST_CASE("tree watch: a collapse between event and apply drops the refresh") {
  REQUIRE(g_dummy_env);
  Temp_tree tree("otter_tree_watch_collapse");
  tree.dir("sub");
  tree.file("sub/a.txt", "disk\n");
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file((tree / "sub" / "a.txt").string()));
  app.set_file_tree_root(tree.root);
  REQUIRE(app.file_tree().expand(tree / "sub"));
  app.sync_tree_watches();

  tree.file("sub/new.txt", "fresh\n"); // exists on disk, unknown to the tree
  app.handle_watch_event(watch_event(otter::file::Watch_kind::created,
                                     (tree / "sub" / "new.txt").string()),
                         1000);
  // The user collapses before the debounce expires: the refresh loses.
  REQUIRE(app.file_tree().collapse(tree / "sub"));
  CHECK_FALSE(app.watch_events_due(1150));
  // Proof: re-expanding reuses the last listing, so new.txt is missing.
  REQUIRE(app.file_tree().expand(tree / "sub"));
  CHECK_FALSE(tree_visible(app, tree / "sub" / "new.txt"));
}

TEST_CASE("tree watch: the watched dir itself deleted refreshes the parent") {
  REQUIRE(g_dummy_env);
  Temp_tree tree("otter_tree_watch_selfdel");
  tree.dir("sub");
  tree.file("sub/a.txt", "disk\n");
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file((tree / "sub" / "a.txt").string()));
  app.set_file_tree_root(tree.root);
  REQUIRE(app.file_tree().expand(tree / "sub"));
  app.sync_tree_watches();

  // The watched dir vanishes and a new root-level entry appears in the
  // same window: only a parent re-list can show either fact.
  std::error_code ec;
  std::filesystem::remove_all(tree / "sub", ec);
  REQUIRE_FALSE(ec);
  tree.file("late.txt", "new root entry\n");
  app.handle_watch_event(
      watch_event(otter::file::Watch_kind::deleted, (tree / "sub").string()),
      1000);
  CHECK_FALSE(app.watch_events_due(1149));
  CHECK(app.watch_events_due(1150)); // self-delete: unwatch + queue parent
  CHECK(app.watch_events_due(1300)); // the queued parent refresh lands
  CHECK_FALSE(tree_visible(app, tree / "sub"));
  CHECK(tree_visible(app, tree / "late.txt"));
}

TEST_CASE("tree watch: deleting the root itself falls back to refresh()") {
  REQUIRE(g_dummy_env);
  Temp_tree tree("otter_tree_watch_rootdel");
  tree.dir("sub");
  tree.file("sub/a.txt", "disk\n");
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file((tree / "sub" / "a.txt").string()));
  app.set_file_tree_root(tree.root);
  REQUIRE(app.file_tree().expand(tree / "sub"));
  app.sync_tree_watches();

  // The root stays on disk (only the event is injected) so refresh() has a
  // listing to re-read; a new root-level file proves the refresh ran.
  tree.file("late.txt", "new root entry\n");
  app.handle_watch_event(
      watch_event(otter::file::Watch_kind::deleted, tree.root.string()), 1000);
  CHECK(app.watch_events_due(1150)); // no parent watch above the root
  CHECK(tree_visible(app, tree / "late.txt"));
}

TEST_CASE("tree watch: watches survive a full refresh") {
  REQUIRE(g_dummy_env);
  Temp_tree tree("otter_tree_watch_refresh");
  tree.dir("sub");
  tree.file("sub/a.txt", "disk\n");
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file((tree / "sub" / "a.txt").string()));
  app.set_file_tree_root(tree.root);
  REQUIRE(app.file_tree().expand(tree / "sub"));
  app.sync_tree_watches();

  tree.file("sub/new.txt", "fresh\n");
  app.file_tree().refresh(); // rebuild replaces every node...
  // ...but the watched set is App state: refresh() never touches it, so
  // the event must still route with NO reconcile in between. (The
  // post-refresh sync is a keep-for-all no-op — nothing needs re-adding.)
  app.handle_watch_event(watch_event(otter::file::Watch_kind::created,
                                     (tree / "sub" / "new.txt").string()),
                         1000);
  CHECK(app.watch_events_due(1150));
  CHECK(tree_visible(app, tree / "sub" / "new.txt"));
}

TEST_CASE("tree watch: a root swap clears the watches") {
  REQUIRE(g_dummy_env);
  Temp_tree tree("otter_tree_watch_swap");
  tree.dir("sub");
  tree.file("sub/a.txt", "disk\n");
  Temp_tree other("otter_tree_watch_swap_other");
  other.dir("sub2");
  other.file("sub2/b.txt", "b\n");
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file((tree / "sub" / "a.txt").string()));
  app.set_file_tree_root(tree.root);
  REQUIRE(app.file_tree().expand(tree / "sub"));
  app.sync_tree_watches();

  app.set_file_tree_root(other.root); // teardown + no re-add until sync
  // The teardown unwatchs the BACKEND registrations, not just the App
  // map: the old root and its expanded dir are unregistered at the
  // watcher itself.
  REQUIRE(app.watcher());
  CHECK_FALSE(app.watcher()->watching((tree / "sub").string()));
  CHECK_FALSE(app.watcher()->watching(tree.root.string()));
  // Old dirs no longer route: their events fall through and drop.
  app.handle_watch_event(watch_event(otter::file::Watch_kind::created,
                                     (tree / "sub" / "x.txt").string()),
                         1000);
  CHECK_FALSE(app.watch_events_due(1150));
  // The new root watches after the first reconcile.
  REQUIRE(app.file_tree().expand(other.root / "sub2"));
  app.sync_tree_watches();
  other.file("sub2/y.txt", "fresh\n");
  app.handle_watch_event(watch_event(otter::file::Watch_kind::created,
                                     (other.root / "sub2" / "y.txt").string()),
                         2000);
  CHECK(app.watch_events_due(2150));
  CHECK(tree_visible(app, other.root / "sub2" / "y.txt"));
}

TEST_CASE("tree watch reconcile: the cap evicts least-recently-touched") {
  using otter::app::App;
  // wanted (traversal order): r, a, b, c, d; cap 2 bounds the NON-ROOT
  // keeps — the root (wanted[0], the caller's contract) is pinned and
  // rides outside the race. registered {a, b, d}; stamps a=10, b=30,
  // d=20; c is unstamped (ranked as touched now, 100). The cap keeps the
  // newest two non-root dirs: c and b. add {r, c}; evict {a, d}.
  const auto over =
      App::tree_watch_reconcile({"r", "a", "b", "c", "d"}, {"a", "b", "d"},
                                {{"a", 10}, {"b", 30}, {"d", 20}}, 100, 2);
  CHECK(over.add == std::vector<std::string>{"r", "c"});
  CHECK(over.evict == std::vector<std::string>{"a", "d"});

  // A reconcile is stable: repeating with the TRUE post-reconcile state
  // (registered {r, b, c}, adds stamped at now) swaps nothing — no
  // per-bump churn.
  const auto again = App::tree_watch_reconcile(
      {"r", "a", "b", "c", "d"}, {"r", "b", "c"},
      {{"a", 10}, {"b", 30}, {"d", 20}, {"r", 100}, {"c", 100}}, 100, 2);
  CHECK(again.add.empty());
  CHECK(again.evict.empty());

  // Under the cap nothing is evicted; the unregistered are additions.
  const auto under =
      App::tree_watch_reconcile({"x", "y"}, {"x"}, {{"x", 1}}, 100, 64);
  CHECK(under.add == std::vector<std::string>{"y"});
  CHECK(under.evict.empty());

  // A registered dir that vanished from `wanted` is evicted whatever its
  // stamp age: collapsed, rooted away — invisible state gets no watch.
  const auto gone = App::tree_watch_reconcile({"x"}, {"x", "gone"},
                                              {{"x", 1}, {"gone", 2}}, 100, 64);
  CHECK(gone.add.empty());
  CHECK(gone.evict == std::vector<std::string>{"gone"});
}

// -- view-control bindings (focus-scoped key layers, soft wrap) ---------------

namespace {

// Pin the sidebar root to an empty temp dir so a run does not scan the
// developer's working directory.
struct View_root_fixture {
  View_root_fixture() {
    root = otter::test::fresh_temp_dir("otter_view_root");
    otter::test::set_env_var("OTTER_ROOT", root.c_str());
  }
  ~View_root_fixture() { otter::test::unset_env_var("OTTER_ROOT"); }

  std::string root;
};

} // namespace

TEST_CASE("view bindings: a panel binding fires only while its panel is "
          "focused") {
  REQUIRE(g_dummy_env);
  View_root_fixture root;
  App app;
  otter::test::hide_files_panel(app);
  const std::string cfg = otter::test::temp_path("otter_view_panel_bind.lua");
  {
    std::ofstream out(cfg, std::ios::binary);
    out << R"lua(
view_hits = 0
assert(otter.panel.bind("files", {
  ["<f8>"] = function() view_hits = view_hits + 1 end,
}) == true)
)lua";
  }
  REQUIRE(app.load_config(cfg));
  REQUIRE(app.set_panel_visible("files", true));

  // Editor focused: <f8> is unbound, so it changes nothing.
  otter::sdl::push_raw_key(otter::key::f_key(8));
  // F6 cycles focus to the visible sidebar; <f8> now runs the panel row.
  otter::sdl::push_raw_key(otter::key::f_key(6));
  otter::sdl::push_raw_key(otter::key::f_key(8));
  // F6 returns to the editor; <f8> must not reach the panel layer again.
  otter::sdl::push_raw_key(otter::key::f_key(6));
  otter::sdl::push_raw_key(otter::key::f_key(8));
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  sol::state_view view(app.script()->lua_state()->raw());
  CHECK(view["view_hits"].get<int>() == 1);
}

TEST_CASE("view bindings: editor.set_wrap(false) exposes the horizontal bar") {
  REQUIRE(g_dummy_env);
  View_root_fixture root;
  const std::string path = otter::test::temp_path("otter_view_wrap.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << std::string(500, 'x') << "\n";
  }
  { // Soft wrap (the default) hides the horizontal axis.
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.load_file(path));
    otter::sdl::push_quit();
    REQUIRE(app.run() == 0);
    const otter::ui::Rect r = panel_of(app, "editor")->rect();
    CHECK(
        app.editor_panel().scrollbar_hit(r.x + r.w * 0.5f, r.y + r.h - 1.0f) !=
        otter::ui::Scroll_axis::horizontal);
  }
  { // Lua turns wrap off before the first geometry pass: the bar appears.
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.load_file(path));
    const std::string cfg = otter::test::temp_path("otter_view_wrap.lua");
    {
      std::ofstream out(cfg, std::ios::binary);
      out << R"lua(
assert(otter.editor.wrap() == true)
assert(otter.editor.set_wrap(false) == true)
assert(otter.editor.wrap() == false)
)lua";
    }
    REQUIRE(app.load_config(cfg));
    otter::sdl::push_quit();
    REQUIRE(app.run() == 0);
    const otter::ui::Rect r = panel_of(app, "editor")->rect();
    CHECK(
        app.editor_panel().scrollbar_hit(r.x + r.w * 0.5f, r.y + r.h - 1.0f) ==
        otter::ui::Scroll_axis::horizontal);
    // wrap() flips back; the run loop's next pass would reflow the rows.
    const auto toggled = app.script()->lua_state()->sol().safe_script(
        "assert(otter.editor.set_wrap(true) == true) "
        "return otter.editor.wrap()");
    REQUIRE(toggled.valid());
    CHECK(toggled.get<bool>(0));
    CHECK(app.editor_panel().wrap_enabled());
  }
}

TEST_CASE("modal plugin: ctrl-o runs the jump-back command") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_ctrl_o_test.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\ntwo\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  // The stack is empty, so the command still runs and reports that there is
  // nowhere to go — proof the chord reached lsp_nav_back, not the base map.
  otter::sdl::push_raw_key('o', /*shift=*/false, /*ctrl=*/true);
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  CHECK(app.status_notice() == "No earlier jump position");
}

TEST_CASE("opening a file records it in recent history") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_recent_open.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "recent\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.recent_files().size() == 1);
  CHECK(app.recent_files().from_end(0)->path == path);
  // Reopening moves the same path to the end instead of adding a row.
  REQUIRE(app.load_file(path));
  CHECK(app.recent_files().size() == 1);
}

TEST_CASE("M-x records the executed command name") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_cmd_history.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));

  push_alt_x();
  otter::sdl::push_text_input("save_file");
  otter::sdl::push_key(Key::enter); // mx_confirm
  push_quit_cmd();
  REQUIRE(app.run() == 0);

  const auto &history = app.command_history();
  REQUIRE(history.size() >= 1);
  CHECK(*history.from_end(0) == "save_file");
}

TEST_CASE("open_recent switches to the most recent other file") {
  REQUIRE(g_dummy_env);
  const std::string first = otter::test::temp_path("otter_recent_a.txt");
  const std::string second = otter::test::temp_path("otter_recent_b.txt");
  {
    std::ofstream out(first, std::ios::binary);
    out << "a\n";
  }
  {
    std::ofstream out(second, std::ios::binary);
    out << "b\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(first));
  REQUIRE(app.load_file(second));

  push_alt_x();
  otter::sdl::push_text_input("open_recent");
  otter::sdl::push_key(Key::enter);
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  CHECK(app.session_path() == first);
}

TEST_CASE("search selects the first match and n/N walk without wrapping bugs") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_search.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo bar foo baz foo\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('/');
  otter::sdl::push_text_input("foo");
  otter::sdl::push_key(Key::enter);
  otter::sdl::push_raw_key('n');
  otter::sdl::push_raw_key('n');
  otter::sdl::push_raw_key('n', /*shift=*/true);
  push_quit_cmd();
  REQUIRE(app.run() == 0);

  const auto range = app.editor().selections().front().range(app.document());
  CHECK(range.first == 8);
  CHECK(range.second == 11);
  REQUIRE(app.search_history().size() >= 1);
  CHECK(*app.search_history().from_end(0) == "foo");
}

TEST_CASE("search_select_all builds one selection per match") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_search_all.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo foo foo\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('/');
  otter::sdl::push_text_input("foo");
  otter::sdl::push_key(Key::enter);
  push_alt_x();
  otter::sdl::push_text_input("search_select_all");
  otter::sdl::push_key(Key::enter);
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  CHECK(app.editor().cursor_count() == 3);
}

TEST_CASE("replace_all rewrites every match in one undo step") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_replace_all.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo bar foo\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('/');
  otter::sdl::push_text_input("foo");
  otter::sdl::push_key(Key::enter);
  push_alt_x();
  otter::sdl::push_text_input("replace_all");
  otter::sdl::push_key(Key::enter); // opens the replacement prompt
  otter::sdl::push_text_input("baz");
  otter::sdl::push_key(Key::enter); // submit
  push_save();                      // the edit must reach disk before quit
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  CHECK(text_of(app.document()) == "baz bar baz\n");
  REQUIRE(app.replace_history().size() >= 1);
  CHECK(app.replace_history().from_end(0)->find == "foo");
  CHECK(app.replace_history().from_end(0)->replace == "baz");
}

TEST_CASE("replace rewrites the selected match and keeps searching") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_replace_one.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo foo\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('/');
  otter::sdl::push_text_input("foo");
  otter::sdl::push_key(Key::enter);
  push_alt_x();
  otter::sdl::push_text_input("replace");
  otter::sdl::push_key(Key::enter); // opens "Replace:"
  otter::sdl::push_text_input("bar");
  otter::sdl::push_key(Key::enter);
  push_save();
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  CHECK(text_of(app.document()) == "bar foo\n");
  const auto range = app.editor().selections().front().range(app.document());
  CHECK(range.first == 4);
  CHECK(range.second == 7);
}

TEST_CASE("replace_all is a single undo step") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_replace_undo.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo bar foo\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('/');
  otter::sdl::push_text_input("foo");
  otter::sdl::push_key(Key::enter);
  push_alt_x();
  otter::sdl::push_text_input("replace_all");
  otter::sdl::push_key(Key::enter);
  otter::sdl::push_text_input("baz");
  otter::sdl::push_key(Key::enter);
  push_undo(); // the whole batch goes back in one step
  push_save();
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  CHECK(text_of(app.document()) == "foo bar foo\n");
}

TEST_CASE("streamed replace keeps the rope spine shallow") {
  // Gated: a long streamed replace edits at a moving boundary once per
  // window; without shape maintenance the spine grows a level per edit
  // (the Windows stack overflow at ~1 MiB of stack). The depth must stay
  // bounded, and the replace must survive to the end.
  if (std::getenv("OTTER_BIG_TEST") == nullptr ||
      std::getenv("OTTER_BIG_FILE") == nullptr)
    return;
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(std::getenv("OTTER_BIG_FILE")));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('/');
  otter::sdl::push_text_input("0123");
  otter::sdl::push_key(Key::enter);
  push_alt_x();
  otter::sdl::push_text_input("replace_all");
  otter::sdl::push_key(Key::enter);
  otter::sdl::push_text_input("zz");
  otter::sdl::push_key(Key::enter);
  push_forget();
  REQUIRE(app.run() == 0);
  CHECK(app.document().rope_stats().max_depth <= 70);
}

TEST_CASE("search on a real big file streams instead of blocking") {
  // Gated (OTTER_BIG_TEST + OTTER_BIG_FILE): the exact scenario that used to
  // freeze the UI and then die with std::bad_alloc — a literal search over
  // the 2 GiB sample. The pump frames stand in for the live event loop:
  // each one services the scan, and the run fails loudly if a bad_alloc or
  // a multi-gigabyte materialization ever happens again.
  if (std::getenv("OTTER_BIG_TEST") == nullptr ||
      std::getenv("OTTER_BIG_FILE") == nullptr)
    return;
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(std::getenv("OTTER_BIG_FILE")));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('/');
  otter::sdl::push_text_input("0123"); // present in both big-file samples
  otter::sdl::push_key(Key::enter);
  for (int i = 0; i < 400; ++i)
    otter::sdl::push_raw_key(0x0FFFFF); // unbound keys: one service frame each
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  // Hits near the caret (the schedule starts at the origin) are painted.
  CHECK(!app.editor_panel().search_highlights().empty());
}

TEST_CASE("search past the match cap keeps n/N and highlights exact") {
  // 200k lines = 200k matches, twice the stored-list cap: positions past it
  // must still be reachable (on-demand sweep) and the visible window must
  // still paint its own highlights (viewport scan, not the stored list).
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_search_cap.txt");
  {
    std::ofstream out(path, std::ios::binary);
    for (int i = 0; i < 200000; ++i)
      out << "a\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('/');
  otter::sdl::push_text_input("a");
  otter::sdl::push_key(Key::enter);    // 200k hits, list capped at 100k
  otter::sdl::push_raw_key('g', true); // G: last line (byte 400000)
  otter::sdl::push_raw_key('n', true); // N: the last match, past the cap
  for (int i = 0; i < 8; ++i)
    otter::sdl::push_raw_key(0x0FFFFF); // service ticks for the sweep + paint
  push_quit_cmd();
  REQUIRE(app.run() == 0);

  CHECK(app.editor().cursor().line(app.document()) == 199999);
  const auto range = app.editor().selections().front().range(app.document());
  CHECK(range.first == 399998);
  CHECK(range.second == 399999);
  CHECK(app.status_notice().find("200000") != std::string::npos);
  // The tail window paints the tail matches; the stored list knows none.
  const auto &highlights = app.editor_panel().search_highlights();
  REQUIRE(!highlights.empty());
  CHECK(highlights.back().first >= 200000);
}

TEST_CASE("replace_all on a streamed document survives the mapped leaves") {
  // A >1 MiB file opens as a STREAMED rope (mapped skeleton leaves); the
  // replace then edits those mapped regions. The Windows crash report for
  // this path was a stack overflow, so the shape is pinned here on every
  // platform: a few hundred matches inside a 2 MiB streamed buffer.
  REQUIRE(g_dummy_env);
  const std::string path =
      otter::test::temp_path("otter_replace_stream_big.txt");
  {
    std::ofstream out(path, std::ios::binary);
    std::string line =
        "the quick brown fox jumps over the lazy dog 0123456789\n";
    std::string block;
    for (int i = 0; i < 1000; ++i)
      block += line; // ~56 KiB
    for (int i = 0; i < 40; ++i)
      out << block; // ~2.2 MiB
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('/');
  otter::sdl::push_text_input("quick");
  otter::sdl::push_key(Key::enter);
  push_alt_x();
  otter::sdl::push_text_input("replace_all");
  otter::sdl::push_key(Key::enter);
  otter::sdl::push_text_input("slow");
  otter::sdl::push_key(Key::enter);
  push_forget();
  REQUIRE(app.run() == 0);

  const std::string text = text_of(app.document());
  CHECK(text.find("quick") == std::string::npos);
  CHECK(text.find("slow") != std::string::npos);
}

TEST_CASE("a replace-all queued behind the scan is cancelled by Esc") {
  // The replace is submitted while the scan is still running, so it QUEUES;
  // Esc must drop it before anything is written.
  REQUIRE(g_dummy_env);
  App app;
  open_scanning_hits(app, "otter_replace_cancel.txt");
  push_queued_replace_all();
  otter::sdl::push_key(Key::escape); // drops the queued job
  push_forget();
  REQUIRE(app.run() == 0);

  const std::string text = text_of(app.document());
  CHECK(text.find('b') == std::string::npos); // nothing was replaced
  CHECK(text.find('a') != std::string::npos);
}

TEST_CASE("a queued replace-all does not survive a new search") {
  // A new query supersedes the queued replace: it belongs to the query that
  // queued it, and firing later would rewrite matches the user never asked
  // about.
  REQUIRE(g_dummy_env);
  App app;
  open_scanning_hits(app, "otter_replace_rebind.txt");
  push_queued_replace_all();
  // The draft pre-fills "a", so clear it and submit the same text again.
  otter::sdl::push_raw_key('/');
  for (int i = 0; i < 4; ++i)
    otter::sdl::push_key(Key::backspace);
  otter::sdl::push_text_input("a");
  otter::sdl::push_key(Key::enter);
  pump_frames(400); // the scan completes
  push_forget();
  REQUIRE(app.run() == 0);

  CHECK(text_of(app.document()).find('b') == std::string::npos);
}

TEST_CASE("a queued replace-all does not survive a search-mode toggle") {
  // Toggling the boundary rule changes which matches the query means, so the
  // queued job must be dropped instead of firing against the toggled query.
  REQUIRE(g_dummy_env);
  App app;
  open_scanning_hits(app, "otter_replace_toggle.txt");
  push_queued_replace_all();
  push_alt_x();
  otter::sdl::push_text_input("search_whole_word");
  otter::sdl::push_key(Key::enter); // toggles the rule the queued job used
  pump_frames(400);
  push_forget();
  REQUIRE(app.run() == 0);

  CHECK(text_of(app.document()).find('b') == std::string::npos);
}

TEST_CASE("replace_all past the match cap streams in undo-sized batches") {
  // 200k matches, twice the stored-list cap: replace_all must cover ALL of
  // them (it re-finds its own windows), in batches small enough to undo
  // one at a time.
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_replace_stream.txt");
  {
    std::ofstream out(path, std::ios::binary);
    for (int i = 0; i < 200000; ++i)
      out << "a\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('/');
  otter::sdl::push_text_input("a");
  otter::sdl::push_key(Key::enter);
  push_alt_x();
  otter::sdl::push_text_input("replace_all");
  otter::sdl::push_key(Key::enter); // opens "Replace all:"
  otter::sdl::push_text_input("b");
  otter::sdl::push_key(Key::enter); // the streamed replace starts
  // The job keeps the loop alive until it drains; the typed forget queues
  // behind it (input is gated like during a paste) and quits afterwards.
  push_forget();
  REQUIRE(app.run() == 0);

  const std::string text = text_of(app.document());
  REQUIRE(text.size() == 400000);
  CHECK(text.find('a') == std::string::npos); // every hit replaced, cap or not
  CHECK(app.status_notice().find("200000") != std::string::npos);
  CHECK(app.status_notice().find("undo steps") != std::string::npos);
}

TEST_CASE("repeating the last search is instant and lands on the next match") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_search_repeat.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo bar foo\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('/');
  otter::sdl::push_text_input("foo");
  otter::sdl::push_key(Key::enter); // match 0 selected, caret at 3
  otter::sdl::push_raw_key('/');
  otter::sdl::push_key(Key::enter); // the prefill runs again from byte 3
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  const auto range = app.editor().selections().front().range(app.document());
  CHECK(range.first == 8);
  CHECK(range.second == 11);
}

TEST_CASE("search highlights persist after the prompt closes") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_search_persist.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo bar foo\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('/');
  otter::sdl::push_text_input("foo");
  otter::sdl::push_key(Key::enter); // submit: highlights stay (hlsearch)
  otter::sdl::push_raw_key('/');
  otter::sdl::push_text_input("ba"); // a draft that matches nothing
  otter::sdl::push_key(Key::escape); // Esc drops the DRAFT, keeps "foo"
  push_quit_cmd();
  REQUIRE(app.run() == 0);

  // The last submitted query is still the active one: both matches stay
  // highlighted, and the caret sits back at the second prompt's origin
  // (byte 3, the end of the first jump's match).
  CHECK(app.editor_panel().search_highlights().size() == 2);
  CHECK(app.editor().selections().front().range(app.document()).first == 3);
}

TEST_CASE("search clears on request") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_search_clear.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo bar foo\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('/');
  otter::sdl::push_text_input("foo");
  otter::sdl::push_key(Key::enter);
  push_alt_x();
  otter::sdl::push_text_input("search_clear");
  otter::sdl::push_key(Key::enter);
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  CHECK(app.editor_panel().search_highlights().empty());
}

TEST_CASE("a search jump is recorded in the navigation timeline") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_search_nav.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo bar foo\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('g', /*shift=*/true); // G: caret at document end
  otter::sdl::push_raw_key('/');
  otter::sdl::push_text_input("foo");
  otter::sdl::push_key(Key::enter); // wraps to the first match
  otter::sdl::push_ctrl_key('o');   // nav_back: return to the pre-search caret
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  CHECK(app.editor().selections().front().range(app.document()).first ==
        app.document().byte_length());
}

TEST_CASE("live search runs on the debounce, without Enter") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_search_live.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo bar foo\n";
  }
  App app;
  app.set_search_debounce_ms(0); // fire on the text event itself
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('/');
  otter::sdl::push_text_input("fo"); // no Enter: the debounce scans
  otter::sdl::push_key(Key::escape); // close the prompt (it owns C-x C-c)
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  // The debounced jump selected the first match; Esc then restored the
  // origin but left the notice (and the persistent-highlight rule applies:
  // no submitted query existed, so nothing stays highlighted).
  CHECK(app.status_notice() == "1/2: fo");
  CHECK(app.editor().selections().front().range(app.document()).first == 0);
}

TEST_CASE("the debounce fires from the service tick without further input") {
  REQUIRE(g_dummy_env);
  const std::string path =
      otter::test::temp_path("otter_search_debounce_tick.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo bar foo\n";
  }
  App app;
  app.set_search_debounce_ms(50);
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('/');
  otter::sdl::push_text_input("fo");
  // Nothing else arrives: the armed deadline has to fire from the service
  // tick (the first query is born there — search_query_ is still empty).
  std::atomic<bool> done{false};
  std::thread quitter([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    if (!done.load(std::memory_order_relaxed)) {
      otter::sdl::push_key(Key::escape); // close the prompt (it owns C-x C-c)
      push_quit_cmd();
    }
  });
  REQUIRE(app.run() == 0);
  done = true;
  quitter.join();
  CHECK(app.status_notice() == "1/2: fo");
  CHECK(app.editor().selections().front().range(app.document()).first == 0);
}

TEST_CASE("search waits for Enter; Esc drops the draft") {
  REQUIRE(g_dummy_env);
  // A distinct path per test: the persisted undo journal is keyed by path,
  // and the live-search test above rewrites its own file (a changed mtime
  // with an empty journal is now tolerated, but tests should not share).
  const std::string path = otter::test::temp_path("otter_search_enter.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo bar foo\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  // A long debounce makes "typing does not scan before Enter" deterministic
  // (the default 150 ms could elapse between events on a loaded machine).
  app.set_search_debounce_ms(60000);
  otter::sdl::push_raw_key('g', /*shift=*/true); // G: end of document
  otter::sdl::push_raw_key('/');
  otter::sdl::push_text_input("fo"); // typing must NOT scan (no Enter)
  otter::sdl::push_key(Key::escape);
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  // No query ran: no status notice, no highlights, and Esc put the caret
  // back at the origin.
  CHECK_MESSAGE(app.status_notice().empty(), app.status_notice());
  CHECK(app.editor_panel().search_highlights().empty());
  CHECK(app.editor().selections().front().range(app.document()).first ==
        app.document().byte_length());
}

TEST_CASE("the search prompt recalls history with Up") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_search_recall.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo bar foo\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('/');
  otter::sdl::push_text_input("foo");
  otter::sdl::push_key(Key::enter); // caret now at the end of match 0
  otter::sdl::push_raw_key('/');
  otter::sdl::push_key(Key::up);    // recall "foo" into the draft
  otter::sdl::push_key(Key::enter); // Enter runs it from byte 3
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  CHECK(app.status_notice() == "2/2: foo");
  const auto range = app.editor().selections().front().range(app.document());
  CHECK(range.first == 8);
  CHECK(range.second == 11);
}

TEST_CASE("an edit marks the search stale instead of re-scanning") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_search_stale.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo bar foo\n";
  }
  App app;
  app.set_search_debounce_ms(0);
  app.set_search_rescan_delay_ms(60000); // never idle-rescans in this test
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('/');
  otter::sdl::push_text_input("foo");
  otter::sdl::push_key(Key::enter);  // selects 0..3
  otter::sdl::push_raw_key('i');     // NORMAL mode ignores plain text
  otter::sdl::push_text_input("X");  // an edit under the search
  otter::sdl::push_key(Key::escape); // back to NORMAL (INSERT eats C-x C-c)
  // n/N must not trust the stale offsets: the windowed sweep finds the next
  // hit from the caret without rescanning the document.
  otter::sdl::push_raw_key('n');
  push_save(); // a clean buffer may quit; the edit still marked the search
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  // The sweep found a real "foo" from the live bytes — the position depends
  // on where INSERT put the caret, the text does not.
  const auto range = app.editor().selections().front().range(app.document());
  CHECK_MESSAGE(
      app.document().text_in_range(range.first, range.second) == "foo",
      (std::string("doc=") + text_of(app.document()) + " sel=" +
       std::to_string(range.first) + ".." + std::to_string(range.second)));
  // The stored offsets were invalidated, but no full rescan ran yet.
  CHECK(app.search_results_stale());
}

TEST_CASE("the idle deadline re-scans an edit's stale results") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_search_rescan.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo bar foo\n";
  }
  App app;
  app.set_search_debounce_ms(0);
  app.set_search_rescan_delay_ms(0); // the next service tick re-scans
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('/');
  otter::sdl::push_text_input("foo");
  otter::sdl::push_key(Key::enter);   // selects 0..3
  otter::sdl::push_raw_key('i');      // NORMAL mode ignores plain text
  otter::sdl::push_text_input("X");   // still two matches, shifted by one
  otter::sdl::push_key(Key::escape);  // back to NORMAL (INSERT eats C-x C-c)
  otter::sdl::push_raw_key(0x0FFFFF); // an unbound key: one service frame
  push_save();
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  CHECK_FALSE(app.search_results_stale());
}

TEST_CASE("notifications: lifetimes, dedup, pause and priority") {
  using otter::app::Message_options;

  otter::app::Notifications centre;
  const auto t0 = otter::app::Notifications::Clock::now();
  centre.tick(t0, false); // open the burst window

  const auto info = centre.post(otter::app::Severity::info, "hello");
  REQUIRE(info != 0);
  REQUIRE(centre.current() != nullptr);
  CHECK(centre.current()->duration_ms == 3000);
  centre.tick(t0, false); // baseline
  centre.tick(t0 + std::chrono::milliseconds(2999), false);
  CHECK(centre.current() != nullptr);
  centre.tick(t0 + std::chrono::milliseconds(3001), false);
  CHECK(centre.current() == nullptr);

  // Sticky error: no countdown, dismissed by hand.
  const auto err = centre.post(otter::app::Severity::error, "boom");
  REQUIRE(err != 0);
  CHECK(centre.current()->duration_ms == 0);
  centre.tick(t0 + std::chrono::hours(1), false);
  REQUIRE(centre.current() != nullptr);
  CHECK(centre.dismiss_current());
  CHECK(centre.current() == nullptr);

  // Dedup: the same message folds into one with a count and restarts its
  // lifetime.
  const auto a = centre.post(otter::app::Severity::info, "same",
                             Message_options{.source = "t"});
  const auto b = centre.post(otter::app::Severity::info, "same",
                             Message_options{.source = "t"});
  CHECK(a == b);
  REQUIRE(centre.current() != nullptr);
  CHECK(centre.current()->count == 2);
  centre.dismiss_current();

  // Pause freezes the countdown.
  centre.post(otter::app::Severity::info, "paced",
              Message_options{.duration_ms = 1000});
  centre.tick(t0, true);
  centre.tick(t0 + std::chrono::milliseconds(900), true);
  CHECK(centre.current() != nullptr);
  centre.tick(t0 + std::chrono::milliseconds(1000), false); // 100ms elapsed
  CHECK(centre.current() != nullptr);
  centre.tick(t0 + std::chrono::milliseconds(2000), false);
  CHECK(centre.current() == nullptr);

  // Priority: an error preempts an info, which returns (with its remaining
  // time) when the error is dismissed.
  centre.post(otter::app::Severity::info, "lower");
  centre.post(otter::app::Severity::error, "higher");
  REQUIRE(centre.current() != nullptr);
  CHECK(centre.current()->severity == otter::app::Severity::error);
  CHECK(centre.dismiss_current());
  REQUIRE(centre.current() != nullptr);
  CHECK(centre.current()->text == "lower");
}

TEST_CASE("a message shows in the status lane and expires on its own") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_message_toast.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "x\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  app.post_message(otter::app::Severity::info, "toast",
                   otter::app::Message_options{.duration_ms = 300});
  CHECK(app.status_notice() == "toast");
  std::atomic<bool> done{false};
  std::thread quitter([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    if (!done.load(std::memory_order_relaxed))
      push_quit_cmd();
  });
  REQUIRE(app.run() == 0);
  done = true;
  quitter.join();
  CHECK(app.status_notice().empty());
}

TEST_CASE("a completed save posts one Saved toast") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_saved_toast.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  otter::sdl::push_text_input("X"); // dirty
  push_save();
  push_quit_cmd(); // the close guard waits for the write
  REQUIRE(app.run() == 0);

  // The badge vanishing is otherwise the only feedback: success names it.
  const otter::app::Message *toast = app.notifications().current();
  REQUIRE(toast != nullptr);
  CHECK(toast->text == "Saved");
  CHECK(toast->severity == otter::app::Severity::success);
  CHECK(app.notifications().history().size() == 1); // exactly one post
}

TEST_CASE("a save whose undo-history attach fails warns instead of Saved") {
  REQUIRE(g_dummy_env);
  const std::string path =
      otter::test::temp_path("otter_saved_history_warn.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "streamed body\n";
  }
  // A streamed open with no journal defers its undo journal to the first
  // save; another owner holding the target directory's lock makes that
  // attach fail, so the completion must keep the warning and drop "Saved".
  const std::string undo_dir = otter::history::undo_dir_for(path);
  REQUIRE_FALSE(undo_dir.empty());
  REQUIRE(std::filesystem::create_directories(undo_dir));
  otter::platform::File_lock owner;
  REQUIRE(
      owner.try_acquire(std::filesystem::path(undo_dir) / "lock").has_value());

  App app;
  otter::test::hide_files_panel(app);
  app.set_stream_threshold(0); // stream even this tiny fixture
  REQUIRE(app.load_file(path));
  otter::sdl::push_text_input("X"); // dirty
  push_save();
  push_quit_cmd(); // the bytes still land; only the history attach fails
  REQUIRE(app.run() == 0);

  const otter::app::Message *toast = app.notifications().current();
  REQUIRE(toast != nullptr);
  CHECK(toast->text == "Saved — undo history did not attach to this path");
  CHECK(toast->severity == otter::app::Severity::warn);
  CHECK(app.notifications().history().size() == 1); // no second "Saved"
}

TEST_CASE("a small paste posts no completion toast") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_paste_no_toast.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo bar\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  otter::sdl::push_mouse_button(35.0f, 45.0f, 2); // double-click "foo"
  push_cut();
  push_paste(); // under 1 MiB: the register path never goes progressive
  push_save();  // the cut+paste pair still marks the buffer dirty
  push_quit_cmd();
  REQUIRE(app.run() == 0);

  CHECK(text_of(app.document()) == "foo bar\n"); // the cut+paste round trip
  // The save toasted; the paste itself posted nothing (a small register
  // never becomes a progressive job, so no "Pasted ..." completion).
  REQUIRE(app.notifications().history().size() == 1);
  CHECK(app.notifications().history().front().text == "Saved");
}

TEST_CASE("a large paste posts one Pasted N MiB toast") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_paste_toast.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "head\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));

  // The register seam: no streamed cut, no pending job, no timing.
  std::vector<otter::history::Text_slot> parts;
  parts.push_back(otter::history::Text_slot{std::string(8u << 20, 'q')});
  app.editor().write_yank_register_parts(std::move(parts), /*linewise=*/false);
  REQUIRE(app.editor().paste_unnamed()); // > 1 MiB → progressive
  REQUIRE(app.editor().paste_active());

  // Drive the exact idle iteration run() uses. Every slice lands at least
  // one 256 KiB chunk, so 8 MiB needs far fewer than the hard 512 cap; a
  // paste that never drains fails in bounded time instead of hanging.
  int iterations = 0;
  while (iterations < 512) {
    app.pump_idle();
    ++iterations;
    if (!app.editor().paste_active() &&
        app.notifications().current() != nullptr)
      break;
  }
  REQUIRE_FALSE(app.editor().paste_active());
  REQUIRE(iterations < 512); // the drain made progress

  std::size_t pasted = 0;
  for (const auto &message : app.notifications().history())
    if (message.text == "Pasted 8 MiB")
      ++pasted;
  CHECK(pasted == 1); // exactly one completion line
  const otter::app::Message *toast = app.notifications().current();
  REQUIRE(toast != nullptr);
  CHECK(toast->text == "Pasted 8 MiB");
  CHECK(toast->severity == otter::app::Severity::success);
}

TEST_CASE("keys typed during replay apply once after drain") {
  REQUIRE(g_dummy_env);
  const std::string path =
      otter::test::write_file("otter_replay_keys.txt", "head\n");
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  // Seed a >1 MiB undoable paste and drain it outside the loop.
  std::vector<otter::history::Text_slot> parts;
  parts.push_back(otter::history::Text_slot{std::string(4u << 20, 'k')});
  app.editor().write_yank_register_parts(std::move(parts), /*linewise=*/false);
  REQUIRE(app.editor().paste_unnamed());
  for (int i = 0; i < 512 && app.editor().paste_active(); ++i)
    app.pump_idle();
  REQUIRE_FALSE(app.editor().paste_active());
  // One event batch: undo starts a streaming replay; the "Z" and the M-x
  // save are queued behind it (they must not touch the document mid-drain),
  // and the quit waits for the drain.
  push_undo();
  otter::sdl::push_text_input("Z");
  push_alt_x();
  otter::sdl::push_text_input("save_file");
  otter::sdl::push_key(Key::enter);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  // The undo finished first, then "Z" applied exactly once at the post-replay
  // caret (the paste's pre-edit point): the saved bytes prove both.
  CHECK(otter::test::read_file(path) == "Zhead\n");
}

TEST_CASE("save during replay waits and anchors post-replay head") {
  REQUIRE(g_dummy_env);
  const std::string path =
      otter::test::write_file("otter_replay_save.txt", "head\n");
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  std::vector<otter::history::Text_slot> parts;
  parts.push_back(otter::history::Text_slot{std::string(4u << 20, 's')});
  app.editor().write_yank_register_parts(std::move(parts), /*linewise=*/false);
  REQUIRE(app.editor().paste_unnamed());
  for (int i = 0; i < 512 && app.editor().paste_active(); ++i)
    app.pump_idle();
  REQUIRE_FALSE(app.editor().paste_active());
  // The M-x save is queued behind the replay, so it snapshots the head AFTER
  // the whole undo landed, not a half-applied buffer.
  push_undo();
  push_alt_x();
  otter::sdl::push_text_input("save_file");
  otter::sdl::push_key(Key::enter);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  CHECK(otter::test::read_file(path) == "head\n"); // wrote the undone bytes
  CHECK_FALSE(app.tab_dirty(0));
  CHECK(app.editor().at_saved_position());
}

TEST_CASE("Esc dismisses a sticky message") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_message_esc.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "x\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  app.post_message(otter::app::Severity::error, "sticky error");
  CHECK(app.status_notice() == "sticky error");
  otter::sdl::push_key(Key::escape);
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  CHECK(app.status_notice().empty());
}

TEST_CASE("notifications: history and burst limiting") {
  otter::app::Notifications centre;
  const auto t0 = otter::app::Notifications::Clock::now();
  centre.tick(t0, false);

  for (int i = 0; i < 7; ++i)
    (void)centre.post(otter::app::Severity::info, "m" + std::to_string(i));
  // Five reach the queue per window; the rest collapse into the overflow
  // line at the next window.
  CHECK(centre.queued() + (centre.current() ? 1u : 0u) == 5u);
  CHECK(centre.history().size() == 5u);
  centre.tick(t0 + std::chrono::seconds(1), false);
  bool saw_overflow = false;
  for (const auto &m : centre.history())
    saw_overflow = saw_overflow || m.text == "2 more messages";
  CHECK(saw_overflow);
}

TEST_CASE("the search prompt title carries the sticky whole-word state") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  const auto run = [&](const char *name) {
    const auto *cmd = app.commands().find_by_name(name);
    REQUIRE(cmd != nullptr);
    REQUIRE(app.commands().execute(cmd->id).has_value());
  };
  run("search");
  CHECK(app.prompt_title() == "Search:");
  run("search_whole_word"); // sticky: the next prompt must say so
  run("search");            // supersedes the open prompt
  CHECK(app.prompt_title() == "Search: (whole word)");
  run("search_whole_word");
  run("search");
  CHECK(app.prompt_title() == "Search:");
  // Regex is sticky too: the title carries it, alone and combined.
  run("search_regex");
  run("search");
  CHECK(app.prompt_title() == "Search: (regex)");
  run("search_whole_word");
  run("search");
  CHECK(app.prompt_title() == "Search: (regex, whole word)");
}

TEST_CASE("whole-word search toggles from M-x and re-searches") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_search_word.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo foobar foo\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('/');
  otter::sdl::push_text_input("foo");
  otter::sdl::push_key(Key::enter); // 3 matches, first selected
  push_alt_x();
  otter::sdl::push_text_input("search_whole_word");
  otter::sdl::push_key(Key::enter);
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  CHECK(app.status_notice() == "2/2: foo");
  const auto range = app.editor().selections().front().range(app.document());
  CHECK(range.first == 11);
  CHECK(range.second == 14);
}

TEST_CASE("the replace prompt recalls the previous replacement with Up") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_replace_recall.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo foo\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('/');
  otter::sdl::push_text_input("foo");
  otter::sdl::push_key(Key::enter);
  push_alt_x();
  otter::sdl::push_text_input("replace");
  otter::sdl::push_key(Key::enter); // "Replace:"
  otter::sdl::push_text_input("bar");
  otter::sdl::push_key(Key::enter); // first match replaced
  push_alt_x();
  otter::sdl::push_text_input("replace");
  otter::sdl::push_key(Key::enter);
  otter::sdl::push_key(Key::up); // recall "bar"
  otter::sdl::push_key(Key::enter);
  push_save();
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  CHECK(text_of(app.document()) == "bar bar\n");
}

TEST_CASE("the persisted search history is recallable across sessions") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_search_prefill.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo bar foo\n";
  }
  {
    App first;
    otter::test::hide_files_panel(first);
    REQUIRE(first.load_file(path));
    REQUIRE(first.load_plugin(plugin_path()));
    otter::sdl::push_raw_key('/');
    otter::sdl::push_text_input("foo");
    otter::sdl::push_key(Key::enter);
    push_quit_cmd();
    REQUIRE(first.run() == 0);
  }
  App second;
  otter::test::hide_files_panel(second);
  REQUIRE(second.load_file(path));
  REQUIRE(second.load_plugin(plugin_path()));
  otter::sdl::push_raw_key('/');
  otter::sdl::push_key(Key::up); // recall the persisted "foo"
  otter::sdl::push_key(Key::enter);
  push_quit_cmd();
  REQUIRE(second.run() == 0);
  CHECK(second.status_notice() == "1/2: foo");
}

TEST_CASE("typing a search one character at a time narrows the matches") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_search_narrow.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo bar foo\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('/');
  otter::sdl::push_text_input("f");
  otter::sdl::push_text_input("o");
  otter::sdl::push_text_input("o"); // narrowing runs on each extension
  otter::sdl::push_key(Key::enter);
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  CHECK(app.status_notice() == "1/2: foo");
  const auto range = app.editor().selections().front().range(app.document());
  CHECK(range.first == 0);
  CHECK(range.second == 3);
}

TEST_CASE("select mode feeds multi-cursor edits") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_select_edit.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo bar foo\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('/');
  otter::sdl::push_text_input("foo");
  otter::sdl::push_key(Key::enter);
  push_alt_x();
  otter::sdl::push_text_input("search_select_all");
  otter::sdl::push_key(Key::enter);
  // C-w is vim's window prefix in normal mode now, so the multi-selection
  // cut goes through its command directly (the base C-w chord still cuts in
  // insert/visual states).
  push_alt_x();
  otter::sdl::push_text_input("cut_selection");
  otter::sdl::push_key(Key::enter);
  push_save();
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  CHECK(text_of(app.document()) == " bar \n");
}

TEST_CASE("search jumps walk backward and forward through the timeline") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_nav_walk.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo bar foo\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('g', /*shift=*/true); // end (byte 12)
  otter::sdl::push_raw_key('/');
  otter::sdl::push_text_input("foo");
  otter::sdl::push_key(Key::enter); // land on match 0 (caret 3)
  otter::sdl::push_raw_key('/');
  otter::sdl::push_text_input("foo");
  otter::sdl::push_key(Key::enter); // land on match 1 (caret 11)
  otter::sdl::push_ctrl_key('o');   // back -> caret 3
  otter::sdl::push_ctrl_key('o');   // back -> byte 12
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  CHECK(app.editor().selections().front().range(app.document()).first == 12);
}

TEST_CASE("replace_all can be undone and redone as one step") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_replace_redo.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo bar foo\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('/');
  otter::sdl::push_text_input("foo");
  otter::sdl::push_key(Key::enter);
  push_alt_x();
  otter::sdl::push_text_input("replace_all");
  otter::sdl::push_key(Key::enter);
  otter::sdl::push_text_input("baz");
  otter::sdl::push_key(Key::enter);
  push_undo();
  push_redo();
  push_save();
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  CHECK(text_of(app.document()) == "baz bar baz\n");
}

TEST_CASE("search_clear drops the active search without moving the caret") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_search_clear_cmd.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo bar foo\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('/');
  otter::sdl::push_text_input("foo");
  otter::sdl::push_key(Key::enter);
  push_alt_x();
  otter::sdl::push_text_input("search_clear");
  otter::sdl::push_key(Key::enter);
  otter::sdl::push_raw_key('n'); // no active search any more
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  CHECK(app.status_notice() == "No active search");
}

TEST_CASE("regex mode finds digit runs and replace_all rewrites them") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_regex.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "a1 b22\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  push_alt_x();
  otter::sdl::push_text_input("search_regex"); // enable PCRE2 mode
  otter::sdl::push_key(Key::enter);
  otter::sdl::push_raw_key('/');
  otter::sdl::push_text_input("\\d+");
  otter::sdl::push_key(Key::enter); // selects the first digit run

  push_alt_x();
  otter::sdl::push_text_input("replace_all");
  otter::sdl::push_key(Key::enter);
  otter::sdl::push_text_input("N");
  otter::sdl::push_key(Key::enter);
  push_save();
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  CHECK(text_of(app.document()) == "aN bN\n");
}

TEST_CASE("whole-word live typing no longer trusts prefix narrowing") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_ww_narrow.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo foobar foo\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  push_alt_x();
  otter::sdl::push_text_input("search_whole_word");
  otter::sdl::push_key(Key::enter); // whole-word on
  otter::sdl::push_raw_key('/');
  otter::sdl::push_text_input("foo");
  otter::sdl::push_text_input("b"); // extends into "foobar": not a word match
  otter::sdl::push_key(
      Key::enter); // submit before quitting: the prompt owns C-x
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  CHECK(app.status_notice() == "No matches: foob");
}

TEST_CASE("live narrowing stays non-overlapping for plain queries") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_narrow_overlap.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "aaab\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('/');
  otter::sdl::push_text_input("a");
  otter::sdl::push_text_input("a");
  otter::sdl::push_key(
      Key::enter); // submit before quitting: the prompt owns C-x
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  CHECK(app.status_notice() == "1/1: aa");
}

TEST_CASE("selecting zero-length matches reports nothing selectable") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_zero_len.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "abc\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  push_alt_x();
  otter::sdl::push_text_input("search_regex");
  otter::sdl::push_key(Key::enter);
  otter::sdl::push_raw_key('/');
  otter::sdl::push_text_input("x*");
  otter::sdl::push_key(Key::enter);
  push_alt_x();
  otter::sdl::push_text_input("search_select_all");
  otter::sdl::push_key(Key::enter);
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  CHECK(app.status_notice() == "Matches have zero length — nothing to select");
  CHECK(app.editor().cursor_count() == 1);
}

TEST_CASE("open_recent switches beside a dirty buffer; quit still guards it") {
  REQUIRE(g_dummy_env);
  const std::string open_path = otter::test::temp_path("otter_recent_cur.txt");
  const std::string other = otter::test::temp_path("otter_recent_old.txt");
  {
    std::ofstream out(open_path, std::ios::binary);
    out << "current\n";
  }
  {
    std::ofstream out(other, std::ios::binary);
    out << "older\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(other));
  REQUIRE(app.load_file(open_path)); // recent: [open_path, other]; two tabs
  otter::sdl::push_raw_key('i');
  otter::sdl::push_text_input("dirty"); // buffer now has unsaved changes
  otter::sdl::push_key(Key::escape);
  push_alt_x();
  otter::sdl::push_text_input("open_recent");
  otter::sdl::push_key(Key::enter); // switches to the OTHER tab, no refusal
  push_quit_cmd(); // the dirty background tab still blocks a plain quit
  push_forget();   // then leave, discarding every tab's unsaved edits
  REQUIRE(app.run() == 0);
  CHECK(app.status_notice() ==
        "Unsaved changes — C-x C-s saves; M-x quit_forget discards");
}

TEST_CASE("literal search scans multi-megabyte files window by window") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_search_big.txt");
  {
    std::ofstream out(path, std::ios::binary);
    std::string block(1024, 'x');
    for (int i = 0; i < 1500; ++i) {
      out << block << "needle"; // ~1.5 MiB, one match per 1030 bytes
    }
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('/');
  otter::sdl::push_text_input("needle");
  otter::sdl::push_key(Key::enter);
  push_alt_x();
  otter::sdl::push_text_input("search_select_all");
  otter::sdl::push_key(Key::enter);
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  CHECK(app.editor().cursor_count() == 1500);
}

TEST_CASE("normal mode remaps the base editing keys like vim") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_normal_keys.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "ab\ncd\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_key(Key::enter); // cr: down + first non-blank, NO newline
  otter::sdl::push_key(Key::tab);   // inert in normal
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  CHECK(text_of(app.document()) == "ab\ncd\n");
  CHECK(app.editor().cursor().line(app.document()) == 1);
  CHECK(app.editor().cursor().char_col(app.document()) == 0);
}

TEST_CASE("visual backspace cuts the selection like d") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_visual_bspc.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "abcd\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('v');
  otter::sdl::push_raw_key('l');
  otter::sdl::push_raw_key('l');
  otter::sdl::push_raw_key('l'); // select "abc" (charwise mark starts empty)
  otter::sdl::push_key(Key::backspace);
  push_save();
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  CHECK(text_of(app.document()) == "d\n");
}

TEST_CASE("visual Enter extends down and Del does not delete") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_visual_ret.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "abc\ndef\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('v');
  otter::sdl::push_raw_key('l');
  otter::sdl::push_raw_key('l');
  otter::sdl::push_raw_key('l');    // select "abc"
  otter::sdl::push_key(Key::enter); // extend down a line
  otter::sdl::push_key(Key::del);   // inert in visual: must not delete
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  CHECK(text_of(app.document()) == "abc\ndef\n");
  CHECK(app.editor().cursor().line(app.document()) == 1);
}

TEST_CASE("clicking the files panel focuses it and the wheel scrolls it") {
  REQUIRE(g_dummy_env);
  const std::string dir = otter::test::fresh_temp_dir("otter_tree_scroll");
  std::filesystem::create_directories(dir);
  for (int i = 0; i < 200; ++i) {
    std::ofstream out(dir + "/f" + std::to_string(i) + ".txt");
    out << "x\n";
  }
  App app;
  app.set_file_tree_root(dir); // sidebar visible with 200 rows to scroll

  // click inside the sidebar, then wheel: 5 rows down at the panel's
  // one-row-per-notch scale
  otter::sdl::push_mouse_button(35.0f, 45.0f);
  otter::sdl::push_wheel(-5.0f);
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  REQUIRE(app.focus_manager().focus() != nullptr);
  CHECK(app.focus_manager().focus()->id() == "files");
  CHECK(app.file_tree_panel()->first_row() == 5);
}

TEST_CASE("clicking the editor hands focus back from the panel") {
  REQUIRE(g_dummy_env);
  const std::string dir = otter::test::fresh_temp_dir("otter_tree_focus2");
  std::filesystem::create_directories(dir);
  for (int i = 0; i < 50; ++i) {
    std::ofstream out(dir + "/g" + std::to_string(i) + ".txt");
    out << "x\n";
  }
  App app;
  app.set_file_tree_root(dir);

  otter::sdl::push_mouse_button(35.0f, 45.0f);   // sidebar: focus files
  otter::sdl::push_mouse_button(400.0f, 400.0f); // editor body: focus editor
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  REQUIRE(app.focus_manager().focus() != nullptr);
  CHECK(app.focus_manager().focus()->id() == "editor");
}

TEST_CASE("panel lifecycle: create, place, focus, destroy") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);

  CHECK(app.create_panel("notes", "placeholder"));
  CHECK_FALSE(app.create_panel("notes", "placeholder")); // id taken
  CHECK_FALSE(app.create_panel("second", "editor"));     // singleton
  CHECK_FALSE(app.create_panel("second", "nope"));       // unknown kind
  CHECK(app.create_panel("second", "placeholder"));
  REQUIRE(app.focus_manager().find("notes") != nullptr);
  CHECK(app.focus_manager().find("notes")->rect().empty()); // unplaced

  // place both placeholders in a column next to the editor
  auto &layout = app.panel_layout();
  layout = otter::ui::Layout_node::split(
      otter::ui::Split_direction::row,
      {otter::ui::Layout_node::leaf("editor", 2.0f),
       otter::ui::Layout_node::split(
           otter::ui::Split_direction::column,
           {otter::ui::Layout_node::leaf("notes", 1.0f),
            otter::ui::Layout_node::leaf("second", 1.0f)})});
  app.set_panel_layout(app.panel_layout()); // recompute rects

  REQUIRE(app.focus_manager().find("notes") != nullptr);
  CHECK_FALSE(app.focus_manager().find("notes")->rect().empty());
  CHECK_FALSE(app.focus_manager().find("second")->rect().empty());

  // focus notes and destroy second: focus moves on, the column collapses
  REQUIRE(app.focus_manager().set_focus("notes"));
  CHECK(app.destroy_panel("second"));
  CHECK(app.focus_manager().find("second") == nullptr);
  CHECK_FALSE(app.panel_layout().remove_leaf("second")); // already gone
  app.set_panel_layout(app.panel_layout());
  CHECK_FALSE(app.focus_manager().find("notes")->rect().empty());

  // script-created panels are destroyable, built-ins are not
  CHECK(app.destroy_panel("notes"));
  CHECK_FALSE(app.destroy_panel("notes"));
  CHECK_FALSE(app.destroy_panel("editor"));
  CHECK_FALSE(app.destroy_panel("files"));

  // the layout collapsed back to a single editor leaf
  auto root = app.panel_layout();
  CHECK(root.is_leaf());
  CHECK(root.panel_id() == "editor");
}

TEST_CASE("destroy parks the panel; the frame seam reaps the grave") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0); // the frame pump needs the window run() creates

  CHECK(app.pending_grave_count() == 0);
  CHECK(app.create_panel("notes", "placeholder"));
  CHECK(app.destroy_panel("notes"));
  // The registry drops the panel immediately (find() is the only lifecycle
  // observable), but the object parks: the destructor runs at the frame
  // seam, outside whatever was executing on the panel when it died.
  CHECK(app.focus_manager().find("notes") == nullptr);
  CHECK(app.pending_grave_count() == 1);
  // A same-id recreate does not collide with the parked grave: the live
  // registry is the only gate.
  CHECK(app.create_panel("notes", "placeholder"));
  CHECK(app.focus_manager().find("notes") != nullptr);
  CHECK(app.pending_grave_count() == 1);

  // pump_frame_for_test mirrors run()'s reap timing: the grave drains and
  // the recreated panel is untouched.
  app.pump_frame_for_test();
  CHECK(app.pending_grave_count() == 0);
  CHECK(app.focus_manager().find("notes") != nullptr);
}

TEST_CASE("a filetree.render handler can destroy its own panel mid-ask") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  Temp_tree tree("otter_ft_self_destroy");
  tree.file("one.txt", "one\n");
  app.set_file_tree_root(tree.root);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0); // the frame pump needs the window run() creates
  REQUIRE(app.create_panel("mytree", "filetree"));
  otter::ui::Panel *mine = app.focus_manager().find("mytree");
  REQUIRE(mine != nullptr);

  // Count-budget mode (script_test's Engine_fixture rationale).
  app.script()->memory_guard().set_count_budget_mode(true);
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    otter.slot.register("filetree.render", function()
      otter.panel.destroy("mytree")
      return "SLOT:name"
    end)
  )lua");

  Slot_draw_backend backend;
  const otter::ui::Rect rect{0.0f, 0.0f, 300.0f, 100.0f};
  const otter::ui::Chrome chrome;
  // The ask destroys the panel whose render pass is running; the pass must
  // complete on the parked object (destroying inside the callback was a
  // use-after-free before the graveyard).
  mine->render(backend, rect, chrome);
  CHECK(std::find(backend.texts.begin(), backend.texts.end(), "SLOT:name") !=
        backend.texts.end());
  CHECK(app.focus_manager().find("mytree") == nullptr);
  CHECK(std::find(app.created_panels().begin(), app.created_panels().end(),
                  std::string("mytree")) == app.created_panels().end());
  CHECK(app.pending_grave_count() == 1);

  // Same-id recreate works immediately (the live registry is the only
  // gate); the old grave still waits for the seam.
  CHECK(app.create_panel("mytree", "filetree"));
  REQUIRE(app.focus_manager().find("mytree") != nullptr);
  CHECK(app.pending_grave_count() == 1);
  // Unregister the slot first so nothing else runs it, then drain.
  view.safe_script(R"lua(otter.slot.unregister("filetree.render"))lua");
  app.pump_frame_for_test();
  CHECK(app.pending_grave_count() == 0);
}

TEST_CASE(
    "a placed panel's render slot can destroy it through the real draw loop") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  Temp_tree tree("otter_ft_self_destroy_draw");
  tree.file("one.txt", "one\n");
  app.set_file_tree_root(tree.root);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0); // the frame pump needs the window run() creates
  REQUIRE(app.create_panel("mytree", "filetree"));
  // The sibling painted AFTER mytree carries a long id (> 15-char SSO):
  // when the mid-render destroy rebuilds layout_.panels, the loop's tail
  // reads that id out of the rebuilt vector. Without the paint-order copy
  // ASan flags the read as heap-use-after-free (the pre-fix binary fails
  // this case; the regression pin lives in the id length, not the checks).
  REQUIRE(app.create_panel("sibling-after-the-destroy-tail", "placeholder"));
  app.set_panel_layout(otter::ui::Layout_node::split(
      otter::ui::Split_direction::row,
      {otter::ui::Layout_node::leaf("editor", 2.0f),
       otter::ui::Layout_node::split(
           otter::ui::Split_direction::column,
           {otter::ui::Layout_node::leaf("mytree", 1.0f),
            otter::ui::Layout_node::leaf("sibling-after-the-destroy-tail",
                                         1.0f)})}));
  // Count-budget mode (script_test's Engine_fixture rationale).
  app.script()->memory_guard().set_count_budget_mode(true);
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    otter.slot.register("filetree.render", function()
      otter.panel.destroy("mytree")
      return "SLOT:name"
    end)
  )lua");

  // The real draw() path: the loop paints editor, then mytree (its ask
  // destroys it mid-pass, rebuilding the live panel list under the loop),
  // then the sibling — the tail read that went through freed memory before
  // the paint-order copy.
  app.pump_frame_for_test();

  CHECK(app.focus_manager().find("mytree") == nullptr);
  CHECK(app.pending_grave_count() == 1); // draw itself never reaps
  CHECK(std::find(app.created_panels().begin(), app.created_panels().end(),
                  std::string("mytree")) == app.created_panels().end());
  // The tail panel survived the mid-loop rebuild — and the tree collapsed
  // past the dead leaf: row{ editor, sibling-after-the-destroy-tail }.
  CHECK(std::find(app.created_panels().begin(), app.created_panels().end(),
                  std::string("sibling-after-the-destroy-tail")) !=
        app.created_panels().end());
  const otter::ui::Layout_node &root = app.panel_layout();
  REQUIRE_FALSE(root.is_leaf());
  REQUIRE(root.children().size() == 2);
  CHECK(root.children()[0].panel_id() == "editor");
  CHECK(root.children()[1].panel_id() == "sibling-after-the-destroy-tail");

  // The parked object drains at the NEXT seam (the pump reaps before it
  // draws); this follow-up frame also proves the loop's tail and the next
  // frame stayed healthy.
  view.safe_script(R"lua(otter.slot.unregister("filetree.render"))lua");
  app.pump_frame_for_test();
  CHECK(app.pending_grave_count() == 0);
}

TEST_CASE("destroying a panel ends a live seam drag before the tree mutates") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0); // the frame pump needs the window run() creates
  REQUIRE(app.create_panel("notes", "placeholder"));
  REQUIRE(app.create_panel("second", "placeholder"));
  REQUIRE(app.create_panel("scratch", "placeholder"));

  // row{ editor(2), column{ row{ notes, second }, scratch } }: destroying
  // scratch collapses the column, and the collapse FREES the inner row node
  // (the children buffer of the collapsing node held it) — the node a live
  // seam drag's hit points into. A drag must end before the tree mutates
  // (the set_panel_layout contract, extended to destroy_panel).
  app.set_panel_layout(otter::ui::Layout_node::split(
      otter::ui::Split_direction::row,
      {otter::ui::Layout_node::leaf("editor", 2.0f),
       otter::ui::Layout_node::split(
           otter::ui::Split_direction::column,
           {otter::ui::Layout_node::split(
                otter::ui::Split_direction::row,
                {otter::ui::Layout_node::leaf("notes", 1.0f),
                 otter::ui::Layout_node::leaf("second", 1.0f)}),
            otter::ui::Layout_node::leaf("scratch", 1.0f)})}));
  app.pump_frame_for_test(); // geometry: real seam coordinates
  const auto rect_of = [&](const char *id) {
    for (const otter::ui::Panel_rect &entry : app.panel_rects())
      if (entry.id == id)
        return entry.rect;
    return otter::ui::Rect{};
  };

  const otter::ui::Rect notes0 = rect_of("notes");
  const otter::ui::Rect second0 = rect_of("second");
  REQUIRE_FALSE(notes0.empty());
  REQUIRE_FALSE(second0.empty());

  // Arm a seam drag on the notes|second seam and prove it is live first:
  // the motion must move the seam.
  const float seam_x = second0.x;
  const float seam_y = notes0.y + notes0.h * 0.5f;
  otter::sdl::push_mouse_button(seam_x, seam_y);
  app.pump_frame_for_test();
  otter::sdl::push_mouse_motion(seam_x + 40.0f, seam_y);
  app.pump_frame_for_test();
  CHECK(rect_of("notes").w > notes0.w + 10.0f); // the drag was live

  // Destroy the sibling that keeps the inner split alive. The drag ends
  // unconditionally here; the follow-up motion below must be a no-op for
  // the split (it would dereference the freed node without the guard).
  CHECK(app.destroy_panel("scratch"));
  CHECK(app.pending_grave_count() == 1);
  const otter::ui::Rect frozen = rect_of("notes");
  otter::sdl::push_mouse_motion(seam_x + 80.0f, seam_y);
  app.pump_frame_for_test(); // the motion and the reap share one seam
  CHECK(rect_of("notes").w == doctest::Approx(frozen.w).epsilon(0.001));
  CHECK(app.pending_grave_count() == 0);
}

TEST_CASE("a failing config rolls the panel layout, visibility, focus and "
          "panels back") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.script() != nullptr);

  const std::string cfg = otter::test::temp_path("otter_layout_rollback.lua");
  {
    std::ofstream out(cfg, std::ios::binary);
    out << R"lua(
assert(otter.panel.create("notes", "placeholder"))
assert(otter.layout.set{
  split = "row",
  children = {
    { panel = "files", kind = "filetree" },
    { panel = "editor", kind = "editor" },
    { panel = "notes", kind = "placeholder" },
  },
})
assert(otter.panel.show("files"))
assert(otter.panel.focus("notes"))
error("boom")
)lua";
  }
  const auto failed = app.load_config(cfg);
  REQUIRE_FALSE(failed.has_value()); // the fixture died at its LAST line
  CHECK(failed.error().detail.find("boom") != std::string::npos);

  // The default tree is back: row{ files, column{ editor, terminal, output } }.
  const otter::ui::Layout_node &root = app.panel_layout();
  CHECK_FALSE(root.is_leaf());
  REQUIRE(root.children().size() == 2);
  CHECK(root.children()[0].panel_id() == "files");
  REQUIRE(root.children()[1].children().size() == 3);
  CHECK(root.children()[1].children()[0].panel_id() == "editor");
  CHECK(root.children()[1].children()[1].panel_id() == "terminal");
  CHECK(root.children()[1].children()[2].panel_id() == "output");
  // The script panel is gone, the files panel is hidden again (the script
  // showed it) and the pre-config focus (the script focused notes) stands.
  CHECK(app.focus_manager().find("notes") == nullptr);
  REQUIRE(app.focus_manager().find("files") != nullptr);
  CHECK_FALSE(app.focus_manager().find("files")->visible());
  REQUIRE(app.focus_manager().focus() != nullptr);
  CHECK(app.focus_manager().focus()->id() == "editor");
}

TEST_CASE("a successful config keeps its layout, visibility and created "
          "panel") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.script() != nullptr);

  const std::string ok = otter::test::temp_path("otter_layout_ok.lua");
  {
    std::ofstream out(ok, std::ios::binary);
    out << R"lua(
assert(otter.panel.create("notes", "placeholder"))
assert(otter.layout.set{
  split = "row",
  children = {
    { panel = "files", kind = "filetree" },
    { panel = "editor", kind = "editor" },
    { panel = "notes", kind = "placeholder" },
  },
})
assert(otter.panel.show("files"))
)lua";
  }
  REQUIRE(app.load_config(ok));

  auto *notes = app.focus_manager().find("notes");
  REQUIRE(notes != nullptr);
  CHECK(notes->kind() == otter::ui::Widget_kind::placeholder);
  // the layout stuck: notes is a placed leaf and files is visible again
  CHECK_FALSE(notes->rect().empty());
  CHECK(app.focus_manager().find("files")->visible());
}

TEST_CASE("a failing config rolls layout and keymap binds together") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.script() != nullptr);

  const std::string cfg = otter::test::temp_path("otter_layout_keymap.lua");
  {
    std::ofstream out(cfg, std::ios::binary);
    out << R"lua(
assert(otter.layout.set{
  split = "row",
  children = {
    { panel = "editor", kind = "editor" },
  },
})
otter.keymap.bind("Z Z", "move_doc_end")
error("boom")
)lua";
  }
  const auto failed = app.load_config(cfg);
  REQUIRE_FALSE(failed.has_value()); // the fixture died at its LAST line
  CHECK(failed.error().detail.find("boom") != std::string::npos);

  // The default tree is back (the script tree had a single editor leaf).
  CHECK_FALSE(app.panel_layout().is_leaf());
  REQUIRE(app.panel_layout().children().size() == 2);
  CHECK(app.panel_layout().children()[0].panel_id() == "files");

  // The bind is gone from the base keymap (a script-side row: rollback
  // rebuilds the base layer from the snapshot rows).
  bool bound = false;
  for (const auto &[seq, id] : app.base_keymap().list_bindings())
    if (otter::key::format_seq(seq) == "Z Z")
      bound = true;
  CHECK_FALSE(bound);
}

TEST_CASE("rollback seam: script panels diff-recreate across a restore") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.script() != nullptr);

  // Round 1: the panel exists at snapshot time and dies after it — restore
  // recreates it from the created-list diff, with the right kind, and it
  // stays destroyable (back in the created list).
  REQUIRE(app.create_panel("notes", "placeholder"));
  otter::script::Snapshot before = otter::script::take_snapshot(*app.script());
  REQUIRE(app.destroy_panel("notes"));
  CHECK(app.focus_manager().find("notes") == nullptr);
  const std::string rollback =
      otter::script::restore_snapshot(*app.script(), before);
  CHECK(rollback.empty());
  auto *notes = app.focus_manager().find("notes");
  REQUIRE(notes != nullptr);
  CHECK(notes->kind() == otter::ui::Widget_kind::placeholder);
  CHECK(std::find(app.created_panels().begin(), app.created_panels().end(),
                  std::string("notes")) != app.created_panels().end());
  // and the claim is exercised: notes is destroyable again
  REQUIRE(app.destroy_panel("notes"));
  CHECK(app.focus_manager().find("notes") == nullptr);

  // Round 2: the panel is created AFTER the snapshot — restore destroys it
  // (absent from the snapshot) and puts the tree back.
  before = otter::script::take_snapshot(*app.script());
  REQUIRE(app.create_panel("scratch", "placeholder"));
  CHECK(app.focus_manager().find("scratch") != nullptr);
  CHECK(otter::script::restore_snapshot(*app.script(), before).empty());
  CHECK(app.focus_manager().find("scratch") == nullptr);
  CHECK(std::find(app.created_panels().begin(), app.created_panels().end(),
                  std::string("scratch")) == app.created_panels().end());
  // The three destroys parked all three outgoing panels (notes twice by
  // direct call, scratch via the sweep); nothing in this test pumps a
  // frame, so the pile still stands here — parked objects release at a
  // frame seam or with ~App.
  CHECK(app.pending_grave_count() == 3);
}

TEST_CASE("rollback restores the snapshot's kind when a script re-creates "
          "an id as another kind") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.script() != nullptr);

  // The snapshot holds notes as a PLACEHOLDER, PLACED in the tree: the
  // kind diff keys on (id, kind) so the snapshot's kind wins, and the
  // re-assert matters — the kind-diff destroy drops the leaf from the
  // just-installed tree, and only the re-assert lays it out again. An
  // id-only diff would skip the recreate and keep the script's new kind.
  REQUIRE(app.create_panel("notes", "placeholder"));
  app.set_panel_layout(
      otter::ui::Layout_node::split(otter::ui::Split_direction::row,
                                    {otter::ui::Layout_node::leaf("files"),
                                     otter::ui::Layout_node::leaf("editor"),
                                     otter::ui::Layout_node::leaf("notes")}));
  otter::script::Snapshot before = otter::script::take_snapshot(*app.script());
  REQUIRE(app.destroy_panel("notes"));
  REQUIRE(app.create_panel("notes", "filetree"));
  auto *notes = app.focus_manager().find("notes");
  REQUIRE(notes != nullptr);
  CHECK(notes->kind() == otter::ui::Widget_kind::filetree);

  CHECK(otter::script::restore_snapshot(*app.script(), before).empty());
  notes = app.focus_manager().find("notes");
  REQUIRE(notes != nullptr);
  CHECK(notes->kind() == otter::ui::Widget_kind::placeholder);
  // The re-assert laid the snapshot tree back out: notes is placed again.
  CHECK_FALSE(notes->rect().empty());
}

TEST_CASE("reload sweeps the layout back to the baseline, then config "
          "files re-apply") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.script() != nullptr);

  // Phase A: a config loaded OUTSIDE the loader's scan (load_config on a
  // temp file) survives only until the next reload. The baseline restore
  // resets the tree, the script panels, visibility and focus to the C++
  // defaults, and nothing re-applies the temp file.
  const std::string cfg = otter::test::temp_path("otter_reload_sweep.lua");
  {
    std::ofstream out(cfg, std::ios::binary);
    out << R"lua(
assert(otter.panel.create("notes", "placeholder"))
assert(otter.layout.set{
  split = "row",
  children = {
    { panel = "files", kind = "filetree" },
    { panel = "editor", kind = "editor" },
    { panel = "notes", kind = "placeholder" },
  },
})
assert(otter.panel.hide("files"))
assert(otter.panel.focus("notes"))
)lua";
  }
  REQUIRE(app.load_config(cfg));
  REQUIRE(app.focus_manager().find("notes") != nullptr);
  REQUIRE(app.focus_manager().focus() != nullptr);
  CHECK(app.focus_manager().focus()->id() == "notes");

  app.script()->reload();

  CHECK(app.focus_manager().find("notes") == nullptr);
  CHECK(app.created_panels().empty());
  // The default tree is back: row{ files, column{ editor, terminal, output } }.
  const otter::ui::Layout_node &root = app.panel_layout();
  CHECK_FALSE(root.is_leaf());
  REQUIRE(root.children().size() == 2);
  CHECK(root.children()[0].panel_id() == "files");
  REQUIRE(root.children()[1].children().size() == 3);
  CHECK(root.children()[1].children()[0].panel_id() == "editor");
  CHECK(root.children()[1].children()[1].panel_id() == "terminal");
  CHECK(root.children()[1].children()[2].panel_id() == "output");
  // The baseline's visibility and focus stand (the config's hide/focus do
  // not survive a reload, and the test's pre-config hide_files_panel call
  // does not either — the baseline predates it).
  REQUIRE(app.focus_manager().find("files") != nullptr);
  CHECK(app.focus_manager().find("files")->visible());
  REQUIRE(app.focus_manager().focus() != nullptr);
  CHECK(app.focus_manager().focus()->id() == "editor");

  // Phase B: a config the loader discovers (a pinned OTTER_CONFIG_DIR with
  // an init.lua) re-applies on the reload's load_all: the panel returns
  // with its layout and visibility. The guards restore the headless env in
  // the dtor — even when reload() throws (or a failed REQUIRE unwinds) —
  // so the overrides, and OTTER_NO_CONFIG's absence, cannot leak into the
  // suite.
  const std::string dir = otter::test::fresh_temp_dir("otter_reload_cfg_dir");
  // fresh_temp_dir only CLEARS the path; the ofstream below cannot create
  // the directory, and a missing init.lua is a quiet skip (load_file's
  // contract), so the config dir is created here.
  std::filesystem::create_directory(dir);
  {
    std::ofstream out(std::filesystem::path(dir) / "init.lua",
                      std::ios::binary);
    out << R"lua(
-- @permissions: ui_control
assert(otter.panel.create("notes", "placeholder"))
assert(otter.layout.set{
  split = "row",
  children = {
    { panel = "files", kind = "filetree" },
    { panel = "editor", kind = "editor" },
    { panel = "notes", kind = "placeholder" },
  },
})
assert(otter.panel.hide("files"))
)lua";
  }
  {
    const Scoped_env_var no_config_off("OTTER_NO_CONFIG", nullptr);
    const Scoped_env_var config_dir("OTTER_CONFIG_DIR", dir.c_str());
    app.script()->reload();
  }
  // The guards have restored the headless env; the asserts below run with
  // the suite's escapes back in force.

  auto *reapplied = app.focus_manager().find("notes");
  REQUIRE(reapplied != nullptr);
  CHECK(reapplied->kind() == otter::ui::Widget_kind::placeholder);
  CHECK_FALSE(reapplied->rect().empty()); // the layout.set re-applied too
  CHECK(app.created_panels().size() == 1);
  REQUIRE(app.focus_manager().find("files") != nullptr);
  CHECK_FALSE(app.focus_manager().find("files")->visible());

  // Phase C: precedence pin (loader.cpp user_config_path): OTTER_CONFIG
  // names an explicit init.lua file and WINS over OTTER_CONFIG_DIR's —
  // with both set to different valid configs, only the OTTER_CONFIG file
  // applies (the dir's init.lua must not also load).
  const std::string cfg_c = otter::test::temp_path("otter_reload_cfg_c.lua");
  {
    std::ofstream out(cfg_c, std::ios::binary);
    out << R"lua(
-- @permissions: ui_control
assert(otter.panel.create("cfg_c", "placeholder"))
)lua";
  }
  const std::string dir_c =
      otter::test::fresh_temp_dir("otter_reload_cfg_dir_c");
  REQUIRE(std::filesystem::create_directory(dir_c));
  {
    std::ofstream out(std::filesystem::path(dir_c) / "init.lua",
                      std::ios::binary);
    REQUIRE(static_cast<bool>(out));
    out << R"lua(
-- @permissions: ui_control
assert(otter.panel.create("cfg_dir_c", "placeholder"))
)lua";
  }
  {
    const Scoped_env_var no_config_off("OTTER_NO_CONFIG", nullptr);
    const Scoped_env_var config("OTTER_CONFIG", cfg_c.c_str());
    const Scoped_env_var config_dir("OTTER_CONFIG_DIR", dir_c.c_str());
    app.script()->reload();
  }
  // Guards have restored the headless env. Only cfg_c ran: its panel is
  // back, the dir's marker is nowhere.
  auto *from_config = app.focus_manager().find("cfg_c");
  REQUIRE(from_config != nullptr);
  CHECK(from_config->kind() == otter::ui::Widget_kind::placeholder);
  CHECK(app.focus_manager().find("cfg_dir_c") == nullptr);
  CHECK(app.created_panels().size() == 1);
}

TEST_CASE("search highlights cover every match") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_hl_ranges.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo bar foo\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('/');
  otter::sdl::push_text_input("foo");
  otter::sdl::push_key(Key::enter);
  push_quit_cmd();
  REQUIRE(app.run() == 0);

  const auto &ranges = app.editor_panel().search_highlights();
  REQUIRE(ranges.size() == 2);
  CHECK(ranges[0].first == 0);
  CHECK(ranges[0].second == 3);
  CHECK(ranges[1].first == 8);
  CHECK(ranges[1].second == 11);
}

TEST_CASE("search highlights cover every match and clear with the search") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_hl_solid.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo bar foo\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('/');
  otter::sdl::push_text_input("foo");
  otter::sdl::push_key(Key::enter);
  push_alt_x();
  otter::sdl::push_text_input("search_clear");
  otter::sdl::push_key(Key::enter);
  otter::sdl::push_raw_key('n'); // no active search any more
  push_quit_cmd();
  REQUIRE(app.run() == 0);

  const auto &ranges = app.editor_panel().search_highlights();
  CHECK(ranges.empty());
}

TEST_CASE("destructive base chords die in normal and visual modes") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_chord_leak.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  // normal: the cut/copy chords must not act
  otter::sdl::push_ctrl_key('k');
  otter::sdl::push_ctrl_key('w');
  push_copy();
  // visual: ctrl-d must not delete the selection's neighbour
  otter::sdl::push_raw_key('v');
  otter::sdl::push_raw_key('l');
  otter::sdl::push_raw_key('l');
  otter::sdl::push_raw_key('l');
  otter::sdl::push_ctrl_key('d');
  otter::sdl::push_key(Key::escape);
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  CHECK(text_of(app.document()) == "foo\n");
}

TEST_CASE("normal dd cuts the line") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_dd_plain.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "abcdef\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('d');
  otter::sdl::push_raw_key('d');
  push_save();
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  CHECK(text_of(app.document()) == "");
}

TEST_CASE("mouse selection enters visual; a bare click lands back in normal") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_mouse_visual.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "abcdef\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  // Bare click (press + release, no drag): visual on press, but the empty
  // selection collapses back to normal on release. The click lands on the
  // text's first row ((35,45) is the mapping other mouse tests rely on);
  // a click past EOF would mark the phantom last line and dd there no-ops.
  otter::sdl::push_mouse_button(35.0f, 45.0f);
  otter::sdl::push_mouse_button(35.0f, 45.0f, 1, false);
  otter::sdl::push_raw_key('d'); // normal: pending dd — visual: cut
  otter::sdl::push_raw_key('d');
  push_save();
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  CHECK(app.states().active_name() == "normal");
  CHECK(text_of(app.document()) == ""); // dd cut the whole line
}

TEST_CASE("mouse drag selects and stays in visual until it acts") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_mouse_drag.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "abcdefgh\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_mouse_button(35.0f, 45.0f);
  otter::sdl::push_mouse_motion(2000.0f, 45.0f); // drag to the line end
  otter::sdl::push_mouse_button(2000.0f, 45.0f, 1, false);
  otter::sdl::push_raw_key('d'); // still visual: cuts the dragged selection
  push_save();
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  CHECK(app.states().active_name() == "normal");
  CHECK(text_of(app.document()).find("abcdefgh") == std::string::npos);
}

TEST_CASE("regex replace_all expands capture backreferences") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_regex_caps.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "a=1 b=22\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  push_alt_x();
  otter::sdl::push_text_input("search_regex"); // enable PCRE2 mode
  otter::sdl::push_key(Key::enter);
  otter::sdl::push_raw_key('/');
  otter::sdl::push_text_input(R"((\w)=(\d+))");
  otter::sdl::push_key(Key::enter);
  push_alt_x();
  otter::sdl::push_text_input("replace_all");
  otter::sdl::push_key(Key::enter);
  otter::sdl::push_text_input(R"(\2:\1)");
  otter::sdl::push_key(Key::enter);
  push_save();
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  CHECK(text_of(app.document()) == "1:a 22:b\n");
}

TEST_CASE("literal replace keeps backreferences as text") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_literal_caps.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo bar\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('/');
  otter::sdl::push_text_input("foo");
  otter::sdl::push_key(Key::enter);
  push_alt_x();
  otter::sdl::push_text_input("replace_all");
  otter::sdl::push_key(Key::enter);
  otter::sdl::push_text_input("\\1x");
  otter::sdl::push_key(Key::enter);
  push_save();
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  CHECK(text_of(app.document()) == "\\1x bar\n");
}

TEST_CASE("replace-one expands captures and advances") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_replace_one_caps.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "a=1 b=22\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  push_alt_x();
  otter::sdl::push_text_input("search_regex");
  otter::sdl::push_key(Key::enter);
  otter::sdl::push_raw_key('/');
  otter::sdl::push_text_input("(\\w)=(\\d+)");
  otter::sdl::push_key(Key::enter);
  push_alt_x();
  otter::sdl::push_text_input("replace");
  otter::sdl::push_key(Key::enter);
  otter::sdl::push_text_input("(\\1)");
  otter::sdl::push_key(Key::enter);
  push_save();
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  // Only the current match was rewritten (\1 -> group 1); the second match
  // stays for n / g r to continue over.
  CHECK(text_of(app.document()) == "(a) b=22\n");
}

TEST_CASE("modal g chords drive the match vocabulary") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_g_chords.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo bar foo\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('/');
  otter::sdl::push_text_input("foo");
  otter::sdl::push_key(Key::enter);
  otter::sdl::push_raw_key('g');
  otter::sdl::push_raw_key('s');     // select every match
  otter::sdl::push_key(Key::escape); // collapse back to one caret
  // replace_all has no chord since gR became the contextual replace_smart;
  // the command stays reachable through M-x.
  push_alt_x();
  otter::sdl::push_text_input("replace_all");
  otter::sdl::push_key(Key::enter);
  otter::sdl::push_text_input("baz");
  otter::sdl::push_key(Key::enter);
  otter::sdl::push_raw_key('g');
  otter::sdl::push_raw_key('c'); // clear the active search
  push_save();
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  CHECK(text_of(app.document()) == "baz bar baz\n");
  CHECK(app.search_matches().empty()); // g c dropped the query
}

TEST_CASE("modal g R replaces the current match and advances") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_g_r.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "foo bar foo\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('/');
  otter::sdl::push_text_input("foo");
  otter::sdl::push_key(Key::enter);
  otter::sdl::push_raw_key('g');
  otter::sdl::push_raw_key('r', true); // gR = replace_smart: no LSP server
                                       // here -> the
                                 // search replace flow (the old g r)
  otter::sdl::push_text_input("qux");
  otter::sdl::push_key(Key::enter);
  push_save();
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  // Only the first match was rewritten; the second is where n / g r
  // continue from.
  CHECK(text_of(app.document()) == "qux bar foo\n");
}

TEST_CASE("app: gg then j lands on line 1 on a streamed document") {
  if (std::getenv("OTTER_BIG_TEST") == nullptr)
    return; // opt-in: builds a >1 GiB file
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_app_g.txt");
  {
    std::ofstream out(path, std::ios::binary);
    const std::string line(64, 'a');
    for (std::size_t i = 0; i < (1100u << 20) / 65; ++i)
      out << line << '\n';
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));
  otter::sdl::push_raw_key('g'); // pending
  otter::sdl::push_raw_key('g'); // move_doc_start
  otter::sdl::push_raw_key('j'); // one line down
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  fprintf(stderr, "[app-g] line=%zu view_top=%zu lines=%zu\n",
          app.editor().cursor().line(app.document()),
          app.viewport().first_line(), app.document().line_count());
  CHECK(app.editor().cursor().line(app.document()) == 1);
}

TEST_CASE("app: cut, paste, then gg and j on a streamed document") {
  if (std::getenv("OTTER_BIG_TEST") == nullptr)
    return; // opt-in: builds a >1 GiB file
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_app_cutpaste.txt");
  {
    std::ofstream out(path, std::ios::binary);
    const std::string line(64, 'a');
    for (std::size_t i = 0; i < (1100u << 20) / 65; ++i)
      out << line << '\n';
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));
  otter::sdl::push_raw_key('v');                 // visual
  otter::sdl::push_raw_key('g', /*shift=*/true); // extend to doc end
  otter::sdl::push_raw_key('d');                 // cut
  otter::sdl::push_raw_key('p');                 // paste back (progressive)
  otter::sdl::push_raw_key('g');                 // pending
  otter::sdl::push_raw_key('g');                 // move_doc_start
  otter::sdl::push_raw_key('j');                 // one line down
  push_save();
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  fprintf(stderr, "[app-cp] line=%zu view_top=%zu len=%zu\\n",
          app.editor().cursor().line(app.document()),
          app.viewport().first_line(), app.document().byte_length());
  CHECK(app.editor().cursor().line(app.document()) == 1);
  CHECK(app.viewport().first_line() <= 1);
}

TEST_CASE("app: the user's giant file survives cut/paste/gg/j/G") {
  const char *file = std::getenv("OTTER_BIG_FILE");
  if (file == nullptr)
    return; // opt-in: point at a real >1 GiB file
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(file));
  REQUIRE(app.load_plugin(plugin_path()));
  otter::sdl::push_raw_key('v');
  otter::sdl::push_raw_key('g', /*shift=*/true);
  otter::sdl::push_raw_key('d');
  otter::sdl::push_raw_key('p');
  otter::sdl::push_raw_key('g');
  otter::sdl::push_raw_key('g');
  otter::sdl::push_raw_key('j');
  otter::sdl::push_raw_key('g');
  otter::sdl::push_raw_key('g');
  otter::sdl::push_raw_key('g', /*shift=*/true); // G after the paste
  push_undo();                                   // undo the paste (progressive)
  push_undo();                                   // undo the cut (progressive)
  // motions DURING the replays (the reported freeze: G mid-undo)
  otter::sdl::push_raw_key('g');
  otter::sdl::push_raw_key('g');
  otter::sdl::push_raw_key('g', /*shift=*/true);
  otter::sdl::push_raw_key('j');
  otter::sdl::push_raw_key('j');
  // default: keep the user's file untouched; OTTER_BIG_SAVE saves the
  // result back (for the byte-exact end-to-end data check)
  if (std::getenv("OTTER_BIG_SAVE") != nullptr)
    push_save();
  else
    push_forget();
  REQUIRE(app.run() == 0);
  fprintf(stderr, "[user-file] line=%zu view_top=%zu len=%zu\n",
          app.editor().cursor().line(app.document()),
          app.viewport().first_line(), app.document().byte_length());
  CHECK(app.document().line_index_consistent());
  // Zero-copy round trip: after cut + paste + undo + undo the restored
  // bytes must be MAPPED leaves over the payload store, not heap copies
  // (the 8 GiB RSS/session that started this).
  const otter::document::Rope::Stats stats = app.document().rope_stats();
  fprintf(stderr,
          "[user-file] heap=%.1fMiB mapped=%.1fMiB leaves(mapped=%zu heap=%zu) "
          "nodes=%zu depth=%zu max_leaf=%.1fKiB\n",
          stats.heap_bytes / 1048576.0, stats.mapped_bytes / 1048576.0,
          stats.mapped_leaves, stats.heap_leaves, stats.nodes, stats.max_depth,
          stats.max_leaf_bytes / 1024.0);
  CHECK(stats.heap_bytes <= (4u << 20)); // no materialized document
  CHECK(stats.mapped_leaves > 0);
  // full consistency: after cut + paste + undo + undo the bytes must equal
  // the file's content (windowed compare over the whole document)
  {
    std::ifstream check(file, std::ios::binary);
    REQUIRE(check.good());
    const std::size_t len = app.document().byte_length();
    bool identical = len == std::filesystem::file_size(file);
    for (std::size_t off = 0; off < len && identical;) {
      const std::size_t take = std::min<std::size_t>(1 << 20, len - off);
      std::string want(take, '\0');
      check.seekg(static_cast<std::streamoff>(off));
      check.read(want.data(), static_cast<std::streamsize>(take));
      identical = app.document().text_in_range(off, off + take) == want;
      off += take;
    }
    fprintf(stderr, "[user-file] undo round-trip identical=%d\n",
            static_cast<int>(identical));
    CHECK(identical);
  }
  // the final G lands at the tail when the scan finished, or at the last
  // confirmed line otherwise — never after a synchronous full scan
  CHECK(app.editor().cursor().line(app.document()) <=
        app.document().known_line_count());
}

TEST_CASE("app: G on the user's file after gg (scan warmth)") {
  const char *file = std::getenv("OTTER_BIG_FILE");
  if (file == nullptr)
    return; // opt-in
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(file));
  REQUIRE(app.load_plugin(plugin_path()));
  const auto t0 = std::chrono::steady_clock::now();
  otter::sdl::push_raw_key('g');
  otter::sdl::push_raw_key('g');
  otter::sdl::push_raw_key('g', /*shift=*/true); // G -> doc end
  push_forget();
  REQUIRE(app.run() == 0);
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - t0)
                      .count();
  fprintf(stderr,
          "[G-app] total %lld ms, cursor line=%zu, known_lines=%zu "
          "complete=%d\n",
          (long long)ms, app.editor().cursor().line(app.document()),
          app.document().known_line_count(),
          (int)app.document().line_index_complete());
  CHECK(app.editor().cursor().line(app.document()) > 0);
}

// -- per-Tab syntax park/resume ----------------------------------------------

namespace {

// The headless app suites ship no runtime/queries tree (only test_syntax
// does), so these cases plant a one-capture query and point the engine's
// OTTER_RUNTIME_DIR search root at it: highlight_spans then answers through
// the real query-loading path end to end.
void plant_c_query() {
  const std::string root = otter::test::fresh_temp_dir("otter_park_runtime");
  std::filesystem::create_directories(root + "/runtime/queries/c");
  {
    std::ofstream out(root + "/runtime/queries/c/highlights.scm");
    out << "(identifier) @keyword\n";
  }
  otter::test::set_env_var("OTTER_RUNTIME_DIR", root.c_str());
}

// Element-wise compare of OWNED span snapshots (Span.scope is a view into
// query-owned memory that a later cold open frees, so comparisons snapshot
// the scopes as strings before any switch churns the engine).
struct Owned_span {
  std::size_t start_byte = 0;
  std::size_t end_byte = 0;
  std::string scope;
};

std::vector<Owned_span>
snapshot_spans(const std::vector<otter::syntax::Span> &spans) {
  std::vector<Owned_span> out;
  out.reserve(spans.size());
  for (const auto &sp : spans)
    out.push_back(
        Owned_span{sp.start_byte, sp.end_byte, std::string(sp.scope)});
  return out;
}

bool spans_equal(const std::vector<Owned_span> &a,
                 const std::vector<Owned_span> &b) {
  if (a.size() != b.size())
    return false;
  for (std::size_t i = 0; i < a.size(); ++i)
    if (a[i].start_byte != b[i].start_byte || a[i].end_byte != b[i].end_byte ||
        a[i].scope != b[i].scope)
      return false;
  return true;
}

} // namespace

TEST_CASE("tab switches park and resume the syntax parse") {
  REQUIRE(g_dummy_env);
  plant_c_query();
  const std::string path_a = otter::test::write_file(
      "otter_park_a.c", "int first(int argc) {\n"
                        "  const char *msg = \"hello\";\n"
                        "  return argc;\n"
                        "}\n");
  const std::string path_b =
      otter::test::write_file("otter_park_b.c", "int second(int argv) {\n"
                                                "  int local = argv;\n"
                                                "  return local;\n"
                                                "}\n");

  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path_a));
  // Snapshots at capture time: Span.scope points into the query of THAT
  // open, which a later switch/cold-open frees.
  const auto spans_a =
      snapshot_spans(app.syntax_spans(0, app.document().byte_length()));
  REQUIRE(!spans_a.empty());
  const std::uint64_t parses_a = app.syntax_parse_count();
  REQUIRE(parses_a == 1); // the fresh app parsed exactly once (A's open)

  REQUIRE(app.load_file(path_b)); // a new tab; B cold-opens, A parks beside it
  CHECK(app.tab_count() == 2);
  CHECK(app.syntax_parse_count() == parses_a + 1);

  const auto spans_b =
      snapshot_spans(app.syntax_spans(0, app.document().byte_length()));
  REQUIRE(!spans_b.empty());

  // First switch back: opening B parked A, so this leg RESUMES A's parse —
  // zero parses, identical spans (the park-on-open flow).
  REQUIRE(app.switch_tab(0));
  CHECK(app.syntax_parse_count() == parses_a + 1);
  const auto spans_a2 =
      snapshot_spans(app.syntax_spans(0, app.document().byte_length()));
  CHECK(spans_equal(spans_a2, spans_a));

  // Steady state: every switch parks the outgoing parse and resumes the
  // incoming one — no parse ever again; only A's and B's opens exist.
  REQUIRE(app.switch_tab(1));
  CHECK(app.syntax_parse_count() == parses_a + 1);
  const auto spans_b2 =
      snapshot_spans(app.syntax_spans(0, app.document().byte_length()));
  CHECK(spans_equal(spans_b2, spans_b));
  REQUIRE(app.switch_tab(0));
  CHECK(app.syntax_parse_count() == parses_a + 1);
  const auto spans_a3 =
      snapshot_spans(app.syntax_spans(0, app.document().byte_length()));
  CHECK(spans_equal(spans_a3, spans_a));
}

TEST_CASE("an edit landing on a parked tab cold-reparses exactly once") {
  REQUIRE(g_dummy_env);
  plant_c_query();
  // Deviation from the plan's driver: a cut's mutation lands in the cut
  // frame and the watcher adopt resolves after the switch-in resume, so no
  // production path edits a parked buffer between park and resume. The test
  // drives the same change-listener path a background completion uses via
  // the mutable tab seam.
  const std::string path_a = otter::test::write_file(
      "otter_park_edit_a.c", "int first(int argc) {\n"
                             "  const char *msg = \"hello\";\n"
                             "  return argc;\n"
                             "}\n");
  const std::string path_b =
      otter::test::write_file("otter_park_edit_b.c", "int second(int argv) {\n"
                                                     "  int local = argv;\n"
                                                     "  return local;\n"
                                                     "}\n");

  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path_a));
  REQUIRE(app.load_file(path_b)); // B active
  REQUIRE(app.switch_tab(0));     // A active (cold: A was closed unparked)
  REQUIRE(app.switch_tab(1));     // B active again; A's parse is parked now
  const std::uint64_t parses_parked = app.syntax_parse_count();

  // A background edit lands on the PARKED tab: the revision bumps while the
  // entry holds the pre-edit tree, so resume must drop it.
  app.tab_document_mutable(0).insert(0, "/* parked edit */\n");

  REQUIRE(app.switch_tab(0)); // resume misses -> exactly one cold re-parse
  CHECK(app.syntax_parse_count() == parses_parked + 1);
  const auto spans = app.syntax_spans(0, app.document().byte_length());
  CHECK(!spans.empty());
}

// -- macros ------------------------------------------------------------------

TEST_CASE("macro book records, names and drops the stop key") {
  otter::app::Macro_book book;
  CHECK_FALSE(book.recording());
  book.start("");
  CHECK(book.recording());
  CHECK(book.recording_name() == "default");
  book.record_key(otter::key::Key{'A', otter::key::mod_shift});
  book.record_text("XY");
  book.record_key(otter::key::Key{otter::key::kEsc, otter::key::mod_none});
  book.record_key(otter::key::Key{'q', otter::key::mod_none}); // stop marker
  book.stop();
  CHECK_FALSE(book.recording());
  const auto *events = book.find("default");
  REQUIRE(events != nullptr);
  REQUIRE(events->size() == 3);
  CHECK((*events)[0].kind == otter::app::Macro_event::Kind::key);
  CHECK((*events)[0].key.code == 'A');
  CHECK((*events)[1].kind == otter::app::Macro_event::Kind::text);
  CHECK((*events)[1].text == "XY");
  CHECK((*events)[2].key.code == otter::key::kEsc);
  CHECK(book.last() == "default");
  CHECK(book.names() == std::vector<std::string>{"default"});
  book.clear();
  CHECK(book.names().empty());
  CHECK(book.last().empty());
}

TEST_CASE("modal plugin: q records, @ replays through the normal dispatch") {
  REQUIRE(g_dummy_env);
  const std::string path = otter::test::temp_path("otter_macro_test.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "one\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.load_plugin(plugin_path()));

  otter::sdl::push_raw_key('q');                 // start recording
  otter::sdl::push_raw_key('a', /*shift=*/true); // append -> insert mode
  otter::sdl::push_text_input("XY");
  otter::sdl::push_raw_key(0x1B); // Esc -> normal
  otter::sdl::push_raw_key('q');  // stop recording
  otter::sdl::push_raw_key('@');  // replay
  push_save();
  push_quit_cmd();
  REQUIRE(app.run() == 0);

  CHECK(text_of(app.document()) == "oneXYXY\n");
  CHECK_FALSE(app.macro_recording());
}

// The band panels (browser/fuzzy/fontsel) draw min(content, 12, budget)
// rows; the budget is the one-third rule: a band never grows past a third
// of the space above the status bar, so a half-screen tile gets a list of
// ~a third, not "the panel took the window". The headless window's space
// above the bar is 686px (status_top 696, see the menu-clamp case).
TEST_CASE("the picker bands budget at most a third of the editor area") {
  REQUIRE(g_dummy_env);
  App app;
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  const float h = app.line_height();
  REQUIRE(h > 0.0f);
  const float available = 686.0f;
  const std::size_t budget = app.panel_row_budget(h, 1);
  const std::size_t capacity = app.panel_row_capacity(h, 1);
  CHECK(budget <= capacity);
  const float third_rows = available / 3.0f / h - 1.0f;
  REQUIRE(third_rows >= 1.0f);
  CHECK(budget == static_cast<std::size_t>(third_rows));
  // Whatever the content caps allow, the produced band stays under half.
  CHECK(static_cast<float>(budget + 1) * h + 10.0f < available * 0.5f);
}

// The startup dashboard: every launch lands on it instead of auto-restoring
// the workspace's session (user ruling). headless_app_env sets
// OTTER_NO_SESSION + OTTER_NO_DASHBOARD for the whole suite, so these cases
// unset both for themselves — through an RAII guard, because a failed
// REQUIRE aborts the case and would leak the pins into every later case.
TEST_CASE("a fresh launch lands on the dashboard") {
  REQUIRE(g_dummy_env);
  struct Env_restore {
    ~Env_restore() {
      otter::test::set_env_var("OTTER_NO_SESSION", "1");
      otter::test::set_env_var("OTTER_NO_DASHBOARD", "1");
    }
  } env_restore;
  otter::test::unset_env_var("OTTER_NO_SESSION");
  otter::test::unset_env_var("OTTER_NO_DASHBOARD");
  App app;
  app.enter_dashboard(false);
  CHECK(app.dashboard_active());
  // The dashboard owns the window: the root IS the dashboard leaf.
  CHECK(app.panel_layout().is_leaf());
  CHECK(app.panel_layout().panel_id() == "dashboard");
  CHECK(app.focus_manager().focus()->id() == "dashboard");
}

TEST_CASE("dashboard escape hatches keep the default startup") {
  REQUIRE(g_dummy_env);
  struct Env_restore {
    ~Env_restore() {
      otter::test::set_env_var("OTTER_NO_SESSION", "1");
      otter::test::set_env_var("OTTER_NO_DASHBOARD", "1");
    }
  } env_restore;
  otter::test::unset_env_var("OTTER_NO_SESSION");
  {
    // OTTER_NO_DASHBOARD=1 rides in from the suite env: the default
    // startup stays byte-identical (layout, no dashboard flag).
    App app;
    app.enter_dashboard(false);
    CHECK_FALSE(app.dashboard_active());
    REQUIRE(app.panel_layout().children().size() == 2);
    CHECK(app.panel_layout().children()[0].panel_id() == "files");
  }
  otter::test::unset_env_var("OTTER_NO_DASHBOARD");
  {
    App app;
    app.enter_dashboard(true); // a startup file: straight to the editor
    CHECK_FALSE(app.dashboard_active());
    CHECK(app.panel_layout().children().size() == 2);
  }
}

TEST_CASE("the dashboard view: rows, selection and command dispatch") {
  REQUIRE(g_dummy_env);
  struct Env_restore {
    ~Env_restore() {
      otter::test::set_env_var("OTTER_NO_SESSION", "1");
      otter::test::set_env_var("OTTER_NO_DASHBOARD", "1");
    }
  } env_restore;
  otter::test::unset_env_var("OTTER_NO_SESSION");
  otter::test::unset_env_var("OTTER_NO_DASHBOARD");
  App app;
  app.enter_dashboard(false);
  REQUIRE(app.dashboard_active());
  auto *panel = app.focus_manager().find("dashboard");
  REQUIRE(panel != nullptr);
  auto *view = panel->content_as<otter::ui::Dashboard_view>();
  REQUIRE(view != nullptr);
  // Synthetic rows: headers never take the selection; movement skips them.
  view->set_rows({
      {"Workspaces", "", -1, ""},
      {"ws-a", "2 tabs", 0, "/x/a.json"},
      {"Recent", "", -1, ""},
      {"notes.txt", "", 1, "/x/notes.txt"},
      {"Open user config (init.lua)", "", 2, ""},
  });
  CHECK(view->selected() == 1);
  otter::test::run_command(app, "dashboard_next");
  CHECK(view->selected() == 3);
  otter::test::run_command(app, "dashboard_next");
  CHECK(view->selected() == 4);
  otter::test::run_command(app, "dashboard_prev");
  CHECK(view->selected() == 3);
  // A rebuild (set_rows) parks past the first header again.
  view->set_rows(view->rows());
  CHECK(view->selected() == 1);
}

TEST_CASE("dashboard rows leave for the editor with their action") {
  REQUIRE(g_dummy_env);
  struct Env_restore {
    ~Env_restore() {
      otter::test::set_env_var("OTTER_NO_SESSION", "1");
      otter::test::set_env_var("OTTER_NO_DASHBOARD", "1");
    }
  } env_restore;
  otter::test::unset_env_var("OTTER_NO_SESSION");
  otter::test::unset_env_var("OTTER_NO_DASHBOARD");
  App app;
  app.enter_dashboard(false);
  REQUIRE(app.dashboard_active());
  auto *panel = app.focus_manager().find("dashboard");
  REQUIRE(panel != nullptr);
  auto *view = panel->content_as<otter::ui::Dashboard_view>();
  REQUIRE(view != nullptr);
  // The config row: exit to the default startup, editor focused.
  view->set_rows({{"Open user config (init.lua)", "", 2, ""}});
  view->list_activate();
  CHECK_FALSE(app.dashboard_active());
  REQUIRE(app.panel_layout().children().size() == 2);
  CHECK(app.panel_layout().children()[0].panel_id() == "files");
  CHECK(app.focus_manager().focus()->id() == "editor");
}

TEST_CASE("the open-folder row hands over to the directory picker") {
  REQUIRE(g_dummy_env);
  struct Env_restore {
    ~Env_restore() {
      otter::test::set_env_var("OTTER_NO_SESSION", "1");
      otter::test::set_env_var("OTTER_NO_DASHBOARD", "1");
    }
  } env_restore;
  otter::test::unset_env_var("OTTER_NO_SESSION");
  otter::test::unset_env_var("OTTER_NO_DASHBOARD");
  App app;
  app.enter_dashboard(false);
  REQUIRE(app.dashboard_active());
  auto *panel = app.focus_manager().find("dashboard");
  REQUIRE(panel != nullptr);
  auto *view = panel->content_as<otter::ui::Dashboard_view>();
  REQUIRE(view != nullptr);
  view->set_rows({{"Open folder...", "", 3, ""}});
  view->list_activate();
  // The dashboard exits and the workspace chooser flow takes over.
  CHECK_FALSE(app.dashboard_active());
  REQUIRE(app.panel_layout().children().size() == 2);
  CHECK(app.focus_manager().focus()->id() == "editor");
}

TEST_CASE("opening a file over the dashboard leaves the dashboard") {
  REQUIRE(g_dummy_env);
  struct Env_restore {
    ~Env_restore() {
      otter::test::set_env_var("OTTER_NO_SESSION", "1");
      otter::test::set_env_var("OTTER_NO_DASHBOARD", "1");
    }
  } env_restore;
  otter::test::unset_env_var("OTTER_NO_SESSION");
  otter::test::unset_env_var("OTTER_NO_DASHBOARD");
  App app;
  // The dashboard arms pre-run (main's startup order), then run() builds
  // the window the frame seam needs.
  app.enter_dashboard(false);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  REQUIRE(app.dashboard_active());
  // Every non-dashboard open path funnels through load_file (file manager,
  // fuzzy, recent files, drag-drop). Content takes the window: the dashboard
  // must leave — the field report was a window that LOOKED frozen: the file
  // loaded into an invisible tab while the focus moved to the hidden
  // editor, so the visible dashboard answered no keys at all.
  Temp_tree tree("otter_dashboard_open");
  tree.file("notes.txt", "hello\n");
  REQUIRE(app.open_path(tree.root / "notes.txt"));
  CHECK_FALSE(app.dashboard_active());
  REQUIRE(app.panel_layout().children().size() == 2);
  CHECK(app.focus_manager().focus()->id() == "editor");
  // The opened file is live behind the default layout: a frame pump must
  // not wedge or crash.
  app.pump_frame_for_test();
}

TEST_CASE("a held workspace lock makes the instance read-only") {
  REQUIRE(g_dummy_env);
  // The workspace guard protects the session and recent stores, so it only
  // runs when persistence is on — the suite's default turns it off.
  const Scoped_env_var session_on("OTTER_NO_SESSION", nullptr);
  const std::string root =
      otter::test::fresh_temp_dir("otter_app_lock_root");
  std::filesystem::create_directories(root);
  const Scoped_env_var workspace("OTTER_ROOT", root.c_str());

  // Another instance's writer lock, at the exact path the App derives.
  const std::string lock_path = otter::history::hashed_key_path(
      otter::platform::data_dir(), "workspaces", root, ".lock");
  std::error_code ec;
  std::filesystem::create_directories(
      std::filesystem::path(lock_path).parent_path(), ec);
  otter::platform::File_lock held;
  REQUIRE(held.try_acquire(lock_path));

  App app;
  CHECK(app.read_only());
  // Read-only touches no shared stores: the session write is refused.
  CHECK_FALSE(app.save_session());
}

// -- git status wiring (phase 18, V1a) --------------------------------------
// Real repositories in the system temp dir; discovery and status run on the
// client's own lane, so the cases pump the service seam until the cache
// settles instead of sleeping a fixed span.

namespace {

std::filesystem::path make_git_repo(const std::string &name) {
  const std::filesystem::path root = otter::test::fresh_temp_dir(name);
  std::filesystem::create_directories(root);
  REQUIRE(otter::git::run(root, {"init", "-q"}, otter::git::k_local_timeout)
              .ok());
  // A repo-local identity: App-run commits must not depend on the
  // developer's global git config (a bare CI or Windows box has none).
  REQUIRE(otter::git::run(root, {"config", "user.name", "Otter"},
                          otter::git::k_local_timeout)
              .ok());
  REQUIRE(otter::git::run(root, {"config", "user.email", "otter@example.com"},
                          otter::git::k_local_timeout)
              .ok());
  return root;
}

// The branch name is the one the tests assert on, independent of the host's
// init.defaultBranch.
void force_branch_main(const std::filesystem::path &root) {
  REQUIRE(otter::git::run(root, {"symbolic-ref", "HEAD", "refs/heads/main"},
                          otter::git::k_local_timeout)
              .ok());
}

void commit_all(const std::filesystem::path &root, const char *message) {
  REQUIRE(otter::git::run(root, {"add", "-A"}, otter::git::k_local_timeout)
              .ok());
  REQUIRE(otter::git::run(root,
                          {"-c", "user.email=otter@test", "-c",
                           "user.name=otter", "commit", "-q", "-m", message},
                          otter::git::k_local_timeout)
              .ok());
}

void write_repo_file(const std::filesystem::path &path,
                     std::string_view content) {
  std::filesystem::create_directories(path.parent_path());
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  REQUIRE(out.good());
  out.write(content.data(), static_cast<std::streamsize>(content.size()));
  REQUIRE(out.good());
}

// One service tick per 5 ms until `pred` holds or the budget runs out. The
// client's worker threads settle discovery/status on real processes, so the
// predicate, not a frame count, is the contract.
template <typename Pred>
void pump_service_until(
    App &app, Pred pred,
    std::chrono::milliseconds budget = std::chrono::seconds(10)) {
  const auto deadline = std::chrono::steady_clock::now() + budget;
  while (!pred()) {
    REQUIRE_MESSAGE(std::chrono::steady_clock::now() < deadline,
                    "service pump timed out");
    app.service_frame_for_test();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
}

// A fixed service window for negative assertions (a mutation that must NOT
// happen): the tick runs, the wall clock passes, nothing changes.
void pump_service_for(App &app, std::chrono::milliseconds span) {
  const auto deadline = std::chrono::steady_clock::now() + span;
  while (std::chrono::steady_clock::now() < deadline) {
    app.service_frame_for_test();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
}

bool cache_bound_to(const App &app, const std::filesystem::path &root) {
  if (!app.git_cache()->root())
    return false;
  std::error_code ec;
  // Both sides canonicalized: git may report a differently-cased or 8.3
  // spelling on Windows.
  const auto bound = std::filesystem::weakly_canonical(*app.git_cache()->root(), ec);
  if (ec)
    return false;
  return bound == std::filesystem::weakly_canonical(root, ec) && !ec;
}

} // namespace

// -- interactive GIT_EDITOR (G-K10, app side) --------------------------------
// The kernel bridge itself is covered by git_test; these cases drive the App
// pump: opening message.txt as a tab, accepting on save+close, rejecting on
// close/timeout/workspace move, and keeping the tab out of the reopen list.

namespace {

std::string trim_line_end(std::string text) {
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
    text.pop_back();
  return text;
}

std::string app_head_oid(const std::filesystem::path &root) {
  const auto result =
      otter::git::run(root, {"rev-parse", "HEAD"}, otter::git::k_status_timeout);
  REQUIRE(result.ok());
  return trim_line_end(result.out);
}

std::string app_head_subject(const std::filesystem::path &root) {
  const auto result = otter::git::run(
      root, {"log", "-1", "--format=%s"}, otter::git::k_status_timeout);
  REQUIRE(result.ok());
  return trim_line_end(result.out);
}

void configure_commit_identity(const std::filesystem::path &root) {
  REQUIRE(otter::git::run(root, {"config", "user.name", "otter"},
                          otter::git::k_local_timeout)
              .ok());
  REQUIRE(otter::git::run(root, {"config", "user.email", "otter@test"},
                          otter::git::k_local_timeout)
              .ok());
  REQUIRE(otter::git::run(root, {"config", "commit.gpgsign", "false"},
                          otter::git::k_local_timeout)
              .ok());
}

bool message_tab_active(App &app) {
  return app.tab_count() != 0 &&
         app.tab_display_name(app.active_tab_index()) == "Git commit message";
}

bool has_message_tab(App &app) {
  for (std::size_t i = 0; i < app.tab_count(); ++i)
    if (app.tab_display_name(i) == "Git commit message")
      return true;
  return false;
}

// Open the message tab through the App seam and wait until it is active.
void open_message_tab(App &app) {
  REQUIRE(app.git_commit_editor(1));
  pump_service_until(app, [&] {
    return app.git_editor_sessions_for_test() == 1 && message_tab_active(app);
  });
}

} // namespace

TEST_CASE("git editor: saving and closing the message tab commits") {
  REQUIRE(g_dummy_env);
  const auto root = make_git_repo("otter_app_git_editor_accept");
  force_branch_main(root);
  configure_commit_identity(root);
  write_repo_file(root / "a.txt", "one\n");
  commit_all(root, "base");
  write_repo_file(root / "a.txt", "two\n");
  REQUIRE(otter::git::run(root, {"add", "-A"}, otter::git::k_local_timeout)
              .ok());

  const std::string cache =
      otter::test::fresh_temp_dir("otter_app_git_editor_accept_cache");
  std::filesystem::create_directories(cache);
  const Scoped_env_var cache_env("OTTER_CACHE_DIR", cache.c_str());
  const Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const Scoped_env_var workspace("OTTER_ROOT", root.string().c_str());

  App app;
  REQUIRE(app.git_client() != nullptr);
  pump_service_until(app, [&] { return cache_bound_to(app, root); });
  open_message_tab(app);

  const std::string message_path = app.session_path();
  CHECK(message_path.find("git-editor") != std::string::npos);
  CHECK(message_path.find("message.txt") != std::string::npos);

  REQUIRE(app.editor().select_all());
  REQUIRE(app.editor().on_text_input("edited subject ✓\n"));
  otter::test::run_command(app, "save_file");
  pump_service_until(app,
                     [&] { return !app.tab_dirty(app.active_tab_index()); });
  app.tab_close();
  pump_service_until(app, [&] { return app.git_editor_sessions_for_test() == 0; });
  pump_service_until(app, [&] {
    return app_head_subject(root) == "edited subject ✓";
  });

  CHECK_FALSE(has_message_tab(app));
  CHECK(app.find_tab_by_path(message_path) == nullptr);
  CHECK_FALSE(std::filesystem::exists(message_path));
  for (const std::string &closed : app.recently_closed().items())
    CHECK(closed != message_path);
  // The kernel removes the session directory before settling the slot.
  const std::filesystem::path editor_root =
      std::filesystem::path(cache) / "git-editor";
  if (std::filesystem::exists(editor_root))
    CHECK(std::filesystem::is_empty(editor_root));
}

TEST_CASE("git editor: a clean close without saving cancels the commit") {
  REQUIRE(g_dummy_env);
  const auto root = make_git_repo("otter_app_git_editor_cancel_clean");
  force_branch_main(root);
  configure_commit_identity(root);
  write_repo_file(root / "a.txt", "one\n");
  commit_all(root, "base");
  write_repo_file(root / "a.txt", "two\n");
  REQUIRE(otter::git::run(root, {"add", "-A"}, otter::git::k_local_timeout)
              .ok());
  const std::string before = app_head_oid(root);

  const std::string cache =
      otter::test::fresh_temp_dir("otter_app_git_editor_cancel_clean_cache");
  std::filesystem::create_directories(cache);
  const Scoped_env_var cache_env("OTTER_CACHE_DIR", cache.c_str());
  const Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const Scoped_env_var workspace("OTTER_ROOT", root.string().c_str());

  App app;
  REQUIRE(app.git_client() != nullptr);
  pump_service_until(app, [&] { return cache_bound_to(app, root); });
  open_message_tab(app);

  app.tab_close();
  pump_service_until(app, [&] { return app.git_editor_sessions_for_test() == 0; });
  pump_service_until(app, [&] { return !has_message_tab(app); });

  CHECK(app_head_oid(root) == before);
  // The staged change is still there: git rejected the message.
  const auto staged = otter::git::run(root, {"diff", "--cached", "--name-only"},
                                      otter::git::k_status_timeout);
  REQUIRE(staged.ok());
  CHECK(staged.out == "a.txt\n");
}

TEST_CASE("git editor: discarding the dirty message on close cancels") {
  REQUIRE(g_dummy_env);
  const auto root = make_git_repo("otter_app_git_editor_cancel_dirty");
  force_branch_main(root);
  configure_commit_identity(root);
  write_repo_file(root / "a.txt", "one\n");
  commit_all(root, "base");
  write_repo_file(root / "a.txt", "two\n");
  REQUIRE(otter::git::run(root, {"add", "-A"}, otter::git::k_local_timeout)
              .ok());
  const std::string before = app_head_oid(root);

  const std::string cache =
      otter::test::fresh_temp_dir("otter_app_git_editor_cancel_dirty_cache");
  std::filesystem::create_directories(cache);
  const Scoped_env_var cache_env("OTTER_CACHE_DIR", cache.c_str());
  const Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const Scoped_env_var workspace("OTTER_ROOT", root.string().c_str());

  App app;
  REQUIRE(app.git_client() != nullptr);
  pump_service_until(app, [&] { return cache_bound_to(app, root); });
  open_message_tab(app);

  REQUIRE(app.editor().on_text_input("not saved\n"));
  app.tab_close();
  REQUIRE(app.popup_count() == 1);
  app.popup_run_action(1); // Don't save
  pump_service_until(app, [&] { return app.git_editor_sessions_for_test() == 0; });
  pump_service_until(app, [&] { return !has_message_tab(app); });

  CHECK(app_head_oid(root) == before);
}

TEST_CASE("git editor: a timeout closes the message tab without committing") {
  REQUIRE(g_dummy_env);
  const auto root = make_git_repo("otter_app_git_editor_timeout");
  force_branch_main(root);
  configure_commit_identity(root);
  write_repo_file(root / "a.txt", "one\n");
  commit_all(root, "base");
  write_repo_file(root / "a.txt", "two\n");
  REQUIRE(otter::git::run(root, {"add", "-A"}, otter::git::k_local_timeout)
              .ok());
  const std::string before = app_head_oid(root);

  const std::string cache =
      otter::test::fresh_temp_dir("otter_app_git_editor_timeout_cache");
  std::filesystem::create_directories(cache);
  const Scoped_env_var cache_env("OTTER_CACHE_DIR", cache.c_str());
  const Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const Scoped_env_var workspace("OTTER_ROOT", root.string().c_str());

  App app;
  REQUIRE(app.git_client() != nullptr);
  pump_service_until(app, [&] { return cache_bound_to(app, root); });
  // Long enough that the tab is reliably observed open before the deadline
  // fires; the case still exercises the real timeout path.
  app.set_git_editor_timeout_for_test(std::chrono::milliseconds(5000));
  const auto started = std::chrono::steady_clock::now();
  open_message_tab(app);
  CHECK(has_message_tab(app));
  // The tab was observed while the deadline was still in the future.
  CHECK(std::chrono::steady_clock::now() - started <
        std::chrono::milliseconds(5000));

  pump_service_until(app, [&] { return app.git_editor_sessions_for_test() == 0; });
  pump_service_until(app, [&] { return !has_message_tab(app); });
  app.clear_git_editor_timeout_for_test();

  CHECK(app_head_oid(root) == before);
}

TEST_CASE("git editor: a workspace move cancels the pending commit") {
  REQUIRE(g_dummy_env);
  const auto root = make_git_repo("otter_app_git_editor_workspace");
  force_branch_main(root);
  configure_commit_identity(root);
  write_repo_file(root / "a.txt", "one\n");
  commit_all(root, "base");
  write_repo_file(root / "a.txt", "two\n");
  REQUIRE(otter::git::run(root, {"add", "-A"}, otter::git::k_local_timeout)
              .ok());
  const std::string before = app_head_oid(root);

  const std::string cache =
      otter::test::fresh_temp_dir("otter_app_git_editor_workspace_cache");
  std::filesystem::create_directories(cache);
  const Scoped_env_var cache_env("OTTER_CACHE_DIR", cache.c_str());
  const Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const Scoped_env_var workspace("OTTER_ROOT", root.string().c_str());

  App app;
  REQUIRE(app.git_client() != nullptr);
  pump_service_until(app, [&] { return cache_bound_to(app, root); });
  open_message_tab(app);

  const std::string other =
      otter::test::fresh_temp_dir("otter_app_git_editor_workspace_other");
  std::filesystem::create_directories(other);
  REQUIRE(app.set_workspace(other));
  pump_service_until(app, [&] { return app.git_editor_sessions_for_test() == 0; });
  pump_service_until(app, [&] { return !has_message_tab(app); });

  CHECK(app_head_oid(root) == before);
}

TEST_CASE("git: a repository workspace installs and serves a snapshot") {
  REQUIRE(g_dummy_env);
  const auto root = make_git_repo("otter_app_git_repo");
  const Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const Scoped_env_var workspace("OTTER_ROOT", root.string().c_str());

  App app;
  REQUIRE(app.git_client() != nullptr);
  REQUIRE(app.git_cache() != nullptr);
  CHECK(app.git_install_count() == 0); // discovery is still queued

  pump_service_until(app, [&] { return cache_bound_to(app, root); });
  CHECK(app.git_install_count() >= 1);
  CHECK(app.git_cache()->root().has_value());

  // A bound repository is a real consumer now: the service seam submits the
  // first status on its own.
  pump_service_until(app, [&] { return app.git_cache()->get().has_value(); });
  CHECK(app.git_cache()->submissions() >= 1);
}

// -- EXT26: install-time stale re-check -------------------------------------
// A status install stat-compares every open tab against the metadata it was
// loaded/saved with; it only latches (never reloads), so dirty buffers keep
// their bytes.

namespace {

std::size_t notice_count(const App &app, const std::string &text) {
  std::size_t count = 0;
  for (const auto &message : app.notifications().history())
    if (message.text == text)
      ++count;
  return count;
}

// Run the production save command (save_file is private; the command
// registry is the public seam the keymap uses).
void save_active(App &app) {
  const auto *save = app.commands().find_by_name("save_file");
  REQUIRE(save != nullptr);
  REQUIRE(app.commands().execute(save->id).has_value());
}

} // namespace

TEST_CASE("git stale: a status install re-checks every open tab") {
  REQUIRE(g_dummy_env);
  const auto root = make_git_repo("otter_app_stale_recheck");
  write_repo_file(root / "a.txt", "alpha\n");
  write_repo_file(root / "b.txt", "beta\n");
  commit_all(root, "base");
  const Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const Scoped_env_var workspace("OTTER_ROOT", root.string().c_str());

  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.git_client() != nullptr);
  REQUIRE(app.git_cache() != nullptr);
  // Baseline install before the tabs open, so the install under test is a
  // real snapshot change (clean -> modified): install_seq advances.
  pump_service_until(app, [&] {
    return cache_bound_to(app, root) && app.git_cache()->get().has_value();
  });
  REQUIRE(app.load_file((root / "a.txt").string()));
  REQUIRE(app.load_file((root / "b.txt").string()));
  REQUIRE(app.tab_count() == 2);
  REQUIRE(app.active_tab_index() == 1);

  // No watch event: the non-active tab's path is unwatched before the
  // rewrite, so only the install-time re-check can see the new bytes.
  app.unwatch_key_for_test(root / "a.txt");
  write_repo_file(root / "a.txt", "alpha rewritten on disk\n");
  const std::size_t stats_before = app.stale_recheck_stats_for_test();
  const std::uint64_t installs = app.git_cache()->install_seq();
  app.git_cache()->mark_dirty();
  pump_service_until(app,
                     [&] { return app.git_cache()->install_seq() > installs; });

  CHECK(app.tab_external_change(0) ==
        otter::app::Tab::External_change::modified);
  REQUIRE_FALSE(app.notifications().history().empty());
  CHECK(app.notifications().history().front().text == "file changed on disk");
  // The real install stats BOTH path tabs (the background one and the
  // untouched active one): the sweep is not limited to the active tab.
  CHECK(app.stale_recheck_stats_for_test() == stats_before + 2);
}

TEST_CASE("git stale: an untouched clean file produces no notice") {
  REQUIRE(g_dummy_env);
  const auto root = make_git_repo("otter_app_stale_clean");
  write_repo_file(root / "a.txt", "alpha\n");
  write_repo_file(root / "b.txt", "beta\n");
  commit_all(root, "base");
  const Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const Scoped_env_var workspace("OTTER_ROOT", root.string().c_str());

  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.git_cache() != nullptr);
  pump_service_until(app, [&] {
    return cache_bound_to(app, root) && app.git_cache()->get().has_value();
  });
  REQUIRE(app.load_file((root / "a.txt").string()));
  REQUIRE(app.load_file((root / "b.txt").string()));
  REQUIRE(app.active_tab_index() == 1);
  const std::size_t before = notice_count(app, "file changed on disk");

  app.unwatch_key_for_test(root / "a.txt");
  write_repo_file(root / "a.txt", "alpha rewritten on disk\n");
  const std::uint64_t installs = app.git_cache()->install_seq();
  app.git_cache()->mark_dirty();
  pump_service_until(app,
                     [&] { return app.git_cache()->install_seq() > installs; });

  // The untouched tab never latches and adds no notice of its own: exactly
  // the rewritten file's one warning appears (the background rewrite case).
  CHECK(app.tab_external_change(1) == otter::app::Tab::External_change::none);
  CHECK(notice_count(app, "file changed on disk") == before + 1);
}

TEST_CASE("git stale: a dirty buffer keeps its bytes") {
  REQUIRE(g_dummy_env);
  const auto root = make_git_repo("otter_app_stale_dirty");
  write_repo_file(root / "a.txt", "alpha\n");
  write_repo_file(root / "b.txt", "beta\n");
  commit_all(root, "base");
  const Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const Scoped_env_var workspace("OTTER_ROOT", root.string().c_str());

  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.git_cache() != nullptr);
  pump_service_until(app, [&] {
    return cache_bound_to(app, root) && app.git_cache()->get().has_value();
  });
  REQUIRE(app.load_file((root / "a.txt").string()));
  REQUIRE(app.load_file((root / "b.txt").string()));
  REQUIRE(app.active_tab_index() == 1);
  REQUIRE(app.editor().on_text_input("X")); // local edit: dirty
  const std::string dirty_text = text_of(app.document());
  const std::size_t dirty_bytes = app.document().byte_length();
  REQUIRE(dirty_text == "Xbeta\n");
  const std::size_t before = notice_count(app, "file changed on disk");

  app.unwatch_key_for_test(root / "b.txt");
  write_repo_file(root / "b.txt", "beta rewritten with different length\n");
  const std::uint64_t installs = app.git_cache()->install_seq();
  app.git_cache()->mark_dirty();
  pump_service_until(app,
                     [&] { return app.git_cache()->install_seq() > installs; });

  // Notice only: the install-time re-check latches (no post for an active,
  // unblocked tab), and the existing resolution policy announces once and
  // never rewrites a dirty buffer.
  CHECK(text_of(app.document()) == dirty_text);
  CHECK(app.document().byte_length() == dirty_bytes);
  CHECK(app.status_notice() == "file changed on disk");
  CHECK(notice_count(app, "file changed on disk") == before + 1);
  REQUIRE_FALSE(app.notifications().history().empty());
  CHECK(app.notifications().history().front().text == "file changed on disk");
  // One post, not two: the re-check stays silent and resolve announces once.
  CHECK(app.notifications().history().front().count == 1);
}

TEST_CASE("git stale: an identical poll does not re-stat") {
  REQUIRE(g_dummy_env);
  const auto root = make_git_repo("otter_app_stale_identical");
  const std::filesystem::path file = root / "a.txt";
  write_repo_file(file, "one\n");
  commit_all(root, "base");
  // Leave the file already modified: every later status poll returns the
  // SAME snapshot (still ` M`), so install_seq must not advance.
  write_repo_file(file, "one changed\n");
  const Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const Scoped_env_var workspace("OTTER_ROOT", root.string().c_str());

  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.git_cache() != nullptr);
  pump_service_until(app, [&] {
    return cache_bound_to(app, root) && app.git_cache()->get().has_value();
  });
  REQUIRE(app.load_file(file.string()));
  REQUIRE(app.active_tab_index() == 0);

  app.unwatch_key_for_test(file);
  const auto loaded = otter::platform::stat(file);
  REQUIRE(loaded.has_value());
  const std::uint64_t installs = app.git_cache()->install_seq();
  const std::size_t before = notice_count(app, "file changed on disk");

  // The bytes change on disk while the porcelain status stays identical.
  write_repo_file(file, "one changed more\n");
  const auto rewritten = otter::platform::stat(file);
  REQUIRE(rewritten.has_value());
  CHECK(rewritten->size != loaded->size);

  // Force a status read that SETTLES with the same snapshot: install_seq
  // holds, so the re-check is never entered and no stat/notice happens.
  // The no-vacuity check below relies on no other status job being in
  // flight when the settle counter is captured.
  REQUIRE_FALSE(app.git_cache()->in_flight());
  const std::size_t settles = app.git_status_settles_for_test();
  const std::size_t stats_before = app.stale_recheck_stats_for_test();
  app.git_cache()->mark_dirty();
  pump_service_until(
      app, [&] { return app.git_status_settles_for_test() > settles; });
  CHECK(app.git_cache()->install_seq() == installs);
  CHECK(app.stale_recheck_stats_for_test() == stats_before);
  CHECK(notice_count(app, "file changed on disk") == before);
  CHECK(app.tab_external_change(0) == otter::app::Tab::External_change::none);
}

TEST_CASE("git stale: a clean active tab adopts silently") {
  REQUIRE(g_dummy_env);
  const auto root = make_git_repo("otter_app_stale_active_clean");
  write_repo_file(root / "a.txt", "alpha\n");
  write_repo_file(root / "b.txt", "beta\n");
  commit_all(root, "base");
  const Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const Scoped_env_var workspace("OTTER_ROOT", root.string().c_str());

  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.git_cache() != nullptr);
  pump_service_until(app, [&] {
    return cache_bound_to(app, root) && app.git_cache()->get().has_value();
  });
  REQUIRE(app.load_file((root / "a.txt").string()));
  REQUIRE(app.load_file((root / "b.txt").string()));
  REQUIRE(app.active_tab_index() == 1);
  const std::size_t before = notice_count(app, "file changed on disk");

  // The ACTIVE tab is rewritten with no watch event. The re-check latches
  // but stays silent; the same tick's resolve decides, and a clean buffer
  // takes the watcher's silent-adopt path (no notice).
  app.unwatch_key_for_test(root / "b.txt");
  write_repo_file(root / "b.txt", "beta rewritten on disk\n");
  const std::uint64_t installs = app.git_cache()->install_seq();
  app.git_cache()->mark_dirty();
  pump_service_until(app,
                     [&] { return app.git_cache()->install_seq() > installs; });

  CHECK(text_of(app.document()) == "beta rewritten on disk\n");
  CHECK(app.tab_external_change(1) == otter::app::Tab::External_change::none);
  CHECK(notice_count(app, "file changed on disk") == before);
}

TEST_CASE("git stale: a deleted file does not latch") {
  REQUIRE(g_dummy_env);
  const auto root = make_git_repo("otter_app_stale_deleted");
  write_repo_file(root / "a.txt", "alpha\n");
  write_repo_file(root / "b.txt", "beta\n");
  commit_all(root, "base");
  const Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const Scoped_env_var workspace("OTTER_ROOT", root.string().c_str());

  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.git_cache() != nullptr);
  pump_service_until(app, [&] {
    return cache_bound_to(app, root) && app.git_cache()->get().has_value();
  });
  REQUIRE(app.load_file((root / "a.txt").string()));
  REQUIRE(app.load_file((root / "b.txt").string()));
  const std::size_t before = notice_count(app, "file changed on disk");

  // Removing a tracked file changes the status (D), so a real install lands;
  // the re-check's stat fails and must NOT latch: deletion belongs to the
  // watcher, which alone may drop the path and post the deleted notice.
  app.unwatch_key_for_test(root / "a.txt");
  std::error_code ec;
  std::filesystem::remove(root / "a.txt", ec);
  REQUIRE_FALSE(ec);
  const std::uint64_t installs = app.git_cache()->install_seq();
  app.git_cache()->mark_dirty();
  pump_service_until(app,
                     [&] { return app.git_cache()->install_seq() > installs; });

  CHECK(app.tab_external_change(0) == otter::app::Tab::External_change::none);
  CHECK(app.tab_external_change(1) == otter::app::Tab::External_change::none);
  CHECK(notice_count(app, "file changed on disk") == before);
}

TEST_CASE("git stale: an already latched tab is not re-reported") {
  REQUIRE(g_dummy_env);
  const auto root = make_git_repo("otter_app_stale_latched");
  write_repo_file(root / "a.txt", "alpha\n");
  write_repo_file(root / "b.txt", "beta\n");
  commit_all(root, "base");
  const Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const Scoped_env_var workspace("OTTER_ROOT", root.string().c_str());

  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.git_cache() != nullptr);
  pump_service_until(app, [&] {
    return cache_bound_to(app, root) && app.git_cache()->get().has_value();
  });
  REQUIRE(app.load_file((root / "a.txt").string()));
  REQUIRE(app.load_file((root / "b.txt").string()));

  app.unwatch_key_for_test(root / "a.txt");
  write_repo_file(root / "a.txt", "alpha rewritten on disk\n");
  const std::uint64_t first = app.git_cache()->install_seq();
  app.git_cache()->mark_dirty();
  pump_service_until(app,
                     [&] { return app.git_cache()->install_seq() > first; });
  REQUIRE(app.tab_external_change(0) ==
          otter::app::Tab::External_change::modified);
  REQUIRE(notice_count(app, "file changed on disk") == 1);

  // A second real install (the file is staged now: M -> M staged): the
  // already-latched tab is skipped, so the notice is not repeated.
  REQUIRE(
      otter::git::run(root, {"add", "--", "a.txt"}, otter::git::k_local_timeout)
          .ok());
  const std::uint64_t second = app.git_cache()->install_seq();
  app.git_cache()->mark_dirty();
  pump_service_until(app,
                     [&] { return app.git_cache()->install_seq() > second; });
  CHECK(app.tab_external_change(0) ==
        otter::app::Tab::External_change::modified);
  CHECK(notice_count(app, "file changed on disk") == 1);
}

TEST_CASE("git stale: a successful save refreshes the baseline") {
  REQUIRE(g_dummy_env);
  const auto root = make_git_repo("otter_app_stale_saved");
  const std::filesystem::path file = root / "a.txt";
  write_repo_file(file, "one\n");
  commit_all(root, "base");
  const Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const Scoped_env_var workspace("OTTER_ROOT", root.string().c_str());

  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.git_cache() != nullptr);
  pump_service_until(app, [&] {
    return cache_bound_to(app, root) && app.git_cache()->get().has_value();
  });
  REQUIRE(app.load_file(file.string()));
  app.unwatch_key_for_test(file);
  REQUIRE(app.editor().on_text_input("X"));
  const std::size_t notice_before = notice_count(app, "file changed on disk");

  // Save the edit through the real background writer: completion records
  // the fresh metadata. The counter is taken after the pump: a status
  // settle that lands during the save may already have stat'ed the tab,
  // and the direct re-check below must add exactly one more.
  save_active(app);
  pump_service_until(app,
                     [&] { return !app.tab_busy(0) && !app.tab_dirty(0); });
  const std::size_t stats_before = app.stale_recheck_stats_for_test();

  // The save changed the worktree status (clean -> modified); the re-check
  // stats the tab and finds it current: no stale notice for our own write.
  app.recheck_stale_tabs_for_test();
  CHECK(app.tab_external_change(0) == otter::app::Tab::External_change::none);
  CHECK(notice_count(app, "file changed on disk") == notice_before);
  CHECK(app.stale_recheck_stats_for_test() == stats_before + 1);
}

TEST_CASE("git stale: a save in flight is skipped") {
  REQUIRE(g_dummy_env);
  const auto root = make_git_repo("otter_app_stale_saving");
  const std::filesystem::path file = root / "a.txt";
  write_repo_file(file, "one\n");
  commit_all(root, "base");
  const Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const Scoped_env_var workspace("OTTER_ROOT", root.string().c_str());

  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.git_cache() != nullptr);
  pump_service_until(app, [&] {
    return cache_bound_to(app, root) && app.git_cache()->get().has_value();
  });
  REQUIRE(app.load_file(file.string()));
  app.unwatch_key_for_test(file);
  const std::size_t stats_before = app.stale_recheck_stats_for_test();
  const std::size_t notice_before = notice_count(app, "file changed on disk");

  // The disk differs from the loaded baseline, but a save owns the tab: the
  // write's completion records the metadata, so the re-check must skip it.
  // save_ stays held until a service tick services the outcome, which makes
  // the direct re-check deterministic even if the worker already finished.
  write_repo_file(file, "one rewritten externally\n");
  save_active(app);
  app.recheck_stale_tabs_for_test();
  CHECK(app.tab_external_change(0) == otter::app::Tab::External_change::none);
  CHECK(app.stale_recheck_stats_for_test() == stats_before);
  CHECK(notice_count(app, "file changed on disk") == notice_before);

  pump_service_until(app, [&] { return !app.tab_busy(0); });
}

TEST_CASE("git: a non-repository workspace installs nothing and never polls") {
  REQUIRE(g_dummy_env);
  const auto dir = otter::test::fresh_temp_dir("otter_app_git_nonrepo");
  std::filesystem::create_directories(dir);
  REQUIRE_FALSE(
      otter::git::run(dir, {"rev-parse", "--show-toplevel"},
                      otter::git::k_local_timeout)
          .ok());
  const Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const Scoped_env_var workspace("OTTER_ROOT", dir.c_str());

  App app;
  REQUIRE(app.git_client() != nullptr);
  pump_service_until(app, [&] { return app.git_install_count() >= 1; });
  CHECK_FALSE(app.git_client()->repo().has_value());
  CHECK_FALSE(app.git_cache()->root().has_value());

  // No bound repository: nothing consumes status, so nothing is submitted.
  for (int i = 0; i < 10; ++i) {
    app.service_frame_for_test();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  CHECK(app.git_cache()->submissions() == 0);
}

TEST_CASE("git: worktree add, move, repair and prune refuse without a bound "
          "root") {
  REQUIRE(g_dummy_env);
  const std::filesystem::path dir =
      otter::test::fresh_temp_dir("otter_app_git_wt_unbound");
  std::filesystem::create_directories(dir);
  const Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const Scoped_env_var workspace("OTTER_ROOT", dir.string().c_str());

  App app;
  REQUIRE(app.git_client() != nullptr);
  pump_service_until(app, [&] { return app.git_install_count() >= 1; });
  REQUIRE_FALSE(app.git_cache()->root().has_value());

  // Refused before any request: false, and no target directory appears. The
  // existing-branch mode and the force flag take the same guard.
  const std::filesystem::path target = dir / "linked";
  const std::uint64_t submissions = app.git_cache()->submissions();
  CHECK_FALSE(app.git_worktree_add(9101, target, "topic",
                                   otter::git::Worktree_add_mode::new_branch));
  CHECK_FALSE(app.git_worktree_add(9105, target, "topic",
                                   otter::git::Worktree_add_mode::existing_branch));
  CHECK_FALSE(app.git_worktree_remove(9106, target, true));
  CHECK_FALSE(app.git_worktree_prune(9102));
  CHECK_FALSE(app.git_worktree_move(9103, target, target.string() + "-moved"));
  CHECK_FALSE(app.git_worktree_repair(9104, target));
  for (int i = 0; i < 10; ++i)
    app.service_frame_for_test();
  CHECK(app.git_cache()->submissions() == submissions);
  CHECK_FALSE(std::filesystem::exists(target));
}

TEST_CASE("git: a .git index event marks the snapshot dirty") {
  REQUIRE(g_dummy_env);
  const auto root = make_git_repo("otter_app_git_event");
  const Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const Scoped_env_var workspace("OTTER_ROOT", root.string().c_str());

  App app;
  pump_service_until(app, [&] { return cache_bound_to(app, root); });
  pump_service_until(app, [&] { return app.git_cache()->get().has_value(); });
  REQUIRE(app.watcher() != nullptr);
  const std::filesystem::path git_dir = app.git_client()->repo()->git_dir;
  REQUIRE(app.watcher()->watching(git_dir / "index"));

  const std::uint64_t before = app.git_cache()->submissions();
  app.handle_watch_event({otter::file::Watch_kind::modified,
                          git_dir / "index"},
                         otter::history::now_ms());
  app.service_frame_for_test();
  CHECK(app.git_cache()->submissions() == before + 1);
}

TEST_CASE("git: switching workspaces moves the .git watch registrations") {
  REQUIRE(g_dummy_env);
  const auto first = make_git_repo("otter_app_git_lifecycle_a");
  const auto second = make_git_repo("otter_app_git_lifecycle_b");
  const Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const Scoped_env_var workspace("OTTER_ROOT", first.string().c_str());

  App app;
  pump_service_until(app, [&] { return cache_bound_to(app, first); });
  REQUIRE(app.watcher() != nullptr);
  const std::filesystem::path first_git_dir =
      app.git_client()->repo()->git_dir;
  CHECK(app.watcher()->watching(first_git_dir / "index"));
  CHECK(app.watcher()->watching(first_git_dir / "HEAD"));
  CHECK(app.watcher()->watching(first_git_dir / "refs" / "heads"));

  REQUIRE(app.set_workspace(second));
  // The bind drops the old registrations synchronously; the new repository
  // installs on a later service tick.
  CHECK_FALSE(app.watcher()->watching(first_git_dir / "index"));
  CHECK_FALSE(app.watcher()->watching(first_git_dir / "HEAD"));
  CHECK_FALSE(app.watcher()->watching(first_git_dir / "refs" / "heads"));

  pump_service_until(app, [&] { return cache_bound_to(app, second); });
  const std::filesystem::path second_git_dir =
      app.git_client()->repo()->git_dir;
  CHECK(app.watcher()->watching(second_git_dir / "index"));
  CHECK(app.watcher()->watching(second_git_dir / "HEAD"));
  CHECK(app.watcher()->watching(second_git_dir / "refs" / "heads"));
}

TEST_CASE("git: OTTER_NO_GIT leaves the app without a client or cache") {
  REQUIRE(g_dummy_env);
  const auto root = make_git_repo("otter_app_git_disabled");
  const Scoped_env_var no_git("OTTER_NO_GIT", "1");
  const Scoped_env_var workspace("OTTER_ROOT", root.string().c_str());

  App app;
  CHECK(app.git_client() == nullptr);
  CHECK(app.git_cache() == nullptr);
  CHECK(app.git_install_count() == 0);
  // Workspace switching (and everything else) keeps working without git.
  CHECK(app.set_workspace(root));
}

TEST_CASE("git: a read-only instance still installs status snapshots") {
  REQUIRE(g_dummy_env);
  const auto root = make_git_repo("otter_app_git_readonly");
  const Scoped_env_var session_on("OTTER_NO_SESSION", nullptr);
  const Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const Scoped_env_var workspace("OTTER_ROOT", root.string().c_str());

  // Another instance's writer lock, at the exact path the App derives.
  const std::string lock_path = otter::history::hashed_key_path(
      otter::platform::data_dir(), "workspaces", root.string(), ".lock");
  std::error_code ec;
  std::filesystem::create_directories(
      std::filesystem::path(lock_path).parent_path(), ec);
  otter::platform::File_lock held;
  REQUIRE(held.try_acquire(lock_path));

  App app;
  REQUIRE(app.read_only());
  // Git reads (discovery and status) are allowed on a read-only instance.
  pump_service_until(app, [&] { return cache_bound_to(app, root); });
  pump_service_until(app, [&] { return app.git_cache()->get().has_value(); });
}

TEST_CASE("git: nested ref directories are watched") {
  REQUIRE(g_dummy_env);
  const auto root = make_git_repo("otter_app_git_nested_refs");
  REQUIRE(otter::git::run(root,
                          {"-c", "user.email=otter@test", "-c",
                           "user.name=otter", "commit", "--allow-empty", "-m",
                           "seed"},
                          otter::git::k_local_timeout)
              .ok());
  REQUIRE(otter::git::run(root, {"branch", "feature/x"},
                          otter::git::k_local_timeout)
              .ok());

  const Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const Scoped_env_var workspace("OTTER_ROOT", root.string().c_str());
  App app;
  pump_service_until(app, [&] { return cache_bound_to(app, root); });
  REQUIRE(app.watcher() != nullptr);
  // refs/heads/feature is a DIRECTORY holding the branch file x: watch_dir
  // on the refs root alone would never see x change.
  CHECK(app.watcher()->watching(root / ".git" / "refs" / "heads"));
  CHECK(app.watcher()->watching(root / ".git" / "refs" / "heads" / "feature"));
}

TEST_CASE("git: a linked worktree watches the common refs directory") {
  REQUIRE(g_dummy_env);
  const auto main_repo = make_git_repo("otter_app_git_wt_main");
  REQUIRE(otter::git::run(main_repo,
                          {"-c", "user.email=otter@test", "-c",
                           "user.name=otter", "commit", "--allow-empty", "-m",
                           "seed"},
                          otter::git::k_local_timeout)
              .ok());
  const std::filesystem::path worktree =
      otter::test::fresh_temp_dir("otter_app_git_wt_link");
  std::filesystem::create_directories(worktree.parent_path());
  std::error_code ec;
  std::filesystem::remove_all(worktree, ec); // worktree add wants it absent
  REQUIRE(otter::git::run(main_repo, {"worktree", "add", worktree.string(),
                                      "HEAD"},
                          otter::git::k_local_timeout)
              .ok());

  const Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const Scoped_env_var workspace("OTTER_ROOT", worktree.string().c_str());
  App app;
  pump_service_until(app, [&] { return cache_bound_to(app, worktree); });
  REQUIRE(app.watcher() != nullptr);
  // Branch refs live in the MAIN repository's common dir, not in
  // .git/worktrees/<name>.
  CHECK(app.watcher()->watching(main_repo / ".git" / "refs" / "heads"));
  CHECK_FALSE(app.watcher()->watching(worktree / ".git" / "refs" / "heads"));
}

TEST_CASE("git: marks follow a re-rooted file tree") {
  REQUIRE(g_dummy_env);
  const auto root = make_git_repo("otter_app_git_reroot");
  std::filesystem::create_directories(root / "src");
  {
    std::ofstream out(root / "src" / "a.txt", std::ios::binary);
    out << "one";
  }
  // Tracked then modified: an UNTRACKED subdirectory would collapse to one
  // "src/" record (-unormal), while a modified tracked file is a file row.
  REQUIRE(otter::git::run(root, {"add", "src/a.txt"},
                          otter::git::k_local_timeout)
              .ok());
  {
    std::ofstream out(root / "src" / "a.txt", std::ios::binary);
    out << "two";
  }

  const Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const Scoped_env_var workspace("OTTER_ROOT", root.string().c_str());
  App app;
  pump_service_until(app, [&] { return cache_bound_to(app, root); });
  // add-then-modify is an AM record: the file letter precedence keeps A.
  pump_service_until(app,
                     [&] { return app.git_mark_at(root / "src" / "a.txt") == 'A'; });

  // Re-root the tree at the subdirectory: keys must re-base onto it instead
  // of joining a workspace-relative path onto the new root (which would key
  // src/src/a.txt and lose the mark).
  app.set_file_tree_root(root / "src");
  pump_service_until(app, [&] {
    return app.git_mark_at(root / "src" / "a.txt") == 'A';
  });
  CHECK(app.git_mark_at(root / "src" / "src" / "a.txt") == 0);
}

TEST_CASE("git: statusbar segment shows the branch after a frame") {
  REQUIRE(g_dummy_env);
  const auto root = make_git_repo("otter_app_git_segment");
  force_branch_main(root);
  const Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const Scoped_env_var workspace("OTTER_ROOT", root.string().c_str());

  App app;
  pump_service_until(app, [&] {
    return app.git_cache()->get().has_value() &&
           app.git_branch_text() == "main";
  });
  CHECK(app.git_branch_text() == "main");

  // The service tick derives the text; a frame is what paints it.
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  app.pump_frame_for_test();
  CHECK_FALSE(app.drawn_git_branch().empty());
  CHECK(app.drawn_git_branch().rfind("main", 0) == 0);
}

TEST_CASE("git: statusbar segment hides outside a repository") {
  REQUIRE(g_dummy_env);
  const auto root = otter::test::fresh_temp_dir("otter_app_git_segment_none");
  std::filesystem::create_directories(root);
  const Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const Scoped_env_var workspace("OTTER_ROOT", root.c_str());

  App app;
  pump_service_until(app, [&] { return app.git_install_count() >= 1; });
  CHECK(app.git_branch_text().empty());

  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  app.pump_frame_for_test();
  CHECK(app.drawn_git_branch().empty());
}

TEST_CASE("git: tree marks cover a file, an aggregated dir and untracked") {
  REQUIRE(g_dummy_env);
  const auto root = make_git_repo("otter_app_git_marks");
  force_branch_main(root);
  write_repo_file(root / "a.txt", "one");
  write_repo_file(root / "sub" / "b.txt", "two");
  commit_all(root, "seed");
  // One worktree modification, one inside a subdirectory (the directory row
  // aggregates to M) and one untracked directory (-unormal reports "build/").
  write_repo_file(root / "a.txt", "one changed");
  write_repo_file(root / "sub" / "b.txt", "two changed");
  write_repo_file(root / "build" / "out.txt", "artifact");

  const Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const Scoped_env_var workspace("OTTER_ROOT", root.string().c_str());
  App app;
  pump_service_until(app, [&] {
    return app.git_mark_at(root / "a.txt") == 'M' &&
           app.git_mark_at(root / "sub") == 'M' &&
           app.git_mark_at(root / "build") == '?';
  });
  CHECK(app.git_mark_at(root / "a.txt") == 'M');
  CHECK(app.git_mark_at(root / "sub") == 'M');
  // The untracked directory marks the directory itself, not a file row.
  CHECK(app.git_mark_at(root / "build") == '?');
  CHECK(app.git_mark_at(root / "build" / "out.txt") == 0);
  CHECK(app.git_mark_at(root / "missing.txt") == 0);
}

TEST_CASE("git: untracked mode all moves the marks onto the files") {
  REQUIRE(g_dummy_env);
  const auto root = make_git_repo("otter_app_git_marks_all");
  force_branch_main(root);
  write_repo_file(root / "a.txt", "one");
  commit_all(root, "seed");
  write_repo_file(root / "build" / "out.txt", "artifact");
  write_repo_file(root / "build" / "deep" / "x.txt", "x");

  const Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const Scoped_env_var workspace("OTTER_ROOT", root.string().c_str());
  App app;
  otter::test::hide_files_panel(app);
  // The default -unormal snapshot aggregates the directory into one row.
  pump_service_until(app, [&] {
    return app.git_cache()->get().has_value() &&
           app.git_mark_at(root / "build") == '?';
  });
  CHECK(app.git_mark_at(root / "build" / "out.txt") == 0);

  // Switch to -uall through the binding and let the forced refetch install:
  // the marks move from the directory row to the individual files.
  {
    sol::state_view view(app.script()->lua_state()->raw());
    view.safe_script("otter.git.set_untracked_mode('all')");
  }
  pump_service_until(app, [&] {
    return app.git_mark_at(root / "build" / "out.txt") == '?' &&
           app.git_mark_at(root / "build" / "deep" / "x.txt") == '?';
  });
  CHECK(app.git_mark_at(root / "build" / "out.txt") == '?');
  CHECK(app.git_mark_at(root / "build" / "deep" / "x.txt") == '?');

  // The Status tab follows the same snapshot: -uall gives each file its own
  // row instead of the aggregated build/ directory notice.
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  pump_service_until(app, [&] { return view->rows().size() == 3; });
  REQUIRE(view->rows().size() == 3);
  CHECK(view->rows()[0].header);
  CHECK(view->rows()[1].path == "build/deep/x.txt");
  CHECK(view->rows()[2].path == "build/out.txt");
}

TEST_CASE("git panel: a restored layout hides it and the next toggle re-docks") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  REQUIRE(app.git_panel_toggle());
  auto *git = app.focus_manager().find("git");
  REQUIRE(git != nullptr);
  REQUIRE(git->visible());
  REQUIRE_FALSE(git->rect().empty());

  // A session restore replaces the tree with the saved one, which cannot
  // name the lazily created git panel. The replacement has to clear the
  // placement latch: a stale "placed" outlives the leaf, and every later
  // toggle then shows a panel with an empty rect instead of docking it.
  otter::app::Session_data session;
  session.layout.kind = otter::app::Session_layout::Kind::split;
  session.layout.direction = "row";
  otter::app::Session_layout files;
  files.panel_id = "files";
  otter::app::Session_layout column;
  column.kind = otter::app::Session_layout::Kind::split;
  column.direction = "column";
  for (const char *id : {"editor", "terminal", "output"}) {
    otter::app::Session_layout leaf;
    leaf.panel_id = id;
    column.children.push_back(leaf);
  }
  session.layout.children.push_back(files);
  session.layout.children.push_back(column);
  otter::app::Session_pane pane;
  pane.id = "editor";
  session.panes.push_back(pane);
  session.focused_pane = "editor";
  (void)app.apply_session_data(session);

  CHECK_FALSE(git->visible());
  REQUIRE(app.git_panel_toggle());
  CHECK(git->visible());
  CHECK_FALSE(git->rect().empty());
}

TEST_CASE("git panel: the saved session never names its leaf") {
  REQUIRE(g_dummy_env);
  const std::string root = otter::test::temp_path("otter_app_git_session_root");
  const std::string config =
      otter::test::temp_path("otter_app_git_session_config");
  std::filesystem::create_directories(root);
  std::filesystem::create_directories(config);
  const Scoped_env_var workspace("OTTER_ROOT", root.c_str());
  const Scoped_env_var config_dir("OTTER_CONFIG_DIR", config.c_str());
  const Scoped_env_var no_config("OTTER_NO_CONFIG", nullptr);
  const Scoped_env_var no_session("OTTER_NO_SESSION", nullptr);

  {
    // No run(): the dashboard is what the loop would enter, and its write
    // gate is a different case. The dock only needs the layout tree.
    App app;
    REQUIRE(app.git_panel_toggle());
    REQUIRE(app.save_session());
  }

  // A leaf naming the lazily created panel would fail apply_session_data's
  // validation and take the whole saved tree with it (every pane collapsing
  // into the primary column), so the write must leave it out.
  const std::string saved =
      otter::test::read_file(otter::app::session_file_for_root(root));
  REQUIRE_FALSE(saved.empty());
  CHECK(saved.find("\"layout\"") != std::string::npos);
  CHECK(saved.find("\"git\"") == std::string::npos);

  std::error_code ec;
  std::filesystem::remove_all(root, ec);
  std::filesystem::remove_all(config, ec);
}

TEST_CASE("git: a changed snapshot redraws, an identical one does not") {
  REQUIRE(g_dummy_env);
  const auto root = make_git_repo("otter_app_git_redraw");
  force_branch_main(root);
  write_repo_file(root / "a.txt", "one");
  commit_all(root, "seed");

  const Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const Scoped_env_var workspace("OTTER_ROOT", root.string().c_str());
  App app;
  pump_service_until(app, [&] {
    return app.git_cache()->get().has_value() &&
           app.git_branch_text() == "main";
  });
  const std::uint64_t first = app.git_display_updates();
  CHECK(first >= 1);

  // Inside the TTL nothing refetches: the counter must not move.
  for (int i = 0; i < 3; ++i) {
    static_cast<void>(app.service_timers_for_test());
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  CHECK(app.git_display_updates() == first);

  // Force one fetch that installs the SAME snapshot: the comparison must
  // swallow it (no redraw).
  const auto submissions = app.git_cache()->submissions();
  app.git_cache()->mark_dirty();
  pump_service_until(app, [&] {
    return app.git_cache()->submissions() > submissions &&
           !app.git_cache()->in_flight();
  });
  CHECK(app.git_display_updates() == first);

  // A new untracked file changes the mark table: the installing tick must
  // report dirty.
  write_repo_file(root / "new.txt", "fresh");
  app.git_cache()->mark_dirty();
  bool redraw = false;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (app.git_display_updates() == first) {
    REQUIRE_MESSAGE(std::chrono::steady_clock::now() < deadline,
                    "redraw pump timed out");
    redraw = app.service_timers_for_test();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  CHECK(app.git_display_updates() == first + 1);
  CHECK(redraw);
}

TEST_CASE("git: a linked worktree names itself in the branch label") {
  REQUIRE(g_dummy_env);
  const auto main_repo = make_git_repo("otter_app_git_wt_label_main");
  REQUIRE(otter::git::run(main_repo,
                          {"-c", "user.email=otter@test", "-c",
                           "user.name=otter", "commit", "--allow-empty", "-m",
                           "seed"},
                          otter::git::k_local_timeout)
              .ok());
  const std::filesystem::path worktree =
      otter::test::fresh_temp_dir("otter_app_git_wt_label");
  std::error_code ec;
  std::filesystem::remove_all(worktree, ec); // worktree add wants it absent
  REQUIRE(otter::git::run(main_repo, {"worktree", "add", worktree.string(),
                                      "HEAD"},
                          otter::git::k_local_timeout)
              .ok());

  const Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const Scoped_env_var workspace("OTTER_ROOT", worktree.string().c_str());
  App app;
  pump_service_until(app, [&] {
    return app.git_cache()->get().has_value() &&
           app.git_branch_text().find(" wt:") != std::string::npos;
  });
  const std::string expected = " wt:" + worktree.filename().string();
  CHECK(app.git_branch_text().find(expected) != std::string::npos);
}

// ---------------------------------------------------------------------------
// git plugin (G-L1): key-trigger replay, the plugin gate and the dashboard
// ---------------------------------------------------------------------------

TEST_CASE("git plugin: the real key press loads, replays and runs the row") {
  REQUIRE(g_dummy_env);
  const Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  otter::test::Leader_guard leader("<space>");
  App app;
  otter::test::hide_files_panel(app);
  // App::run scans the assets; these cases assert the pending set before the
  // loop, so run the established scan explicitly (it re-runs inside run()).
  const auto base = otter::sdl::base_path();
  REQUIRE(base);
  app.script()->loader()->load_all(*base);
  CHECK(app.script()->loader()->pending_count() == 1);

  otter::sdl::push_raw_key(' '); // Space misses every layer -> keys trigger
  otter::sdl::push_raw_key('g'); // replay opened the <leader>g prefix
  otter::sdl::push_raw_key('s'); // executes `git`
  push_save();
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  CHECK(app.script()->loader()->is_loaded("git"));
  CHECK(app.script()->loader()->pending_count() == 0);
  CHECK(
      app.base_keymap().lookup(otter::test::seq_of("<space> g s")).has_value());
  const auto &history = app.notifications().history();
  REQUIRE_FALSE(history.empty());
  CHECK(history.front().text == "git: no repository status available");
}

TEST_CASE("git plugin: OTTER_NO_PLUGIN keeps the kernel UI, drops Lua") {
  REQUIRE(g_dummy_env);
  const auto root = make_git_repo("otter_app_git_plugin_off");
  force_branch_main(root);
  write_repo_file(root / "a.txt", "one\n");
  commit_all(root, "seed");
  write_repo_file(root / "a.txt", "one changed\n"); // unstaged M

  const Scoped_env_var no_git("OTTER_NO_GIT", nullptr);   // real client
  const Scoped_env_var no_plugin("OTTER_NO_PLUGIN", "1"); // plugins off
  const Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  const Scoped_env_var workspace("OTTER_ROOT", root.string().c_str());

  App app;
  pump_service_until(app, [&] {
    return app.git_branch_text() == "main" &&
           app.git_mark_at(root / "a.txt") == 'M';
  });
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  app.pump_frame_for_test();
  CHECK(app.drawn_git_branch().rfind("main", 0) == 0);

  // The Lua action surface is absent; the kernel UI above kept working.
  CHECK(app.script()->loader()->pending_count() == 0);
  CHECK_FALSE(app.script()->loader()->is_loaded("git"));
  CHECK(app.commands().find_by_name("git") == nullptr);
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script("NO_PLUGIN_GIT = otter.command.execute('git')");
  CHECK_FALSE(view["NO_PLUGIN_GIT"].get<bool>());
}

TEST_CASE("git plugin: the undo commands register and bind under the leader") {
  REQUIRE(g_dummy_env);
  const auto root = make_git_repo("otter_app_git_undo_commands");
  force_branch_main(root);
  write_repo_file(root / "a.txt", "one\n");
  commit_all(root, "seed");

  const Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  const Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  const Scoped_env_var no_session("OTTER_NO_SESSION", nullptr);
  const Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", nullptr);
  const Scoped_env_var no_res("OTTER_RESOURCE_DIR", nullptr);
  otter::test::Leader_guard leader("<space>");
  const Scoped_env_var workspace("OTTER_ROOT", root.string().c_str());

  App app;
  const auto base = otter::sdl::base_path();
  REQUIRE(base);
  app.script()->loader()->load_all(*base);
  pump_service_until(app, [&] {
    return app.script()->loader()->is_loaded("git") &&
           cache_bound_to(app, root);
  });

  const auto *undo = app.commands().find_by_name("git_undo");
  REQUIRE(undo != nullptr);
  const auto *redo = app.commands().find_by_name("git_redo");
  REQUIRE(redo != nullptr);
  CHECK(app.base_keymap().lookup(otter::test::seq_of("<space> g u")).value() ==
        undo->id);
  CHECK(app.base_keymap().lookup(otter::test::seq_of("<space> g U")).value() ==
        redo->id);
  const auto *rebase = app.commands().find_by_name("git_rebase_branch");
  REQUIRE(rebase != nullptr);
  const auto *abort = app.commands().find_by_name("git_rebase_abort");
  REQUIRE(abort != nullptr);
  CHECK(app.base_keymap().lookup(otter::test::seq_of("<space> g o")).value() ==
        rebase->id);
  CHECK(app.base_keymap().lookup(otter::test::seq_of("<space> g O")).value() ==
        abort->id);
  sol::state_view view(app.script()->lua_state()->raw());
  CHECK(view["otter"]["git"]["undo_mode"].get<std::string>() == "soft");
}

TEST_CASE("git plugin: dashboard cold status degrades cleanly") {
  REQUIRE(g_dummy_env);
  const auto root = make_git_repo("otter_app_git_dashboard_cold");
  force_branch_main(root);
  write_repo_file(root / "a.txt", "a\n");
  commit_all(root, "seed");

  const Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  const Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  const Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", nullptr);
  const Scoped_env_var no_session("OTTER_NO_SESSION", nullptr);
  const Scoped_env_var no_res("OTTER_RESOURCE_DIR", nullptr);
  otter::test::Leader_guard leader("<space>");
  const Scoped_env_var workspace("OTTER_ROOT", root.string().c_str());

  App app;
  // This case never runs the loop; scan the assets here so the on_git_repo
  // trigger can load the pending plugin during the discovery pump.
  const auto base = otter::sdl::base_path();
  REQUIRE(base);
  app.script()->loader()->load_all(*base);
  app.enter_dashboard(false); // main.cpp does this, not the constructor
  REQUIRE(app.dashboard_active());

  // Discovery installs, but the dashboard suppresses status consumption.
  pump_service_until(app, [&] {
    return app.git_install_count() >= 1 && cache_bound_to(app, root);
  });
  CHECK_FALSE(app.git_cache()->get().has_value());

  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script("assert(otter.command.execute('git') == true)");
  const auto &history = app.notifications().history();
  REQUIRE_FALSE(history.empty());
  CHECK(history.front().text == "git: no repository status available");
}

// -- generated buffers (phase 18, V3a) --------------------------------------

TEST_CASE("open_buffer_text opens a named generated buffer read-only") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string name = "a/example.txt (HEAD)";
  const std::string text = "alpha\nbeta\ngamma\n";

  REQUIRE(app.open_buffer_text(name, text, /*read_only=*/true));

  CHECK(app.tab_count() == 2); // the seed tab survives; the buffer appends
  CHECK(app.active_tab_index() == 1);
  CHECK(app.tab_display_name(1) == name);
  CHECK(otter::test::text_of(app.document()) == text);
  CHECK(app.editor().read_only());
  CHECK_FALSE(app.document().modified());
  CHECK(app.session_path().empty());
  CHECK(app.tab_path(1).empty());
  CHECK_FALSE(app.tab_dirty(1));
  // The user's original tab stays untouched behind it.
  CHECK_FALSE(app.tab_document(0).modified());
}

TEST_CASE("a generated buffer rejects typed input and save") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string text = "alpha\nbeta\n";
  REQUIRE(app.open_buffer_text("b/example.txt (worktree)", text, true));

  // Save is refused before any path/dialog exists.
  otter::test::run_command(app, "save_file");
  CHECK(app.status_notice() == "Read-only buffer");
  CHECK(app.popup_count() == 0);
  CHECK(app.session_path().empty());

  // A typed event through the loop is a rejected no-op. run() is the
  // window-creating path the event loop needs (pump_frame_for_test alone
  // assumes run() already built one).
  otter::sdl::push_text_input("X");
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  CHECK(otter::test::text_of(app.document()) == text);
  CHECK_FALSE(app.document().modified());
  CHECK_FALSE(app.editor().on_text_input("Y"));
  // No journal entries backed the generated body, so undo is a no-op too.
  CHECK_FALSE(app.editor().undo());
  CHECK(otter::test::text_of(app.document()) == text);
}

TEST_CASE("a generated buffer closes clean with no card") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.open_buffer_text("a/generated (index)", "x\n", true));
  REQUIRE(app.tab_count() == 2);
  REQUIRE_FALSE(app.tab_dirty(1));

  CHECK(app.close_tab(1));
  CHECK(app.tab_count() == 1);
  CHECK(app.popup_count() == 0); // no unsaved-changes card
}

TEST_CASE("two open_buffer_text calls make independent tabs") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.open_buffer_text("same name", "one\n", true));
  REQUIRE(app.open_buffer_text("same name", "two\n", true));

  CHECK(app.tab_count() == 3); // seed + two generated buffers
  CHECK(app.tab_display_name(1) == "same name");
  CHECK(app.tab_display_name(2) == "same name");
  CHECK(otter::test::text_of(app.tab_document(1)) == "one\n");
  CHECK(otter::test::text_of(app.tab_document(2)) == "two\n");
  CHECK(app.active_tab_index() == 2);
}

TEST_CASE("a generated buffer stays out of the session file") {
  REQUIRE(g_dummy_env);
  // The suite's headless env turns sessions off; this case pins its own
  // config dir and opts back in before constructing the App.
  const Scoped_env_var session_on("OTTER_NO_SESSION", nullptr);
  const std::string config =
      otter::test::fresh_temp_dir("otter_generated_session_config");
  std::filesystem::create_directories(config);
  const Scoped_env_var config_dir("OTTER_CONFIG_DIR", config.c_str());
  const std::string root =
      otter::test::fresh_temp_dir("otter_generated_session_root");
  std::filesystem::create_directories(root);
  const Scoped_env_var workspace("OTTER_ROOT", root.c_str());

  {
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.open_buffer_text("a/file (HEAD)", "alpha\n", true));
    REQUIRE(app.save_session());
    const std::string json = otter::test::read_file(app.session_file_path());
    CHECK(json.find("a/file (HEAD)") == std::string::npos);
    CHECK(json.find("alpha") == std::string::npos);
  }
  {
    App app;
    otter::test::hide_files_panel(app);
    app.restore_session(); // no row resurrects the generated buffer
    CHECK(app.tab_count() == 1);
    CHECK_FALSE(app.editor().read_only());
  }
}

TEST_CASE("a generated buffer refuses the Lua doc-write surface") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string text = "alpha\nbeta\n";
  REQUIRE(app.open_buffer_text("a/lua (HEAD)", text, true));

  sol::state_view view(app.script()->lua_state()->raw());
  // otter.buffer.* and the doc usertype share checked_writable: a rule or a
  // built-in command (org todo cycling, checkbox toggling) that writes the
  // document directly must be refused exactly like typing.
  const sol::protected_function_result inserted = view.safe_script(
      "otter.buffer.insert(0, 'X')", sol::script_pass_on_error);
  CHECK_FALSE(inserted.valid());
  const sol::protected_function_result erased =
      view.safe_script("otter.buffer.erase(0, 1)", sol::script_pass_on_error);
  CHECK_FALSE(erased.valid());
  CHECK(otter::test::text_of(app.document()) == text);
  CHECK_FALSE(app.document().modified());
}

TEST_CASE("a generated buffer refuses save-as before the dialog") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.open_buffer_text("b/pick (worktree)", "x\n", true));

  otter::test::run_command(app, "save_file_as");
  CHECK(app.status_notice() == "Read-only buffer");
  CHECK(app.popup_count() == 0);
}

TEST_CASE("opening a file never consumes a generated buffer") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string path =
      otter::test::write_file("otter_generated_open.txt", "file\n");
  REQUIRE(app.open_buffer_text("a/gen (HEAD)", "gen\n", true));
  REQUIRE(app.tab_count() == 2);

  // The generated tab is content, not the startup placeholder: the file
  // appends instead of replacing it, and the fresh tab is editable (the
  // read-only latch belongs to the buffer, not the slot).
  REQUIRE(app.load_file(path));
  CHECK(app.tab_count() == 3);
  CHECK(app.tab_display_name(1) == "a/gen (HEAD)");
  CHECK(app.tab_path(1).empty());
  CHECK(app.tab_path(2) == path);
  CHECK(app.active_tab_index() == 2);
  CHECK_FALSE(app.editor().read_only());
  CHECK(app.editor().on_text_input("Z")); // the new file takes edits
  CHECK(otter::test::text_of(app.document()) == "Zfile\n");
}

TEST_CASE("on_tab_opened fires for a generated buffer") {
  REQUIRE(g_dummy_env);
  App app;
  otter::test::hide_files_panel(app);
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    GEN_OPENED = 0
    GEN_PATH = "unset"
    otter.hook.add("on_tab_opened", function(path)
      GEN_OPENED = GEN_OPENED + 1
      GEN_PATH = path
    end)
  )lua");

  REQUIRE(app.open_buffer_text("a/hook (HEAD)", "h\n", true));
  CHECK(view["GEN_OPENED"].get<int>() == 1);
  CHECK(view["GEN_PATH"].get<std::string>().empty());
}

// -- diff split view (phase 18, V3b) ---------------------------------------

namespace {

// A repository with one committed file the case then modifies, and the App
// pointed at it with the git kernel on. The service pump waits for the
// discovery install so open_diff() has a bound root.
struct Diff_repo {
  std::filesystem::path root;
  otter::test::Scoped_env_var no_git{"OTTER_NO_GIT", nullptr};
  otter::test::Scoped_env_var workspace;

  explicit Diff_repo(const std::string &name)
      : root(make_git_repo(name)),
        workspace("OTTER_ROOT", root.string().c_str()) {}
};

} // namespace

TEST_CASE("diff view: a worktree range opens two read-only side tabs") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_diff_worktree");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\ntwo\nthree\n");
  commit_all(repo.root, "base");
  write_repo_file(repo.root / "a.txt", "one\nTWO\nthree\n");

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] { return cache_bound_to(app, repo.root); });

  REQUIRE(app.open_diff("a.txt", otter::git::Diff_range::worktree_vs_index));
  pump_service_until(app, [&] { return app.diff_pair_count() == 1; });

  // The split made a second pane; the LEFT (original) pane is focused last
  // and holds the user's tab plus the old side.
  CHECK(app.editor_pane_count() == 2);
  CHECK(app.tab_count() == 2);
  CHECK(app.active_tab_index() == 1);
  CHECK(app.tab_display_name(0) == "Untitled"); // the user's tab survives
  CHECK(app.tab_display_name(1) == "a/a.txt (index)");
  CHECK(otter::test::text_of(app.tab_document(1)) == "one\ntwo\nthree\n");
  CHECK(app.tab_path(1).empty());
  CHECK(app.editor().read_only());

  otter::test::run_command(app, "window_next");
  CHECK(app.tab_count() == 2);
  CHECK(app.active_tab_index() == 1);
  CHECK(app.tab_display_name(1) == "b/a.txt (worktree)");
  CHECK(otter::test::text_of(app.tab_document(1)) == "one\nTWO\nthree\n");
  CHECK(app.editor().read_only());
}

TEST_CASE("diff view: scrolling the anchor maps through the hunk") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_diff_scroll");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "s.txt",
                  "l1\nl2\nl3\nl4\nl5\nl6\nl7\nl8\nl9\nl10\n");
  commit_all(repo.root, "base");
  // Delete line 4: every line after it shifts up by one on the new side.
  write_repo_file(repo.root / "s.txt", "l1\nl2\nl3\nl5\nl6\nl7\nl8\nl9\nl10\n");

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] { return cache_bound_to(app, repo.root); });
  REQUIRE(app.open_diff("s.txt", otter::git::Diff_range::worktree_vs_index));
  pump_service_until(app, [&] { return app.diff_pair_count() == 1; });

  // Old line 9 (0-based 8) is after the hunk: new line 8 (0-based 7).
  app.editor_panel_at(0).set_scroll_anchor({8, 0});
  app.after_view_scroll_for_test();
  CHECK(app.editor_panel_at(1).scroll_anchor().line == 7);

  // A context line INSIDE the hunk pairs 1:1 (old l3 = new l3).
  app.editor_panel_at(0).set_scroll_anchor({2, 0});
  app.after_view_scroll_for_test();
  CHECK(app.editor_panel_at(1).scroll_anchor().line == 2);

  // The deleted line anchors at the deletion point: old l4 -> new l4 (l5).
  app.editor_panel_at(0).set_scroll_anchor({3, 0});
  app.after_view_scroll_for_test();
  CHECK(app.editor_panel_at(1).scroll_anchor().line == 3);

  // The reverse direction: new line 8 maps back to old line 9.
  otter::test::run_command(app, "window_next");
  app.editor_panel_at(1).set_scroll_anchor({7, 0});
  app.after_view_scroll_for_test();
  CHECK(app.editor_panel_at(0).scroll_anchor().line == 8);
}

TEST_CASE("diff view: an added file has an empty left side") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_diff_added");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "base.txt", "base\n");
  commit_all(repo.root, "base");
  write_repo_file(repo.root / "new.txt", "new\n");
  REQUIRE(otter::git::run(repo.root, {"add", "new.txt"},
                          otter::git::k_local_timeout)
              .ok());

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] { return cache_bound_to(app, repo.root); });
  REQUIRE(app.open_diff("new.txt", otter::git::Diff_range::worktree_vs_head));
  pump_service_until(app, [&] { return app.diff_pair_count() == 1; });

  CHECK(app.tab_display_name(1) == "a/ (HEAD)");
  CHECK(otter::test::text_of(app.tab_document(1)).empty());
  otter::test::run_command(app, "window_next");
  CHECK(app.tab_display_name(1) == "b/new.txt (worktree)");
  CHECK(otter::test::text_of(app.tab_document(1)) == "new\n");
}

TEST_CASE("diff view: a deleted file has an empty right side") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_diff_deleted");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "gone.txt", "gone\n");
  commit_all(repo.root, "base");
  std::error_code ec;
  std::filesystem::remove(repo.root / "gone.txt", ec);
  REQUIRE_FALSE(ec);

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] { return cache_bound_to(app, repo.root); });
  REQUIRE(app.open_diff("gone.txt", otter::git::Diff_range::worktree_vs_index));
  pump_service_until(app, [&] { return app.diff_pair_count() == 1; });

  CHECK(app.tab_display_name(1) == "a/gone.txt (index)");
  CHECK(otter::test::text_of(app.tab_document(1)) == "gone\n");
  otter::test::run_command(app, "window_next");
  CHECK(app.tab_display_name(1) == "b/ (worktree)");
  CHECK(otter::test::text_of(app.tab_document(1)).empty());
}

TEST_CASE("diff view: a binary change posts a notice and opens no tabs") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_diff_binary");
  force_branch_main(repo.root);
  const std::string first("ab\0cd\n", 6);
  const std::string second("ab\0XY\n", 6);
  write_repo_file(repo.root / "bin.dat", first);
  commit_all(repo.root, "base");
  write_repo_file(repo.root / "bin.dat", second);

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] { return cache_bound_to(app, repo.root); });
  REQUIRE(app.open_diff("bin.dat", otter::git::Diff_range::worktree_vs_index));
  pump_service_until(app,
                     [&] { return app.status_notice() == "Binary file: bin.dat"; });
  CHECK(app.editor_pane_count() == 1);
  CHECK(app.tab_count() == 1);
  CHECK(app.diff_pair_count() == 0);
}

TEST_CASE("diff view: a clean file posts No changes and opens no tabs") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_diff_clean");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "clean.txt", "same\n");
  commit_all(repo.root, "base");

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] { return cache_bound_to(app, repo.root); });
  REQUIRE(app.open_diff("clean.txt",
                        otter::git::Diff_range::worktree_vs_index));
  pump_service_until(app, [&] {
    return app.status_notice() == "No changes: clean.txt";
  });
  CHECK(app.editor_pane_count() == 1);
  CHECK(app.tab_count() == 1);
  CHECK(app.diff_pair_count() == 0);
}

TEST_CASE("diff view: reopening re-focuses, a dead side rebuilds the pair") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_diff_reopen");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "r.txt", "one\ntwo\n");
  commit_all(repo.root, "base");
  write_repo_file(repo.root / "r.txt", "one\nTWO\n");

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] { return cache_bound_to(app, repo.root); });
  REQUIRE(app.open_diff("r.txt", otter::git::Diff_range::worktree_vs_index));
  pump_service_until(app, [&] { return app.diff_pair_count() == 1; });
  REQUIRE(app.editor_pane_count() == 2);
  REQUIRE(app.tab_count() == 2);

  // Identical (path, range): no duplicate tabs, no extra pane.
  CHECK(app.open_diff("r.txt", otter::git::Diff_range::worktree_vs_index));
  CHECK(app.editor_pane_count() == 2);
  CHECK(app.tab_count() == 2);
  CHECK(app.active_tab_index() == 1);
  CHECK(app.tab_display_name(1) == "a/r.txt (index)");
  CHECK(app.diff_pair_count() == 1);

  // Close one side: the pair prunes, and the next open builds a fresh one
  // in the SAME split (the right pane is reused, never nested).
  REQUIRE(app.close_tab(1));
  CHECK(app.diff_pair_count() == 0);
  CHECK(app.open_diff("r.txt", otter::git::Diff_range::worktree_vs_index));
  pump_service_until(app, [&] { return app.diff_pair_count() == 1; });
  CHECK(app.editor_pane_count() == 2); // reused pane, no nested split
  CHECK(app.tab_count() == 2);
  CHECK(app.active_tab_index() == 1);
  CHECK(app.tab_display_name(1) == "a/r.txt (index)");
  CHECK(otter::test::text_of(app.tab_document(1)) == "one\ntwo\n");

  // The surviving side of the dead pair was retired: the reused right pane
  // holds the carried user tab plus exactly one side, not a stack of stale
  // snapshots.
  otter::test::run_command(app, "window_next");
  CHECK(app.tab_count() == 2);
  CHECK(app.tab_display_name(app.active_tab_index()) ==
        "b/r.txt (worktree)");
  otter::test::run_command(app, "window_next"); // back to the left pane

  // A second cycle behaves identically: repeated open/close never
  // accumulates panes or generated tabs.
  REQUIRE(app.close_tab(1));
  CHECK(app.open_diff("r.txt", otter::git::Diff_range::worktree_vs_index));
  pump_service_until(app, [&] { return app.diff_pair_count() == 1; });
  CHECK(app.editor_pane_count() == 2);
  CHECK(app.tab_count() == 2);
}

TEST_CASE("diff view: neither side lands in the session file") {
  REQUIRE(g_dummy_env);
  const Scoped_env_var session_on("OTTER_NO_SESSION", nullptr);
  const std::string config =
      otter::test::fresh_temp_dir("otter_diff_session_config");
  std::filesystem::create_directories(config);
  const Scoped_env_var config_dir("OTTER_CONFIG_DIR", config.c_str());
  Diff_repo repo("otter_app_diff_session");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "s.txt", "one\ntwo\n");
  commit_all(repo.root, "base");
  write_repo_file(repo.root / "s.txt", "one\nTWO\n");

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] { return cache_bound_to(app, repo.root); });
  REQUIRE(app.open_diff("s.txt", otter::git::Diff_range::worktree_vs_index));
  pump_service_until(app, [&] { return app.diff_pair_count() == 1; });
  REQUIRE(app.save_session());
  const std::string json =
      otter::test::read_file(app.session_file_path());
  CHECK(json.find("a/s.txt (index)") == std::string::npos);
  CHECK(json.find("b/s.txt (worktree)") == std::string::npos);
}

TEST_CASE("diff view: an identical request in flight is not queued twice") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_diff_dedupe");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "d.txt", "one\n");
  commit_all(repo.root, "base");
  write_repo_file(repo.root / "d.txt", "ONE\n");

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] { return cache_bound_to(app, repo.root); });
  // Both calls land before the service tick reads the settled diff: the
  // second must ride the queued build, not start another split.
  REQUIRE(app.open_diff("d.txt", otter::git::Diff_range::worktree_vs_index));
  REQUIRE(app.open_diff("d.txt", otter::git::Diff_range::worktree_vs_index));
  pump_service_until(app, [&] { return app.diff_pair_count() == 1; });

  CHECK(app.diff_pair_count() == 1);
  CHECK(app.editor_pane_count() == 2); // one split, not two
  CHECK(app.tab_count() == 2);         // one side tab per pane
}

TEST_CASE("diff view: a workspace switch retires the old pair") {
  REQUIRE(g_dummy_env);
  const auto root_a = make_git_repo("otter_app_diff_switch_a");
  force_branch_main(root_a);
  write_repo_file(root_a / "s.txt", "A-index\n");
  commit_all(root_a, "base a");
  write_repo_file(root_a / "s.txt", "A-work\n");
  const auto root_b = make_git_repo("otter_app_diff_switch_b");
  force_branch_main(root_b);
  write_repo_file(root_b / "s.txt", "B-index\n");
  commit_all(root_b, "base b");
  write_repo_file(root_b / "s.txt", "B-work\n");

  const otter::test::Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const otter::test::Scoped_env_var workspace("OTTER_ROOT",
                                              root_a.string().c_str());
  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] { return cache_bound_to(app, root_a); });
  REQUIRE(app.open_diff("s.txt", otter::git::Diff_range::worktree_vs_index));
  pump_service_until(app, [&] { return app.diff_pair_count() == 1; });
  REQUIRE(app.tab_display_name(app.active_tab_index()) == "a/s.txt (index)");
  REQUIRE(otter::test::text_of(app.document()) == "A-index\n");

  // The old pair shows the old repository: it must not answer the same
  // request in the new workspace. The fresh pair reads the new index.
  REQUIRE(app.set_workspace(root_b));
  pump_service_until(app, [&] { return cache_bound_to(app, root_b); });
  CHECK(app.diff_pair_count() == 0); // stale pair retired by the prune
  REQUIRE(app.open_diff("s.txt", otter::git::Diff_range::worktree_vs_index));
  pump_service_until(app, [&] { return app.diff_pair_count() == 1; });
  CHECK(app.tab_display_name(app.active_tab_index()) == "a/s.txt (index)");
  CHECK(otter::test::text_of(app.document()) == "B-index\n");
  CHECK(app.document().modified() == false);
  CHECK(app.editor().read_only());
}

// -- git panel (phase 18, V2a) ---------------------------------------------

TEST_CASE("git panel: the toggle docks left of the editor and shows rows") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_git_panel_rows");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\n");
  write_repo_file(repo.root / "staged.txt", "s\n");
  commit_all(repo.root, "base");
  write_repo_file(repo.root / "staged.txt", "s staged\n");
  REQUIRE(otter::git::run(repo.root, {"add", "staged.txt"},
                          otter::git::k_local_timeout)
              .ok());
  write_repo_file(repo.root / "a.txt", "one changed\n"); // unstaged
  write_repo_file(repo.root / "new.txt", "n\n");          // untracked

  App app; // the files sidebar stays visible: the default docking shape
  pump_service_until(app, [&] {
    return cache_bound_to(app, repo.root) &&
           app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  pump_service_until(app, [&] { return view->rows().size() == 5; });

  CHECK(view->tabs().size() == 7);
  CHECK(view->tabs().front() == "Status");
  REQUIRE(view->rows().size() == 5);
  CHECK(view->rows()[0].text == "Staged (1)");
  CHECK(view->rows()[1].text == "M  staged.txt");
  CHECK(view->rows()[2].text == "Unstaged (2)");
  CHECK(view->rows()[3].path == "a.txt");
  CHECK(view->rows()[4].path == "new.txt");
  CHECK(view->selected() == 1); // the first file row, not the header

  // Docked between the files sidebar and the editor column, spanning the
  // FULL height (a leaf split inside the column would only be as tall as
  // the editor).
  const otter::ui::Rect files_rect = panel_of(app, "files")->rect();
  const otter::ui::Rect git_rect = panel_of(app, "git")->rect();
  const otter::ui::Rect editor_rect = panel_of(app, "editor")->rect();
  CHECK_FALSE(git_rect.empty());
  CHECK(files_rect.x + files_rect.w <= git_rect.x + 0.5f);
  CHECK(git_rect.x + git_rect.w <= editor_rect.x + 0.5f);
  CHECK(git_rect.y == doctest::Approx(files_rect.y));
  CHECK(git_rect.h == doctest::Approx(files_rect.h));

  // A visible sibling below the editor (the output log) keeps the panel
  // full-height while the editor shrinks.
  REQUIRE(app.set_panel_visible("output", true));
  const otter::ui::Rect git_wide = panel_of(app, "git")->rect();
  const otter::ui::Rect editor_shrunk = panel_of(app, "editor")->rect();
  CHECK(editor_shrunk.h < git_wide.h);
  CHECK(git_wide.h == doctest::Approx(panel_of(app, "files")->rect().h));

  // The terminal-toggle shape: focused+visible hides, then shows again.
  REQUIRE(app.git_panel_toggle());
  CHECK_FALSE(panel_of(app, "git")->visible());
  REQUIRE(app.git_panel_toggle());
  CHECK(panel_of(app, "git")->visible());
  CHECK(app.focus_manager().focus() == panel_of(app, "git"));
}

TEST_CASE("git panel: selection skips headers and activation opens the diff") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_git_panel_activate");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\n");
  write_repo_file(repo.root / "staged.txt", "s\n");
  commit_all(repo.root, "base");
  write_repo_file(repo.root / "staged.txt", "s staged\n");
  REQUIRE(otter::git::run(repo.root, {"add", "staged.txt"},
                          otter::git::k_local_timeout)
              .ok());
  write_repo_file(repo.root / "a.txt", "one changed\n");

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] {
    return cache_bound_to(app, repo.root) &&
           app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  pump_service_until(app, [&] { return view->rows().size() == 4; });
  REQUIRE(view->selected() == 1);

  // Enter on the staged row compares the index against HEAD.
  otter::test::run_command(app, "list_activate");
  pump_service_until(app, [&] { return app.diff_pair_count() == 1; });
  CHECK(app.tab_display_name(app.active_tab_index()) ==
        "a/staged.txt (HEAD)");
  CHECK(otter::test::text_of(app.document()) == "s\n");

  // Focus back to the panel and move to the unstaged row: Enter now
  // compares the worktree against the index.
  REQUIRE(app.focus_manager().set_focus("git"));
  otter::test::run_command(app, "list_next"); // staged -> a.txt, skipping hdr
  REQUIRE(view->rows()[view->selected()].path == "a.txt");
  otter::test::run_command(app, "list_activate");
  pump_service_until(app, [&] { return app.diff_pair_count() == 2; });
  CHECK(app.tab_display_name(app.active_tab_index()) == "a/a.txt (index)");
  CHECK(otter::test::text_of(app.document()) == "one\n");
}

TEST_CASE("git panel: empty states cover a clean repo and no repository") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_git_panel_empty");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\n");
  commit_all(repo.root, "base");

  {
    App app;
    otter::test::hide_files_panel(app);
    pump_service_until(app, [&] {
      return cache_bound_to(app, repo.root) &&
             app.git_cache()->get().has_value();
    });
    REQUIRE(app.git_panel_toggle());
    auto *view = app.git_panel_view();
    REQUIRE(view != nullptr);
    pump_service_until(app, [&] { return view->empty_text().size() > 0; });
    CHECK(view->rows().empty());
    CHECK(view->empty_text() == "Working tree clean");
  }
  {
    // A workspace that is not a repository: the panel still toggles and
    // says so without a client or a snapshot.
    const std::string plain =
        otter::test::fresh_temp_dir("otter_app_git_panel_nonrepo");
    std::filesystem::create_directories(plain);
    const otter::test::Scoped_env_var workspace("OTTER_ROOT", plain.c_str());
    App app;
    otter::test::hide_files_panel(app);
    pump_service_until(app, [&] { return app.git_install_count() >= 1; });
    REQUIRE(app.git_panel_toggle());
    auto *view = app.git_panel_view();
    REQUIRE(view != nullptr);
    pump_service_until(app, [&] { return view->empty_text().size() > 0; });
    CHECK(view->rows().empty());
    CHECK(view->empty_text() == "No repository");
  }
}

TEST_CASE("git panel: a refreshed snapshot keeps the selected path") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_git_panel_refresh");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "a\n");
  write_repo_file(repo.root / "b.txt", "b\n");
  commit_all(repo.root, "base");
  write_repo_file(repo.root / "a.txt", "a changed\n");
  write_repo_file(repo.root / "b.txt", "b changed\n");

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] {
    return cache_bound_to(app, repo.root) &&
           app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  pump_service_until(app, [&] { return view->rows().size() == 3; });

  otter::test::run_command(app, "list_next"); // a.txt -> b.txt
  REQUIRE(view->rows()[view->selected()].path == "b.txt");

  write_repo_file(repo.root / "c.txt", "c\n");
  app.git_cache()->mark_dirty();
  pump_service_until(app, [&] {
    return app.git_cache()->get() &&
           app.git_cache()->get()->files.size() == 3;
  });
  pump_service_until(app, [&] { return view->rows().size() == 4; });
  CHECK(view->rows()[view->selected()].path == "b.txt");
}

TEST_CASE("git panel: the C++ default keys drive the focused list") {
  REQUIRE(g_dummy_env); // the suite runs with OTTER_NO_PLUGIN=1
  Diff_repo repo("otter_app_git_panel_keys");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "a\n");
  write_repo_file(repo.root / "b.txt", "b\n");
  commit_all(repo.root, "base");
  write_repo_file(repo.root / "a.txt", "a changed\n");
  write_repo_file(repo.root / "b.txt", "b changed\n");

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] {
    return cache_bound_to(app, repo.root) &&
           app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  pump_service_until(app, [&] { return app.git_panel_view()->rows().size() == 3; });
  const std::size_t before = app.git_panel_view()->selected();

  otter::sdl::push_raw_key('j');
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  // The panel layer's C++ defaults (bind_default_keys) moved the selection
  // without any Lua loaded.
  CHECK(app.git_panel_view() != nullptr);
  CHECK(app.git_panel_view()->rows()[app.git_panel_view()->selected()].path ==
        "b.txt");
  CHECK(app.git_panel_view()->selected() != before);
}

TEST_CASE("git panel: an untracked row opens an empty-vs-worktree pair") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_git_panel_untracked");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "a\n");
  commit_all(repo.root, "base");
  write_repo_file(repo.root / "new.txt", "n\n");            // untracked file
  write_repo_file(repo.root / "dir" / "x.txt", "x\n");      // untracked dir

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] {
    return cache_bound_to(app, repo.root) &&
           app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  pump_service_until(app, [&] { return view->rows().size() == 3; });
  REQUIRE(view->rows()[1].path == "dir/");
  REQUIRE(view->rows()[2].path == "new.txt");

  // An untracked directory row is a notice, never a diff.
  REQUIRE(view->selected() == 1);
  otter::test::run_command(app, "list_activate");
  CHECK(app.status_notice() == "Untracked directory: dir/");
  CHECK(app.diff_pair_count() == 0);

  // The untracked file diffs as empty vs its worktree bytes.
  otter::test::run_command(app, "list_next");
  REQUIRE(view->rows()[view->selected()].path == "new.txt");
  otter::test::run_command(app, "list_activate");
  pump_service_until(app, [&] { return app.diff_pair_count() == 1; });
  CHECK(app.tab_display_name(app.active_tab_index()) == "a/ (index)");
  CHECK(otter::test::text_of(app.document()).empty());
  otter::test::run_command(app, "window_next");
  CHECK(app.tab_display_name(app.active_tab_index()) ==
        "b/new.txt (worktree)");
  CHECK(otter::test::text_of(app.document()) == "n\n");
}

TEST_CASE("git panel: a destroyed panel recreates with fresh rows") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_git_panel_destroy");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "a\n");
  commit_all(repo.root, "base");
  write_repo_file(repo.root / "a.txt", "a changed\n");

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] {
    return cache_bound_to(app, repo.root) &&
           app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  pump_service_until(app, [&] { return app.git_panel_view()->rows().size() == 2; });
  const std::string panel_id(panel_of(app, "git")->id());
  CHECK(panel_id == "git");

  REQUIRE(app.destroy_panel("git"));
  CHECK(app.git_panel_view() == nullptr);

  // Recreated lazily: same id, rows rebuilt at once, re-docked (a non-empty
  // rect), not a blank view.
  REQUIRE(app.git_panel_toggle());
  REQUIRE(app.git_panel_view() != nullptr);
  CHECK(app.git_panel_view()->rows().size() == 2);
  CHECK_FALSE(panel_of(app, "git")->rect().empty());
}

TEST_CASE("git panel: a layout swap that omits it resets the dock") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_git_panel_layout_set");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "a\n");
  commit_all(repo.root, "base");
  write_repo_file(repo.root / "a.txt", "a changed\n");

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] {
    return cache_bound_to(app, repo.root) &&
           app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  pump_service_until(app, [&] { return app.git_panel_view()->rows().size() == 2; });

  // otter.layout.set replaces the tree: the omitted git panel goes hidden
  // and the next toggle re-docks it instead of focusing an empty slot.
  app.set_panel_layout(otter::app::make_default_panel_layout());
  CHECK_FALSE(panel_of(app, "git")->visible());
  CHECK(panel_of(app, "git")->rect().empty());
  REQUIRE(app.git_panel_toggle());
  CHECK(panel_of(app, "git")->visible());
  CHECK_FALSE(panel_of(app, "git")->rect().empty());
}

// -- git panel tabs (phase 18, V2b-1) --------------------------------------

namespace {

// The name of the git panel's active tab.
std::string git_panel_tab_name(const otter::ui::Git_view &view) {
  return view.tabs()[view.active_tab()];
}

// Forward-step the git panel to the named tab through its own command (the
// key path is covered by the tab-strip case). The strip is walked at most
// once: a name that is not in it fails the case instead of spinning.
void git_panel_go_to(App &app, std::string_view name) {
  otter::ui::Git_view *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  const std::size_t count = view->tabs().size();
  for (std::size_t step = 0; step < count; ++step) {
    if (git_panel_tab_name(*view) == name)
      return;
    otter::test::run_command(app, "git_panel_next_tab");
  }
  REQUIRE(git_panel_tab_name(*view) == name);
}

} // namespace

TEST_CASE("git panel: the tab strip switches and wraps through the C++ keys") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_git_panel_tabs");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "a\n");
  commit_all(repo.root, "base");

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] {
    return cache_bound_to(app, repo.root) &&
           app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  REQUIRE(view->tabs().size() == 7);
  CHECK(view->tabs()[0] == "Status");
  CHECK(view->tabs()[1] == "Branches");
  CHECK(view->tabs()[2] == "Tags");
  CHECK(view->tabs()[3] == "Remotes");
  CHECK(view->tabs()[4] == "History");
  CHECK(view->tabs()[5] == "Stash");
  CHECK(view->tabs()[6] == "Worktrees");
  CHECK(view->active_tab() == 0);
  CHECK(app.git_panel_active_tab() == 0);

  // `]` alone advances to Branches.
  otter::sdl::push_raw_key(']');
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  CHECK(git_panel_tab_name(*view) == "Branches");
  CHECK(app.git_panel_active_tab() == view->active_tab());

  // shift-<tab> retreats back to Status.
  otter::sdl::push_raw_key(otter::key::kTab, /*shift=*/true);
  app.pump_frame_for_test();
  CHECK(git_panel_tab_name(*view) == "Status");

  // A backward step from the first tab wraps to the last one.
  otter::sdl::push_raw_key('[');
  app.pump_frame_for_test();
  CHECK(git_panel_tab_name(*view) == "Worktrees");
  CHECK(app.git_panel_active_tab() == view->active_tab());

  // <tab> wraps forward from the last tab back to the first.
  otter::sdl::push_raw_key(otter::key::kTab);
  app.pump_frame_for_test();
  CHECK(git_panel_tab_name(*view) == "Status");
  CHECK(app.git_panel_active_tab() == 0);

  // `]` wraps through every other tab, then back to the first.
  for (const char *expect : {"Branches", "Tags", "Remotes", "History", "Stash",
                             "Worktrees"}) {
    otter::sdl::push_raw_key(']');
    app.pump_frame_for_test();
    CHECK(git_panel_tab_name(*view) == expect);
  }
  otter::sdl::push_raw_key(']');
  app.pump_frame_for_test();
  CHECK(git_panel_tab_name(*view) == "Status");
}

TEST_CASE("git panel: the Branches tab lists local refs with the current "
          "marker") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_git_panel_branches");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "a\n");
  commit_all(repo.root, "base");
  REQUIRE(otter::git::run(repo.root, {"checkout", "-q", "-b", "feature"},
                          otter::git::k_local_timeout)
              .ok());
  write_repo_file(repo.root / "f.txt", "f\n");
  commit_all(repo.root, "feature");
  // A remote-tracking ref the list must skip, and an upstream the main row
  // must suffix with its short name. `git branch` only accepts the upstream
  // once a remote of that name is configured.
  REQUIRE(otter::git::run(repo.root, {"remote", "add", "origin",
                                      "otter-app-origin.git"},
                          otter::git::k_local_timeout)
              .ok());
  REQUIRE(otter::git::run(repo.root,
                          {"update-ref", "refs/remotes/origin/main", "HEAD"},
                          otter::git::k_local_timeout)
              .ok());
  REQUIRE(otter::git::run(repo.root,
                          {"branch", "--set-upstream-to=origin/main", "main"},
                          otter::git::k_local_timeout)
              .ok());

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] {
    return cache_bound_to(app, repo.root) &&
           app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  git_panel_go_to(app, "Branches");
  REQUIRE(git_panel_tab_name(*view) == "Branches");
  pump_service_until(app, [&] { return view->rows().size() == 2; });

  std::vector<std::string> texts;
  for (const otter::ui::Git_view::Row &row : view->rows())
    texts.push_back(row.text);
  CHECK(std::find(texts.begin(), texts.end(), "* feature") != texts.end());
  CHECK(std::find(texts.begin(), texts.end(), "  main -> origin/main") !=
        texts.end());
  // Exactly the two local branches: the remote-tracking ref never became a
  // row (the only "origin/main" bytes are main's upstream suffix).
  CHECK(texts.size() == 2);

  // The suite runs without plugins: Enter on a branches row cannot resolve
  // the checkout command and says so once.
  otter::test::run_command(app, "list_activate");
  CHECK(app.status_notice() == "No git action plugin");
}

TEST_CASE("git panel: the Remotes tab lists fetch URLs") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_git_panel_remotes");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "a\n");
  commit_all(repo.root, "base");
  const std::filesystem::path origin =
      repo.root.parent_path() / "otter-app-origin.git";
  REQUIRE(otter::git::run(repo.root,
                          {"remote", "add", "origin", origin.string()},
                          otter::git::k_local_timeout)
              .ok());

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] {
    return cache_bound_to(app, repo.root) &&
           app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  git_panel_go_to(app, "Remotes");
  REQUIRE(git_panel_tab_name(*view) == "Remotes");
  pump_service_until(app, [&] { return view->rows().size() == 1; });
  CHECK(view->rows()[0].text == "origin " + origin.string());
  CHECK(view->rows()[0].name == "origin");

  // Enter has no action: it is a notice pointing at the row menu, never a
  // diff or a write.
  otter::test::run_command(app, "list_activate");
  CHECK(app.status_notice() == "Use the row menu for remote actions");
  CHECK(app.diff_pair_count() == 0);
}

TEST_CASE("git panel: the Tags tab lists tags with their short oid") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_git_panel_tags");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\n");
  commit_all(repo.root, "base");
  REQUIRE(otter::git::run(repo.root, {"tag", "v1.0"},
                          otter::git::k_local_timeout)
              .ok());
  REQUIRE(otter::git::run(repo.root, {"tag", "v2.0"},
                          otter::git::k_local_timeout)
              .ok());
  const auto head =
      otter::git::run(repo.root, {"rev-parse", "HEAD"},
                      otter::git::k_status_timeout);
  REQUIRE(head.ok());

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] {
    return cache_bound_to(app, repo.root) &&
           app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  git_panel_go_to(app, "Tags");
  REQUIRE(git_panel_tab_name(*view) == "Tags");
  pump_service_until(app, [&] { return view->rows().size() == 2; });

  // The parser's refname order, "<name> <short oid>" per row.
  CHECK(view->rows()[0].name == "v1.0");
  CHECK(view->rows()[1].name == "v2.0");
  CHECK_FALSE(view->rows()[0].id.empty());
  CHECK(view->rows()[0].text == "v1.0 " + view->rows()[0].id);
  // A lightweight tag names its commit: the short oid is a prefix of HEAD.
  CHECK(head.out.rfind(view->rows()[0].id, 0) == 0);

  // panel_selection answers {tab, name, oid} for the selected row.
  REQUIRE(app.script() != nullptr);
  sol::state_view lua(app.script()->lua_state()->raw());
  lua.safe_script("SEL_TAG = otter.git.panel_selection()");
  REQUIRE(lua["SEL_TAG"].get_type() == sol::type::table);
  CHECK(lua["SEL_TAG"]["tab"].get<std::string>() == "tags");
  CHECK(lua["SEL_TAG"]["name"].get<std::string>() == "v1.0");
  CHECK(lua["SEL_TAG"]["oid"].get<std::string>() == view->rows()[0].id);

  // Enter on a tag row is a notice: the writes live in the plugin's menu.
  otter::test::run_command(app, "list_activate");
  CHECK(app.status_notice() == "Use the row menu for tag actions");
  CHECK(app.diff_pair_count() == 0);
}

TEST_CASE("git panel: a deleted tag refreshes the visible Tags tab") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_git_panel_tag_delete");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\n");
  commit_all(repo.root, "base");
  REQUIRE(otter::git::run(repo.root, {"tag", "v1.0"},
                          otter::git::k_local_timeout)
              .ok());
  REQUIRE(otter::git::run(repo.root, {"tag", "v2.0"},
                          otter::git::k_local_timeout)
              .ok());

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] {
    return cache_bound_to(app, repo.root) &&
           app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  git_panel_go_to(app, "Tags");
  pump_service_until(app, [&] { return view->rows().size() == 2; });
  const std::uint64_t loads = app.git_panel_tag_loads();
  REQUIRE(loads >= 1);

  // The typed write through the App transport (the suite runs without
  // plugins, so the job id names a callback that was never registered).
  REQUIRE(app.git_tag_delete(9001, "v1.0"));
  pump_service_until(app, [&] {
    const auto listed = otter::git::run(repo.root, {"tag", "--list"},
                                        otter::git::k_status_timeout);
    return listed.ok() && listed.out.find("v1.0") == std::string::npos;
  });
  // What the plugin does after a successful write: a non-clearing refetch.
  // The delete's watcher event can already have a status read in flight
  // (ensure_fresh refuses a second one); let it settle first so the
  // assertion below tests the refetch, not the job-dedup window.
  pump_service_until(app, [&] { return !app.git_cache()->in_flight(); });
  app.git_cache()->mark_dirty();
  REQUIRE(app.git_refresh_status());
  pump_service_until(app, [&] {
    return view->rows().size() == 1 && view->rows()[0].name == "v2.0";
  });
  CHECK(app.git_panel_tag_loads() > loads);
}

TEST_CASE("git panel: a removed remote refreshes the visible Remotes tab") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_git_panel_remote_remove");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\n");
  commit_all(repo.root, "base");
  REQUIRE(otter::git::run(repo.root,
                          {"remote", "add", "origin",
                           "https://example.com/r.git"},
                          otter::git::k_local_timeout)
              .ok());
  REQUIRE(otter::git::run(repo.root,
                          {"remote", "add", "backup",
                           "https://example.com/b.git"},
                          otter::git::k_local_timeout)
              .ok());

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] {
    return cache_bound_to(app, repo.root) &&
           app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  git_panel_go_to(app, "Remotes");
  pump_service_until(app, [&] { return view->rows().size() == 2; });
  const std::uint64_t loads = app.git_panel_remote_loads();
  REQUIRE(loads >= 1);

  REQUIRE(app.git_remote_remove(9002, "origin"));
  pump_service_until(app, [&] {
    const auto listed = otter::git::run(repo.root, {"remote"},
                                        otter::git::k_status_timeout);
    return listed.ok() && listed.out.find("origin") == std::string::npos;
  });
  // Same as the tag test: a watcher-driven status read may be in flight when
  // the write settles, so wait it out before requesting the refetch.
  pump_service_until(app, [&] { return !app.git_cache()->in_flight(); });
  app.git_cache()->mark_dirty();
  REQUIRE(app.git_refresh_status());
  pump_service_until(app, [&] {
    return view->rows().size() == 1 && view->rows()[0].name == "backup";
  });
  CHECK(app.git_panel_remote_loads() > loads);
}

TEST_CASE("git panel: an install refreshes the visible Branches tab") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_git_panel_branch_refresh");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "a\n");
  commit_all(repo.root, "base");

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] {
    return cache_bound_to(app, repo.root) &&
           app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  git_panel_go_to(app, "Branches");
  pump_service_until(app, [&] { return view->rows().size() == 1; });
  REQUIRE(view->rows()[0].text == "* main");
  const std::uint64_t loads = app.git_panel_branch_loads();
  REQUIRE(loads >= 1);

  // A staged change moves the status install; the visible tab refetches on
  // that install (no polling beyond the install cadence).
  write_repo_file(repo.root / "b.txt", "b\n");
  REQUIRE(otter::git::run(repo.root, {"add", "b.txt"},
                          otter::git::k_local_timeout)
              .ok());
  app.git_cache()->mark_dirty();
  pump_service_until(app,
                     [&] { return app.git_panel_branch_loads() > loads; });
  // The refreshed list still names the checked-out branch.
  pump_service_until(app, [&] {
    return view->rows().size() == 1 && view->rows()[0].text == "* main";
  });
}

TEST_CASE("git panel: a refs watch event reloads the visible ref list") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_git_panel_refs_event");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "a\n");
  commit_all(repo.root, "base");
  REQUIRE(otter::git::run(repo.root, {"tag", "v0"},
                          otter::git::k_local_timeout)
              .ok());
  // The Remotes rows are remote NAMES (`git remote -v`), and the refs/remotes
  // tree only gets registered at bind when the directory exists, so seed it
  // before the App binds.
  REQUIRE(otter::git::run(repo.root,
                          {"remote", "add", "origin",
                           "https://example.com/r.git"},
                          otter::git::k_local_timeout)
              .ok());
  REQUIRE(otter::git::run(repo.root,
                          {"update-ref", "refs/remotes/origin/seed", "HEAD"},
                          otter::git::k_local_timeout)
              .ok());

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] {
    return cache_bound_to(app, repo.root) && app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  // A one-hour TTL proves the reloads below come from the refs watcher
  // events, never from the per-kind expiry.
  app.git_panel_set_list_ttl_for_test(std::chrono::hours(1));

  git_panel_go_to(app, "Branches");
  pump_service_until(app, [&] { return view->rows().size() == 1; });
  REQUIRE(view->rows()[0].text == "* main");
  // The injected paths below use the per-worktree git_dir, which equals
  // git_common_dir() only for a non-linked repository: a linked worktree's
  // refs live in the main repository's .git (App::git_common_dir), and that
  // has no public test accessor, so the linked case is not covered here.
  const std::filesystem::path git_dir = app.git_client()->repo()->git_dir;
  const std::uint64_t branch_events = app.git_cache()->events();
  const std::uint64_t branch_loads = app.git_panel_branch_loads();

  // A branch appears on disk and the refs watcher announces it.
  REQUIRE(otter::git::run(repo.root, {"branch", "topic"},
                          otter::git::k_local_timeout)
              .ok());
  app.handle_watch_event({otter::file::Watch_kind::modified,
                          git_dir / "refs" / "heads" / "topic"},
                         otter::history::now_ms());
  // The invalidation is synchronous: the snapshot is dirty before any tick.
  CHECK(app.git_cache()->events() > branch_events);
  pump_service_until(
      app, [&] { return app.git_panel_branch_loads() > branch_loads; });
  pump_service_until(app, [&] {
    return std::any_of(view->rows().begin(), view->rows().end(),
                       [](const otter::ui::Git_view::Row &row) {
                         return row.text == "  topic";
                       });
  });

  // Tags is a separate ref tree; its own event reloads its own list.
  git_panel_go_to(app, "Tags");
  pump_service_until(app, [&] { return view->rows().size() == 1; });
  REQUIRE(view->rows()[0].name == "v0");
  const std::uint64_t tag_events = app.git_cache()->events();
  const std::uint64_t tag_loads = app.git_panel_tag_loads();

  REQUIRE(otter::git::run(repo.root, {"tag", "v1"},
                          otter::git::k_local_timeout)
              .ok());
  app.handle_watch_event({otter::file::Watch_kind::modified,
                          git_dir / "refs" / "tags" / "v1"},
                         otter::history::now_ms());
  CHECK(app.git_cache()->events() > tag_events);
  pump_service_until(app,
                     [&] { return app.git_panel_tag_loads() > tag_loads; });
  pump_service_until(app, [&] {
    return std::any_of(view->rows().begin(), view->rows().end(),
                       [](const otter::ui::Git_view::Row &row) {
                         return row.name == "v1";
                       });
  });

  // Remotes rides on the same refs tree: an event under refs/remotes reloads
  // its own list. Its rows are remote NAMES (`git remote -v`), so the reload
  // counter is the signal and the row set is unchanged.
  git_panel_go_to(app, "Remotes");
  pump_service_until(app, [&] { return view->rows().size() == 1; });
  REQUIRE(view->rows()[0].name == "origin");
  const std::uint64_t remote_events = app.git_cache()->events();
  const std::uint64_t remote_loads = app.git_panel_remote_loads();

  REQUIRE(otter::git::run(repo.root,
                          {"update-ref", "refs/remotes/origin/x", "HEAD"},
                          otter::git::k_local_timeout)
              .ok());
  app.handle_watch_event({otter::file::Watch_kind::modified,
                          git_dir / "refs" / "remotes" / "origin" / "x"},
                         otter::history::now_ms());
  CHECK(app.git_cache()->events() > remote_events);
  pump_service_until(
      app, [&] { return app.git_panel_remote_loads() > remote_loads; });
  REQUIRE(view->rows().size() == 1);
  CHECK(view->rows()[0].name == "origin");
}

TEST_CASE("git panel: a fresh ref list stays cached until its TTL elapses") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_git_panel_list_ttl");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "a\n");
  commit_all(repo.root, "base");
  REQUIRE(otter::git::run(repo.root, {"tag", "v1"},
                          otter::git::k_local_timeout)
              .ok());

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] {
    return cache_bound_to(app, repo.root) && app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  // Watches off for the whole case: the TTL is the only way a later external
  // branch can arrive, so no stray .git event can blur the counters.
  app.git_clear_watches_for_test();

  // Branches installs once and keeps its row.
  git_panel_go_to(app, "Branches");
  pump_service_until(app, [&] { return view->rows().size() == 1; });
  REQUIRE(view->rows()[0].text == "* main");

  // Tags is the non-branch kind: it installs once as well.
  git_panel_go_to(app, "Tags");
  pump_service_until(app, [&] { return view->rows().size() == 1; });
  REQUIRE(view->rows()[0].name == "v1");

  // Switching away and back inside the default TTL re-paints the remembered
  // rows without re-reading git. The counter is sampled at the switch itself
  // (request_active_load runs synchronously there, with no service tick in
  // between), so this cannot be blurred by a background status install.
  const std::uint64_t branch_loads = app.git_panel_branch_loads();
  otter::test::run_command(app, "git_panel_prev_tab");
  REQUIRE(git_panel_tab_name(*view) == "Branches");
  CHECK(app.git_panel_branch_loads() == branch_loads);
  // The cached rows are painted synchronously, never a "Loading…" flash.
  REQUIRE(view->rows().size() == 1);
  CHECK(view->rows()[0].text == "* main");
  CHECK(view->empty_text() != "Loading branches…");

  const std::uint64_t tag_loads = app.git_panel_tag_loads();
  otter::test::run_command(app, "git_panel_next_tab");
  REQUIRE(git_panel_tab_name(*view) == "Tags");
  CHECK(app.git_panel_tag_loads() == tag_loads);
  REQUIRE(view->rows().size() == 1);
  CHECK(view->rows()[0].name == "v1");

  // An EMPTY list also records its install: this repo has no remotes, so a
  // revisit inside the TTL must keep "No remotes" without a re-read.
  git_panel_go_to(app, "Remotes");
  pump_service_until(app,
                     [&] { return view->empty_text() == "No remotes"; });
  const std::uint64_t remote_loads = app.git_panel_remote_loads();
  otter::test::run_command(app, "git_panel_next_tab");
  REQUIRE(git_panel_tab_name(*view) == "History");
  otter::test::run_command(app, "git_panel_prev_tab");
  REQUIRE(git_panel_tab_name(*view) == "Remotes");
  CHECK(app.git_panel_remote_loads() == remote_loads);
  CHECK(view->empty_text() == "No remotes");
  otter::test::run_command(app, "git_panel_next_tab");
  REQUIRE(git_panel_tab_name(*view) == "History");
  otter::test::run_command(app, "git_panel_next_tab");
  REQUIRE(git_panel_tab_name(*view) == "Stash");
  otter::test::run_command(app, "git_panel_next_tab");
  REQUIRE(git_panel_tab_name(*view) == "Worktrees");
  otter::test::run_command(app, "git_panel_next_tab");
  REQUIRE(git_panel_tab_name(*view) == "Status");
  otter::test::run_command(app, "git_panel_next_tab");
  REQUIRE(git_panel_tab_name(*view) == "Branches");

  // A zero TTL expires every list: a switch re-reads and repaints the
  // installed rows. The branch is created with watches off, so only the TTL
  // (not a watcher/install event) can bring it in.
  REQUIRE(otter::git::run(repo.root, {"branch", "topic"},
                          otter::git::k_local_timeout)
              .ok());
  app.git_panel_set_list_ttl_for_test(std::chrono::milliseconds(0));

  const std::uint64_t branch_before = app.git_panel_branch_loads();
  otter::test::run_command(app, "git_panel_next_tab");
  REQUIRE(git_panel_tab_name(*view) == "Tags");
  otter::test::run_command(app, "git_panel_prev_tab");
  REQUIRE(git_panel_tab_name(*view) == "Branches");
  // The expired refresh is in flight: the old rows stay painted.
  REQUIRE(view->rows().size() == 1);
  CHECK(view->empty_text() != "Loading branches…");
  pump_service_until(app, [&] {
    return app.git_panel_branch_loads() > branch_before &&
           view->rows().size() == 2;
  });
  CHECK(app.git_panel_branch_loads() > branch_before);
  bool topic_seen = false;
  for (const otter::ui::Git_view::Row &row : view->rows())
    if (row.text == "  topic")
      topic_seen = true;
  CHECK(topic_seen);

  // The Tags list carries its own timestamp: it re-reads under the timeout
  // even though Branches just did.
  const std::uint64_t tag_before = app.git_panel_tag_loads();
  otter::test::run_command(app, "git_panel_next_tab");
  REQUIRE(git_panel_tab_name(*view) == "Tags");
  pump_service_until(app,
                     [&] { return app.git_panel_tag_loads() > tag_before; });
  CHECK(app.git_panel_tag_loads() > tag_before);

  // Clearing the seam restores the production table: another switch inside
  // the 30 s window reuses the list again.
  app.git_panel_clear_list_ttl_for_test();
  const std::uint64_t branch_after_clear = app.git_panel_branch_loads();
  otter::test::run_command(app, "git_panel_prev_tab"); // Tags -> Branches
  REQUIRE(git_panel_tab_name(*view) == "Branches");
  otter::test::run_command(app, "git_panel_next_tab");
  REQUIRE(git_panel_tab_name(*view) == "Tags");
  otter::test::run_command(app, "git_panel_prev_tab");
  REQUIRE(git_panel_tab_name(*view) == "Branches");
  CHECK(app.git_panel_branch_loads() == branch_after_clear);
}

TEST_CASE("git panel: per-kind list timestamps age independently") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_git_panel_list_ttl_per_kind");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "a\n");
  commit_all(repo.root, "base");

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] {
    return cache_bound_to(app, repo.root) && app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  app.git_clear_watches_for_test();

  // Stash installs at t=0 (its TTL is 10 s).
  git_panel_go_to(app, "Stash");
  pump_service_until(app,
                     [&] { return view->empty_text() == "No stashes"; });
  app.git_panel_advance_list_clock_for_test(std::chrono::seconds(6));

  // Worktrees installs at t=6 (its TTL is 5 s). A shared timestamp would now
  // read 6, making the stash look 5 s old and skip its refresh.
  git_panel_go_to(app, "Worktrees");
  pump_service_until(app, [&] { return view->rows().size() == 1; });
  app.git_panel_advance_list_clock_for_test(std::chrono::seconds(5));

  const std::uint64_t stash_before = app.git_panel_stash_loads();
  otter::test::run_command(app, "git_panel_prev_tab");
  REQUIRE(git_panel_tab_name(*view) == "Stash");
  pump_service_until(
      app, [&] { return app.git_panel_stash_loads() > stash_before; });
  CHECK(app.git_panel_stash_loads() > stash_before);

  app.git_panel_clear_list_ttl_for_test();
}

TEST_CASE("git panel: a visible list refreshes on its TTL, not on a status "
          "settle") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_git_panel_list_ttl_visible");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "a\n");
  commit_all(repo.root, "base");

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] {
    return cache_bound_to(app, repo.root) && app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  app.git_clear_watches_for_test();
  git_panel_go_to(app, "Branches");
  pump_service_until(app, [&] { return view->rows().size() == 1; });
  const std::uint64_t loads = app.git_panel_branch_loads();
  const std::uint64_t events = app.git_cache()->events();

  // Force one status read + settle through the cache seam (a headless App
  // does not poll status on its own). Raise the TTL again immediately so the
  // tick does not chain another submission while we wait. A settle is not an
  // invalidation: the event counter and the fresh list stay put.
  app.git_cache()->set_ttl(std::chrono::milliseconds(0));
  REQUIRE(app.git_cache()->ensure_fresh());
  app.git_cache()->set_ttl(std::chrono::hours(1));
  pump_service_until(app, [&] { return !app.git_cache()->in_flight(); });
  CHECK(app.git_cache()->events() == events);
  CHECK(app.git_panel_branch_loads() == loads);

  // The visible list refreshes when its own TTL elapses, without a tab
  // switch: the next service tick asks for it.
  app.git_panel_advance_list_clock_for_test(std::chrono::seconds(31));
  app.service_frame_for_test();
  pump_service_until(app,
                     [&] { return app.git_panel_branch_loads() > loads; });
  CHECK(app.git_panel_branch_loads() > loads);

  app.git_panel_clear_list_ttl_for_test();
  app.git_cache()->set_ttl(std::chrono::milliseconds(5000));
}

#ifndef _WIN32
TEST_CASE("git panel: a failing ref refresh waits for its TTL") {
  REQUIRE(g_dummy_env);
  if (::geteuid() == 0)
    return; // root ignores permission bits
  Diff_repo repo("otter_app_git_panel_list_ttl_failure");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "a\n");
  commit_all(repo.root, "base");

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] {
    return cache_bound_to(app, repo.root) && app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  app.git_clear_watches_for_test();
  git_panel_go_to(app, "Branches");
  pump_service_until(app, [&] { return view->rows().size() == 1; });
  const std::uint64_t loads = app.git_panel_branch_loads();

  // A PATH shim that fails only `git branch`: status and the other reads
  // keep working, so the cache stays bound and the panel stays on Branches.
  std::string real_git;
  {
    std::FILE *pipe = ::popen("command -v git", "r");
    if (pipe == nullptr)
      return;
    char buf[1024];
    if (::fgets(buf, sizeof buf, pipe) != nullptr)
      real_git = buf;
    ::pclose(pipe);
    while (!real_git.empty() &&
           (real_git.back() == '\n' || real_git.back() == '\r'))
      real_git.pop_back();
  }
  if (real_git.empty())
    return;
  const std::string shim_dir =
      otter::test::fresh_temp_dir("otter_ext21_git_shim");
  std::error_code ec;
  std::filesystem::create_directories(shim_dir, ec);
  if (ec)
    return;
  const std::string shim = shim_dir + "/git";
  {
    std::ofstream out(shim, std::ios::binary);
    out << "#!/bin/sh\n"
        << "if [ \"$1\" = \"branch\" ]; then\n"
        << "  echo 'shim: branch read failed' >&2\n"
        << "  exit 1\n"
        << "fi\n"
        << "exec \"" << real_git << "\" \"$@\"\n";
    REQUIRE(out.good());
  }
  std::filesystem::permissions(shim, std::filesystem::perms::owner_all, ec);
  if (ec)
    return;
  const char *old_path = std::getenv("PATH");
  const std::string new_path =
      shim_dir + ":" + (old_path != nullptr ? old_path : "");

  // Expire the list, then tick under the failing shim: one attempt is made,
  // the failure records its time, and no per-frame retry follows.
  app.git_panel_advance_list_clock_for_test(std::chrono::seconds(31));
  {
    const Scoped_env_var path("PATH", new_path.c_str());
    app.service_frame_for_test();
    pump_service_until(app,
                       [&] { return app.git_panel_branch_loads() > loads; });
    // Let the submitted read settle (the failure records its attempt time)
    // before opening the no-retry window.
    pump_service_for(app, std::chrono::milliseconds(100));
    const std::uint64_t failed = app.git_panel_branch_loads();
    for (int i = 0; i < 100; ++i)
      app.service_frame_for_test();
    CHECK(app.git_panel_branch_loads() == failed);
  }

  // PATH restored; the attempt clock is cleared with the TTL seam so later
  // cases see the production table.
  app.git_panel_clear_list_ttl_for_test();
}
TEST_CASE("git panel: a cold list is not retried from the per-tick path") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_git_panel_list_ttl_cold");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "a\n");
  commit_all(repo.root, "base");

  std::string real_git;
  {
    std::FILE *pipe = ::popen("command -v git", "r");
    if (pipe == nullptr)
      return;
    char buf[1024];
    if (::fgets(buf, sizeof buf, pipe) != nullptr)
      real_git = buf;
    ::pclose(pipe);
    while (!real_git.empty() &&
           (real_git.back() == '\n' || real_git.back() == '\r'))
      real_git.pop_back();
  }
  if (real_git.empty())
    return;
  const std::string shim_dir =
      otter::test::fresh_temp_dir("otter_ext21_git_shim_cold");
  std::error_code ec;
  std::filesystem::create_directories(shim_dir, ec);
  if (ec)
    return;
  const std::string shim = shim_dir + "/git";
  {
    std::ofstream out(shim, std::ios::binary);
    out << "#!/bin/sh\n"
        << "if [ \"$1\" = \"branch\" ]; then\n"
        << "  echo 'shim: branch read failed' >&2\n"
        << "  exit 1\n"
        << "fi\n"
        << "exec \"" << real_git << "\" \"$@\"\n";
    REQUIRE(out.good());
  }
  std::filesystem::permissions(shim, std::filesystem::perms::owner_all, ec);
  if (ec)
    return;
  const char *old_path = std::getenv("PATH");
  const std::string new_path =
      shim_dir + ":" + (old_path != nullptr ? old_path : "");

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] {
    return cache_bound_to(app, repo.root) && app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  app.git_clear_watches_for_test();

  // The first Branches activation fails under the shim: the list stays cold,
  // and the per-tick path must not retry it.
  {
    const Scoped_env_var path("PATH", new_path.c_str());
    git_panel_go_to(app, "Branches");
    REQUIRE(app.git_panel_branch_loads() >= 1);
    // Let the failing read settle before the no-retry window.
    pump_service_for(app, std::chrono::milliseconds(100));
    const std::uint64_t cold = app.git_panel_branch_loads();
    for (int i = 0; i < 100; ++i)
      app.service_frame_for_test();
    CHECK(app.git_panel_branch_loads() == cold);
  }

  // A user activation after the shim is gone retries and loads the list.
  // Wait for the failed read to settle first: a host where spawning git is
  // slower (macOS) can still have it in flight here, and an in-flight read
  // absorbs the activation instead of starting a fresh one.
  pump_service_until(app, [&] {
    return app.git_panel_pending_loads_for_test() == 0;
  });
  const std::uint64_t before = app.git_panel_branch_loads();
  otter::test::run_command(app, "git_panel_next_tab");
  otter::test::run_command(app, "git_panel_prev_tab");
  pump_service_until(app, [&] {
    return app.git_panel_branch_loads() > before && view->rows().size() == 1;
  });
  CHECK(app.git_panel_branch_loads() > before);
}
#endif

TEST_CASE("git panel: an install invalidates a ref list despite an "
          "unexpired TTL") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_git_panel_list_ttl_invalidate");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "a\n");
  commit_all(repo.root, "base");

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] {
    return cache_bound_to(app, repo.root) && app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  git_panel_go_to(app, "Branches");
  pump_service_until(app, [&] { return view->rows().size() == 1; });
  REQUIRE(view->rows()[0].text == "* main");
  const std::uint64_t loads = app.git_panel_branch_loads();
  REQUIRE(loads >= 1);

  // A TTL far in the future: only the invalidation can re-read.
  app.git_panel_set_list_ttl_for_test(std::chrono::hours(1));

  // Hide the panel, add a branch, and mark the cache dirty. `mark_dirty` is
  // the suite's refresh/install seam: it bumps the event sequence, so the next
  // service tick clears every loaded list even though the TTL is unexpired.
  // A hidden panel pays nothing.
  REQUIRE(app.git_panel_toggle());
  CHECK_FALSE(panel_of(app, "git")->visible());
  app.git_clear_watches_for_test();
  REQUIRE(otter::git::run(repo.root, {"branch", "topic"},
                          otter::git::k_local_timeout)
              .ok());
  app.git_cache()->mark_dirty();
  app.service_frame_for_test(); // git_panel_sync consumes the event bump
  CHECK(app.git_panel_branch_loads() == loads);

  // Re-activating reloads because the invalidation cleared the loaded flag,
  // even though the TTL has not expired.
  REQUIRE(app.git_panel_toggle());
  CHECK(app.git_panel_branch_loads() > loads);
  pump_service_until(app, [&] {
    if (view->rows().size() != 2)
      return false;
    for (const otter::ui::Git_view::Row &row : view->rows())
      if (row.text == "  topic")
        return true;
    return false;
  });

  app.git_panel_clear_list_ttl_for_test();
}

TEST_CASE("git panel: renamed and created branches refresh the visible "
          "Branches tab") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_git_panel_branch_writes");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "a\n");
  commit_all(repo.root, "base");
  REQUIRE(otter::git::run(repo.root, {"branch", "feature"},
                          otter::git::k_local_timeout)
              .ok());

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] {
    return cache_bound_to(app, repo.root) &&
           app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  git_panel_go_to(app, "Branches");
  pump_service_until(app, [&] { return view->rows().size() == 2; });

  REQUIRE(app.git_branch_rename(9003, "feature", "renamed"));
  pump_service_until(app, [&] {
    const auto listed = otter::git::run(repo.root, {"branch", "--list"},
                                        otter::git::k_status_timeout);
    return listed.ok() && listed.out.find("renamed") != std::string::npos &&
           listed.out.find("feature") == std::string::npos;
  });

  // Create also checks the new branch out.
  REQUIRE(app.git_branch_create(9004, "created"));
  pump_service_until(app, [&] {
    const auto head = otter::git::run(repo.root,
                                      {"rev-parse", "--abbrev-ref", "HEAD"},
                                      otter::git::k_status_timeout);
    return head.ok() && head.out.rfind("created", 0) == 0;
  });

  REQUIRE(app.git_branch_delete(9005, "renamed", false));
  pump_service_until(app, [&] {
    const auto listed = otter::git::run(repo.root, {"branch", "--list"},
                                        otter::git::k_status_timeout);
    return listed.ok() && listed.out.find("renamed") == std::string::npos;
  });

  pump_service_until(app, [&] { return !app.git_cache()->in_flight(); });
  app.git_cache()->mark_dirty();
  REQUIRE(app.git_refresh_status());
  pump_service_until(app, [&] {
    return view->rows().size() == 2 && view->rows()[0].name == "created" &&
           view->rows()[1].name == "main";
  });
  CHECK(view->rows()[0].text == "* created");
  CHECK(view->rows()[1].text == "  main");
}

TEST_CASE("git panel: a workspace switch drops and reloads the tab data") {
  REQUIRE(g_dummy_env);
  const auto repo_a = make_git_repo("otter_app_git_panel_tabs_a");
  force_branch_main(repo_a);
  write_repo_file(repo_a / "a.txt", "a\n");
  commit_all(repo_a, "base a");
  REQUIRE(otter::git::run(repo_a, {"checkout", "-q", "-b", "feature"},
                          otter::git::k_local_timeout)
              .ok());
  write_repo_file(repo_a / "f.txt", "f\n");
  commit_all(repo_a, "feature");

  const auto repo_b = make_git_repo("otter_app_git_panel_tabs_b");
  REQUIRE(otter::git::run(repo_b, {"checkout", "-q", "-b", "topic"},
                          otter::git::k_local_timeout)
              .ok());
  write_repo_file(repo_b / "b.txt", "b\n");
  commit_all(repo_b, "base b");

  const Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const Scoped_env_var workspace("OTTER_ROOT", repo_a.string().c_str());
  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] {
    return cache_bound_to(app, repo_a) && app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  git_panel_go_to(app, "Branches");
  pump_service_until(app, [&] {
    for (const otter::ui::Git_view::Row &row : view->rows())
      if (row.text == "* feature")
        return true;
    return false;
  });

  REQUIRE(app.set_workspace(repo_b));
  pump_service_until(app, [&] { return cache_bound_to(app, repo_b); });
  pump_service_until(app, [&] {
    if (git_panel_tab_name(*view) != "Branches")
      return false;
    for (const otter::ui::Git_view::Row &row : view->rows())
      if (row.text == "* topic")
        return true;
    return false;
  });
  CHECK(git_panel_tab_name(*view) == "Branches");
  // The old workspace's rows are gone, not just covered by the new ones.
  for (const otter::ui::Git_view::Row &row : view->rows())
    CHECK(row.text.find("feature") == std::string::npos);
}

TEST_CASE("git panel: a single click on a Branches row does not check out") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_git_panel_click_branch");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "a\n");
  commit_all(repo.root, "base");
  REQUIRE(otter::git::run(repo.root, {"checkout", "-q", "-b", "feature"},
                          otter::git::k_local_timeout)
              .ok());

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] {
    return cache_bound_to(app, repo.root) && app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  git_panel_go_to(app, "Branches");
  pump_service_until(app, [&] { return view->rows().size() == 2; });
  REQUIRE(view->rows()[0].text == "* feature");
  REQUIRE(view->rows()[1].text == "  main");

  // Select main (the row a click could mutate from) and single-click it: the
  // click views that commit's detail, never a checkout, so the working tree
  // must not move and the checkout action must not dispatch.
  otter::test::run_command(app, "list_next");
  REQUIRE(view->rows()[view->selected()].text == "  main");
  view->activate_for_test(/*clicks=*/1);
  pump_service_for(app, std::chrono::milliseconds(200));
  const auto head = otter::git::run(repo.root,
                                    {"symbolic-ref", "--short", "HEAD"},
                                    otter::git::k_local_timeout);
  REQUIRE(head.ok());
  CHECK(head.out.find("feature") == 0);
  // The headless env has no plugin: a dispatched checkout answers with the
  // missing-plugin notice, which a single click did not produce.
  CHECK(app.status_notice().find("No git action plugin") == std::string::npos);

  // The double click still dispatches the checkout.
  view->activate_for_test(/*clicks=*/2);
  CHECK(app.status_notice() == "No git action plugin");
}

TEST_CASE("git panel: a single click on a branch row opens its latest commit") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_git_panel_click_detail");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\n");
  commit_all(repo.root, "base");
  REQUIRE(otter::git::run(repo.root, {"checkout", "-q", "-b", "feature"},
                          otter::git::k_local_timeout)
              .ok());
  write_repo_file(repo.root / "b.txt", "feature\n");
  commit_all(repo.root, "feature work");
  const auto git_run = [&](std::vector<std::string> args) {
    std::string out =
        otter::git::run(repo.root, std::move(args), otter::git::k_local_timeout)
            .out;
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r'))
      out.pop_back();
    return out;
  };
  const std::string feature_oid = git_run({"rev-parse", "HEAD"});
  const std::string feature_short = git_run({"rev-parse", "--short", "HEAD"});
  REQUIRE_FALSE(feature_oid.empty());
  REQUIRE(otter::git::run(repo.root, {"checkout", "-q", "main"},
                          otter::git::k_local_timeout)
              .ok());

  // The plugin is needed for the double click's checkout.
  const Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  const Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  const Scoped_env_var no_session("OTTER_NO_SESSION", nullptr);
  const Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", nullptr);
  const Scoped_env_var no_res("OTTER_RESOURCE_DIR", nullptr);
  otter::test::Leader_guard leader("<space>");

  App app;
  otter::test::hide_files_panel(app);
  const auto base = otter::sdl::base_path();
  REQUIRE(base);
  app.script()->loader()->load_all(*base);
  pump_service_until(app, [&] {
    return app.script()->loader()->is_loaded("git") &&
           cache_bound_to(app, repo.root) && app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  git_panel_go_to(app, "Branches");
  pump_service_until(app, [&] { return view->rows().size() == 2; });

  std::size_t feature_row = view->rows().size();
  for (std::size_t i = 0; i < view->rows().size(); ++i)
    if (view->rows()[i].text == "  feature")
      feature_row = i;
  REQUIRE(feature_row < view->rows().size());
  REQUIRE(view->select_row(feature_row));

  // A single click opens the feature tip's read-only commit detail and must
  // not move HEAD off main.
  const std::size_t before = app.tab_count();
  view->activate_for_test(/*clicks=*/1);
  pump_service_until(app, [&] { return app.tab_count() == before + 1; });
  CHECK(app.tab_display_name(app.active_tab_index()) ==
        feature_short + " (commit)");
  CHECK(text_of(app.document()).find(feature_oid) != std::string::npos);
  CHECK(git_run({"rev-parse", "--abbrev-ref", "HEAD"}) == "main");

  // The double click still runs the checkout. SDL delivers it as two presses:
  // the first already opened the preview, so its read-only tab remains (the
  // file tree's "first click already acted" model).
  view->activate_for_test(/*clicks=*/2);
  pump_service_until(app, [&] {
    return git_run({"rev-parse", "--abbrev-ref", "HEAD"}) == "feature";
  });
  CHECK(app.tab_count() == before + 1);
}

TEST_CASE("git panel: showing a hidden panel reloads its stale ref tab") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_git_panel_show_reload");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "a\n");
  commit_all(repo.root, "base");

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] {
    return cache_bound_to(app, repo.root) && app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  git_panel_go_to(app, "Branches");
  pump_service_until(app, [&] { return view->rows().size() == 1; });

  // Hide, then create a branch while hidden: the event invalidates the list
  // but the hidden panel pays no refetch.
  REQUIRE(app.git_panel_toggle()); // hides (the panel is focused)
  REQUIRE(otter::git::run(repo.root, {"branch", "extra"},
                          otter::git::k_local_timeout)
              .ok());
  const std::uint64_t loads = app.git_panel_branch_loads();
  app.git_cache()->mark_dirty();
  pump_service_for(app, std::chrono::milliseconds(300));
  CHECK(app.git_panel_branch_loads() == loads);

  // Showing again repaints and reloads the invalidated tab.
  REQUIRE(app.git_panel_toggle());
  pump_service_until(app, [&] {
    for (const otter::ui::Git_view::Row &row : view->rows())
      if (row.text.find("extra") != std::string::npos)
        return true;
    return false;
  });
  CHECK(app.git_panel_branch_loads() > loads);
}

// -- git panel data tabs (phase 18, V2b-2) ---------------------------------

namespace {

std::string trimmed_git_out(const std::filesystem::path &root,
                            const std::vector<std::string> &args) {
  const auto result = otter::git::run(root, args, otter::git::k_local_timeout);
  REQUIRE(result.ok());
  std::string out = result.out;
  while (!out.empty() && (out.back() == '\n' || out.back() == '\r'))
    out.pop_back();
  return out;
}

bool path_same(const std::filesystem::path &a,
               const std::filesystem::path &b) {
  std::error_code ec;
  const auto left = std::filesystem::weakly_canonical(a, ec);
  if (ec)
    return false;
  const auto right = std::filesystem::weakly_canonical(b, ec);
  return !ec && left == right;
}

} // namespace

TEST_CASE("git panel: the History tab lists commits and a commit refreshes it") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_git_panel_history");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\n");
  commit_all(repo.root, "base");
  const std::string short_oid =
      trimmed_git_out(repo.root, {"rev-parse", "--short", "HEAD"});
  const std::string oid = trimmed_git_out(repo.root, {"rev-parse", "HEAD"});

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] {
    return cache_bound_to(app, repo.root) &&
           app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  git_panel_go_to(app, "History");
  REQUIRE(git_panel_tab_name(*view) == "History");
  pump_service_until(app, [&] { return view->rows().size() == 1; });
  CHECK(view->rows()[0].id == oid);
  CHECK(view->rows()[0].text == short_oid + " base");
  CHECK(view->rows()[0].path.empty());
  CHECK(view->rows()[0].subject == "base");

  // A new commit changes the status install; Log_cache invalidates and the
  // visible History tab refetches (newest first).
  write_repo_file(repo.root / "a.txt", "two\n");
  commit_all(repo.root, "second");
  pump_service_until(app, [&] { return view->rows().size() == 2; });
  CHECK(view->rows()[0].subject == "second");
  CHECK(view->rows()[1].subject == "base");
  CHECK(view->rows()[0].id != view->rows()[1].id);
}

TEST_CASE("git panel: history.all lists other refs after a runtime config assignment") {
  REQUIRE(g_dummy_env);
  const auto root = make_git_repo("otter_app_git_history_all");
  force_branch_main(root);
  write_repo_file(root / "a.txt", "one\n");
  commit_all(root, "base");
  REQUIRE(otter::git::run(root, {"checkout", "-q", "-b", "side"},
                          otter::git::k_local_timeout)
              .ok());
  write_repo_file(root / "side.txt", "side\n");
  commit_all(root, "side only");
  const std::string side_oid = trimmed_git_out(root, {"rev-parse", "HEAD"});
  REQUIRE(otter::git::run(root, {"checkout", "-q", "main"},
                          otter::git::k_local_timeout)
              .ok());

  const Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  const Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  const Scoped_env_var no_session("OTTER_NO_SESSION", nullptr);
  const Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", nullptr);
  const Scoped_env_var no_res("OTTER_RESOURCE_DIR", nullptr);
  otter::test::Leader_guard leader("<space>");
  const Scoped_env_var workspace("OTTER_ROOT", root.string().c_str());

  App app;
  const auto base = otter::sdl::base_path();
  REQUIRE(base);
  app.script()->loader()->load_all(*base);
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] {
    return app.script()->loader()->is_loaded("git") &&
           cache_bound_to(app, root) && app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  git_panel_go_to(app, "History");
  pump_service_until(app, [&] { return view->rows().size() == 1; });

  const auto history_oids = [&] {
    std::vector<std::string> oids;
    for (const auto &row : view->rows())
      oids.push_back(row.id);
    return oids;
  };
  // The default scope is HEAD's ancestry only.
  std::vector<std::string> before = history_oids();
  CHECK(std::find(before.begin(), before.end(), side_oid) == before.end());

  // The install emission applies history.all=true; the visible tab reloads.
  sol::state_view lua(app.script()->lua_state()->raw());
  lua.safe_script("otter.git.config.history = { all = true }");
  app.git_cache()->invalidate_status();
  pump_service_until(app, [&] {
    const std::vector<std::string> oids = history_oids();
    return oids.size() == 2 &&
           std::find(oids.begin(), oids.end(), side_oid) != oids.end();
  });

  // The cross-branch row is a valid panel_selection target for cherry-pick.
  std::size_t side_index = 0;
  for (std::size_t i = 0; i < view->rows().size(); ++i) {
    if (view->rows()[i].id == side_oid) {
      side_index = i;
      break;
    }
  }
  REQUIRE(view->select_row(side_index));
  lua.safe_script("HISTORY_SELECTION = otter.git.panel_selection()");
  CHECK(lua["HISTORY_SELECTION"]["tab"].get<std::string>() == "history");
  CHECK(lua["HISTORY_SELECTION"]["oid"].get<std::string>() == side_oid);
  CHECK(app.commands().find_by_name("git_cherry_pick_commit") != nullptr);

  // The selected oid drives the real cherry-pick: the cross-branch commit
  // lands on HEAD as a new commit.
  const std::string head_before = trimmed_git_out(root, {"rev-parse", "HEAD"});
  otter::test::run_command(app, "git_cherry_pick_commit");
  pump_service_until(app, [&] {
    return trimmed_git_out(root, {"rev-parse", "HEAD"}) != head_before;
  });
  CHECK(trimmed_git_out(root, {"log", "-1", "--format=%s"}) == "side only");
}

TEST_CASE("git panel: a hidden History tab reloads its scope on the next visit") {
  REQUIRE(g_dummy_env);
  const auto root = make_git_repo("otter_app_git_history_all_hidden");
  force_branch_main(root);
  write_repo_file(root / "a.txt", "one\n");
  commit_all(root, "base");
  REQUIRE(otter::git::run(root, {"checkout", "-q", "-b", "side"},
                          otter::git::k_local_timeout)
              .ok());
  write_repo_file(root / "side.txt", "side\n");
  commit_all(root, "side only");
  const std::string side_oid = trimmed_git_out(root, {"rev-parse", "HEAD"});
  REQUIRE(otter::git::run(root, {"checkout", "-q", "main"},
                          otter::git::k_local_timeout)
              .ok());

  const Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  const Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  const Scoped_env_var no_session("OTTER_NO_SESSION", nullptr);
  const Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", nullptr);
  const Scoped_env_var no_res("OTTER_RESOURCE_DIR", nullptr);
  otter::test::Leader_guard leader("<space>");
  const Scoped_env_var workspace("OTTER_ROOT", root.string().c_str());

  App app;
  const auto base = otter::sdl::base_path();
  REQUIRE(base);
  app.script()->loader()->load_all(*base);
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] {
    return app.script()->loader()->is_loaded("git") &&
           cache_bound_to(app, root) && app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  git_panel_go_to(app, "History");
  pump_service_until(app, [&] { return view->rows().size() == 1; });

  const auto history_oids = [&] {
    std::vector<std::string> oids;
    for (const auto &row : view->rows())
      oids.push_back(row.id);
    return oids;
  };
  std::vector<std::string> before = history_oids();
  CHECK(std::find(before.begin(), before.end(), side_oid) == before.end());

  // Move to another tab: History is hidden while the scope changes.
  git_panel_go_to(app, "Branches");
  sol::state_view lua(app.script()->lua_state()->raw());
  lua.safe_script("otter.git.config.history = { all = true }");
  app.git_cache()->mark_dirty();
  pump_service_until(app, [&] { return app.git_client()->history_all(); });
  // Hidden History pays nothing: the invalidated first page is not fetched.
  CHECK_FALSE(app.git_log_cache()->has_page(
      0, otter::git::Log_cache::k_default_page));
  CHECK_FALSE(app.git_log_cache()->in_flight());

  // The next activation requests the new scope.
  git_panel_go_to(app, "History");
  pump_service_until(app, [&] {
    const std::vector<std::string> oids = history_oids();
    return oids.size() == 2 &&
           std::find(oids.begin(), oids.end(), side_oid) != oids.end();
  });
}

TEST_CASE("git panel: switching history.all back to HEAD drops the old rows at once") {
  REQUIRE(g_dummy_env);
  const auto root = make_git_repo("otter_app_git_history_all_transient");
  force_branch_main(root);
  write_repo_file(root / "a.txt", "one\n");
  commit_all(root, "base");
  REQUIRE(otter::git::run(root, {"checkout", "-q", "-b", "side"},
                          otter::git::k_local_timeout)
              .ok());
  write_repo_file(root / "side.txt", "side\n");
  commit_all(root, "side only");
  const std::string side_oid = trimmed_git_out(root, {"rev-parse", "HEAD"});
  REQUIRE(otter::git::run(root, {"checkout", "-q", "main"},
                          otter::git::k_local_timeout)
              .ok());

  const Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  const Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  const Scoped_env_var no_session("OTTER_NO_SESSION", nullptr);
  const Scoped_env_var no_dashboard("OTTER_NO_DASHBOARD", nullptr);
  const Scoped_env_var no_res("OTTER_RESOURCE_DIR", nullptr);
  otter::test::Leader_guard leader("<space>");
  const Scoped_env_var workspace("OTTER_ROOT", root.string().c_str());

  App app;
  const auto base = otter::sdl::base_path();
  REQUIRE(base);
  app.script()->loader()->load_all(*base);
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] {
    return app.script()->loader()->is_loaded("git") &&
           cache_bound_to(app, root) && app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  git_panel_go_to(app, "History");
  pump_service_until(app, [&] { return view->rows().size() == 1; });

  const auto history_oids = [&] {
    std::vector<std::string> oids;
    for (const auto &row : view->rows())
      oids.push_back(row.id);
    return oids;
  };
  sol::state_view lua(app.script()->lua_state()->raw());
  lua.safe_script("otter.git.config.history = { all = true }");
  app.git_cache()->invalidate_status();
  pump_service_until(app, [&] {
    const std::vector<std::string> oids = history_oids();
    return oids.size() == 2 &&
           std::find(oids.begin(), oids.end(), side_oid) != oids.end();
  });

  // Back to HEAD ancestry: the visible tab must not keep the cross-branch row
  // selectable while the fresh first page loads.
  lua.safe_script("HISTORY_ALL_RESULT = otter.git.set_history_all(false)");
  CHECK(lua["HISTORY_ALL_RESULT"].get<bool>());
  const std::vector<std::string> immediate = history_oids();
  CHECK(immediate.empty());
  CHECK(std::find(immediate.begin(), immediate.end(), side_oid) ==
        immediate.end());

  pump_service_until(app, [&] {
    const std::vector<std::string> oids = history_oids();
    return oids.size() == 1 &&
           std::find(oids.begin(), oids.end(), side_oid) == oids.end();
  });
}

TEST_CASE("git panel: Enter on a History row opens a read-only commit buffer") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_git_panel_detail");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\ntwo\nthree\n");
  commit_all(repo.root, "base");
  write_repo_file(repo.root / "a.txt", "one\nTWO\nthree\n");
  commit_all(repo.root, "second");
  const std::string short_oid =
      trimmed_git_out(repo.root, {"rev-parse", "--short", "HEAD"});
  const std::string oid = trimmed_git_out(repo.root, {"rev-parse", "HEAD"});

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] {
    return cache_bound_to(app, repo.root) &&
           app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  git_panel_go_to(app, "History");
  pump_service_until(app, [&] { return view->rows().size() == 2; });
  REQUIRE(view->rows()[0].subject == "second");

  const std::size_t before = app.tab_count();
  otter::test::run_command(app, "list_activate");
  pump_service_until(app, [&] { return app.tab_count() == before + 1; });

  CHECK(app.editor().read_only());
  CHECK(app.document().modified() == false);
  CHECK(app.tab_display_name(app.active_tab_index()) ==
        short_oid + " (commit)");
  const std::string text = otter::test::text_of(app.document());
  CHECK(text.find("commit " + oid) != std::string::npos);
  CHECK(text.find("Author: otter otter@test") != std::string::npos);
  CHECK(text.find("second") != std::string::npos);
  CHECK(text.find("M a.txt") != std::string::npos);
  CHECK(text.find("@@") != std::string::npos);
  CHECK(text.find("TWO") != std::string::npos);

  // A repeat Enter focuses the same buffer instead of opening a second one.
  otter::test::run_command(app, "list_activate");
  pump_service_for(app, std::chrono::milliseconds(100));
  CHECK(app.tab_count() == before + 1);
}

TEST_CASE("git panel: the Stash tab lists stashes and Enter opens the patch") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_git_panel_stash");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\n");
  commit_all(repo.root, "base");
  write_repo_file(repo.root / "a.txt", "stashed change\n");
  REQUIRE(otter::git::run(repo.root, {"stash", "push", "-m", "my stash"},
                          otter::git::k_local_timeout)
              .ok());

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] {
    return cache_bound_to(app, repo.root) &&
           app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  git_panel_go_to(app, "Stash");
  REQUIRE(git_panel_tab_name(*view) == "Stash");
  pump_service_until(app, [&] { return view->rows().size() == 1; });
  CHECK(view->rows()[0].id == "stash@{0}");
  CHECK(view->rows()[0].text.rfind("stash@{0}", 0) == 0);
  CHECK(view->rows()[0].text.find("my stash") != std::string::npos);
  CHECK(view->rows()[0].message.find("my stash") != std::string::npos);

  const std::size_t tabs = app.tab_count();
  otter::test::run_command(app, "list_activate");
  // A second Enter while the read is still in flight is a no-op: one buffer.
  otter::test::run_command(app, "list_activate");
  pump_service_until(app, [&] { return app.tab_count() == tabs + 1; });
  CHECK(app.editor().read_only());
  CHECK_FALSE(app.document().modified());
  CHECK(app.tab_display_name(app.active_tab_index()) == "stash@{0} (stash)");
  const std::string text = otter::test::text_of(app.document());
  CHECK(text.find("@@") != std::string::npos);
  CHECK(text.find("stashed change") != std::string::npos);
  CHECK(app.diff_pair_count() == 0);

  // A repeat Enter focuses the same buffer instead of opening a second one.
  otter::test::run_command(app, "list_activate");
  pump_service_for(app, std::chrono::milliseconds(100));
  CHECK(app.tab_count() == tabs + 1);
}

TEST_CASE("git panel: a stash read outside a repository reports it") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_git_panel_stash_no_repo");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\n");
  commit_all(repo.root, "base");
  write_repo_file(repo.root / "a.txt", "stashed\n");
  REQUIRE(otter::git::run(repo.root, {"stash", "push", "-m", "loss"},
                          otter::git::k_local_timeout)
              .ok());

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] {
    return cache_bound_to(app, repo.root) && app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  git_panel_go_to(app, "Stash");
  pump_service_until(app, [&] { return view->rows().size() == 1; });

  // The row came from a read of the real repository; the patch read now runs
  // where git no longer finds one.
  std::error_code ec;
  std::filesystem::rename(repo.root / ".git", repo.root / ".git-hidden", ec);
  REQUIRE_FALSE(ec);
  const std::size_t tabs = app.tab_count();
  otter::test::run_command(app, "list_activate");
  pump_service_until(app, [&] { return app.status_notice() == "No repository"; });
  CHECK(app.tab_count() == tabs);

  std::filesystem::rename(repo.root / ".git-hidden", repo.root / ".git", ec);
  REQUIRE_FALSE(ec);
}

TEST_CASE("git panel: a second stash Enter while one is loading is refused") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_git_panel_stash_twice");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\n");
  commit_all(repo.root, "base");
  write_repo_file(repo.root / "a.txt", "first stash\n");
  REQUIRE(otter::git::run(repo.root, {"stash", "push", "-m", "first"},
                          otter::git::k_local_timeout)
              .ok());
  write_repo_file(repo.root / "b.txt", "second stash\n");
  REQUIRE(otter::git::run(repo.root, {"stash", "push", "-u", "-m", "second"},
                          otter::git::k_local_timeout)
              .ok());

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] {
    return cache_bound_to(app, repo.root) && app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  git_panel_go_to(app, "Stash");
  pump_service_until(app, [&] { return view->rows().size() == 2; });
  REQUIRE(view->rows()[0].id == "stash@{0}");

  const std::size_t tabs = app.tab_count();
  otter::test::run_command(app, "list_activate"); // stash@{0} starts loading
  REQUIRE(view->select_row(1));                   // stash@{1}
  otter::test::run_command(app, "list_activate");
  CHECK(app.status_notice() == "A stash diff is still loading");
  pump_service_until(app, [&] { return app.tab_count() == tabs + 1; });
  // The first read still lands: one buffer, for the first stash.
  CHECK(app.tab_display_name(app.active_tab_index()) == "stash@{0} (stash)");
  // The refusal notice retires with the read it described.
  CHECK(app.status_notice() != "A stash diff is still loading");
}

TEST_CASE("git panel: the Worktrees tab lists linked worktrees and Enter "
          "switches the workspace") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_git_panel_worktrees");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\n");
  commit_all(repo.root, "base");
  const std::filesystem::path sibling =
      otter::test::fresh_temp_dir("otter_app_git_panel_worktree_sibling");
  REQUIRE(otter::git::run(repo.root, {"worktree", "add", sibling.string()},
                          otter::git::k_local_timeout)
              .ok());

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] {
    return cache_bound_to(app, repo.root) &&
           app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  git_panel_go_to(app, "Worktrees");
  REQUIRE(git_panel_tab_name(*view) == "Worktrees");
  pump_service_until(app, [&] { return view->rows().size() == 2; });

  // The main checkout is the current one; the linked sibling names its
  // branch and path.
  REQUIRE(view->rows()[0].current);
  CHECK(path_same(view->rows()[0].id, repo.root));
  CHECK(view->rows()[0].text.find("[current]") != std::string::npos);
  bool saw_sibling = false;
  for (const otter::ui::Git_view::Row &row : view->rows()) {
    if (!path_same(row.id, sibling))
      continue;
    saw_sibling = true;
    CHECK(row.current == false);
    CHECK_FALSE(row.branch.empty());
    CHECK(row.text.find(sibling.filename().string()) != std::string::npos);
  }
  CHECK(saw_sibling);

  // Enter on the sibling row switches the workspace: the existing
  // set_workspace does the rediscovery and the session identity follows.
  std::size_t sibling_row = view->rows().size();
  for (std::size_t i = 0; i < view->rows().size(); ++i)
    if (path_same(view->rows()[i].id, sibling))
      sibling_row = i;
  REQUIRE(sibling_row < view->rows().size());
  const std::string sibling_id = view->rows()[sibling_row].id;
  REQUIRE(view->select_row(sibling_row));
  const std::size_t tabs = app.tab_count();
  otter::test::run_command(app, "list_activate");
  CHECK(app.status_notice() == "Workspace: " + sibling_id);
  pump_service_until(app, [&] { return cache_bound_to(app, sibling); });
  CHECK(app.tab_count() == tabs); // a switch, not a new tab
}

TEST_CASE("git panel: a missing worktree directory and a single click do not "
          "switch") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_git_panel_worktree_guards");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\n");
  commit_all(repo.root, "base");
  const std::filesystem::path sibling =
      otter::test::fresh_temp_dir("otter_app_git_panel_worktree_guard_wt");
  REQUIRE(otter::git::run(repo.root, {"worktree", "add", sibling.string()},
                          otter::git::k_local_timeout)
              .ok());

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] {
    return cache_bound_to(app, repo.root) && app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  git_panel_go_to(app, "Worktrees");
  pump_service_until(app, [&] { return view->rows().size() == 2; });
  std::size_t sibling_row = view->rows().size();
  for (std::size_t i = 0; i < view->rows().size(); ++i)
    if (path_same(view->rows()[i].id, sibling))
      sibling_row = i;
  REQUIRE(sibling_row < view->rows().size());
  REQUIRE(view->select_row(sibling_row));

  // A single click only selects. A regression would call set_workspace
  // synchronously, so the notice and the root are compared immediately —
  // no wall-clock window to outrun.
  const std::string notice_before = app.status_notice();
  const std::string root_before = app.workspace_root_string();
  view->activate_for_test(/*clicks=*/1);
  CHECK(app.status_notice() == notice_before);
  CHECK(app.workspace_root_string() == root_before);
  CHECK(cache_bound_to(app, repo.root));

  // Enter on the CURRENT checkout is a no-op (no rebind, no notice).
  REQUIRE(view->select_row(0));
  REQUIRE(view->rows()[0].current);
  const std::string current_notice = app.status_notice();
  const std::string current_root = app.workspace_root_string();
  otter::test::run_command(app, "list_activate");
  // Nothing changed synchronously: the current row short-circuits.
  CHECK(app.workspace_root_string() == current_root);
  CHECK(app.status_notice() == current_notice);
  CHECK(cache_bound_to(app, repo.root));

  // A vanished directory is refused before set_workspace can fail obscurely.
  std::error_code ec;
  std::filesystem::remove_all(sibling, ec);
  REQUIRE_FALSE(ec);
  // Back to the sibling row (the current-row check above moved the selection).
  sibling_row = view->rows().size();
  for (std::size_t i = 0; i < view->rows().size(); ++i)
    if (path_same(view->rows()[i].id, sibling))
      sibling_row = i;
  REQUIRE(sibling_row < view->rows().size());
  REQUIRE(view->select_row(sibling_row));
  otter::test::run_command(app, "list_activate");
  CHECK(app.status_notice() == "Worktree directory is missing");
  CHECK(cache_bound_to(app, repo.root));
}

TEST_CASE("git panel: a worktrees watch event reloads the Worktrees list") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_git_panel_worktrees_event");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "a\n");
  commit_all(repo.root, "base");
  // .git/worktrees must exist at bind time for the parent registration: a
  // repository with no linked worktree yet has no such directory.
  const std::filesystem::path first =
      otter::test::fresh_temp_dir("otter_app_git_panel_worktrees_event_first");
  REQUIRE(otter::git::run(repo.root, {"worktree", "add", first.string()},
                          otter::git::k_local_timeout)
              .ok());

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] {
    return cache_bound_to(app, repo.root) &&
           app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  // A one-hour TTL proves the reload below comes from the watch event, never
  // from the per-kind expiry.
  app.git_panel_set_list_ttl_for_test(std::chrono::hours(1));
  git_panel_go_to(app, "Worktrees");
  pump_service_until(app, [&] { return view->rows().size() == 2; });
  const std::uint64_t loads = app.git_panel_worktree_loads();
  REQUIRE(loads >= 1);

  // A second worktree appears outside the app. Its directory under
  // <common>/worktrees is new, so the registered PARENT is what announces
  // it.
  const std::filesystem::path second =
      otter::test::fresh_temp_dir("otter_app_git_panel_worktrees_event_second");
  REQUIRE(otter::git::run(repo.root, {"worktree", "add", second.string()},
                          otter::git::k_local_timeout)
              .ok());
  const std::filesystem::path git_dir = app.git_client()->repo()->git_dir;
  const std::uint64_t events = app.git_cache()->events();
  app.handle_watch_event({otter::file::Watch_kind::created,
                          git_dir / "worktrees" / second.filename()},
                         otter::history::now_ms());
  // The invalidation is synchronous: the snapshot is dirty before any tick.
  CHECK(app.git_cache()->events() > events);
  pump_service_until(app,
                     [&] { return app.git_panel_worktree_loads() > loads; });
  pump_service_until(app, [&] { return view->rows().size() == 3; });
  bool saw_second = false;
  for (const otter::ui::Git_view::Row &row : view->rows())
    if (path_same(row.id, second))
      saw_second = true;
  CHECK(saw_second);
}

TEST_CASE("git panel: a reflog watch event reloads the Stash list") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_git_panel_reflog_event");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\n");
  commit_all(repo.root, "base");

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] {
    return cache_bound_to(app, repo.root) &&
           app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  app.git_panel_set_list_ttl_for_test(std::chrono::hours(1));
  git_panel_go_to(app, "Stash");
  pump_service_until(app, [&] { return view->empty_text() == "No stashes"; });
  const std::uint64_t loads = app.git_panel_stash_loads();
  REQUIRE(loads >= 1);

  // A stash lands outside the app; the reflog tree is the event's source.
  write_repo_file(repo.root / "a.txt", "stash one\n");
  REQUIRE(otter::git::run(repo.root, {"stash", "push", "-m", "one"},
                          otter::git::k_local_timeout)
              .ok());
  const std::filesystem::path git_dir = app.git_client()->repo()->git_dir;
  const std::uint64_t events = app.git_cache()->events();
  app.handle_watch_event(
      {otter::file::Watch_kind::modified, git_dir / "logs" / "refs" / "stash"},
      otter::history::now_ms());
  CHECK(app.git_cache()->events() > events);
  pump_service_until(app, [&] { return app.git_panel_stash_loads() > loads; });
  pump_service_until(app, [&] { return view->rows().size() == 1; });
  REQUIRE(view->rows().size() == 1);
  CHECK(view->rows()[0].id == "stash@{0}");
}

TEST_CASE("git panel: an install refreshes the visible Stash tab, showing "
          "reloads it") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_git_panel_stash_refresh");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\n");
  commit_all(repo.root, "base");
  write_repo_file(repo.root / "a.txt", "stash one\n");
  REQUIRE(otter::git::run(repo.root, {"stash", "push", "-m", "one"},
                          otter::git::k_local_timeout)
              .ok());

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] {
    return cache_bound_to(app, repo.root) &&
           app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  git_panel_go_to(app, "Stash");
  pump_service_until(app, [&] { return view->rows().size() == 1; });
  const std::uint64_t loads = app.git_panel_stash_loads();
  REQUIRE(loads >= 1);

  // A second stash with the tab visible: the install invalidates and the
  // visible tab refetches.
  write_repo_file(repo.root / "a.txt", "stash two\n");
  REQUIRE(otter::git::run(repo.root, {"stash", "push", "-m", "two"},
                          otter::git::k_local_timeout)
              .ok());
  app.git_cache()->mark_dirty();
  pump_service_until(app, [&] { return app.git_panel_stash_loads() > loads; });
  pump_service_until(app, [&] { return view->rows().size() == 2; });

  // Hidden, a new stash invalidates the list but pays no refetch.
  REQUIRE(app.git_panel_toggle()); // hides (the panel is focused)
  write_repo_file(repo.root / "a.txt", "stash three\n");
  REQUIRE(otter::git::run(repo.root, {"stash", "push", "-m", "three"},
                          otter::git::k_local_timeout)
              .ok());
  const std::uint64_t hidden_loads = app.git_panel_stash_loads();
  app.git_cache()->mark_dirty();
  pump_service_for(app, std::chrono::milliseconds(300));
  CHECK(app.git_panel_stash_loads() == hidden_loads);

  // Showing again repaints and reloads the invalidated tab.
  REQUIRE(app.git_panel_toggle());
  pump_service_until(app,
                     [&] { return app.git_panel_stash_loads() > hidden_loads; });
  pump_service_until(app, [&] { return view->rows().size() == 3; });
  CHECK(view->rows()[0].id == "stash@{0}");
}

TEST_CASE("git panel: a workspace switch drops and reloads the data tabs") {
  REQUIRE(g_dummy_env);
  const auto repo_a = make_git_repo("otter_app_git_panel_data_a");
  force_branch_main(repo_a);
  write_repo_file(repo_a / "a.txt", "one\n");
  commit_all(repo_a, "base a");
  write_repo_file(repo_a / "a.txt", "stash a\n");
  REQUIRE(otter::git::run(repo_a, {"stash", "push", "-m", "stash a"},
                          otter::git::k_local_timeout)
              .ok());
  const std::filesystem::path sibling =
      otter::test::fresh_temp_dir("otter_app_git_panel_data_a_wt");
  REQUIRE(otter::git::run(repo_a, {"worktree", "add", sibling.string()},
                          otter::git::k_local_timeout)
              .ok());

  const auto repo_b = make_git_repo("otter_app_git_panel_data_b");
  force_branch_main(repo_b);
  write_repo_file(repo_b / "b.txt", "b\n");
  commit_all(repo_b, "base b");

  const Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const Scoped_env_var workspace("OTTER_ROOT", repo_a.string().c_str());
  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] {
    return cache_bound_to(app, repo_a) && app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);

  // History (repo_a's subject), Stash (one entry) and Worktrees (two).
  git_panel_go_to(app, "History");
  pump_service_until(app, [&] {
    return view->rows().size() == 1 &&
           view->rows()[0].subject == "base a";
  });
  git_panel_go_to(app, "Stash");
  pump_service_until(app, [&] { return view->rows().size() == 1; });
  CHECK(view->rows()[0].id == "stash@{0}");
  git_panel_go_to(app, "Worktrees");
  pump_service_until(app, [&] { return view->rows().size() == 2; });

  REQUIRE(app.set_workspace(repo_b));
  pump_service_until(app, [&] { return cache_bound_to(app, repo_b); });

  // The active Worktrees tab drops repo_a's rows and reloads repo_b's single
  // checkout.
  pump_service_until(app, [&] { return view->rows().size() == 1; });
  CHECK(path_same(view->rows()[0].id, repo_b));

  // History reloads from the new root.
  git_panel_go_to(app, "History");
  pump_service_until(app, [&] {
    return view->rows().size() == 1 &&
           view->rows()[0].subject == "base b";
  });
  CHECK(view->rows()[0].text.find("base a") == std::string::npos);

  // Stash has no entries in repo_b.
  git_panel_go_to(app, "Stash");
  pump_service_until(app, [&] { return view->empty_text() == "No stashes"; });
  CHECK(view->rows().empty());
}

TEST_CASE("git panel: a failed commit detail read clears the loading notice") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_git_panel_detail_fail");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "a\n");
  commit_all(repo.root, "base");

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] {
    return cache_bound_to(app, repo.root) && app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  git_panel_go_to(app, "History");
  pump_service_until(app, [&] { return view->rows().size() == 1; });

  // Make the detail read fail: the repository stops being one. The failure
  // must not park "Loading commit…" behind the cache's retry backoff.
  std::error_code ec;
  std::filesystem::rename(repo.root / ".git", repo.root / ".git-hidden", ec);
  REQUIRE_FALSE(ec);
  otter::test::run_command(app, "list_activate");
  pump_service_until(app, [&] {
    return app.status_notice().find("Loading commit…") == std::string::npos;
  });
  // The list itself is untouched (the last good page stays visible).
  CHECK(view->rows().size() == 1);

  std::filesystem::rename(repo.root / ".git-hidden", repo.root / ".git", ec);
  REQUIRE_FALSE(ec);
}

TEST_CASE("git panel: a commit made while the panel is destroyed refreshes "
          "history") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_git_panel_destroy_commit");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "a\n");
  commit_all(repo.root, "base");

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] {
    return cache_bound_to(app, repo.root) && app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  git_panel_go_to(app, "History");
  pump_service_until(app, [&] { return view->rows().size() == 1; });

  REQUIRE(app.destroy_panel("git"));
  CHECK(app.git_panel_view() == nullptr);
  write_repo_file(repo.root / "b.txt", "b\n");
  commit_all(repo.root, "second");
  app.git_cache()->mark_dirty();
  // The tick keeps running with no panel: the new install retires the pages.
  pump_service_for(app, std::chrono::milliseconds(400));

  REQUIRE(app.git_panel_toggle());
  view = app.git_panel_view();
  REQUIRE(view != nullptr);
  git_panel_go_to(app, "History");
  pump_service_until(app, [&] {
    return view->rows().size() == 2 && view->rows()[0].subject == "second";
  });
}

// -- merge view (phase 18, G-V4) -------------------------------------------

namespace {

struct Merge_repo {
  std::filesystem::path root;
  otter::test::Scoped_env_var no_git{"OTTER_NO_GIT", nullptr};
  otter::test::Scoped_env_var workspace;

  explicit Merge_repo(const std::string &name)
      : root(make_git_repo(name)),
        workspace("OTTER_ROOT", root.string().c_str()) {}
};

void run_git(const std::filesystem::path &root,
             const std::vector<std::string> &args) {
  REQUIRE(
      otter::git::run(root, args, otter::git::k_local_timeout).ok());
}

// Two branches edit the same paths; the failed merge leaves git's markers in
// the worktree and unmerged rows in the index.
void make_conflicts(const std::filesystem::path &root,
                    const std::vector<std::string> &paths,
                    const std::vector<std::string> &bases,
                    const std::vector<std::string> &ours,
                    const std::vector<std::string> &theirs) {
  REQUIRE(paths.size() == bases.size());
  REQUIRE(paths.size() == ours.size());
  REQUIRE(paths.size() == theirs.size());
  force_branch_main(root);
  for (std::size_t i = 0; i < paths.size(); ++i)
    write_repo_file(root / paths[i], bases[i]);
  commit_all(root, "base");
  run_git(root, {"checkout", "-q", "-b", "feature"});
  for (std::size_t i = 0; i < paths.size(); ++i)
    write_repo_file(root / paths[i], theirs[i]);
  commit_all(root, "theirs");
  run_git(root, {"checkout", "-q", "main"});
  for (std::size_t i = 0; i < paths.size(); ++i)
    write_repo_file(root / paths[i], ours[i]);
  commit_all(root, "ours");
  REQUIRE_FALSE(
      otter::git::run(root, {"merge", "feature"}, otter::git::k_local_timeout)
          .ok());
}

void pump_conflict_snapshot(App &app, const std::filesystem::path &root) {
  pump_service_until(app, [&] {
    if (!cache_bound_to(app, root))
      return false;
    const auto &snapshot = app.git_cache()->get();
    if (!snapshot)
      return false;
    for (const otter::git::File_status &file : snapshot->files)
      if (file.unmerged)
        return true;
    return false;
  });
}

bool snapshot_lists_unmerged(App &app, const std::string &path) {
  const auto &snapshot = app.git_cache()->get();
  if (!snapshot)
    return false;
  for (const otter::git::File_status &file : snapshot->files)
    if (file.unmerged && file.path == path)
      return true;
  return false;
}

} // namespace

TEST_CASE("merge marker spans cover marker lines from parsed regions") {
  const std::string text = "zero\n"
                           "<<<<<<< HEAD\n"
                           "ours\n"
                           "=======\n"
                           "theirs\n"
                           ">>>>>>> feature\n"
                           "last\n";
  const auto spans_of = [](std::string_view body) {
    otter::document::Document doc;
    doc.set_text(std::string(body));
    return otter::app::merge_marker_spans(doc);
  };
  const auto spans = spans_of(text);
  REQUIRE(spans.size() == 3);
  const std::string start_marker = "<<<<<<< HEAD";
  const std::string separator_marker = "=======";
  const std::string end_marker = ">>>>>>> feature";
  CHECK(spans[0].start_byte == text.find("<<<<<<<"));
  CHECK(spans[0].end_byte == spans[0].start_byte + start_marker.size());
  CHECK(spans[1].start_byte == text.find("======="));
  CHECK(spans[1].end_byte == spans[1].start_byte + separator_marker.size());
  CHECK(spans[2].start_byte == text.find(">>>>>>>"));
  CHECK(spans[2].end_byte == spans[2].start_byte + end_marker.size());
  for (const otter::document::PropertySpan &span : spans) {
    CHECK(span.priority == 20);
    CHECK(span.source == "merge-marker");
    CHECK(std::get<std::string>(span.props.at("face")) == "diag.error");
  }

  // Marker-shaped lines OUTSIDE a region (a divider, an RST underline, an
  // unclosed start) paint nothing: the spans derive from the parser.
  CHECK(spans_of("title\n=======\nbody\n").empty());
  CHECK(spans_of("<<<<<<<< nope\n=======\n").empty());
  CHECK(spans_of("<<<<<<< A\nunclosed\n").empty());
}

TEST_CASE("merge marker spans read a mapped document across a chunk boundary") {
  // The scanner consumes the document's chunk views. A marker line split by
  // the 1 MiB leaf boundary must still paint: the prefix here starts three
  // bytes before the boundary, and the CRLFs make the span ends trim.
  constexpr std::size_t kChunk = 1u << 20;
  std::string body(kChunk - 3, 'x');
  body.back() = '\n'; // the marker line starts at the last filler byte + 1
  const std::size_t begin = body.size();
  body += "<<<<<<< HEAD\r\n";
  body += "ours\r\n";
  const std::size_t separator = body.size();
  body += "=======\r\n";
  body += "theirs\r\n";
  const std::size_t theirs_line = body.size();
  body += ">>>>>>> feature\r\n";

  otter::test::Mapped_blob blob =
      otter::test::make_blob("otter_app_merge_chunk.txt", body);
  otter::document::Document doc;
  doc.open_mapped(blob.file, kChunk);
  const auto spans = otter::app::merge_marker_spans(doc);
  REQUIRE(spans.size() == 3);
  CHECK(spans[0].start_byte == begin);
  CHECK(spans[0].end_byte == begin + std::string("<<<<<<< HEAD").size());
  CHECK(spans[1].start_byte == separator);
  CHECK(spans[1].end_byte == separator + std::string("=======").size());
  CHECK(spans[2].start_byte == theirs_line);
  CHECK(spans[2].end_byte ==
        theirs_line + std::string(">>>>>>> feature").size());
}

TEST_CASE("merge accept: ours replaces the region as one undo step") {
  REQUIRE(g_dummy_env);
  Merge_repo repo("otter_app_merge_ours");
  make_conflicts(repo.root, {"conflict.txt"}, {"base\n"}, {"ours\n"},
                 {"theirs\n"});

  App app;
  otter::test::hide_files_panel(app);
  pump_conflict_snapshot(app, repo.root);
  REQUIRE(app.load_file((repo.root / "conflict.txt").string()));

  const std::string original = text_of(app.document());
  const auto regions = otter::git::find_conflict_regions(original);
  REQUIRE(regions.size() == 1);
  REQUIRE(app.editor().select_range(regions.front().begin + 7,
                                    regions.front().begin + 7));
  otter::test::run_command(app, "merge_accept_ours");
  CHECK(text_of(app.document()) == "ours\n");

  // The whole marker block came back with ONE undo; redo reapplies it.
  otter::test::run_command(app, "undo");
  CHECK(text_of(app.document()) == original);
  otter::test::run_command(app, "redo");
  CHECK(text_of(app.document()) == "ours\n");
}

TEST_CASE("merge accept: theirs and both keep exactly the chosen sides") {
  REQUIRE(g_dummy_env);
  Merge_repo repo("otter_app_merge_sides");
  make_conflicts(repo.root, {"a.txt", "b.txt"}, {"base-a\n", "base-b\n"},
                 {"ours-a\n", "ours-b\n"}, {"theirs-a\n", "theirs-b\n"});

  App app;
  otter::test::hide_files_panel(app);
  pump_conflict_snapshot(app, repo.root);

  REQUIRE(app.load_file((repo.root / "a.txt").string()));
  auto regions = otter::git::find_conflict_regions(text_of(app.document()));
  REQUIRE(regions.size() == 1);
  REQUIRE(app.editor().select_range(regions.front().begin + 7,
                                    regions.front().begin + 7));
  otter::test::run_command(app, "merge_accept_theirs");
  CHECK(text_of(app.document()) == "theirs-a\n");

  REQUIRE(app.load_file((repo.root / "b.txt").string()));
  regions = otter::git::find_conflict_regions(text_of(app.document()));
  REQUIRE(regions.size() == 1);
  REQUIRE(app.editor().select_range(regions.front().begin + 7,
                                    regions.front().begin + 7));
  otter::test::run_command(app, "merge_accept_both");
  CHECK(text_of(app.document()) == "ours-b\ntheirs-b\n");
}

TEST_CASE("merge accept: no region under the cursor leaves the text") {
  REQUIRE(g_dummy_env);
  const std::string path =
      otter::test::write_file("otter_app_merge_plain.txt", "plain\n");
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(path));
  REQUIRE(app.editor().select_range(0, 0));

  otter::test::run_command(app, "merge_accept_theirs");
  CHECK(app.status_notice() == "No conflict at the cursor");
  CHECK(text_of(app.document()) == "plain\n");
}

TEST_CASE("merge accept: a read-only buffer is refused") {
  REQUIRE(g_dummy_env);
  const std::string text = "<<<<<<< HEAD\n"
                           "ours\n"
                           "=======\n"
                           "theirs\n"
                           ">>>>>>> feature\n";
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.open_buffer_text("merge-result", text, /*read_only=*/true));

  otter::test::run_command(app, "merge_accept_ours");
  CHECK(app.status_notice() == "Read-only buffer");
  CHECK(text_of(app.document()) == text);
}

TEST_CASE("merge accept: the last accept stages the resolved path") {
  REQUIRE(g_dummy_env);
  Merge_repo repo("otter_app_merge_stage");
  // The two edited lines sit far enough apart that git keeps two separate
  // conflict regions (adjacent hunks coalesce into one).
  make_conflicts(repo.root, {"conflict.txt"},
                 {"one\nbase-one\nthree\nfour\nfive\nsix\nseven\n"
                  "eight\nbase-two\nnine\n"},
                 {"one\nours-one\nthree\nfour\nfive\nsix\nseven\n"
                  "eight\nours-two\nnine\n"},
                 {"one\ntheirs-one\nthree\nfour\nfive\nsix\nseven\n"
                  "eight\ntheirs-two\nnine\n"});

  App app;
  otter::test::hide_files_panel(app);
  pump_conflict_snapshot(app, repo.root);
  REQUIRE(app.load_file((repo.root / "conflict.txt").string()));

  auto regions = otter::git::find_conflict_regions(text_of(app.document()));
  REQUIRE(regions.size() == 2);
  REQUIRE(app.editor().select_range(regions[0].begin + 7,
                                    regions[0].begin + 7));
  otter::test::run_command(app, "merge_accept_ours");
  // One region remains: the file is not staged yet.
  CHECK(snapshot_lists_unmerged(app, "conflict.txt"));
  CHECK(text_of(app.document()).find("<<<<<<<") != std::string::npos);

  regions = otter::git::find_conflict_regions(text_of(app.document()));
  REQUIRE(regions.size() == 1);
  REQUIRE(app.editor().select_range(regions.front().begin + 7,
                                    regions.front().begin + 7));
  otter::test::run_command(app, "merge_accept_theirs");
  CHECK(text_of(app.document()) ==
        "one\nours-one\nthree\nfour\nfive\nsix\nseven\neight\n"
        "theirs-two\nnine\n");

  // The last accept saves the buffer, and the save completion stages it;
  // the service tick settles that add and the status snapshot loses the
  // unmerged row.
  pump_service_until(app, [&] {
    const auto staged =
        otter::git::run(repo.root, {"diff", "--cached", "--name-only"},
                        otter::git::k_local_timeout);
    return staged.ok() && staged.out.find("conflict.txt") != std::string::npos;
  });
  pump_service_until(
      app, [&] { return !snapshot_lists_unmerged(app, "conflict.txt"); });
  // The STAGED blob is the resolved bytes, never the marker file the merge
  // left on disk.
  const auto blob =
      otter::git::run(repo.root, {"show", ":conflict.txt"},
                      otter::git::k_local_timeout);
  REQUIRE(blob.ok());
  CHECK(blob.out ==
        "one\nours-one\nthree\nfour\nfive\nsix\nseven\neight\n"
        "theirs-two\nnine\n");
  CHECK(blob.out.find("<<<<<<<") == std::string::npos);
  CHECK(blob.out.find(">>>>>>>") == std::string::npos);
  // The success notice is in the history (the status line itself can hold
  // an unrelated notice by the time the save/add land).
  pump_service_until(app, [&] {
    const auto &history = app.notifications().history();
    return !history.empty() &&
           history.front().text == "Conflicts resolved: conflict.txt staged";
  });
}

TEST_CASE("merge stage: a read-only instance refuses the resolved add") {
  REQUIRE(g_dummy_env);
  const Scoped_env_var session_on("OTTER_NO_SESSION", nullptr);
  const Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  const Scoped_env_var no_res("OTTER_RESOURCE_DIR", nullptr);

  Merge_repo repo("otter_app_merge_stage_readonly");
  // Two separated conflict regions, exactly as the writable staging case: the
  // second accept saves the resolved buffer, and the save completion is what
  // would hand the path to `git add`.
  make_conflicts(repo.root, {"conflict.txt"},
                 {"one\nbase-one\nthree\nfour\nfive\nsix\nseven\n"
                  "eight\nbase-two\nnine\n"},
                 {"one\nours-one\nthree\nfour\nfive\nsix\nseven\n"
                  "eight\nours-two\nnine\n"},
                 {"one\ntheirs-one\nthree\nfour\nfive\nsix\nseven\n"
                  "eight\ntheirs-two\nnine\n"});

  // Another instance's writer lock, at the exact path the App derives.
  const std::string lock_path = otter::history::hashed_key_path(
      otter::platform::data_dir(), "workspaces", repo.root.string(), ".lock");
  std::error_code ec;
  std::filesystem::create_directories(
      std::filesystem::path(lock_path).parent_path(), ec);
  otter::platform::File_lock held;
  REQUIRE(held.try_acquire(lock_path));

  App app;
  REQUIRE(app.read_only());
  otter::test::hide_files_panel(app);
  pump_conflict_snapshot(app, repo.root);
  REQUIRE(app.load_file((repo.root / "conflict.txt").string()));

  auto regions = otter::git::find_conflict_regions(text_of(app.document()));
  REQUIRE(regions.size() == 2);
  REQUIRE(app.editor().select_range(regions[0].begin + 7,
                                    regions[0].begin + 7));
  otter::test::run_command(app, "merge_accept_ours");
  regions = otter::git::find_conflict_regions(text_of(app.document()));
  REQUIRE(regions.size() == 1);
  REQUIRE(app.editor().select_range(regions.front().begin + 7,
                                    regions.front().begin + 7));
  otter::test::run_command(app, "merge_accept_theirs");

  // The save completion would stage the resolved path; the kernel gate refuses
  // it, so the index stays empty, the row stays unmerged, and exactly one
  // read-only refusal is posted (a later watcher notice may front it).
  pump_service_until(app, [&] {
    for (const otter::app::Message &message : app.notifications().history())
      if (message.text == "Read-only instance")
        return true;
    return false;
  });
  int read_only_notices = 0;
  for (const otter::app::Message &message : app.notifications().history())
    if (message.text == "Read-only instance")
      ++read_only_notices;
  CHECK(read_only_notices == 1);
  // An unmerged path already shows in `diff --cached`, so "not staged" is the
  // remaining conflict stages: a successful `git add` would clear them.
  const auto conflict_stages =
      otter::git::run(repo.root, {"ls-files", "-u", "--", "conflict.txt"},
                      otter::git::k_local_timeout);
  REQUIRE(conflict_stages.ok());
  CHECK_FALSE(conflict_stages.out.empty());
  CHECK(snapshot_lists_unmerged(app, "conflict.txt"));
}

// -- git panel context menu (G-V2c-1) ---------------------------------------

namespace {

// The y of a painted row in screen coordinates. The press must land on the
// row's band: rows_top = line_h + 4, rect-local, and the view stores
// first_row.
float git_row_y(App &app, const otter::ui::Git_view &view, std::size_t index) {
  const otter::ui::Rect rect = panel_of(app, "git")->rect();
  const float h = app.line_height();
  REQUIRE(h > 0.0f);
  REQUIRE(index >= view.first_row());
  return rect.y + (h + 4.0f) +
         static_cast<float>(index - view.first_row()) * h + h / 2.0f;
}

void right_press_git_row(App &app, const otter::ui::Git_view &view,
                         std::size_t index) {
  const otter::ui::Rect rect = panel_of(app, "git")->rect();
  push_right_press(rect.x + 4.0f, git_row_y(app, view, index));
  app.pump_frame_for_test();
}

// Load the built-in git plugin against the repository at `root` (the
// on_git_repo trigger fires once discovery installs).
void load_git_plugin(App &app, const std::filesystem::path &root) {
  const auto base = otter::sdl::base_path();
  REQUIRE(base);
  app.script()->loader()->load_all(*base);
  auto *loader = app.script()->loader();
  REQUIRE(loader != nullptr);
  pump_service_until(app, [&] {
    return loader->is_loaded("git") && cache_bound_to(app, root);
  });
}

// One modified file committed at HEAD, the panel toggled and its rows
// pumped: `rows` is header + file (size 2), selected lands on the file.
// Callers with more files pump the exact size themselves.
void show_git_panel(App &app, const std::filesystem::path &root) {
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] {
    return cache_bound_to(app, root) && app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  REQUIRE(app.git_panel_view() != nullptr);
  pump_service_until(app,
                     [&] { return app.git_panel_view()->rows().size() >= 2; });
}

// A clean worktree (no Status rows): the cache binds, the panel toggles, and
// the caller pumps the tab it needs.
void show_git_panel_clean(App &app, const std::filesystem::path &root) {
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] {
    return cache_bound_to(app, root) && app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  REQUIRE(app.git_panel_view() != nullptr);
}

} // namespace

// -- EXT19: buffer vs index ------------------------------------------------

TEST_CASE("git diff EXT19: a dirty buffer diffs the index against the buffer") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_diff_buffer_dirty");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\n");
  commit_all(repo.root, "base");
  // The status row exists because the DISK differs from the index; the
  // buffer then diverges further without saving.
  write_repo_file(repo.root / "a.txt", "one\ndisk\n");

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] { return cache_bound_to(app, repo.root); });
  REQUIRE(app.load_file((repo.root / "a.txt").string()));
  // Edit WITHOUT saving: the whole body becomes "one\ntwo\n".
  otter::test::run_command(app, "select_all");
  REQUIRE(app.editor().on_text_input("one\ntwo\n"));
  REQUIRE(app.document().modified());

  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  pump_service_until(app, [&] { return view->rows().size() == 2; });
  REQUIRE(view->rows()[view->selected()].path == "a.txt");

  otter::test::run_command(app, "git_panel_open");
  pump_service_until(app, [&] { return app.diff_pair_count() == 1; });

  // Old side: the INDEX stays "one\n"; the unsaved "two" must not appear.
  REQUIRE(app.active_tab_index() == 1);
  CHECK(app.tab_display_name(app.active_tab_index()) == "a/a.txt (index)");
  CHECK(otter::test::text_of(app.document()) == "one\n");
  CHECK(otter::test::text_of(app.document()).find("two") == std::string::npos);
  const std::uint64_t left_tab_id = app.active_tab_id();

  // New side: the in-memory buffer, including the unsaved edit.
  otter::test::run_command(app, "window_next");
  CHECK(app.tab_display_name(app.active_tab_index()) ==
        "b/a.txt (worktree)");
  CHECK(otter::test::text_of(app.document()) == "one\ntwo\n");

  // The identical snapshot re-focuses the existing pair instead of opening a
  // second one or rebuilding the split.
  const std::size_t tabs_before = app.tab_count();
  otter::test::run_command(app, "git_panel_open");
  for (int i = 0; i < 20; ++i)
    app.service_frame_for_test();
  CHECK(app.diff_pair_count() == 1);
  CHECK(app.tab_count() == tabs_before);
  CHECK(app.editor_pane_count() == 2);
  // The same side tab, not a rebuilt one: a retire-and-rebuild would mint a
  // fresh tab id even though the counts converge.
  CHECK(app.active_tab_id() == left_tab_id);
}

TEST_CASE("git diff EXT19: a new buffer edit replaces the stale pair") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_diff_buffer_stale");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\n");
  commit_all(repo.root, "base");
  // A disk-side change keeps the status row while the buffer is dirty.
  write_repo_file(repo.root / "a.txt", "one\ndisk\n");

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] { return cache_bound_to(app, repo.root); });
  REQUIRE(app.load_file((repo.root / "a.txt").string()));
  otter::test::run_command(app, "select_all");
  REQUIRE(app.editor().on_text_input("one\ntwo\n"));
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  pump_service_until(app, [&] { return view->rows().size() == 2; });
  otter::test::run_command(app, "git_panel_open");
  pump_service_until(app, [&] { return app.diff_pair_count() == 1; });

  // Save through the real key path, then edit again to a different dirty
  // body.
  REQUIRE(app.switch_tab(0));
  push_save();
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  REQUIRE_FALSE(app.document().modified());
  otter::test::run_command(app, "select_all");
  REQUIRE(app.editor().on_text_input("one\nthree\n"));
  REQUIRE(app.document().modified());

  otter::test::run_command(app, "git_panel_open");
  pump_service_until(app, [&] { return app.diff_pair_count() == 1; });

  // The old snapshot pair is gone; the new pair is the only one, in the
  // reused split, and shows the current bytes rather than the stale "two".
  CHECK(app.editor_pane_count() == 2);
  REQUIRE(app.active_tab_index() == 1);
  CHECK(app.tab_display_name(app.active_tab_index()) == "a/a.txt (index)");
  CHECK(otter::test::text_of(app.document()) == "one\n");
  otter::test::run_command(app, "window_next");
  CHECK(app.tab_display_name(app.active_tab_index()) ==
        "b/a.txt (worktree)");
  CHECK(otter::test::text_of(app.document()) == "one\nthree\n");
  CHECK(otter::test::text_of(app.document()).find("two") == std::string::npos);
}

TEST_CASE("git diff EXT19: saving the buffer returns to the disk diff") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_diff_buffer_saved");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\n");
  commit_all(repo.root, "base");
  write_repo_file(repo.root / "a.txt", "one\ndisk\n");

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] { return cache_bound_to(app, repo.root); });
  REQUIRE(app.load_file((repo.root / "a.txt").string()));
  otter::test::run_command(app, "select_all");
  REQUIRE(app.editor().on_text_input("one\ntwo\n"));
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  pump_service_until(app, [&] { return view->rows().size() == 2; });
  otter::test::run_command(app, "git_panel_open");
  pump_service_until(app, [&] { return app.diff_pair_count() == 1; });

  REQUIRE(app.switch_tab(0));
  push_save();
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  REQUIRE_FALSE(app.document().modified());

  // The clean buffer no longer qualifies: the saved disk bytes are the new
  // side (the earlier snapshot pair is retired).
  otter::test::run_command(app, "git_panel_open");
  pump_service_until(app, [&] { return app.diff_pair_count() == 1; });
  REQUIRE(app.active_tab_index() == 1);
  CHECK(app.tab_display_name(app.active_tab_index()) == "a/a.txt (index)");
  CHECK(otter::test::text_of(app.document()) == "one\n");
  otter::test::run_command(app, "window_next");
  CHECK(app.tab_display_name(app.active_tab_index()) ==
        "b/a.txt (worktree)");
  CHECK(otter::test::text_of(app.document()) == "one\ntwo\n");
}

TEST_CASE("git diff EXT19: a deleted row diffs the index against the disk") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_diff_buffer_deleted");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\n");
  commit_all(repo.root, "base");

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] {
    return cache_bound_to(app, repo.root) && app.git_cache()->get().has_value();
  });
  REQUIRE(app.load_file((repo.root / "a.txt").string()));
  // Dirty the buffer WITHOUT saving so it keeps two lines in memory.
  otter::test::run_command(app, "select_all");
  REQUIRE(app.editor().on_text_input("one\ntwo\n"));
  REQUIRE(app.document().modified());

  // Drop the tab's watch first: the on-disk delete must not clear the tab's
  // path, or the row would no longer be a dirty buffer to fall back to.
  app.unwatch_key_for_test(repo.root / "a.txt");
  std::error_code ec;
  REQUIRE(std::filesystem::remove(repo.root / "a.txt", ec));
  REQUIRE_FALSE(ec);
  app.git_cache()->mark_dirty();
  pump_service_until(app, [&] {
    const auto snapshot = app.git_cache()->get();
    if (!snapshot)
      return false;
    for (const otter::git::File_status &file : snapshot->files)
      if (file.path == "a.txt")
        return file.worktree == otter::git::Change::deleted;
    return false;
  });

  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  pump_service_until(app, [&] {
    return std::any_of(view->rows().begin(), view->rows().end(),
                       [](const otter::ui::Git_view::Row &row) {
                         return !row.header && row.path == "a.txt";
                       });
  });
  std::size_t row = view->rows().size();
  for (std::size_t i = 0; i < view->rows().size(); ++i)
    if (!view->rows()[i].header && view->rows()[i].path == "a.txt")
      row = i;
  REQUIRE(row < view->rows().size());
  REQUIRE(view->select_row(row));

  otter::test::run_command(app, "git_panel_open");
  pump_service_until(app, [&] { return app.diff_pair_count() == 1; });

  // A deleted worktree has no buffer side: the index blob still holds "one"
  // and the new side is empty. The unsaved two-line buffer must not answer.
  // The a-side assertions below are intentionally NON-discriminating: the
  // buffer form shows the same index side. The discriminating signal is the
  // empty b-side — the buffer form would carry "one\ntwo\n" there.
  REQUIRE(app.active_tab_index() == 1);
  CHECK(app.tab_display_name(app.active_tab_index()) == "a/a.txt (index)");
  CHECK(otter::test::text_of(app.document()) == "one\n");
  otter::test::run_command(app, "window_next");
  CHECK(app.tab_display_name(app.active_tab_index()) == "b/ (worktree)");
  CHECK(otter::test::text_of(app.document()).empty());
}

TEST_CASE("git diff EXT19: a second open supersedes an in-flight build") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_diff_buffer_inflight");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\n");
  commit_all(repo.root, "base");
  write_repo_file(repo.root / "a.txt", "one\ndisk\n");

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] { return cache_bound_to(app, repo.root); });
  REQUIRE(app.load_file((repo.root / "a.txt").string()));
  otter::test::run_command(app, "select_all");
  REQUIRE(app.editor().on_text_input("one\ntwo\n"));
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  pump_service_until(app, [&] { return view->rows().size() == 2; });

  // Queue the first buffer build and edit again before it settles: the
  // second request retires the in-flight build rather than racing it.
  otter::test::run_command(app, "git_panel_open");
  otter::test::run_command(app, "select_all");
  REQUIRE(app.editor().on_text_input("one\nfour\n"));
  otter::test::run_command(app, "git_panel_open");
  pump_service_until(app, [&] { return app.diff_pair_count() == 1; });

  REQUIRE(app.active_tab_index() == 1);
  CHECK(app.tab_display_name(app.active_tab_index()) == "a/a.txt (index)");
  CHECK(otter::test::text_of(app.document()) == "one\n");
  otter::test::run_command(app, "window_next");
  CHECK(otter::test::text_of(app.document()) == "one\nfour\n");
  CHECK(otter::test::text_of(app.document()).find("two") == std::string::npos);
}

TEST_CASE("git diff EXT19: a temp-file failure falls back to the disk diff") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_diff_buffer_fallback");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\n");
  commit_all(repo.root, "base");
  write_repo_file(repo.root / "a.txt", "one\ndisk\n");

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] { return cache_bound_to(app, repo.root); });
  REQUIRE(app.load_file((repo.root / "a.txt").string()));
  otter::test::run_command(app, "select_all");
  REQUIRE(app.editor().on_text_input("one\ntwo\n"));
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  pump_service_until(app, [&] { return view->rows().size() == 2; });

  // Point the cache dir at a regular file: the snapshot temp cannot be
  // created, so the buffer form declines and the disk diff answers.
  const std::string cache_dir =
      otter::test::fresh_temp_dir("otter_ext19_cache");
  std::error_code ec;
  std::filesystem::create_directories(cache_dir, ec);
  REQUIRE_FALSE(ec);
  const std::string blocker = cache_dir + "/blocker";
  {
    std::ofstream out(blocker, std::ios::binary);
    out << "x";
    REQUIRE(out.good());
  }
  {
    const Scoped_env_var cache("OTTER_CACHE_DIR", blocker.c_str());
    otter::test::run_command(app, "git_panel_open");
    pump_service_until(app, [&] { return app.diff_pair_count() == 1; });
  }

  REQUIRE(app.active_tab_index() == 1);
  CHECK(app.tab_display_name(app.active_tab_index()) == "a/a.txt (index)");
  CHECK(otter::test::text_of(app.document()) == "one\n");
  otter::test::run_command(app, "window_next");
  CHECK(app.tab_display_name(app.active_tab_index()) ==
        "b/a.txt (worktree)");
  CHECK(otter::test::text_of(app.document()) == "one\ndisk\n");
  CHECK(otter::test::text_of(app.document()).find("two") == std::string::npos);
}

TEST_CASE("git diff EXT19: an async index-temp failure falls back to the disk "
          "diff") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_diff_buffer_async_fallback");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\n");
  commit_all(repo.root, "base");
  write_repo_file(repo.root / "a.txt", "one\ndisk\n");

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] { return cache_bound_to(app, repo.root); });
  REQUIRE(app.load_file((repo.root / "a.txt").string()));
  otter::test::run_command(app, "select_all");
  REQUIRE(app.editor().on_text_input("one\ntwo\n"));
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  pump_service_until(app, [&] { return view->rows().size() == 2; });

  const std::string writable =
      otter::test::fresh_temp_dir("otter_ext19_async_cache");
  std::error_code ec;
  std::filesystem::create_directories(writable, ec);
  REQUIRE_FALSE(ec);
  const std::string blocker_dir =
      otter::test::fresh_temp_dir("otter_ext19_async_block");
  std::filesystem::create_directories(blocker_dir, ec);
  REQUIRE_FALSE(ec);
  const std::string blocker = blocker_dir + "/blocker";
  {
    std::ofstream out(blocker, std::ios::binary);
    out << "x";
    REQUIRE(out.good());
  }

  {
    // The snapshot temp succeeds under the writable cache dir; the queued
    // blob then settles while the cache dir points at a file, so writing the
    // INDEX temp fails inside service_diff_jobs and the async fallback runs.
    const Scoped_env_var cache("OTTER_CACHE_DIR", writable.c_str());
    otter::test::run_command(app, "git_panel_open");
    const Scoped_env_var blocked("OTTER_CACHE_DIR", blocker.c_str());
    pump_service_until(app, [&] { return app.diff_pair_count() == 1; });
  }

  REQUIRE(app.active_tab_index() == 1);
  CHECK(app.tab_display_name(app.active_tab_index()) == "a/a.txt (index)");
  CHECK(otter::test::text_of(app.document()) == "one\n");
  otter::test::run_command(app, "window_next");
  CHECK(otter::test::text_of(app.document()) == "one\ndisk\n");
  CHECK(otter::test::text_of(app.document()).find("two") == std::string::npos);
}

TEST_CASE("git diff EXT19: an oversized dirty buffer keeps the disk diff") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_diff_buffer_huge");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\n");
  commit_all(repo.root, "base");
  write_repo_file(repo.root / "a.txt", "one\ndisk\n");

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] { return cache_bound_to(app, repo.root); });
  REQUIRE(app.load_file((repo.root / "a.txt").string()));
  otter::test::run_command(app, "select_all");
  REQUIRE(app.editor().on_text_input(
      std::string(8 * 1024 * 1024 + 1, 'x')));
  REQUIRE(app.document().modified());
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  pump_service_until(app, [&] { return view->rows().size() == 2; });

  // The snapshot would exceed the diff-side cap: the disk diff answers.
  otter::test::run_command(app, "git_panel_open");
  pump_service_until(app, [&] { return app.diff_pair_count() == 1; });
  REQUIRE(app.active_tab_index() == 1);
  CHECK(otter::test::text_of(app.document()) == "one\n");
  otter::test::run_command(app, "window_next");
  CHECK(otter::test::text_of(app.document()) == "one\ndisk\n");
}

TEST_CASE("git diff EXT19: a clean buffer keeps the disk diff") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_diff_buffer_clean");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\n");
  commit_all(repo.root, "base");
  write_repo_file(repo.root / "a.txt", "one changed\n");

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] { return cache_bound_to(app, repo.root); });
  REQUIRE(app.load_file((repo.root / "a.txt").string())); // clean buffer
  REQUIRE_FALSE(app.document().modified());

  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  pump_service_until(app, [&] { return view->rows().size() == 2; });
  otter::test::run_command(app, "git_panel_open");
  pump_service_until(app, [&] { return app.diff_pair_count() == 1; });

  CHECK(app.tab_display_name(app.active_tab_index()) == "a/a.txt (index)");
  CHECK(otter::test::text_of(app.document()) == "one\n");
  otter::test::run_command(app, "window_next");
  CHECK(app.tab_display_name(app.active_tab_index()) ==
        "b/a.txt (worktree)");
  CHECK(otter::test::text_of(app.document()) == "one changed\n");
}

TEST_CASE("git diff EXT19: a staged row keeps index vs HEAD with a dirty "
          "buffer") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_diff_buffer_staged");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "staged.txt", "s\n");
  commit_all(repo.root, "base");
  write_repo_file(repo.root / "staged.txt", "s staged\n");
  REQUIRE(otter::git::run(repo.root, {"add", "staged.txt"},
                          otter::git::k_local_timeout)
              .ok());

  App app;
  otter::test::hide_files_panel(app);
  pump_service_until(app, [&] { return cache_bound_to(app, repo.root); });
  REQUIRE(app.load_file((repo.root / "staged.txt").string()));
  otter::test::run_command(app, "select_all");
  REQUIRE(app.editor().on_text_input("s buffer\n"));
  REQUIRE(app.document().modified());

  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  pump_service_until(app, [&] { return view->rows().size() == 2; });
  REQUIRE(view->rows()[view->selected()].path == "staged.txt");

  // The staged row is index_vs_head: the dirty buffer does not change it.
  otter::test::run_command(app, "git_panel_open");
  pump_service_until(app, [&] { return app.diff_pair_count() == 1; });
  CHECK(app.tab_display_name(app.active_tab_index()) ==
        "a/staged.txt (HEAD)");
  CHECK(otter::test::text_of(app.document()) == "s\n");
  otter::test::run_command(app, "window_next");
  CHECK(app.tab_display_name(app.active_tab_index()) ==
        "b/staged.txt (index)");
  CHECK(otter::test::text_of(app.document()) == "s staged\n");
}

TEST_CASE("git menu: refusals leave the panel untouched") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_git_menu_refusals");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\n");
  commit_all(repo.root, "base");
  write_repo_file(repo.root / "a.txt", "one changed\n");

  App app; // plugin off (the suite's default)
  show_git_panel(app, repo.root);
  auto *view = app.git_panel_view();
  REQUIRE(view->rows().size() == 2);
  REQUIRE(view->selected() == 1);
  const std::size_t selected_before = view->selected();

  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  const float h = app.line_height();
  REQUIRE(h > 0.0f);
  const otter::ui::Rect git_rect = panel_of(app, "git")->rect();

  // The tab strip: above rows_top, no row.
  push_right_press(git_rect.x + 4.0f, git_rect.y + h / 2.0f);
  app.pump_frame_for_test();
  CHECK(app.popup_count() == 0);
  CHECK(view->selected() == selected_before);

  // A group header opens nothing and does not move the selection.
  right_press_git_row(app, *view, 0);
  CHECK(app.popup_count() == 0);
  CHECK(view->selected() == selected_before);

  // The blank strip below the painted rows.
  push_right_press(git_rect.x + 4.0f, git_rect.y + git_rect.h - h / 2.0f);
  app.pump_frame_for_test();
  CHECK(app.popup_count() == 0);
  CHECK(view->selected() == selected_before);

  // Over the editor: the press focuses the editor, no menu.
  const otter::ui::Rect editor_rect = panel_of(app, "editor")->rect();
  push_right_press(editor_rect.x + editor_rect.w / 2.0f,
                   editor_rect.y + editor_rect.h / 2.0f);
  app.pump_frame_for_test();
  CHECK(app.popup_count() == 0);
  REQUIRE(app.focus_manager().focus() != nullptr);
  CHECK(app.focus_manager().focus()->id() == "editor");
  CHECK(view->selected() == selected_before);
}

TEST_CASE("git menu: every tab builds its own card") {
  REQUIRE(g_dummy_env);
  const Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr); // built-in on
  Diff_repo repo("otter_app_git_menu_tabs");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\n");
  commit_all(repo.root, "base");
  write_repo_file(repo.root / "a.txt", "one changed\n");
  REQUIRE(otter::git::run(repo.root, {"branch", "feature"},
                          otter::git::k_local_timeout)
              .ok());
  REQUIRE(otter::git::run(repo.root, {"tag", "v1.0"},
                          otter::git::k_local_timeout)
              .ok());
  REQUIRE(otter::git::run(repo.root,
                          {"remote", "add", "origin",
                           "https://example.com/r.git"},
                          otter::git::k_local_timeout)
              .ok());

  App app;
  load_git_plugin(app, repo.root);
  REQUIRE(app.commands().find_by_name("git_menu") != nullptr);
  show_git_panel(app, repo.root);
  auto *view = app.git_panel_view();
  REQUIRE(view->rows().size() == 2);
  const std::string path = view->rows()[1].path;
  REQUIRE(path == "a.txt");

  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  // Status: Stage / Unstage / Discard / Open diff / Stage all / Unstage all /
  // Commit…, titled by the path.
  right_press_git_row(app, *view, 1);
  REQUIRE(app.popup_count() == 1);
  CHECK(app.popup_action_count() == 7);
  CHECK(app.popup_front_title() == path);
  otter::sdl::push_key(otter::sdl::Key::escape);
  app.pump_frame_for_test();
  REQUIRE(app.popup_count() == 0);

  // Branches: Checkout, Merge, Rebase onto…, Abort merge, Abort rebase,
  // Create branch…, Rename branch… and Delete branch, titled by the branch
  // name.
  git_panel_go_to(app, "Branches");
  pump_service_until(app, [&] { return view->rows().size() == 2; });
  REQUIRE(view->active_tab_name() == "branches");
  const std::string branch = view->rows()[0].name;
  REQUIRE_FALSE(branch.empty());
  right_press_git_row(app, *view, 0);
  REQUIRE(app.popup_count() == 1);
  CHECK(app.popup_action_count() == 8);
  CHECK(app.popup_front_title() == branch);
  // The menu's Rebase onto… row reaches the plugin command and its card.
  app.popup_run_action(2);
  pump_service_until(app, [&] { return app.popup_action_count() == 2; });
  CHECK(app.popup_front_title() == "Rebase onto " + branch + "?");
  app.popup_run_action(1); // Cancel
  REQUIRE(app.popup_count() == 0);

  // Tags: Create tag… / Delete tag, titled by the tag name.
  git_panel_go_to(app, "Tags");
  REQUIRE(view->active_tab_name() == "tags");
  pump_service_until(app, [&] { return view->rows().size() == 1; });
  REQUIRE(view->rows()[0].name == "v1.0");
  right_press_git_row(app, *view, 0);
  REQUIRE(app.popup_count() == 1);
  CHECK(app.popup_action_count() == 2);
  CHECK(app.popup_front_title() == "v1.0");
  otter::sdl::push_key(otter::sdl::Key::escape);
  app.pump_frame_for_test();
  REQUIRE(app.popup_count() == 0);

  // Remotes: Add remote… / Remove remote / Fetch / Pull / Push, titled by the
  // remote name.
  git_panel_go_to(app, "Remotes");
  REQUIRE(view->active_tab_name() == "remotes");
  pump_service_until(app, [&] { return view->rows().size() == 1; });
  REQUIRE(view->rows()[0].name == "origin");
  right_press_git_row(app, *view, 0);
  REQUIRE(app.popup_count() == 1);
  CHECK(app.popup_action_count() == 5);
  CHECK(app.popup_front_title() == "origin");
  otter::sdl::push_key(otter::sdl::Key::escape);
  app.pump_frame_for_test();
  REQUIRE(app.popup_count() == 0);

  // History: Open commit / Checkout / Copy hash / Revert commit / Abort
  // revert / Cherry-pick commit / Abort cherry-pick, titled by the short oid.
  git_panel_go_to(app, "History");
  pump_service_until(app, [&] { return !view->rows().empty(); });
  REQUIRE(view->active_tab_name() == "history");
  const std::string short_oid = view->rows()[0].id.substr(0, 7);
  REQUIRE_FALSE(short_oid.empty());
  right_press_git_row(app, *view, 0);
  REQUIRE(app.popup_count() == 1);
  CHECK(app.popup_action_count() == 7);
  CHECK(app.popup_front_title() == short_oid);
  otter::sdl::push_key(otter::sdl::Key::escape);
  app.pump_frame_for_test();
  REQUIRE(app.popup_count() == 0);

  // Stash: View diff / Pop / Apply / Drop, titled by the stash ref.
  write_repo_file(repo.root / "a.txt", "stashed change\n");
  REQUIRE(otter::git::run(repo.root, {"stash", "push", "-m", "menu stash"},
                          otter::git::k_local_timeout)
              .ok());
  git_panel_go_to(app, "Stash");
  REQUIRE(view->active_tab_name() == "stash");
  pump_service_until(app, [&] { return view->rows().size() == 1; });
  REQUIRE(view->rows()[0].id == "stash@{0}");
  right_press_git_row(app, *view, 0);
  REQUIRE(app.popup_count() == 1);
  CHECK(app.popup_action_count() == 4);
  CHECK(app.popup_front_title() == "stash@{0}");
  otter::sdl::push_key(otter::sdl::Key::escape);
  app.pump_frame_for_test();
  REQUIRE(app.popup_count() == 0);

  // Worktrees: Add / Remove / Lock / Unlock / Move / Repair / Prune, titled
  // by the path.
  const std::filesystem::path sibling =
      otter::test::fresh_temp_dir("otter_app_git_menu_tabs_wt");
  REQUIRE(otter::git::run(repo.root, {"worktree", "add", sibling.string()},
                          otter::git::k_local_timeout)
              .ok());
  git_panel_go_to(app, "Worktrees");
  REQUIRE(view->active_tab_name() == "worktrees");
  pump_service_until(app, [&] { return view->rows().size() == 2; });
  std::size_t sibling_index = 0;
  for (std::size_t i = 0; i < view->rows().size(); ++i)
    if (path_same(view->rows()[i].id, sibling))
      sibling_index = i;
  REQUIRE(path_same(view->rows()[sibling_index].id, sibling));
  const std::string wait_title = view->rows()[sibling_index].id;
  right_press_git_row(app, *view, sibling_index);
  REQUIRE(app.popup_count() == 1);
  CHECK(app.popup_action_count() == 7);
  CHECK(app.popup_action_labels() ==
        std::vector<std::string>{"Add worktree…", "Remove", "Lock", "Unlock",
                                 "Move…", "Repair…", "Prune stale"});
  CHECK(app.popup_front_title() == wait_title);
}

TEST_CASE("git menu: the picked entry acts on the pointer row") {
  REQUIRE(g_dummy_env);
  const Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  Diff_repo repo("otter_app_git_menu_pointer");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "a\n");
  write_repo_file(repo.root / "b.txt", "b\n");
  commit_all(repo.root, "base");
  write_repo_file(repo.root / "a.txt", "a changed\n");
  write_repo_file(repo.root / "b.txt", "b changed\n");

  App app;
  load_git_plugin(app, repo.root);
  show_git_panel(app, repo.root);
  auto *view = app.git_panel_view();
  pump_service_until(app, [&] { return view->rows().size() == 3; });
  REQUIRE(view->selected() == 1); // a.txt
  REQUIRE(view->rows()[1].path == "a.txt");
  REQUIRE(view->rows()[2].path == "b.txt");

  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  // Right-press b.txt while a.txt is selected: the selection moves to the
  // pointer row, and slot 0 (Stage) acts on it.
  right_press_git_row(app, *view, 2);
  REQUIRE(app.popup_count() == 1);
  CHECK(app.popup_front_title() == "b.txt");
  REQUIRE(view->selected() == 2);
  app.popup_run_action(0);
  CHECK(app.popup_count() == 0);
  CHECK(view->selected() == 2);
  pump_service_until(app, [&] {
    const auto staged = otter::git::run(repo.root,
                                        {"diff", "--cached", "--name-only"},
                                        otter::git::k_status_timeout);
    return staged.ok() && staged.out.find("b.txt") != std::string::npos;
  });
  // The panel regroups from the refreshed snapshot: b.txt is staged.
  pump_service_until(app, [&] {
    return view->rows().size() == 4 && view->rows()[0].text == "Staged (1)";
  });
  CHECK(view->rows()[1].path == "b.txt");
}

TEST_CASE("git menu: the batch rows act on the whole tree") {
  REQUIRE(g_dummy_env);
  const Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr); // built-in on
  Diff_repo repo("otter_app_git_menu_batch");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "a\n");
  write_repo_file(repo.root / "b.txt", "b\n");
  commit_all(repo.root, "base");
  write_repo_file(repo.root / "a.txt", "a changed\n");
  write_repo_file(repo.root / "b.txt", "b changed\n");

  App app;
  load_git_plugin(app, repo.root);
  show_git_panel(app, repo.root);
  auto *view = app.git_panel_view();
  pump_service_until(app, [&] { return view->rows().size() == 3; });
  REQUIRE(view->rows()[1].path == "a.txt");
  REQUIRE(view->rows()[2].path == "b.txt");

  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  // Slot 4 (Stage all) stages both modified files, not just the pointer row.
  right_press_git_row(app, *view, 2);
  REQUIRE(app.popup_count() == 1);
  app.popup_run_action(4);
  CHECK(app.popup_count() == 0);
  pump_service_until(app, [&] {
    const auto staged = otter::git::run(repo.root,
                                        {"diff", "--cached", "--name-only"},
                                        otter::git::k_status_timeout);
    return staged.ok() && staged.out == "a.txt\nb.txt\n";
  });

  // Slot 5 (Unstage all) clears the index again.
  pump_service_until(app, [&] {
    return view->rows().size() == 3 && view->rows()[0].text == "Staged (2)";
  });
  right_press_git_row(app, *view, 1);
  REQUIRE(app.popup_count() == 1);
  app.popup_run_action(5);
  CHECK(app.popup_count() == 0);
  pump_service_until(app, [&] {
    const auto staged = otter::git::run(repo.root,
                                        {"diff", "--cached", "--name-only"},
                                        otter::git::k_status_timeout);
    return staged.ok() && staged.out.empty();
  });

  // Slot 6 (Commit…) opens the typed-message prompt; the test does not
  // commit.
  pump_service_until(app, [&] {
    return view->rows().size() == 3 && view->rows()[0].text == "Unstaged (2)";
  });
  right_press_git_row(app, *view, 1);
  REQUIRE(app.popup_count() == 1);
  app.popup_run_action(6);
  CHECK(app.popup_count() == 0);
  CHECK(app.prompt_title() == "Commit message");
  otter::sdl::push_key(otter::sdl::Key::escape);
  app.pump_frame_for_test();
}

TEST_CASE("the batch rows refuse in a read-only instance") {
  REQUIRE(g_dummy_env);
  const Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  // The workspace writer lock only runs with persistence on.
  const Scoped_env_var session_on("OTTER_NO_SESSION", nullptr);
  const Scoped_env_var no_res("OTTER_RESOURCE_DIR", nullptr);

  Diff_repo repo("otter_app_git_menu_batch_readonly");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\n");
  commit_all(repo.root, "base");
  write_repo_file(repo.root / "a.txt", "one changed\n");

  // Another instance's writer lock, at the exact path the App derives.
  const std::string lock_path = otter::history::hashed_key_path(
      otter::platform::data_dir(), "workspaces", repo.root.string(), ".lock");
  std::error_code ec;
  std::filesystem::create_directories(
      std::filesystem::path(lock_path).parent_path(), ec);
  otter::platform::File_lock held;
  REQUIRE(held.try_acquire(lock_path));

  App app;
  REQUIRE(app.read_only());
  load_git_plugin(app, repo.root);
  show_git_panel(app, repo.root);
  auto *view = app.git_panel_view();
  REQUIRE(view->rows().size() == 2);
  REQUIRE(view->rows()[1].path == "a.txt");

  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  // Each slot's refusal must be its own post: clear the live lane first so a
  // deduped "Read-only instance" from the previous slot cannot mask a later
  // one, then compare the history front id.
  const auto expect_index = [&](std::string_view expected) {
    const auto staged = otter::git::run(repo.root,
                                        {"diff", "--cached", "--name-only"},
                                        otter::git::k_status_timeout);
    REQUIRE(staged.ok());
    CHECK(staged.out == expected);
  };
  const auto pick = [&](std::size_t slot) {
    app.notifications().clear();
    const auto &before = app.notifications().history();
    const std::uint64_t before_id = before.empty() ? 0 : before.front().id;
    right_press_git_row(app, *view, 1);
    REQUIRE(app.popup_count() == 1);
    app.popup_run_action(slot);
    CHECK(app.popup_count() == 0);
    CHECK(app.prompt_title().empty()); // the refusal precedes any prompt
    const auto &history = app.notifications().history();
    REQUIRE(!history.empty());
    CHECK(history.front().id != before_id); // this slot posted its own refusal
    CHECK(history.front().text == "Read-only instance");
  };

  // Slot 4 (Stage all): nothing staged, nothing may become staged.
  pick(4);
  expect_index("");

  // Slot 5 (Unstage all): stage a file behind Otter's back first, so the
  // refusal is not vacuous.
  REQUIRE(otter::git::run(repo.root, {"add", "--", "a.txt"},
                          otter::git::k_local_timeout)
              .ok());
  pick(5);
  expect_index("a.txt\n");

  // Slot 6 (Commit…): the staged index stays put and no prompt opens.
  pick(6);
  expect_index("a.txt\n");
}

TEST_CASE("row-agnostic batch rows survive a status install") {
  REQUIRE(g_dummy_env);
  const Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  Diff_repo repo("otter_app_git_menu_row_agnostic");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "a\n");
  write_repo_file(repo.root / "b.txt", "b\n");
  commit_all(repo.root, "base");
  write_repo_file(repo.root / "a.txt", "a changed\n");
  write_repo_file(repo.root / "b.txt", "b changed\n");

  App app;
  load_git_plugin(app, repo.root);
  show_git_panel(app, repo.root);
  auto *view = app.git_panel_view();
  pump_service_until(app, [&] { return view->rows().size() == 3; });

  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  // Open the card on b.txt, then remove that row externally: the install
  // falls back to a.txt, so the captured identity no longer matches.
  right_press_git_row(app, *view, 2);
  REQUIRE(app.popup_count() == 1);
  const std::uint64_t installs = app.git_cache()->install_seq();
  REQUIRE(otter::git::run(repo.root, {"add", "--", "b.txt"},
                          otter::git::k_local_timeout)
              .ok());
  REQUIRE(otter::git::run(repo.root,
                          {"-c", "user.email=otter@test", "-c",
                           "user.name=otter", "commit", "-q", "-m", "only b"},
                          otter::git::k_local_timeout)
              .ok());
  app.git_cache()->mark_dirty();
  pump_service_until(app,
                     [&] { return app.git_cache()->install_seq() > installs; });
  pump_service_until(app, [&] {
    return view->rows().size() == 2 &&
           view->rows()[0].text == "Unstaged (1)" &&
           view->rows()[1].path == "a.txt";
  });
  REQUIRE(view->selected() == 1);

  // Stage all is row-agnostic: it runs against the whole tree even though the
  // selected row is no longer the one the card was opened on.
  app.popup_run_action(4);
  CHECK(app.popup_count() == 0);
  CHECK(app.status_notice().find("Git row changed") == std::string::npos);
  pump_service_until(app, [&] {
    const auto staged = otter::git::run(repo.root,
                                        {"diff", "--cached", "--name-only"},
                                        otter::git::k_status_timeout);
    return staged.ok() && staged.out == "a.txt\n";
  });

  // A row-bound action keeps the identity re-check: opening the card on the
  // staged a.txt row and then removing it externally makes Discard refuse.
  pump_service_until(app, [&] {
    return view->rows().size() == 2 && view->rows()[0].text == "Staged (1)" &&
           view->rows()[1].path == "a.txt";
  });
  right_press_git_row(app, *view, 1);
  REQUIRE(app.popup_count() == 1);
  const std::uint64_t installs2 = app.git_cache()->install_seq();
  REQUIRE(otter::git::run(repo.root,
                          {"-c", "user.email=otter@test", "-c",
                           "user.name=otter", "commit", "-q", "-m", "only a"},
                          otter::git::k_local_timeout)
              .ok());
  app.git_cache()->mark_dirty();
  pump_service_until(
      app, [&] { return app.git_cache()->install_seq() > installs2; });
  pump_service_until(app, [&] { return view->rows().empty(); });
  app.popup_run_action(2);
  CHECK(app.popup_count() == 0);
  CHECK(app.status_notice() == "Git row changed; reopen the menu");
}

TEST_CASE("git menu: the status card caps at nine rows") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_git_menu_cap");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\n");
  commit_all(repo.root, "base");
  write_repo_file(repo.root / "a.txt", "one changed\n");

  App app; // plugin off: the test assigns the table
  show_git_panel(app, repo.root);
  auto *view = app.git_panel_view();
  REQUIRE(view->rows().size() == 2);
  sol::state_view lua(app.script()->lua_state()->raw());
  lua.safe_script(R"lua(
    local rows = {}
    for i = 1, 10 do
      rows[i] = { label = "Probe " .. i, command = "list_next" }
    end
    otter.git.menu.status = rows
  )lua");

  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  right_press_git_row(app, *view, 1);
  REQUIRE(app.popup_count() == 1);
  CHECK(app.popup_action_count() == 9); // the tenth row is beyond the cap
}

TEST_CASE("git menu: agnostic rows still re-check the tab and command") {
  REQUIRE(g_dummy_env);
  const Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  Diff_repo repo("otter_app_git_menu_agnostic_guards");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\n");
  commit_all(repo.root, "base");
  write_repo_file(repo.root / "a.txt", "one changed\n");

  App app;
  load_git_plugin(app, repo.root);
  show_git_panel(app, repo.root);
  auto *view = app.git_panel_view();
  REQUIRE(view->rows().size() == 2);

  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  // Tab re-check: the card opened on Status, then the panel switches tabs.
  right_press_git_row(app, *view, 1);
  REQUIRE(app.popup_count() == 1);
  git_panel_go_to(app, "Branches");
  REQUIRE(view->active_tab_name() == "branches");
  app.popup_run_action(4);
  CHECK(app.popup_count() == 0);
  CHECK(app.status_notice() == "Git row changed; reopen the menu");

  // Command liveness: retire the id after the card is built.
  git_panel_go_to(app, "Status");
  pump_service_until(app, [&] { return view->rows().size() == 2; });
  right_press_git_row(app, *view, 1);
  REQUIRE(app.popup_count() == 1);
  sol::state_view lua(app.script()->lua_state()->raw());
  lua.safe_script("otter.command.unregister('git_stage_all')");
  app.popup_run_action(4);
  CHECK(app.popup_count() == 0);
  CHECK(app.status_notice() == "Git action is unavailable");
}

TEST_CASE("git menu: an agnostic row is dropped after a workspace rebind") {
  REQUIRE(g_dummy_env);
  const Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  const auto first = make_git_repo("otter_app_git_menu_rebind_a");
  force_branch_main(first);
  write_repo_file(first / "a.txt", "one\n");
  commit_all(first, "base");
  write_repo_file(first / "a.txt", "one changed\n");
  const Scoped_env_var workspace("OTTER_ROOT", first.string().c_str());

  const auto second = make_git_repo("otter_app_git_menu_rebind_b");
  force_branch_main(second);
  write_repo_file(second / "b.txt", "two\n");
  commit_all(second, "base");
  write_repo_file(second / "b.txt", "two changed\n");

  App app;
  load_git_plugin(app, first);
  show_git_panel(app, first);
  auto *view = app.git_panel_view();
  REQUIRE(view->rows().size() == 2);

  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  right_press_git_row(app, *view, 1);
  REQUIRE(app.popup_count() == 1);
  REQUIRE(app.set_workspace(second));
  pump_service_until(app, [&] { return cache_bound_to(app, second); });

  // The card survived the rebind; Stage all must not run against the new repo.
  app.popup_run_action(4);
  CHECK(app.popup_count() == 0);
  CHECK(app.status_notice() == "Workspace changed; reopen the menu");
  const auto second_staged =
      otter::git::run(second, {"diff", "--cached", "--name-only"},
                      otter::git::k_status_timeout);
  REQUIRE(second_staged.ok());
  CHECK(second_staged.out.empty());
  const auto first_staged =
      otter::git::run(first, {"diff", "--cached", "--name-only"},
                      otter::git::k_status_timeout);
  REQUIRE(first_staged.ok());
  CHECK(first_staged.out.empty());
}

TEST_CASE("git menu: an agnostic row survives an empty status tab") {
  REQUIRE(g_dummy_env);
  const Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  Diff_repo repo("otter_app_git_menu_agnostic_empty");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\n");
  commit_all(repo.root, "base");
  write_repo_file(repo.root / "a.txt", "one changed\n");

  App app;
  load_git_plugin(app, repo.root);
  show_git_panel(app, repo.root);
  auto *view = app.git_panel_view();
  REQUIRE(view->rows().size() == 2);

  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  // Open on the only row, then remove it externally: the install leaves the
  // Status tab with no rows at all.
  right_press_git_row(app, *view, 1);
  REQUIRE(app.popup_count() == 1);
  const std::uint64_t installs = app.git_cache()->install_seq();
  REQUIRE(otter::git::run(repo.root, {"add", "--", "a.txt"},
                          otter::git::k_local_timeout)
              .ok());
  REQUIRE(otter::git::run(repo.root,
                          {"-c", "user.email=otter@test", "-c",
                           "user.name=otter", "commit", "-q", "-m", "clean"},
                          otter::git::k_local_timeout)
              .ok());
  app.git_cache()->mark_dirty();
  pump_service_until(app,
                     [&] { return app.git_cache()->install_seq() > installs; });
  pump_service_until(app, [&] { return view->rows().empty(); });

  // A brand-new untracked file, deliberately NOT installed into the view:
  // Stage all must still run from the zero-row card and stage it.
  write_repo_file(repo.root / "c.txt", "new\n");
  app.popup_run_action(4);
  CHECK(app.popup_count() == 0);
  CHECK(app.status_notice().find("Git row changed") == std::string::npos);
  pump_service_until(app, [&] {
    const auto staged = otter::git::run(repo.root,
                                        {"diff", "--cached", "--name-only"},
                                        otter::git::k_status_timeout);
    return staged.ok() && staged.out == "c.txt\n";
  });
}

TEST_CASE("git menu: Discard reuses the confirmation card") {
  REQUIRE(g_dummy_env);
  const Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  Diff_repo repo("otter_app_git_menu_discard");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\n");
  commit_all(repo.root, "base");
  write_repo_file(repo.root / "a.txt", "one changed\n");

  App app;
  load_git_plugin(app, repo.root);
  show_git_panel(app, repo.root);
  auto *view = app.git_panel_view();
  REQUIRE(view->rows().size() == 2);

  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  right_press_git_row(app, *view, 1);
  REQUIRE(app.popup_count() == 1);
  app.popup_run_action(2); // Discard
  REQUIRE(app.popup_count() == 1);
  CHECK(app.popup_front_title() == "Discard changes to a.txt?");
  CHECK(app.popup_action_count() == 2);
  app.popup_run_action(1); // Cancel
  CHECK(app.popup_count() == 0);
  CHECK(otter::test::read_file((repo.root / "a.txt").string()) ==
        "one changed\n");
}

TEST_CASE("git menu: Open diff and Open commit run the Enter action") {
  REQUIRE(g_dummy_env);
  const Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  Diff_repo repo("otter_app_git_menu_open");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\n");
  commit_all(repo.root, "base");
  write_repo_file(repo.root / "a.txt", "one changed\n");

  App app;
  load_git_plugin(app, repo.root);
  show_git_panel(app, repo.root);
  auto *view = app.git_panel_view();
  REQUIRE(view->rows().size() == 2);

  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  // Status: "Open diff" (slot 3) is the Enter path on the pressed row.
  right_press_git_row(app, *view, 1);
  REQUIRE(app.popup_count() == 1);
  app.popup_run_action(3);
  pump_service_until(app, [&] { return app.diff_pair_count() == 1; });
  CHECK(app.tab_display_name(app.active_tab_index()) == "a/a.txt (index)");
  CHECK(otter::test::text_of(app.document()) == "one\n");

  // History: "Open commit" (slot 0) opens the same detail buffer as Enter.
  REQUIRE(app.focus_manager().set_focus("git"));
  git_panel_go_to(app, "History");
  pump_service_until(app, [&] { return view->rows().size() == 1; });
  const std::size_t before = app.tab_count();
  right_press_git_row(app, *view, 0);
  REQUIRE(app.popup_count() == 1);
  app.popup_run_action(0);
  pump_service_until(app, [&] { return app.tab_count() == before + 1; });
  CHECK(app.editor().read_only());
  CHECK(app.tab_display_name(app.active_tab_index()).find(" (commit)") !=
        std::string::npos);
}

TEST_CASE("git menu: an unknown command is skipped and named") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_git_menu_unknown");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\n");
  commit_all(repo.root, "base");
  write_repo_file(repo.root / "a.txt", "one changed\n");

  App app; // plugin off: the test assigns the table
  show_git_panel(app, repo.root);
  auto *view = app.git_panel_view();
  REQUIRE(view->rows().size() == 2);
  sol::state_view lua(app.script()->lua_state()->raw());
  lua.safe_script(R"lua(
    otter.git.menu.status = {
      { label = "Probe", command = "list_next" },
      { label = "Gone",  command = "no_such_cmd" },
    }
  )lua");

  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  right_press_git_row(app, *view, 1);
  REQUIRE(app.popup_count() == 1);
  CHECK(app.popup_action_count() == 1); // only the resolvable row
  CHECK(app.status_notice().find("no_such_cmd") != std::string::npos);
}

TEST_CASE("git menu: without the plugin a right press opens nothing") {
  REQUIRE(g_dummy_env); // OTTER_NO_PLUGIN: no status table exists
  Diff_repo repo("otter_app_git_menu_noplugin");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\n");
  commit_all(repo.root, "base");
  write_repo_file(repo.root / "a.txt", "one changed\n");

  App app;
  show_git_panel(app, repo.root);
  auto *view = app.git_panel_view();
  REQUIRE(view->rows().size() == 2);
  REQUIRE(view->selected() == 1);

  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  right_press_git_row(app, *view, 1);
  CHECK(app.popup_count() == 0);
  CHECK(view->selected() == 1);
}

// -- G-V2c-2: stash and worktree row actions --------------------------------

TEST_CASE("git menu: View diff opens the read-only stash patch buffer") {
  REQUIRE(g_dummy_env);
  const Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  Diff_repo repo("otter_app_git_menu_stash_view");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\n");
  commit_all(repo.root, "base");
  write_repo_file(repo.root / "a.txt", "stashed line\n");
  REQUIRE(otter::git::run(repo.root, {"stash", "push", "-m", "view"},
                          otter::git::k_local_timeout)
              .ok());

  App app;
  load_git_plugin(app, repo.root);
  show_git_panel_clean(app, repo.root);
  auto *view = app.git_panel_view();
  git_panel_go_to(app, "Stash");
  pump_service_until(app, [&] { return view->rows().size() == 1; });
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  const std::size_t before = app.tab_count();
  right_press_git_row(app, *view, 0);
  REQUIRE(app.popup_count() == 1);
  app.popup_run_action(0); // View diff: the Enter path
  pump_service_until(app, [&] { return app.tab_count() == before + 1; });
  CHECK(app.editor().read_only());
  CHECK_FALSE(app.document().modified());
  CHECK(app.tab_display_name(app.active_tab_index()) == "stash@{0} (stash)");
  const std::string text = otter::test::text_of(app.document());
  CHECK(text.find("@@") != std::string::npos);
  CHECK(text.find("stashed line") != std::string::npos);
}

TEST_CASE("git menu: Drop confirms and removes the stash") {
  REQUIRE(g_dummy_env);
  const Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  Diff_repo repo("otter_app_git_menu_stash_drop");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\n");
  commit_all(repo.root, "base");
  write_repo_file(repo.root / "a.txt", "stashed line\n");
  REQUIRE(otter::git::run(repo.root, {"stash", "push", "-m", "drop"},
                          otter::git::k_local_timeout)
              .ok());

  App app;
  load_git_plugin(app, repo.root);
  show_git_panel_clean(app, repo.root);
  auto *view = app.git_panel_view();
  git_panel_go_to(app, "Stash");
  pump_service_until(app, [&] { return view->rows().size() == 1; });
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  // Cancel keeps the entry.
  right_press_git_row(app, *view, 0);
  REQUIRE(app.popup_count() == 1);
  app.popup_run_action(3); // Drop
  REQUIRE(app.popup_count() == 1);
  CHECK(app.popup_front_title() == "Drop stash stash@{0}?");
  CHECK(app.popup_action_count() == 2);
  app.popup_run_action(1); // Cancel
  CHECK(app.popup_count() == 0);
  const auto kept =
      otter::git::run(repo.root, {"stash", "list"}, otter::git::k_status_timeout);
  REQUIRE(kept.ok());
  CHECK_FALSE(kept.out.empty());

  // Confirm removes it; the panel refetches to the empty Stash tab.
  right_press_git_row(app, *view, 0);
  REQUIRE(app.popup_count() == 1);
  app.popup_run_action(3);
  REQUIRE(app.popup_count() == 1);
  app.popup_run_action(0); // Drop
  pump_service_until(app, [&] {
    return view->rows().empty() && view->empty_text() == "No stashes";
  });
  const auto dropped =
      otter::git::run(repo.root, {"stash", "list"}, otter::git::k_status_timeout);
  REQUIRE(dropped.ok());
  CHECK(dropped.out.empty());
}

TEST_CASE("git menu: Pop conflicts post a notice and refresh the Status tab") {
  REQUIRE(g_dummy_env);
  const Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  Diff_repo repo("otter_app_git_menu_stash_pop");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "base\n");
  commit_all(repo.root, "base");
  write_repo_file(repo.root / "a.txt", "stashed\n");
  REQUIRE(otter::git::run(repo.root, {"stash", "push", "-m", "pop"},
                          otter::git::k_local_timeout)
              .ok());
  write_repo_file(repo.root / "a.txt", "committed\n");
  commit_all(repo.root, "conflicting");

  App app;
  load_git_plugin(app, repo.root);
  show_git_panel_clean(app, repo.root);
  auto *view = app.git_panel_view();
  git_panel_go_to(app, "Stash");
  pump_service_until(app, [&] { return view->rows().size() == 1; });
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  right_press_git_row(app, *view, 0);
  REQUIRE(app.popup_count() == 1);
  app.popup_run_action(1); // Pop
  pump_service_until(app, [&] {
    const auto &history = app.notifications().history();
    return !history.empty() &&
           history.front().text ==
               "Stash pop left conflicts; resolve them from the Status tab";
  });

  // The entry is kept (git's pop-on-conflict behavior).
  const auto stashes =
      otter::git::run(repo.root, {"stash", "list"}, otter::git::k_status_timeout);
  REQUIRE(stashes.ok());
  CHECK_FALSE(stashes.out.empty());

  // The refresh made the unmerged row actionable on the Status tab.
  git_panel_go_to(app, "Status");
  pump_service_until(app, [&] { return snapshot_lists_unmerged(app, "a.txt"); });
}

TEST_CASE("git menu: worktree Lock, Unlock and Remove act on the row") {
  REQUIRE(g_dummy_env);
  const Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  Diff_repo repo("otter_app_git_menu_worktree");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\n");
  commit_all(repo.root, "base");
  const std::filesystem::path sibling =
      otter::test::fresh_temp_dir("otter_app_git_menu_worktree_sibling");
  REQUIRE(otter::git::run(repo.root, {"worktree", "add", sibling.string()},
                          otter::git::k_local_timeout)
              .ok());

  App app;
  load_git_plugin(app, repo.root);
  show_git_panel_clean(app, repo.root);
  auto *view = app.git_panel_view();
  git_panel_go_to(app, "Worktrees");
  pump_service_until(app, [&] { return view->rows().size() == 2; });
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  const auto sibling_index = [&]() -> std::size_t {
    for (std::size_t i = 0; i < view->rows().size(); ++i)
      if (path_same(view->rows()[i].id, sibling))
        return i;
    return view->rows().size();
  };
  const auto sibling_locked = [&]() -> bool {
    for (const auto &row : view->rows())
      if (path_same(row.id, sibling))
        return row.locked;
    return false;
  };
  REQUIRE(sibling_index() < view->rows().size());
  const std::string path_text = view->rows()[sibling_index()].id;

  right_press_git_row(app, *view, sibling_index());
  REQUIRE(app.popup_count() == 1);
  app.popup_run_action(2); // Lock
  pump_service_until(app, [&] { return sibling_locked(); });

  right_press_git_row(app, *view, sibling_index());
  REQUIRE(app.popup_count() == 1);
  app.popup_run_action(3); // Unlock
  pump_service_until(app, [&] {
    return sibling_index() < view->rows().size() && !sibling_locked();
  });

  right_press_git_row(app, *view, sibling_index());
  REQUIRE(app.popup_count() == 1);
  app.popup_run_action(1); // Remove
  REQUIRE(app.popup_count() == 1);
  CHECK(app.popup_front_title() == "Remove worktree " + path_text + "?");
  CHECK(app.popup_action_count() == 2);
  app.popup_run_action(0); // Remove (force = false)
  pump_service_until(app, [&] {
    return view->rows().size() == 1 && sibling_index() >= view->rows().size();
  });
  std::error_code ec;
  CHECK_FALSE(std::filesystem::exists(sibling, ec));
}

TEST_CASE("git menu: the current worktree is refused") {
  REQUIRE(g_dummy_env);
  const Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  Diff_repo repo("otter_app_git_menu_worktree_current");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\n");
  commit_all(repo.root, "base");
  const std::filesystem::path sibling =
      otter::test::fresh_temp_dir("otter_app_git_menu_wt_current_sibling");
  REQUIRE(otter::git::run(repo.root, {"worktree", "add", sibling.string()},
                          otter::git::k_local_timeout)
              .ok());

  App app;
  load_git_plugin(app, repo.root);
  show_git_panel_clean(app, repo.root);
  auto *view = app.git_panel_view();
  git_panel_go_to(app, "Worktrees");
  pump_service_until(app, [&] { return view->rows().size() == 2; });
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  std::size_t current_index = view->rows().size();
  for (std::size_t i = 0; i < view->rows().size(); ++i)
    if (view->rows()[i].current)
      current_index = i;
  REQUIRE(current_index < view->rows().size());

  right_press_git_row(app, *view, current_index);
  REQUIRE(app.popup_count() == 1);
  app.popup_run_action(1); // Remove
  pump_service_until(app, [&] {
    const auto &history = app.notifications().history();
    return !history.empty() &&
           history.front().text == "Cannot remove the current worktree";
  });
  CHECK(app.popup_count() == 0); // no confirmation card
  std::error_code ec;
  CHECK(std::filesystem::exists(sibling, ec));
}

TEST_CASE("git menu: a read-only instance refuses the stash action") {
  REQUIRE(g_dummy_env);
  const Scoped_env_var no_git("OTTER_NO_GIT", nullptr);
  const Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  // The workspace writer lock only runs with persistence on.
  const Scoped_env_var session_on("OTTER_NO_SESSION", nullptr);
  const Scoped_env_var no_res("OTTER_RESOURCE_DIR", nullptr);

  Diff_repo repo("otter_app_git_menu_stash_readonly");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\n");
  commit_all(repo.root, "base");
  write_repo_file(repo.root / "a.txt", "stashed\n");
  REQUIRE(otter::git::run(repo.root, {"stash", "push", "-m", "guard"},
                          otter::git::k_local_timeout)
              .ok());

  // Another instance's writer lock, at the exact path the App derives.
  const std::string lock_path = otter::history::hashed_key_path(
      otter::platform::data_dir(), "workspaces", repo.root.string(), ".lock");
  std::error_code ec;
  std::filesystem::create_directories(
      std::filesystem::path(lock_path).parent_path(), ec);
  otter::platform::File_lock held;
  REQUIRE(held.try_acquire(lock_path));

  App app;
  REQUIRE(app.read_only());
  load_git_plugin(app, repo.root);
  show_git_panel_clean(app, repo.root);
  auto *view = app.git_panel_view();
  git_panel_go_to(app, "Stash");
  pump_service_until(app, [&] { return view->rows().size() == 1; });
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);

  right_press_git_row(app, *view, 0);
  REQUIRE(app.popup_count() == 1);
  app.popup_run_action(3); // Drop
  pump_service_until(app, [&] {
    const auto &history = app.notifications().history();
    return !history.empty() && history.front().text == "Read-only instance";
  });
  CHECK(app.popup_count() == 0); // refused before the confirmation card
  const auto stashes =
      otter::git::run(repo.root, {"stash", "list"}, otter::git::k_status_timeout);
  REQUIRE(stashes.ok());
  CHECK_FALSE(stashes.out.empty());
}

// ---------------------------------------------------------------------------
// git custom commands (G-L4): the picker path through the App
// ---------------------------------------------------------------------------

TEST_CASE("git custom commands: the App picker lists and runs entries") {
  REQUIRE(g_dummy_env);
  const Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  const Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  const Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const Scoped_env_var no_res("OTTER_RESOURCE_DIR", nullptr);
  otter::test::Leader_guard leader("<space>");
  Diff_repo repo("otter_app_g4_picker");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\n");
  commit_all(repo.root, "init");

  App app;
  load_git_plugin(app, repo.root);
  pump_service_until(app,
                     [&] { return app.git_cache()->get().has_value(); });

  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    otter.git.custom_commands = {
      { name = "Greet", command = "echo app-custom" },
      { name = "Oops", command = "git nonexistent-subcommand" },
    }
  )lua");
  const otter::command::Command *command =
      app.commands().find_by_name("git_custom_commands");
  REQUIRE(command != nullptr);
  REQUIRE(app.commands().execute(command->id).has_value());

  CHECK(app.popup_count() == 1);
  CHECK(app.popup_front_title() == "Custom git commands");
  REQUIRE(app.popup_action_count() == 2);
  const std::vector<std::string> labels = app.popup_action_labels();
  REQUIRE(labels.size() == 2);
  CHECK(labels[0] == "Greet");
  CHECK(labels[1] == "Oops");

  app.popup_run_action(0);
  pump_service_until(app, [&] {
    for (const otter::app::Message &message : app.notifications().history())
      if (message.text == "app-custom")
        return true;
    return false;
  });
}

TEST_CASE("git custom commands: confirm Run runs and Cancel runs nothing") {
  REQUIRE(g_dummy_env);
  const Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  const Scoped_env_var no_config("OTTER_NO_CONFIG", "1");
  const Scoped_env_var no_session("OTTER_NO_SESSION", "1");
  const Scoped_env_var no_res("OTTER_RESOURCE_DIR", nullptr);
  otter::test::Leader_guard leader("<space>");
  Diff_repo repo("otter_app_g4_confirm");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\n");
  commit_all(repo.root, "init");
  const std::filesystem::path marker = repo.root / "otter_custom_marker.txt";

  App app;
  load_git_plugin(app, repo.root);
  pump_service_until(app,
                     [&] { return app.git_cache()->get().has_value(); });

  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    otter.git.custom_commands = {
      { name = "Toucher", command = "echo ran > otter_custom_marker.txt",
        confirm = true },
    }
  )lua");
  const otter::command::Command *command =
      app.commands().find_by_name("git_custom_commands");
  REQUIRE(command != nullptr);
  const auto open_picker = [&] {
    REQUIRE(app.commands().execute(command->id).has_value());
    REQUIRE(app.popup_count() == 1);
    REQUIRE(app.popup_action_count() == 1);
  };

  // Run: the nested card gates the shell, then the command lands.
  open_picker();
  app.popup_run_action(0);
  REQUIRE(app.popup_front_title() == "Run Toucher?");
  REQUIRE(app.popup_action_count() == 2);
  app.popup_run_action(0);
  pump_service_until(app, [&] { return std::filesystem::exists(marker); });
  pump_service_until(app, [&] {
    for (const otter::app::Message &message : app.notifications().history())
      if (message.text == "Toucher: done")
        return true;
    return false;
  });
  REQUIRE(std::filesystem::remove(marker));

  // Cancel: same gate, no shell, no file. A control shell queued behind the
  // (would-be) cancel proves the lane drained, so a slow spawn cannot let a
  // regression escape the absence check.
  open_picker();
  app.popup_run_action(0);
  REQUIRE(app.popup_front_title() == "Run Toucher?");
  app.popup_run_action(1);
  CHECK(app.popup_count() == 0);
  view.safe_script(
      "otter.git.run_shell_async('echo sync > otter_control_marker.txt', "
      "function() end)");
  const std::filesystem::path control = repo.root / "otter_control_marker.txt";
  pump_service_until(app, [&] { return std::filesystem::exists(control); });
  CHECK_FALSE(std::filesystem::exists(marker));
  std::filesystem::remove(control);
}

TEST_CASE("git custom commands: without the plugin the command is absent") {
  REQUIRE(g_dummy_env);
  const Scoped_env_var no_plugin("OTTER_NO_PLUGIN", "1");
  App app;
  CHECK(app.commands().find_by_name("git_custom_commands") == nullptr);
}

TEST_CASE("git panel: the position config docks right or bottom on show") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_git_panel_position");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\n");
  commit_all(repo.root, "base");

  App app; // the files sidebar stays visible: the anchors compare against it
  REQUIRE(app.script() != nullptr);
  sol::state_view lua(app.script()->lua_state()->raw());
  lua.safe_script("otter.git.panel = { position = 'right' }");
  pump_service_until(app, [&] {
    return cache_bound_to(app, repo.root) &&
           app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  REQUIRE(app.git_panel_view() != nullptr);

  const otter::ui::Rect files = panel_of(app, "files")->rect();
  const otter::ui::Rect git = panel_of(app, "git")->rect();
  const otter::ui::Rect editor = panel_of(app, "editor")->rect();
  // Right: the end of the top-level row and the full window height.
  CHECK(git.x >= editor.x + editor.w - 0.5f);
  CHECK(git.x + git.w == doctest::Approx(otter::app::kWindowWidth));
  CHECK(git.y == doctest::Approx(files.y));
  CHECK(git.h == doctest::Approx(files.h));

  // A position change while the panel is shown waits for the next show.
  lua.safe_script("otter.git.panel = { position = 'bottom' }");
  CHECK(panel_of(app, "git")->rect().x == doctest::Approx(git.x));
  REQUIRE(app.git_panel_toggle()); // hide
  REQUIRE(app.git_panel_toggle()); // show: re-dock on the new side
  const otter::ui::Rect bottom = panel_of(app, "git")->rect();
  const otter::ui::Rect editor_below = panel_of(app, "editor")->rect();
  const otter::ui::Rect files_below = panel_of(app, "files")->rect();
  // Bottom: across the whole width, below the editor tree.
  CHECK(bottom.y >= editor_below.y + editor_below.h - 0.5f);
  CHECK(bottom.x == doctest::Approx(files_below.x));
  CHECK(bottom.w == doctest::Approx(otter::app::kWindowWidth));
  CHECK(bottom.h > 0.0f);
  CHECK(bottom.h < files_below.h);
}

TEST_CASE("git panel: tab_order permutes the strip and keeps the active kind") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_git_panel_order");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\n");
  commit_all(repo.root, "base");

  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.script() != nullptr);
  sol::state_view lua(app.script()->lua_state()->raw());
  lua.safe_script("otter.git.panel = { tab_order = { 'history', 'status' } }");
  pump_service_until(app, [&] {
    return cache_bound_to(app, repo.root) &&
           app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  REQUIRE(view->tabs().size() == 7);
  CHECK(view->tabs()[0] == "History");
  CHECK(view->tabs()[1] == "Status");
  CHECK(view->tabs()[2] == "Branches");
  CHECK(view->tabs()[3] == "Tags");
  CHECK(view->tabs()[4] == "Remotes");
  CHECK(view->tabs()[5] == "Stash");
  CHECK(view->tabs()[6] == "Worktrees");

  // The active tab is still Status by IDENTITY: only its slot moved.
  CHECK(view->active_tab() == 1);
  CHECK(app.git_panel_active_tab() == 1);
  CHECK(git_panel_tab_name(*view) == "Status");

  // History really loads from its new slot (prev from Status wraps to 0).
  otter::test::run_command(app, "git_panel_prev_tab");
  CHECK(git_panel_tab_name(*view) == "History");
  pump_service_until(app, [&] { return view->rows().size() == 1; });
  REQUIRE(view->rows().size() == 1);
  CHECK_FALSE(view->rows()[0].id.empty());

  // A reorder while shown applies on the next show and still keeps History
  // active (identity, never an index).
  lua.safe_script("otter.git.panel = { tab_order = { 'status', 'history' } }");
  REQUIRE(app.git_panel_toggle()); // hide
  REQUIRE(app.git_panel_toggle()); // show
  CHECK(view->tabs()[0] == "Status");
  CHECK(view->tabs()[1] == "History");
  CHECK(git_panel_tab_name(*view) == "History");
  CHECK(view->active_tab() == 1);
  CHECK(app.git_panel_active_tab() == 1);
  CHECK(view->rows().size() == 1);
}

TEST_CASE("git panel: default_tab and tabs_enabled trim the strip") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_git_panel_default_tab");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\n");
  commit_all(repo.root, "base");

  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.script() != nullptr);
  sol::state_view lua(app.script()->lua_state()->raw());
  lua.safe_script(
      "otter.git.panel = { default_tab = 'history',"
      " tabs_enabled = { 'status', 'history' } }");
  pump_service_until(app, [&] {
    return cache_bound_to(app, repo.root) &&
           app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  // Only the two enabled tabs, in tab_order order, and the first show seats
  // the configured default.
  REQUIRE(view->tabs().size() == 2);
  CHECK(view->tabs()[0] == "Status");
  CHECK(view->tabs()[1] == "History");
  CHECK(git_panel_tab_name(*view) == "History");
  CHECK(view->active_tab() == 1);
  CHECK(app.git_panel_active_tab() == 1);

  // next visits only the enabled tabs: History -> Status -> History.
  otter::test::run_command(app, "git_panel_next_tab");
  CHECK(git_panel_tab_name(*view) == "Status");
  otter::test::run_command(app, "git_panel_next_tab");
  CHECK(git_panel_tab_name(*view) == "History");

  // A user switch survives a hide/show: the default is applied once.
  otter::test::run_command(app, "git_panel_next_tab"); // History -> Status
  REQUIRE(git_panel_tab_name(*view) == "Status");
  REQUIRE(app.git_panel_toggle()); // hide
  REQUIRE(app.git_panel_toggle()); // show
  CHECK(git_panel_tab_name(*view) == "Status");

  // While hidden, tighten tabs_enabled: the active Status is now disabled,
  // and the absent default "status" is too, so the first enabled tab wins.
  lua.safe_script("otter.git.panel = { tabs_enabled = { 'history' } }");
  REQUIRE(app.git_panel_toggle()); // hide
  REQUIRE(app.git_panel_toggle()); // show
  REQUIRE(view->tabs().size() == 1);
  CHECK(view->tabs()[0] == "History");
  CHECK(git_panel_tab_name(*view) == "History");

  // Re-enable Status, switch to it, then hide: a configured default_tab that
  // is itself disabled falls back to the first enabled tab (History).
  lua.safe_script(
      "otter.git.panel = { default_tab = 'history',"
      " tabs_enabled = { 'status', 'history' } }");
  REQUIRE(app.git_panel_toggle()); // hide
  REQUIRE(app.git_panel_toggle()); // show
  REQUIRE(view->tabs().size() == 2);
  CHECK(git_panel_tab_name(*view) == "History");
  otter::test::run_command(app, "git_panel_next_tab"); // History -> Status
  REQUIRE(git_panel_tab_name(*view) == "Status");
  lua.safe_script(
      "otter.git.panel = { default_tab = 'branches',"
      " tabs_enabled = { 'history' } }");
  REQUIRE(app.git_panel_toggle()); // hide
  REQUIRE(app.git_panel_toggle()); // show
  REQUIRE(view->tabs().size() == 1);
  CHECK(view->tabs()[0] == "History");
  CHECK(git_panel_tab_name(*view) == "History");
}

TEST_CASE("git panel: default_tab falls back and tabs_enabled keeps tab_order") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_git_panel_enabled_order");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\n");
  commit_all(repo.root, "base");

  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.script() != nullptr);
  sol::state_view lua(app.script()->lua_state()->raw());
  lua.safe_script(
      "otter.git.panel = { default_tab = 'branches',"
      " tab_order = { 'history', 'status' },"
      " tabs_enabled = { 'status', 'history' } }");
  pump_service_until(app, [&] {
    return cache_bound_to(app, repo.root) &&
           app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  // The enabled subset keeps tab_order's sequence.
  REQUIRE(view->tabs().size() == 2);
  CHECK(view->tabs()[0] == "History");
  CHECK(view->tabs()[1] == "Status");
  // default_tab is disabled on the first show: the ladder prefers Status
  // over the first enabled tab (History).
  CHECK(git_panel_tab_name(*view) == "Status");

  // prev/next cycle only the enabled pair.
  otter::test::run_command(app, "git_panel_prev_tab");
  CHECK(git_panel_tab_name(*view) == "History");
  otter::test::run_command(app, "git_panel_next_tab");
  CHECK(git_panel_tab_name(*view) == "Status");

  // A later show keeps the user's tab even after default_tab becomes valid.
  lua.safe_script(
      "otter.git.panel = { default_tab = 'history',"
      " tabs_enabled = { 'status', 'history' } }");
  REQUIRE(app.git_panel_toggle()); // hide
  REQUIRE(app.git_panel_toggle()); // show
  CHECK(git_panel_tab_name(*view) == "Status");

  // Disabling the active Status moves to the enabled default_tab (History),
  // not the first enabled tab (Branches).
  lua.safe_script(
      "otter.git.panel = { default_tab = 'history',"
      " tabs_enabled = { 'branches', 'history' } }");
  REQUIRE(app.git_panel_toggle()); // hide
  REQUIRE(app.git_panel_toggle()); // show
  REQUIRE(view->tabs().size() == 2);
  CHECK(view->tabs()[0] == "Branches");
  CHECK(view->tabs()[1] == "History");
  CHECK(git_panel_tab_name(*view) == "History");
}

TEST_CASE("git panel: a recreated panel re-applies default_tab") {
  REQUIRE(g_dummy_env);
  Diff_repo repo("otter_app_git_panel_default_recreate");
  force_branch_main(repo.root);
  write_repo_file(repo.root / "a.txt", "one\n");
  commit_all(repo.root, "base");

  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.script() != nullptr);
  sol::state_view lua(app.script()->lua_state()->raw());
  lua.safe_script("otter.git.panel = { default_tab = 'history' }");
  pump_service_until(app, [&] {
    return cache_bound_to(app, repo.root) &&
           app.git_cache()->get().has_value();
  });
  REQUIRE(app.git_panel_toggle());
  auto *view = app.git_panel_view();
  REQUIRE(view != nullptr);
  CHECK(git_panel_tab_name(*view) == "History");

  // A destroyed panel is a fresh model with no user tab to keep: the next
  // creation applies default_tab again instead of starting on Status.
  REQUIRE(app.destroy_panel("git"));
  CHECK(app.git_panel_view() == nullptr);
  REQUIRE(app.git_panel_toggle());
  view = app.git_panel_view();
  REQUIRE(view != nullptr);
  CHECK(git_panel_tab_name(*view) == "History");

  // Both default_tab and Status disabled on a fresh panel: the first
  // enabled tab is the fallback.
  REQUIRE(app.destroy_panel("git"));
  lua.safe_script(
      "otter.git.panel = { default_tab = 'branches',"
      " tabs_enabled = { 'history' } }");
  REQUIRE(app.git_panel_toggle());
  view = app.git_panel_view();
  REQUIRE(view != nullptr);
  REQUIRE(view->tabs().size() == 1);
  CHECK(view->tabs()[0] == "History");
  CHECK(git_panel_tab_name(*view) == "History");
}

TEST_CASE("git panel: an unmerged snapshot collapses and restores the share") {
  REQUIRE(g_dummy_env);
  Merge_repo repo("otter_app_git_panel_collapse");
  make_conflicts(repo.root, {"c.txt"}, {"base\n"}, {"ours\n"}, {"theirs\n"});

  App app; // the files sidebar stays visible: the shipped 1:4:1 row
  pump_conflict_snapshot(app, repo.root);
  REQUIRE(app.git_panel_toggle());
  REQUIRE(app.git_panel_view() != nullptr);
  const otter::ui::Rect git_before = panel_of(app, "git")->rect();
  REQUIRE_FALSE(git_before.empty());

  // The first tick with the visible panel and the unmerged snapshot shrinks
  // the panel to the minimum share.
  pump_service_until(app, [&] {
    return app.git_panel_conflict_collapsed();
  });
  const otter::ui::Rect collapsed = panel_of(app, "git")->rect();
  const float row_width = static_cast<float>(otter::app::kWindowWidth);
  CHECK(collapsed.w < git_before.w * 0.5f);
  CHECK(collapsed.w <= row_width * 0.06f);
  CHECK(collapsed.w >= row_width * 0.04f);

  // Resolving the conflict (staging the file clears the unmerged rows)
  // restores the share the panel held before the collapse. A queued refetch
  // makes the check independent of the .git index watcher's latency.
  run_git(repo.root, {"add", "c.txt"});
  static_cast<void>(app.git_refresh_status());
  pump_service_until(app, [&] {
    return !app.git_panel_conflict_collapsed();
  });
  const otter::ui::Rect restored = panel_of(app, "git")->rect();
  CHECK(restored.w == doctest::Approx(git_before.w).epsilon(0.02));
}

TEST_CASE("git panel: collapse_on_conflict=false leaves the share alone") {
  REQUIRE(g_dummy_env);
  Merge_repo repo("otter_app_git_panel_no_collapse");
  make_conflicts(repo.root, {"c.txt"}, {"base\n"}, {"ours\n"}, {"theirs\n"});

  App app;
  REQUIRE(app.script() != nullptr);
  sol::state_view lua(app.script()->lua_state()->raw());
  lua.safe_script("otter.git.panel = { collapse_on_conflict = false }");
  pump_conflict_snapshot(app, repo.root);
  REQUIRE(app.git_panel_toggle());
  REQUIRE(app.git_panel_view() != nullptr);
  const otter::ui::Rect before = panel_of(app, "git")->rect();
  REQUIRE_FALSE(before.empty());

  // A full service window with the unmerged snapshot visible: the disabled
  // switch never shrinks the panel and the share stays byte-for-byte.
  pump_service_for(app, std::chrono::milliseconds(150));
  CHECK_FALSE(app.git_panel_conflict_collapsed());
  const otter::ui::Rect after = panel_of(app, "git")->rect();
  CHECK(after.x == doctest::Approx(before.x));
  CHECK(after.w == doctest::Approx(before.w));
}

TEST_CASE("git panel: the restore clamps a remembered share above the band") {
  REQUIRE(g_dummy_env);
  Merge_repo repo("otter_app_git_panel_collapse_clamp");
  make_conflicts(repo.root, {"c.txt"}, {"base\n"}, {"ours\n"}, {"theirs\n"});

  App app;
  pump_conflict_snapshot(app, repo.root);
  REQUIRE(app.git_panel_toggle());
  REQUIRE(app.git_panel_view() != nullptr);

  // A share the tree can hold but set_panel_ratio only accepts inside its
  // band: weights 30:1 put git at ~96.8% before the edge fires. Without the
  // restore clamp the ratio is rejected, the latch is already cleared, and
  // the panel stays at the minimum width.
  std::vector<otter::ui::Layout_node> children;
  children.push_back(otter::ui::Layout_node::leaf("editor", 1.0f));
  children.push_back(otter::ui::Layout_node::leaf("git", 30.0f));
  app.set_panel_layout(otter::ui::Layout_node::split(
      otter::ui::Split_direction::row, std::move(children)));
  const otter::ui::Rect wide = panel_of(app, "git")->rect();
  REQUIRE(wide.w > otter::app::kWindowWidth * 0.90f);

  pump_service_until(app, [&] { return app.git_panel_conflict_collapsed(); });
  const otter::ui::Rect collapsed = panel_of(app, "git")->rect();
  CHECK(collapsed.w <= otter::app::kWindowWidth * 0.06f);

  run_git(repo.root, {"add", "c.txt"});
  static_cast<void>(app.git_refresh_status());
  pump_service_until(app, [&] {
    return !app.git_panel_conflict_collapsed();
  });
  const otter::ui::Rect restored = panel_of(app, "git")->rect();
  // Clamped to the accepted maximum (95%), never stuck at the minimum.
  CHECK(restored.w ==
        doctest::Approx(otter::app::kWindowWidth * 0.95f).epsilon(0.01));
}

TEST_CASE("git panel: right and bottom docking also collapse and restore") {
  REQUIRE(g_dummy_env);
  for (const std::string position : {"right", "bottom"}) {
    Merge_repo repo("otter_app_git_panel_collapse_" + position);
    make_conflicts(repo.root, {"c.txt"}, {"base\n"}, {"ours\n"}, {"theirs\n"});

    App app;
    REQUIRE(app.script() != nullptr);
    sol::state_view lua(app.script()->lua_state()->raw());
    lua.safe_script("otter.git.panel = { position = '" + position + "' }");
    pump_conflict_snapshot(app, repo.root);
    REQUIRE(app.git_panel_toggle());
    REQUIRE(app.git_panel_view() != nullptr);
    const otter::ui::Rect before = panel_of(app, "git")->rect();
    REQUIRE_FALSE(before.empty());

    pump_service_until(app, [&] {
      return app.git_panel_conflict_collapsed();
    });
    const otter::ui::Rect collapsed = panel_of(app, "git")->rect();
    if (position == "right") {
      CHECK(collapsed.w <= otter::app::kWindowWidth * 0.06f);
      CHECK(collapsed.w >= otter::app::kWindowWidth * 0.04f);
    } else {
      CHECK(collapsed.h <= otter::app::kWindowHeight * 0.06f);
      CHECK(collapsed.h >= otter::app::kWindowHeight * 0.04f);
    }

    run_git(repo.root, {"add", "c.txt"});
    static_cast<void>(app.git_refresh_status());
    pump_service_until(app, [&] {
      return !app.git_panel_conflict_collapsed();
    });
    const otter::ui::Rect restored = panel_of(app, "git")->rect();
    if (position == "right")
      CHECK(restored.w == doctest::Approx(before.w).epsilon(0.02));
    else
      CHECK(restored.h == doctest::Approx(before.h).epsilon(0.02));
  }
}

// WP6 (phase 20): the plugin manager lists the catalog by root, toggles a
// user plugin through the registry, survives a reload, and closes back to
// the default layout.
TEST_CASE("plugin manager lists the catalog and toggles a plugin") {
  REQUIRE(g_dummy_env);
  const std::string dir =
      otter::test::fresh_temp_dir("otter_plugin_manager_cfg");
  std::filesystem::create_directories(std::filesystem::path(dir) / "plugins");
  {
    std::ofstream out(std::filesystem::path(dir) / "plugins" / "toggle.lua",
                      std::ios::binary);
    out << "-- @permissions: ui_control\n"
           "otter.config.set('toggle_ran', true)\n";
  }
  const Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  const Scoped_env_var no_config("OTTER_NO_CONFIG", nullptr);
  const Scoped_env_var config_dir("OTTER_CONFIG_DIR", dir.c_str());

  App app;
  otter::test::hide_files_panel(app);
  app.script()->loader()->load_all("");
  REQUIRE(app.script()->loader()->is_loaded("toggle"));
  run_command(app, "plugin_manager");
  REQUIRE(app.plugin_view() != nullptr);

  bool saw_header = false;
  bool saw_plugin = false;
  for (const auto &row : app.plugin_view()->rows()) {
    if (row.action < 0 && row.label == "User plugins")
      saw_header = true;
    if (row.id == "user-plugin:toggle") {
      saw_plugin = true;
      CHECK(row.enabled);
      CHECK(row.loaded);
      CHECK(row.detail.find("ui_control") != std::string::npos);
      CHECK(row.detail.find("directive") != std::string::npos);
    }
  }
  CHECK(saw_header);
  CHECK(saw_plugin);

  // A reload requested through the Lua API (no App-side reopen flags) also
  // restores the manager: service_timers observes the reload generation.
  {
    sol::state_view view(app.script()->lua_state()->raw());
    REQUIRE(view.safe_script("assert(otter.plugin.reload())").valid());
  }
  app.service_timers_for_test();
  REQUIRE(app.plugin_view() != nullptr);

  REQUIRE(app.plugin_view()->select_id("user-plugin:toggle"));
  run_command(app, "plugin_activate");
  const auto *record = app.script()->plugins().find("user-plugin:toggle");
  REQUIRE(record != nullptr);
  CHECK_FALSE(record->enabled);
  CHECK(std::filesystem::exists(std::filesystem::path(dir) / "plugins.json"));
  REQUIRE(app.plugin_view()->select_id("user-plugin:toggle"));

  // The reload is deferred to the service tick and keeps the manager open
  // with rebuilt rows.
  run_command(app, "plugin_reload");
  app.service_timers_for_test();
  REQUIRE(app.plugin_view() != nullptr);
  CHECK(app.plugin_view()->select_id("user-plugin:toggle"));

  run_command(app, "plugin_manager_close");
  CHECK(app.plugin_view() == nullptr);
  CHECK(app.focus_manager().find("plugins") == nullptr);
}

// WP6 follow-up: the manager installs a local plugin through the path prompt
// (the deferred reload lands on the service tick) and removes the installed
// copy through the confirmation card.
TEST_CASE("plugin manager installs from a path and removes a user copy") {
  REQUIRE(g_dummy_env);
  const std::string cfg = otter::test::fresh_temp_dir("otter_pm_install_cfg");
  std::filesystem::create_directories(cfg);
  const std::string src_root =
      otter::test::fresh_temp_dir("otter_pm_install_src");
  const std::filesystem::path src_plugin =
      std::filesystem::path(src_root) / "ui_probe";
  std::filesystem::create_directories(src_plugin);
  {
    std::ofstream out(src_plugin / "init.lua", std::ios::binary);
    out << "otter.config.set('ui_probe_ran', true)\n";
  }
  const Scoped_env_var no_plugin("OTTER_NO_PLUGIN", nullptr);
  const Scoped_env_var no_config("OTTER_NO_CONFIG", nullptr);
  const Scoped_env_var config_dir("OTTER_CONFIG_DIR", cfg.c_str());

  App app;
  otter::test::hide_files_panel(app);
  app.script()->loader()->load_all("");
  run_command(app, "plugin_manager");
  REQUIRE(app.plugin_view() != nullptr);

  // 'i' opens the install path prompt; cancelling leaves the catalog alone.
  run_command(app, "plugin_install");
  CHECK(app.states().active_name() == "prompt");
  CHECK(app.prompt_title() ==
        "Install plugin from directory or .lua file");
  run_command(app, "prompt_cancel");
  CHECK(app.states().active_name() != "prompt");
  CHECK_FALSE(std::filesystem::exists(std::filesystem::path(cfg) /
                                      "plugins" / "ui_probe"));

  // The path copy and its deferred reload: the manager reopens on the tick
  // with the freshly installed row selected.
  app.plugin_install_path(src_plugin.string(), false);
  app.service_timers_for_test();
  REQUIRE(app.plugin_view() != nullptr);
  CHECK(app.script()->loader()->is_loaded("ui_probe"));
  REQUIRE(app.plugin_view()->selected_row() != nullptr);
  CHECK(app.plugin_view()->selected_row()->id == "user-plugin:ui_probe");
  REQUIRE(app.plugin_view()->select_id("user-plugin:ui_probe"));

  // Installing a different source with the same name offers the replace
  // confirmation; declining keeps the old copy, accepting overwrites and
  // reloads.
  {
    const std::filesystem::path update_root =
        std::filesystem::path(src_root) / "update";
    const std::filesystem::path update = update_root / "ui_probe";
    std::filesystem::create_directories(update);
    {
      std::ofstream out(update / "init.lua", std::ios::binary);
      out << "otter.config.set('ui_probe_v2', true)\n";
    }
    app.plugin_install_path(update.string(), false);
    REQUIRE(app.popup_modal_active());
    CHECK(app.popup_front_title() == "Plugin already installed");
    app.popup_dismiss(false);
    CHECK_FALSE(app.script()->config().has("ui_probe_v2"));
    CHECK(app.script()->loader()->is_loaded("ui_probe"));
    app.plugin_install_path(update.string(), false);
    REQUIRE(app.popup_modal_active());
    app.popup_dismiss(true);
    app.service_timers_for_test();
    REQUIRE(app.plugin_view() != nullptr);
    CHECK(app.script()->loader()->is_loaded("ui_probe"));
    CHECK(app.script()->config().has("ui_probe_v2"));
    REQUIRE(app.plugin_view()->select_id("user-plugin:ui_probe"));
  }

  // A failed install reports the reason in the message lane.
  app.plugin_install_path((std::filesystem::path(src_root) / "missing").string(),
                          false);
  REQUIRE_FALSE(app.notifications().history().empty());
  CHECK(app.notifications().history().front().text.find("plugin install:") !=
        std::string::npos);

  // 'd' asks before deleting; declining keeps the copy, accepting deletes
  // it and the reload drops the row.
  REQUIRE(app.plugin_view()->select_id("user-plugin:ui_probe"));
  run_command(app, "plugin_remove");
  REQUIRE(app.popup_modal_active());
  CHECK(app.popup_front_title() == "Remove plugin");
  app.popup_dismiss(false);
  CHECK(std::filesystem::exists(std::filesystem::path(cfg) / "plugins" /
                               "ui_probe"));
  CHECK(app.script()->plugins().find("user-plugin:ui_probe") != nullptr);
  run_command(app, "plugin_remove");
  REQUIRE(app.popup_modal_active());
  app.popup_dismiss(true);
  app.service_timers_for_test();
  REQUIRE(app.plugin_view() != nullptr);
  CHECK(app.script()->plugins().find("user-plugin:ui_probe") == nullptr);
  CHECK_FALSE(std::filesystem::exists(std::filesystem::path(cfg) /
                                      "plugins" / "ui_probe"));

  // With the manager closed the remove command explains itself instead of
  // silently doing nothing.
  run_command(app, "plugin_manager_close");
  run_command(app, "plugin_remove");
  REQUIRE_FALSE(app.notifications().history().empty());
  CHECK(app.notifications().history().front().text.find(
            "plugin manager is not open") != std::string::npos);
}

// WP7 (phase 20): an untrusted workspace with candidates raises one modal
// card; answering "Trust and load" records the decision, reloads, and the
// workspace plugin runs.
TEST_CASE("untrusted workspace plugins prompt and trust on answer") {
  REQUIRE(g_dummy_env);
  const Scoped_env_var workspace_on("OTTER_NO_WORKSPACE_PLUGINS", nullptr);
  const Scoped_env_var no_trust("OTTER_TRUST_WORKSPACE", nullptr);
  const std::string dir =
      otter::test::fresh_temp_dir("otter_ws_trust_prompt");
  const std::filesystem::path plugins = std::filesystem::path(dir) /
                                        ".otter" / "plugins";
  std::filesystem::create_directories(plugins);
  {
    std::ofstream out(plugins / "p.lua", std::ios::binary);
    out << "otter.config.set('ws_trust_loaded', true)\n";
  }
  const std::string cfg =
      otter::test::fresh_temp_dir("otter_ws_trust_cfg");
  std::filesystem::create_directories(cfg);
  const Scoped_env_var config_dir("OTTER_CONFIG_DIR", cfg.c_str());

  App app;
  otter::test::hide_files_panel(app);
  // The loader's scan is what installs the state directory (plugins.json /
  // trust files); the switch prompt then has somewhere to persist.
  app.script()->loader()->load_all("");
  REQUIRE(app.set_workspace(dir));
  REQUIRE(app.popup_modal_active());
  CHECK(app.popup_front_title() == "Workspace plugins");
  CHECK_FALSE(app.script()->loader()->is_loaded("p"));

  app.popup_run_action(0); // "Trust and load"
  // The trust action requests the reload; the service tick consumes it.
  app.service_timers_for_test();
  CHECK(app.script()->loader()->is_loaded("p"));
  CHECK(app.script()->config().has("ws_trust_loaded"));
  const std::string canonical = otter::platform::path_to_utf8(
      otter::platform::canon_or_same(
          otter::platform::path_from_utf8(dir)));
  const std::string trust_file = otter::history::hashed_key_path(
      otter::platform::path_from_utf8(cfg), "workspaces", canonical,
      ".trust.json");
  CHECK(std::filesystem::exists(trust_file));
  app.popup_dismiss(true);
}

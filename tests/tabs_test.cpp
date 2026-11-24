// Stage 14 (multi-tab), part 1: the tab list itself — open/switch/close,
// per-tab state, the save job's owner routing, the watcher's background
// latch and rename-following. The tab bar, the keys and the close card
// join this file with part 2.
//
// Every case drives App's public seams directly (load_file/switch_tab/
// close_tab); the loop (app.run) only comes in where a worker has to land.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <filesystem>
#include <fstream>
#include <string>

#include "app/app.h"
#include "app_helper.h"
#include "document/document.h"
#include "env_helper.h"
#include "file/watcher.h"
#include "ui/editor_view.h"

using otter::app::App;
using otter::test::push_quit_cmd;
using otter::test::read_file;
using otter::test::run_command;
using otter::test::text_of;
using otter::test::write_file;

namespace {

const bool g_env = otter::test::headless_app_env("otter_tabs_test_data");

} // namespace

TEST_CASE("the first open takes the untitled placeholder's place") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  CHECK(app.tab_count() == 1); // never zero tabs, not even at startup
  CHECK(app.session_path().empty());
  const std::string a = write_file("otter_tabs_placeholder.txt", "alpha\n");
  REQUIRE(app.load_file(a));
  CHECK(app.tab_count() == 1); // no stray "Untitled" left behind
  CHECK(app.session_path() == a);
}

TEST_CASE("a second file opens a new tab and becomes active") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("otter_tabs_second_a.txt", "alpha\n");
  const std::string b = write_file("otter_tabs_second_b.txt", "beta\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.load_file(b));
  CHECK(app.tab_count() == 2);
  CHECK(app.active_tab_index() == 1);
  CHECK(app.session_path() == b);
  CHECK(text_of(app.document()) == "beta\n");
  // the first buffer is intact behind it
  CHECK(text_of(app.tab_document(0)) == "alpha\n");
}

TEST_CASE("an already-open file switches instead of duplicating") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("otter_tabs_dedupe_a.txt", "alpha\n");
  const std::string b = write_file("otter_tabs_dedupe_b.txt", "beta\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.load_file(b));
  CHECK(app.active_tab_index() == 1);
  REQUIRE(app.load_file(a)); // same file: a switch, not a third tab
  CHECK(app.tab_count() == 2);
  CHECK(app.active_tab_index() == 0);
  CHECK(text_of(app.document()) == "alpha\n");
}

TEST_CASE("each tab keeps its own cursor") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a =
      write_file("otter_tabs_cursor_a.txt", "one\ntwo\nthree\n");
  const std::string b = write_file("otter_tabs_cursor_b.txt", "beta\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.editor().select_range(app.document().byte_offset_of_line(2),
                                    app.document().byte_offset_of_line(2)));
  CHECK(app.editor().cursor().line() == 2);
  REQUIRE(app.load_file(b));
  CHECK(app.editor().cursor().line() == 0); // the new tab starts at the top
  REQUIRE(app.switch_tab(0));
  CHECK(app.editor().cursor().line() == 2); // and the old one remembers
  REQUIRE(app.switch_tab(1));
  CHECK_FALSE(app.switch_tab(1)); // already active: a no-op, reported
  CHECK_FALSE(app.switch_tab(99));
}

TEST_CASE("each tab keeps its own scroll position") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  std::string text;
  for (int i = 0; i < 200; ++i)
    text += "line " + std::to_string(i) + "\n";
  const std::string a = write_file("otter_tabs_scroll_a.txt", text.c_str());
  const std::string b = write_file("otter_tabs_scroll_b.txt", "beta\n");
  REQUIRE(app.load_file(a));
  app.editor_panel().scroll_rows(40);
  REQUIRE(app.editor_panel().first_line() == 40);
  REQUIRE(app.load_file(b)); // a new tab starts at the top...
  CHECK(app.editor_panel().first_line() == 0);
  REQUIRE(app.switch_tab(0)); // ...and the old one is where it was left
  CHECK(app.editor_panel().first_line() == 40);
  CHECK(app.viewport().first_line() == 40); // the observable mirror agrees
  REQUIRE(app.switch_tab(1));
  CHECK(app.editor_panel().first_line() == 0);
  REQUIRE(app.switch_tab(0));
  CHECK(app.editor_panel().first_line() == 40); // and back again
}

TEST_CASE("edits belong to their tab: a switch never leaks them") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("otter_tabs_edit_a.txt", "alpha\n");
  const std::string b = write_file("otter_tabs_edit_b.txt", "beta\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.editor().on_text_input("X"));
  CHECK(text_of(app.document()) == "Xalpha\n");
  CHECK(app.tab_dirty(0));
  REQUIRE(app.load_file(b));
  CHECK_FALSE(app.tab_dirty(1));
  // undo on the clean tab has nothing of the other tab's to undo
  CHECK_FALSE(app.editor().undo());
  CHECK(text_of(app.document()) == "beta\n");
  REQUIRE(app.switch_tab(0));
  CHECK(text_of(app.document()) == "Xalpha\n");
  CHECK(app.editor().undo()); // its own history is right there
  CHECK(text_of(app.document()) == "alpha\n");
  CHECK_FALSE(app.tab_dirty(0)); // back at the saved position
}

TEST_CASE("closing the active tab activates its neighbor; the last tab "
          "closes into a fresh untitled one") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("otter_tabs_close_a.txt", "alpha\n");
  const std::string b = write_file("otter_tabs_close_b.txt", "beta\n");
  const std::string c = write_file("otter_tabs_close_c.txt", "gamma\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.load_file(b));
  REQUIRE(app.load_file(c));
  CHECK(app.active_tab_index() == 2);
  // close the middle one from the side: the active tab stays where it is
  REQUIRE(app.close_tab(1));
  CHECK(app.tab_count() == 2);
  CHECK(app.active_tab_index() == 1);
  CHECK(app.session_path() == c);
  // close the active one: the neighbor after it (clamped) takes over
  REQUIRE(app.close_tab(1));
  CHECK(app.tab_count() == 1);
  CHECK(app.active_tab_index() == 0);
  CHECK(app.session_path() == a);
  // the last tab never leaves an empty list
  REQUIRE(app.close_tab(0));
  CHECK(app.tab_count() == 1);
  CHECK(app.active_tab_index() == 0);
  CHECK(app.session_path().empty());
  CHECK(app.document().byte_length() == 0);
  // a fresh clean tab closes too — into another fresh one
  CHECK(app.close_tab(0));
  CHECK(app.tab_count() == 1);
  CHECK(app.session_path().empty());
}

TEST_CASE("a dirty tab refuses to close until it is back at the saved "
          "position") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("otter_tabs_dirty_close.txt", "alpha\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.editor().on_text_input("X"));
  CHECK_FALSE(app.close_tab(0)); // unsaved edits: refused, the tab stays
  CHECK(app.tab_count() == 1);
  CHECK(app.status_notice() == "Unsaved changes — save before closing the tab");
  CHECK(app.editor().undo());
  CHECK_FALSE(app.tab_dirty(0));
  CHECK(app.close_tab(0)); // clean again: the close goes through
  CHECK(app.tab_count() == 1);
  CHECK(app.session_path().empty());
}

TEST_CASE("a save that finishes after a tab switch lands on its own tab") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("otter_tabs_save_owner.txt", "alpha\n");
  const std::string b = write_file("otter_tabs_save_other.txt", "beta\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.editor().on_text_input("X"));
  run_command(app, "save_file"); // the worker now writes tab 0's snapshot
  REQUIRE(app.load_file(b));     // ...while another tab becomes active
  CHECK(app.tab_count() == 2);
  CHECK(app.tab_dirty(0)); // still dirty until the completion lands
  push_quit_cmd();         // passes once the save made it clean
  REQUIRE(app.run() == 0);
  // the completion reached the OWNING tab, not the active one
  CHECK_FALSE(app.tab_dirty(0));
  CHECK_FALSE(app.tab_dirty(1));
  CHECK(read_file(a) == "Xalpha\n");
  CHECK(read_file(b) == "beta\n");
}

TEST_CASE("a background tab's external change latches and resolves on "
          "switch-in") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("otter_tabs_watch_a.txt", "one\n");
  const std::string b = write_file("otter_tabs_watch_b.txt", "two\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.load_file(b)); // b active, a in the background
  // The watcher can be unavailable on some platforms; without it the event
  // is never registered and the switch-in has nothing to resolve.
  const bool watching = !app.watched_path().empty();
  // The disk copy of the BACKGROUND file changes.
  static_cast<void>(write_file("otter_tabs_watch_a.txt", "one\nCHANGED\n"));
  app.handle_watch_event({otter::file::Watch_kind::modified, a}, 5000);
  CHECK_FALSE(
      app.watch_events_due(5000 + 1000)); // latched: no redraw, no prompt
  CHECK(text_of(app.tab_document(0)) == "one\n"); // untouched while background
  REQUIRE(
      app.switch_tab(0)); // switch-in resolves the latch: clean buffer adopts
  if (watching)
    CHECK(text_of(app.document()) == "one\nCHANGED\n");
  else
    CHECK(text_of(app.document()) == "one\n");
}

TEST_CASE("a background tab with unsaved edits keeps them across an external "
          "change") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("otter_tabs_watch_dirty.txt", "one\n");
  const std::string b = write_file("otter_tabs_watch_dirty_b.txt", "two\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.editor().on_text_input("X"));
  REQUIRE(app.load_file(b));
  const bool watching = !app.watched_path().empty();
  static_cast<void>(write_file("otter_tabs_watch_dirty.txt", "one\nCHANGED\n"));
  app.handle_watch_event({otter::file::Watch_kind::modified, a}, 5000);
  CHECK_FALSE(app.watch_events_due(5000 + 1000));
  REQUIRE(app.switch_tab(0));
  CHECK(text_of(app.document()) == "Xone\n"); // local edits win
  if (watching)
    CHECK(app.status_notice() ==
          "file changed on disk"); // and the notice says why
}

TEST_CASE("a background tab's deleted file drops the name at once and says so "
          "on switch-in") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("otter_tabs_watch_deleted.txt", "one\n");
  const std::string b = write_file("otter_tabs_watch_deleted_b.txt", "two\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.load_file(b)); // b active, a in the background
  const bool watching = !app.watched_path().empty();
  std::filesystem::remove(a);
  app.handle_watch_event({otter::file::Watch_kind::deleted, a}, 5000);
  CHECK_FALSE(
      app.watch_events_due(5000 + 1000)); // a background tab only latches
  CHECK(app.session_path() == b);         // the active tab hears nothing
  REQUIRE(app.switch_tab(0));
  CHECK(text_of(app.document()) == "one\n"); // the buffer (and history) stay
  if (watching) {
    CHECK(app.session_path().empty()); // the name went with the file
    CHECK(app.status_notice() == "file deleted on disk"); // the notice waited
  } else {
    CHECK(app.session_path() == a);
  }
}

TEST_CASE("a background tab's rename never hijacks the active watch") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("otter_tabs_watch_mirror_a.txt", "alpha\n");
  const std::string b = write_file("otter_tabs_watch_mirror_b.txt", "beta\n");
  const std::string renamed =
      otter::test::temp_path("otter_tabs_watch_mirror_renamed.txt");
  std::filesystem::remove(renamed);
  REQUIRE(app.load_file(a));
  REQUIRE(app.load_file(b));
  REQUIRE(app.switch_tab(0)); // a active, b in the background
  const bool watching = !app.watched_path().empty();
  REQUIRE(app.apply_file_rename(b, renamed)); // the BACKGROUND file moves
  if (watching) // the mirror still names the active tab's file
    CHECK(std::string_view(app.watched_path())
              .ends_with("otter_tabs_watch_mirror_a.txt"));
  // The active file is deleted on disk: only ITS registration goes.
  std::filesystem::remove(a);
  app.handle_watch_event({otter::file::Watch_kind::deleted, a}, 5000);
  REQUIRE(app.watch_events_due(5000 + 1000));
  CHECK(app.session_path().empty());
  CHECK(app.watched_path().empty());
  if (watching) { // the background tab's file is still watched: its change
                  // latches
    static_cast<void>(
        write_file("otter_tabs_watch_mirror_renamed.txt", "beta\nCHANGED\n"));
    app.handle_watch_event({otter::file::Watch_kind::modified, renamed}, 8000);
    CHECK_FALSE(app.watch_events_due(9000));
    REQUIRE(app.switch_tab(1));
    CHECK(app.session_path() == renamed);
    CHECK(text_of(app.document()) == "beta\nCHANGED\n");
  }
}

TEST_CASE("a rename on disk carries every tab holding the file") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("otter_tabs_rename.txt", "alpha\n");
  const std::string b = write_file("otter_tabs_rename_b.txt", "beta\n");
  const std::string renamed = otter::test::temp_path("otter_tabs_renamed.txt");
  std::filesystem::remove(renamed);
  REQUIRE(app.load_file(a));
  REQUIRE(app.load_file(b)); // the renamed file is in a BACKGROUND tab
  REQUIRE(app.apply_file_rename(a, renamed));
  REQUIRE(app.switch_tab(0));
  CHECK(app.session_path() == renamed); // the tab follows the file
  CHECK_FALSE(app.load_file(a));        // the old name is gone from disk
  CHECK(app.active_tab_index() == 0);   // a failed open leaves the list alone
  CHECK(app.tab_count() == 2);
}

#ifndef _WIN32
TEST_CASE("a rename of the real file carries a tab opened through a symlink") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  // A fresh directory of plain names: temp_path() canonicalizes, which would
  // resolve the link to the real file once it exists.
  const std::filesystem::path dir(
      otter::test::fresh_temp_dir("otter_tabs_symlink"));
  REQUIRE(std::filesystem::create_directories(dir));
  const std::filesystem::path real = dir / "real.txt";
  const std::filesystem::path link = dir / "link.txt";
  const std::filesystem::path renamed = dir / "renamed.txt";
  {
    std::ofstream out(real, std::ios::binary | std::ios::trunc);
    out << "alpha\n";
  }
  std::error_code link_ec;
  std::filesystem::create_symlink(real, link, link_ec);
  REQUIRE_FALSE(link_ec);
  REQUIRE(
      app.load_file(link.string())); // the tab is keyed by the link's spelling
  CHECK(app.session_path() == link.string());
  REQUIRE(
      app.apply_file_rename(real, renamed)); // the file BEHIND the link moves
  CHECK(app.session_path() == renamed.string()); // identity, not spelling
}
#endif

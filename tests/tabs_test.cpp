// Stage 14 (multi-tab): the tab list (open/switch/close, per-tab state,
// the save job's owner routing, the watcher's background latch and
// rename-following) plus its part 2 — the keys, the command layer and the
// close card with its recently-closed reopen list.
//
// Every case drives App's public seams directly (load_file/switch_tab/
// close_tab, the tab_* commands); the loop (app.run) only comes in where a
// worker has to land.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "app/app.h"
#include "app_helper.h"
#include "document/document.h"
#include "document_helpers.h"
#include "env_helper.h"
#include "file/watcher.h"
#include "sdl/sdl.h"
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

TEST_CASE("a dirty tab's close asks first: the card keeps it until answered") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("otter_tabs_card_a.txt", "alpha\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.editor().on_text_input("X"));
  CHECK_FALSE(app.close_tab(0)); // dirty: the card replaces the plain refusal
  CHECK(app.popup_count() == 1);
  CHECK(app.popup_action_count() == 3);
  CHECK(app.tab_count() == 1);
  CHECK(app.tab_dirty(0));
  app.popup_run_action(2); // Cancel: nothing happens, the card leaves
  CHECK(app.popup_count() == 0);
  CHECK(app.tab_count() == 1);
  CHECK(app.tab_dirty(0));
  CHECK(app.editor().undo());
  CHECK_FALSE(app.tab_dirty(0));
  CHECK(app.close_tab(0)); // clean again: closes without a card
  CHECK(app.popup_count() == 0);
  CHECK(app.tab_count() == 1); // fresh untitled after the last close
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

// -- stage 14 F2: the tab keys and the close card ---------------------------

TEST_CASE("tab_next and tab_prev wrap; one tab is a silent no-op") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  app.tab_next(); // the startup untitled tab alone: silent no-ops
  CHECK(app.active_tab_index() == 0);
  CHECK(app.status_notice().empty());
  app.tab_prev();
  CHECK(app.active_tab_index() == 0);
  CHECK(app.status_notice().empty());

  const std::string a = write_file("otter_tabs_cycle_a.txt", "alpha\n");
  const std::string b = write_file("otter_tabs_cycle_b.txt", "beta\n");
  const std::string c = write_file("otter_tabs_cycle_c.txt", "gamma\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.load_file(b));
  REQUIRE(app.load_file(c)); // active = 2
  app.tab_next();
  CHECK(app.active_tab_index() == 0); // 2 -> 0: the wrap
  app.tab_next();
  CHECK(app.active_tab_index() == 1);
  app.tab_prev();
  CHECK(app.active_tab_index() == 0);
  app.tab_prev();
  CHECK(app.active_tab_index() == 2); // 0 -> 2: the wrap back
  app.tab_prev();
  CHECK(app.active_tab_index() == 1);
}

TEST_CASE("tab_switch:N picks the exact tab; tab_last is always the last one") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("otter_tabs_slot_a.txt", "alpha\n");
  const std::string b = write_file("otter_tabs_slot_b.txt", "beta\n");
  const std::string c = write_file("otter_tabs_slot_c.txt", "gamma\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.load_file(b));
  REQUIRE(app.load_file(c)); // active = 2
  run_command(app, "tab_switch:0");
  CHECK(app.active_tab_index() == 0);
  CHECK(app.session_path() == a);
  run_command(app, "tab_switch:2");
  CHECK(app.active_tab_index() == 2);
  run_command(app, "tab_last"); // beyond the named slots: LAST of 3
  CHECK(app.active_tab_index() == 2);
  run_command(app, "tab_switch:7"); // out of range with 3 tabs: silent
  CHECK(app.active_tab_index() == 2);
  // With nine tabs, tab_last lands on index 8 exactly.
  for (int i = 0; i < 6; ++i) {
    const std::string f = write_file(
        ("otter_tabs_slot_x" + std::to_string(i) + ".txt").c_str(), "x\n");
    REQUIRE(app.load_file(f));
  }
  CHECK(app.tab_count() == 9);
  run_command(app, "tab_switch:0");
  CHECK(app.active_tab_index() == 0);
  run_command(app, "tab_last");
  CHECK(app.active_tab_index() == 8);
}

TEST_CASE(
    "tab_new appends an untitled active tab; the outgoing one is intact") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("otter_tabs_new_a.txt", "alpha\n");
  REQUIRE(app.load_file(a));
  app.tab_new();
  CHECK(app.tab_count() == 2);
  CHECK(app.active_tab_index() == 1);
  CHECK(app.session_path().empty()); // fresh untitled is active
  CHECK(app.document().byte_length() == 0);
  CHECK(text_of(app.tab_document(0)) == "alpha\n"); // the outgoing one kept
  CHECK(app.find_tab_by_path(a) != nullptr);        // ...including its path
  // The body now edits the NEW buffer: nothing leaks into the parked one.
  REQUIRE(app.editor().on_text_input("N"));
  CHECK(text_of(app.document()) == "N");
  CHECK(text_of(app.tab_document(0)) == "alpha\n");
}

TEST_CASE("tab_close (the command) closes the clean active tab") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("otter_tabs_kc_a.txt", "alpha\n");
  const std::string b = write_file("otter_tabs_kc_b.txt", "beta\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.load_file(b)); // active 1
  run_command(app, "tab_close");
  CHECK(app.tab_count() == 1);
  CHECK(app.active_tab_index() == 0); // the neighbour (clamped) took over
  CHECK(app.session_path() == a);
}

TEST_CASE("tab_reopen restores the last closed tab and consumes the entry") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("otter_tabs_reopen_a.txt", "alpha\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.close_tab(0)); // → fresh untitled, path recorded
  REQUIRE(app.recently_closed().size() == 1);
  CHECK(app.recently_closed().items().back() == a); // newest at the back
  CHECK(app.tab_reopen());
  CHECK(app.tab_count() == 1); // the untitled placeholder is replaced
  CHECK(app.session_path() == a);
  CHECK(text_of(app.document()) == "alpha\n");
  CHECK(app.recently_closed().empty()); // the entry is consumed
}

TEST_CASE("the reopen list caps at 10, dropping the oldest") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  std::vector<std::string> files;
  for (int i = 0; i < 11; ++i) {
    files.push_back(write_file(
        ("otter_tabs_cap_" + std::to_string(i) + ".txt").c_str(), "x\n"));
    REQUIRE(app.load_file(files.back()));
    REQUIRE(app.close_tab(0));
  }
  CHECK(app.recently_closed().size() == 10);
  CHECK(app.recently_closed().items().back() == files[10]); // newest
  CHECK(app.recently_closed().items().front() == files[1]); // files[0] dropped
}

TEST_CASE("a non-adjacent re-close moves the path to the newest slot") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("otter_tabs_reclose_a.txt", "alpha\n");
  const std::string b = write_file("otter_tabs_reclose_b.txt", "beta\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.close_tab(0)); // [a]
  REQUIRE(app.load_file(b));
  REQUIRE(app.close_tab(0)); // [b, a]
  REQUIRE(app.load_file(a));
  REQUIRE(app.close_tab(0)); // a again: the global dedupe moves it to newest
  REQUIRE(app.recently_closed().items().size() == 2);
  CHECK(app.recently_closed().items().back() == a);  // newest
  CHECK(app.recently_closed().items().front() == b); // oldest
}

TEST_CASE("closing the same path twice in a row keeps ONE entry") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("otter_tabs_dedupe_close.txt", "alpha\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.close_tab(0)); // [a]
  REQUIRE(app.load_file(a)); // manual reopen keeps the entry
  REQUIRE(app.close_tab(0)); // the touch dedupes: still ONE entry
  CHECK(app.recently_closed().size() == 1);
}

TEST_CASE("closing untitled tabs records nothing") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.close_tab(0)); // → fresh untitled
  REQUIRE(app.close_tab(0)); // → another fresh untitled
  CHECK(app.recently_closed().empty());
  CHECK(app.tab_count() == 1);
}

TEST_CASE("a dirty untitled tab refuses the close without a card") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.editor().on_text_input("X")); // dirty, no path to save onto
  CHECK_FALSE(app.close_tab(0));
  CHECK(app.popup_count() == 0); // the plain refusal, not the card
  CHECK(app.status_notice() == "Unsaved changes — save before closing the tab");
  CHECK(app.tab_count() == 1);
  CHECK(app.tab_dirty(0));
  // Back to clean (undo past the edit), the close goes through.
  CHECK(app.editor().undo());
  CHECK_FALSE(app.tab_dirty(0));
  CHECK(app.close_tab(0));
  CHECK(app.session_path().empty()); // fresh untitled took over
}

TEST_CASE(
    "tab_reopen on a vanished file posts the notice and drops the entry") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("otter_tabs_gone.txt", "alpha\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.close_tab(0));
  std::filesystem::remove(a);
  CHECK_FALSE(app.tab_reopen()); // the open refused
  CHECK(app.tab_count() == 1);
  CHECK(app.recently_closed().empty()); // entry always consumed
  CHECK(std::string_view(app.status_notice()).starts_with("Open failed"));
}

TEST_CASE(
    "tab_reopen on an already-open path switches instead of duplicating") {
  REQUIRE(g_env);
  const std::string a = write_file("otter_tabs_already_a.txt", "alpha\n");
  const std::string b = write_file("otter_tabs_already_b.txt", "beta\n");
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(a));
  REQUIRE(app.load_file(b)); // active 1
  REQUIRE(app.close_tab(0)); // a (background) closes, [a]
  CHECK(app.tab_count() == 1);
  REQUIRE(app.load_file(a)); // manual reopen keeps the entry; a is active again
  CHECK(app.recently_closed().size() == 1);
  CHECK(app.tab_reopen()); // already active: a switch, not a duplicate
  CHECK(app.tab_count() == 2);
  CHECK(app.recently_closed().empty()); // the entry is consumed
}

TEST_CASE("the card's Save writes, then closes the tab") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("otter_tabs_card_save.txt", "alpha\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.editor().on_text_input("X"));
  REQUIRE_FALSE(app.close_tab(0)); // the card
  app.popup_run_action(0);         // Save: the write starts now
  CHECK(app.popup_count() == 0);   // the card left before its callback
  push_quit_cmd(); // the loop lands the write, then the close, then quits
  REQUIRE(app.run() == 0);
  CHECK(read_file(a) == "Xalpha\n");
  CHECK(app.tab_count() == 1);
  CHECK(app.session_path().empty()); // fresh untitled after the last close
  REQUIRE(app.recently_closed().size() == 1);
  CHECK(app.recently_closed().items().back() == a);
}

TEST_CASE("a save whose buffer drifted while writing re-asks the close") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("otter_tabs_drift.txt", "alpha\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.editor().on_text_input("X"));
  REQUIRE_FALSE(app.close_tab(0));          // the card
  app.popup_run_action(0);                  // Save: the snapshot is sealed NOW
  REQUIRE(app.editor().on_text_input("Y")); // the drift: lands pre-completion
  push_quit_cmd();
  // The completion re-asks instead of closing (the drifted edit must be
  // re-confirmed), so the quit re-asks too — keep offering quit_forget
  // until a round lands with no save in flight (the failed-save idiom).
  std::atomic<bool> done{false};
  std::thread reissue = otter::test::keep_offering_forget(done);
  const int rc = app.run();
  done = true;
  reissue.join();
  REQUIRE(rc == 0);

  // The drift's durable evidence. The completion cannot close (the drifted
  // edit is unsaved and must be re-confirmed) — with the snapshot written,
  // the only other reachable branch would have torn the tab down and
  // recorded its path, so the empty reopen list + the surviving tab pin
  // the re-ask. The refusal posts into the message centre (the owner may
  // be a background tab, so the notice never rides the active tab's lane)
  // and the history ring keeps it through the quit dance: assert it there.
  CHECK(app.tab_count() == 1);
  CHECK(app.recently_closed().empty());  // no teardown, nothing recorded
  CHECK(app.tab_document(0).modified()); // the drifted edit is still unsaved
  CHECK(app.popup_count() == 0);
  CHECK(std::any_of(app.notifications().history().begin(),
                    app.notifications().history().end(),
                    [](const otter::app::Message &m) {
                      return m.severity == otter::app::Severity::warn &&
                             m.text == "Buffer changed while saving — close "
                                       "again to confirm";
                    }));
  CHECK(read_file(a) == "Xalpha\n"); // the snapshot landed
}

TEST_CASE("the card's Don't save closes without writing") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("otter_tabs_card_discard.txt", "alpha\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.editor().on_text_input("X"));
  REQUIRE_FALSE(app.close_tab(0)); // the card
  app.popup_run_action(1);         // Don't save: close now, no write
  CHECK(app.popup_count() == 0);
  CHECK(app.tab_count() == 1);       // closed into a fresh untitled
  CHECK(app.session_path().empty()); // the untitled took over
  CHECK(read_file(a) == "alpha\n"); // disk untouched, edit dropped with the tab
  CHECK(app.recently_closed().size() == 1);
  CHECK(app.recently_closed().items().back() == a);
}

TEST_CASE("a busy tab still refuses the close card-less") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("otter_tabs_busy_close.txt", "alpha\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.editor().on_text_input("X"));
  run_command(app, "save_file"); // the save job exists until the loop polls it
  CHECK(app.tab_busy(0));
  CHECK_FALSE(app.close_tab(0)); // busy wins over the card
  CHECK(app.status_notice() == "Busy — close again when it finishes");
  CHECK(app.popup_count() == 0); // the card never opened
  CHECK(app.tab_count() == 1);
  // Let the save land on the way out so the App tears down cleanly.
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  CHECK_FALSE(app.tab_dirty(0));
  CHECK(read_file(a) == "Xalpha\n");
}

TEST_CASE("the chords resolve to the tab commands") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("otter_tabs_chord_a.txt", "alpha\n");
  const std::string b = write_file("otter_tabs_chord_b.txt", "beta\n");
  const std::string c = write_file("otter_tabs_chord_c.txt", "gamma\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.load_file(b));
  REQUIRE(app.load_file(c)); // active 2
  // Pushed keys only process inside run(), so the chords accumulate and the
  // final state pins every one of them: cycling, wrapping, the exact slots,
  // the close, the fresh tab and the reopen must all resolve for the tab
  // list below to hold.
  otter::sdl::push_raw_key(0x09, false, true); // ctrl-<tab>: 2 -> 0
  otter::sdl::push_raw_key(0x09, true, true);  // ctrl-shift-<tab>: 0 -> 2
  otter::sdl::push_raw_key('2', false, true);  // ctrl-2 -> tab_switch:1
  otter::sdl::push_raw_key('9', false, true);  // ctrl-9 -> the LAST tab (2)
  otter::sdl::push_ctrl_key('x');              // ctrl-x k -> close c
  otter::sdl::push_raw_key('k');
  otter::sdl::push_raw_key('t', false, true); // ctrl-t -> fresh untitled
  otter::sdl::push_raw_key('t', true, true);  // ctrl-shift-t -> reopen c
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  CHECK(app.tab_count() == 3);
  CHECK(app.session_path() == c); // the reopen took the untitled's place
  CHECK(text_of(app.tab_document(0)) == "alpha\n");
  CHECK(text_of(app.tab_document(1)) == "beta\n");
  CHECK(text_of(app.tab_document(2)) == "gamma\n");
  CHECK(app.recently_closed().empty()); // the reopen consumed the entry
}

#ifndef _WIN32
TEST_CASE("the card's Save on a failing write keeps the tab and offers retry") {
  REQUIRE(g_env);
  if (::geteuid() == 0)
    return; // root ignores the directory mode: the write cannot fail
  otter::test::Scoped_unwritable_dir guard("otter_tabs_card_fail_dir");

  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(guard.file()));
  REQUIRE(app.editor().on_text_input("X"));
  guard.block_writes();

  REQUIRE_FALSE(app.close_tab(0)); // the card
  app.popup_run_action(0);         // Save: write fails under the mode
  push_quit_cmd();
  // The failed write re-asks instead of quitting (the tab stays), so keep
  // offering quit_forget until a round lands in a no-save, no-card window
  // (the single-tab failed-save idiom; the retry card presses itself away
  // on the way). After the quit, the failure's card may be pressed away or
  // queued — assert the retry offer without its count.
  std::atomic<bool> done{false};
  std::thread reissue = otter::test::keep_offering_forget(done);
  const int rc = app.run();
  done = true;
  reissue.join();
  REQUIRE(rc == 0);

  CHECK(app.tab_count() == 1);           // the tab survived the failed close
  CHECK(app.tab_document(0).modified()); // quit_forget's discard keeps bytes
  CHECK(std::any_of(app.notifications().history().begin(),
                    app.notifications().history().end(),
                    [](const otter::app::Message &m) {
                      return m.text.starts_with("Save failed");
                    }));
  {
    std::ifstream in(guard.file(), std::ios::binary);
    std::string on_disk;
    std::getline(in, on_disk);
    CHECK(on_disk == "original");
  }
}
#endif

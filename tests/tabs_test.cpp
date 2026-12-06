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
#include "script/lua_state.h"
#include "script/script.h"
#include "sdl/sdl.h"

#include "ui/editor_view.h"
#include "ui/tab_bar.h"
#include <SDL3/SDL_events.h>

#include <sol/sol.hpp>

using otter::app::App;
using otter::test::push_quit_cmd;
using otter::test::read_file;
using otter::test::run_command;
using otter::test::text_of;
using otter::test::write_file;

namespace ui = otter::ui;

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

TEST_CASE("switch refused while replay active") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("otter_tabs_replay_a.txt", "alpha\n");
  const std::string b = write_file("otter_tabs_replay_b.txt", "beta\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.load_file(b)); // b is the active tab
  // A >1 MiB paste in the active tab, drained to its undo record.
  std::vector<otter::history::Text_slot> parts;
  parts.push_back(otter::history::Text_slot{std::string(4u << 20, 'z')});
  app.editor().write_yank_register_parts(std::move(parts), /*linewise=*/false);
  REQUIRE(app.editor().paste_unnamed());
  for (int i = 0; i < 512 && app.editor().paste_active(); ++i)
    app.pump_idle();
  REQUIRE_FALSE(app.editor().paste_active());
  // Undoing the >1 MiB paste is a streaming replay: the switch refuses so
  // the replay's queued input cannot leak into the other tab's buffer.
  REQUIRE(app.editor().undo());
  REQUIRE(app.editor().history_replay_active());
  CHECK_FALSE(app.switch_tab(0)); // refused: the replay owns this tab
  // Each Editor owns its own pipeline: the other tab never entered the
  // replay, and the switch works once this tab's replay drains.
  for (int i = 0; i < 512 && app.editor().history_replay_active(); ++i)
    app.pump_idle();
  REQUIRE_FALSE(app.editor().history_replay_active());
  REQUIRE(app.switch_tab(0));
  CHECK_FALSE(app.editor().history_replay_active());
  CHECK(text_of(app.document()) == "alpha\n");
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
  CHECK(app.editor().cursor().line(app.document()) == 2);
  REQUIRE(app.load_file(b));
  CHECK(app.editor().cursor().line(app.document()) ==
        0); // the new tab starts at the top
  REQUIRE(app.switch_tab(0));
  CHECK(app.editor().cursor().line(app.document()) ==
        2); // and the old one remembers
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

// -- stage 14 F3: the tab bar -----------------------------------------------

// The app-level cases click the strip at constants: the fixtures use short
// basenames ("tb1") so every title measures under a min tab's content width
// and every tab lays at kTabMinWidth — 80 px with the × zone inside —
// pinning the zones: tab i starts at 12 + 80*i, its × zone is the right
// 18 px of that span.

TEST_CASE("the tab bar lays the strip at the container's top and clamps "
          "tab widths") {
  const ui::Rect container{50.0f, 100.0f, 400.0f, 600.0f};
  const ui::Tab_bar_geometry empty = ui::compute_tab_bar(container, {});
  CHECK(empty.strip.x == 50.0f);
  CHECK(empty.strip.y == 100.0f);
  CHECK(empty.strip.w == 400.0f);
  CHECK(empty.strip.h == 28.0f);
  CHECK(empty.entries.empty());
  CHECK_FALSE(empty.truncated);

  // min clamp: a zero-width title still lays at 80 px (the × zone lives
  // inside the tab)
  const ui::Tab_bar_item min_item{"tb", false, false, 0.0f};
  const ui::Tab_bar_geometry geo_min =
      ui::compute_tab_bar(container, {min_item});
  REQUIRE(geo_min.entries.size() == 1);
  CHECK(geo_min.entries[0].index == 0);
  CHECK(geo_min.entries[0].tab.x == 62.0f);    // container.x + kTabPad
  CHECK(geo_min.entries[0].tab.w == 80.0f);    // kTabMinWidth, × inside
  CHECK(geo_min.entries[0].close.x == 124.0f); // tab.x + 80 - 18
  CHECK(geo_min.entries[0].close.w == 18.0f);
  CHECK_FALSE(geo_min.truncated);

  // max clamp: a 1000 px title stops at 200 px, × zone inside
  const ui::Tab_bar_item wide_item{"tb", false, false, 1000.0f};
  const ui::Tab_bar_geometry geo_wide =
      ui::compute_tab_bar(container, {wide_item});
  REQUIRE(geo_wide.entries.size() == 1);
  CHECK(geo_wide.entries[0].tab.w == 200.0f);
  CHECK(geo_wide.entries[0].close.x == 62.0f + 200.0f - 18.0f);

  // exact boundaries: 38 px of title fills the min tab, 158 px the max —
  // one px beyond each flips the clamp
  const ui::Tab_bar_item at_min{"tb", false, false, 38.0f};
  CHECK(ui::compute_tab_bar(container, {at_min}).entries[0].tab.w == 80.0f);
  const ui::Tab_bar_item over_min{"tb", false, false, 39.0f};
  CHECK(ui::compute_tab_bar(container, {over_min}).entries[0].tab.w == 81.0f);
  const ui::Tab_bar_item under_max{"tb", false, false, 157.0f};
  CHECK(ui::compute_tab_bar(container, {under_max}).entries[0].tab.w == 199.0f);
  const ui::Tab_bar_item at_max{"tb", false, false, 158.0f};
  CHECK(ui::compute_tab_bar(container, {at_max}).entries[0].tab.w == 200.0f);
}

TEST_CASE("the close zone is the tab's right 18 px and resolves before the "
          "switch zone; the rest of the strip is a no-op") {
  const ui::Rect container{0.0f, 0.0f, 400.0f, 600.0f};
  const ui::Tab_bar_item one{"tb", false, false, 100.0f};
  const ui::Tab_bar_geometry geo = ui::compute_tab_bar(container, {one});
  REQUIRE(geo.entries.size() == 1);
  // tab = {12, 0, 142, 28} (100 + 24 clamps nothing, +18 close zone)
  CHECK(geo.entries[0].tab.w == 142.0f);

  // × zone: the right 18 px of the tab, at any row of the strip
  const auto hit_close = ui::tab_bar_hit(geo, 145.0f, 14.0f);
  REQUIRE(hit_close.has_value());
  CHECK(hit_close->index == 0);
  CHECK(hit_close->close);
  const auto hit_close_top = ui::tab_bar_hit(geo, 153.0f, 0.5f);
  REQUIRE(hit_close_top.has_value());
  CHECK(hit_close_top->close);

  // the body of the tab: switch
  const auto hit_switch = ui::tab_bar_hit(geo, 20.0f, 14.0f);
  REQUIRE(hit_switch.has_value());
  CHECK_FALSE(hit_switch->close);

  // strip remainder (before the first tab), outside the strip's band and
  // the "…" zone: nothing
  CHECK_FALSE(ui::tab_bar_hit(geo, 5.0f, 14.0f).has_value());
  CHECK_FALSE(ui::tab_bar_hit(geo, 145.0f, 40.0f).has_value());
  CHECK_FALSE(ui::tab_bar_hit(geo, 145.0f, -1.0f).has_value());

  // truncation: five min-width tabs on a 300 px strip → three lay (80 px
  // each, × zone included), the rest behind the "…"
  const ui::Rect tight{0.0f, 0.0f, 300.0f, 600.0f};
  std::vector<ui::Tab_bar_item> five(
      5, ui::Tab_bar_item{"tb", false, false, 0.0f});
  const ui::Tab_bar_geometry truncated = ui::compute_tab_bar(tight, five);
  REQUIRE(truncated.entries.size() == 3);
  CHECK(truncated.truncated);
  // the third tab now occupies x = [172, 252): (250, 14) is its × zone
  const auto hit_last = ui::tab_bar_hit(truncated, 250.0f, 14.0f);
  REQUIRE(hit_last.has_value());
  CHECK(hit_last->index == 2);
  CHECK(hit_last->close);
  // behind the last laid tab — the "…" zone: the hit test answers no tab
  CHECK_FALSE(ui::tab_bar_hit(truncated, 270.0f, 14.0f).has_value());

  // an empty item list: the whole strip is a no-op
  const ui::Tab_bar_geometry none = ui::compute_tab_bar(container, {});
  CHECK_FALSE(ui::tab_bar_hit(none, 145.0f, 14.0f).has_value());
}

TEST_CASE("the strip lays at most 10 tabs and width truncates before the "
          "cap") {
  std::vector<ui::Tab_bar_item> many;
  for (int i = 0; i < 15; ++i)
    many.push_back({"tb", false, false, 0.0f});
  const ui::Rect wide{0.0f, 0.0f, 1280.0f, 696.0f};
  const ui::Tab_bar_geometry capped = ui::compute_tab_bar(wide, many);
  CHECK(capped.entries.size() == 10);
  CHECK(capped.entries.back().index == 9);
  CHECK(capped.entries.back().tab.x == 12.0f + 80.0f * 9.0f);
  CHECK(capped.truncated);
  CHECK_FALSE(capped.overflow_before);
  CHECK(capped.overflow_after);

  // a 300 px strip fits three of the same tabs: fit beats the cap
  const ui::Rect narrow{0.0f, 0.0f, 300.0f, 696.0f};
  const ui::Tab_bar_geometry fitted = ui::compute_tab_bar(narrow, many);
  CHECK(fitted.entries.size() == 3);
  CHECK(fitted.truncated);
  CHECK_FALSE(fitted.overflow_before);
  CHECK(fitted.overflow_after);

  // The ACTIVE tab never scrolls out: with the 13th tab active the window
  // slides forward so its row is laid (and a leading "…" marks the hidden
  // prefix).
  std::vector<ui::Tab_bar_item> with_active = many;
  with_active[12].active = true;
  const ui::Tab_bar_geometry scrolled =
      ui::compute_tab_bar(narrow, with_active);
  REQUIRE(!scrolled.entries.empty());
  CHECK(scrolled.entries.front().index > 0);
  bool active_visible = false;
  for (const ui::Tab_bar_entry &entry : scrolled.entries)
    if (entry.index == 12)
      active_visible = true;
  CHECK(active_visible);
  CHECK(scrolled.truncated);
  // The window followed the active tab: the prefix hides earlier tabs, but
  // the LAST tab is on screen, so no trailing "…" may paint.
  CHECK(scrolled.overflow_before);
  CHECK_FALSE(scrolled.overflow_after);
}

// A deterministic stand-in for the font (output_view_test precedent):
// width == byte length, so the truncation points are exact.
class Byte_width_backend final : public otter::render::Backend {
public:
  void clear(otter::render::Color) override {}
  void draw_rect(float, float, float, float, otter::render::Color) override {}
  void draw_text(float, float, std::string_view,
                 otter::render::Color) override {}
  void present() override {}
  float line_height() const override { return 10.0f; }
  float text_ascent() const override { return 0.0f; }
  float measure_text(std::string_view text) const override {
    return static_cast<float>(text.size());
  }
};

TEST_CASE("fit_text answers the full title when it measures in") {
  Byte_width_backend backend; // width == bytes
  CHECK(ui::fit_text(backend, "tb1", 100.0f) == "tb1");
  CHECK(ui::fit_text(backend, "abcd", 4.0f) == "abcd"); // exactly full
  CHECK(ui::fit_text(backend, "", 4.0f) == "");         // empty: nothing to fit
}

TEST_CASE("fit_text ellipsizes on a code-point boundary within the room") {
  Byte_width_backend backend; // width == bytes
  CHECK(ui::fit_text(backend, "abcde", 4.0f) == "a…");
  // "äöü" is 2 bytes per char: the prefix never splits a code point, so
  // room for only one char plus the "…" answers one char
  CHECK(ui::fit_text(backend, "\xc3\xa4\xc3\xb6\xc3\xbc", 5.0f) == "\xc3\xa4…");
  // three chars exactly fill room 6; a byte more forces the "…"
  CHECK(ui::fit_text(backend, "\xc3\xa4\xc3\xb6\xc3\xbc", 6.0f) ==
        "\xc3\xa4\xc3\xb6\xc3\xbc");
  CHECK(ui::fit_text(backend, "\xc3\xa4\xc3\xb6\xc3\xbcx", 6.0f) ==
        "\xc3\xa4…");
}

TEST_CASE("clicking a tab switches it; clicking × closes a clean tab") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("tb1", "alpha\n");
  const std::string b = write_file("tb2", "beta\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.load_file(b)); // active 1
  CHECK(app.tab_count() == 2);

  // the switch zone of tab 0 (left of its × zone)
  otter::sdl::push_mouse_button(40.0f, 14.0f);
  // the × zone of (the new) tab 0: [12+80-18, 12+80)
  otter::sdl::push_mouse_button(80.0f, 14.0f);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  CHECK(app.active_tab_index() == 0);
  CHECK(app.tab_count() == 1);
  CHECK(app.session_path() == b); // tb1 closed, tb2 took over
  CHECK(text_of(app.tab_document(0)) == "beta\n");
}

TEST_CASE("clicking × on a dirty tab opens the card; a busy tab refuses "
          "the click") {
  REQUIRE(g_env);
  // -- dirty: the card opens and Esc declines through the popup layer.
  // The untitled plain-refusal path sets the notice; the card path does
  // not, so the empty notice + surviving dirty tab pin the card.
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("tb1", "alpha\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.editor().on_text_input("X"));
  otter::sdl::push_mouse_button(80.0f, 14.0f);   // × → the card
  otter::sdl::push_key(otter::sdl::Key::escape); // decline through the popup
  // The tab is still dirty after the decline: the plain quit guard would
  // card, so leave through quit_forget (the discard idiom).
  otter::test::push_forget();
  REQUIRE(app.run() == 0);
  CHECK(app.popup_count() == 0);
  CHECK(app.status_notice().empty());
  CHECK(app.tab_count() == 1);
  CHECK(text_of(app.document()) == "Xalpha\n"); // the tab survived, edits kept

  // -- busy: the save job is in flight until the loop polls it; the close
  // refuses card-less (the run only ends because no card ever opened — the
  // dirty-close card would have queued the quit behind itself). The busy
  // notice is asserted by the command-seam test; here the save completion
  // has already replaced it by the time run() returns.
  App app2;
  otter::test::hide_files_panel(app2);
  REQUIRE(app2.load_file(a));
  REQUIRE(app2.editor().on_text_input("X"));
  run_command(app2, "save_file"); // the job exists until the loop polls it
  CHECK(app2.tab_busy(0));
  otter::sdl::push_mouse_button(80.0f, 14.0f); // × while busy
  otter::sdl::push_quit();
  REQUIRE(app2.run() == 0);
  CHECK(app2.popup_count() == 0);
  CHECK(app2.tab_count() == 1);
  CHECK_FALSE(app2.tab_dirty(0)); // the save landed on the way out
  CHECK(read_file(a) == "Xalpha\n");
}

TEST_CASE("clicks outside the strip never switch; the strip's remainder "
          "consumes its press") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("tb1", "alpha\n");
  const std::string b = write_file("tb2", "one\ntwo\nthree\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.load_file(b)); // active 1
  // Park the caret on the last line, then press the strip's remainder far
  // right of both tabs (they end at 12 + 2*80): the press is the strip's —
  // the pre-F3 fall-through clamped it to line 0 through byte_at — so the
  // caret must stay parked and the tab must not switch or close.
  run_command(app, "move_line_down");
  run_command(app, "move_line_down");
  REQUIRE(app.editor().cursor().line(app.document()) == 2);
  otter::sdl::push_mouse_button(1270.0f, 14.0f);
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  CHECK(app.active_tab_index() == 1); // no switch
  CHECK(app.tab_count() == 2);        // no close
  CHECK(app.editor().cursor().line(app.document()) ==
        2); // the press never reached byte_at

  // editor hidden: the strip's slot is gone; the same click does nothing
  App app2;
  otter::test::hide_files_panel(app2);
  REQUIRE(app2.load_file(a));
  REQUIRE(app2.set_panel_visible("editor", false));
  otter::sdl::push_mouse_button(40.0f, 14.0f); // would switch tab 0
  otter::sdl::push_quit();
  REQUIRE(app2.run() == 0);
  CHECK(app2.active_tab_index() == 0);
  CHECK(app2.tab_count() == 1);
}

TEST_CASE("tab_display_name and tab_status_text name the active buffer") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  CHECK(app.tab_display_name(0) == "Untitled");
  CHECK(app.tab_status_text() == "Untitled 1/1");

  const std::string a = write_file("tb1", "alpha\n");
  REQUIRE(app.load_file(a));
  CHECK(app.tab_display_name(0) == "tb1"); // basename, not the temp path
  CHECK(app.tab_status_text() == "tb1 1/1");

  REQUIRE(app.editor().on_text_input("X"));
  CHECK(app.tab_status_text() == "tb1 • 1/1"); // the dirty bullet

  const std::string b = write_file("tb2", "beta\n");
  REQUIRE(app.load_file(b));
  CHECK(app.tab_display_name(0) == "tb1"); // a parked tab keeps its name
  CHECK(app.tab_status_text() == "tb2 2/2");
}

// -- item C-1: the opened-hook origin policy and the quit veto ---------------

TEST_CASE("the last-close refill fires no opened hook") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.script() != nullptr);
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    OPENED = ""
    otter.event.on("on_tab_opened", function(p)
      OPENED = OPENED .. "|" .. (p or "?")
    end)
  )lua");
  const std::string a = write_file("otter_tabs_refill_a.txt", "alpha\n");
  const std::string b = write_file("otter_tabs_refill_b.txt", "beta\n");
  REQUIRE(app.load_file(a)); // replaces the startup placeholder: no hook
  REQUIRE(app.load_file(b)); // a real user open: the hook fires
  CHECK(view["OPENED"].get<std::string>() == "|" + b);
  view["OPENED"] = "";
  REQUIRE(app.close_tab(0)); // closes a; b remains, no refill
  REQUIRE(app.close_tab(0)); // last close -> fresh untitled refill
  CHECK(app.tab_count() == 1);
  CHECK(app.session_path().empty());
  // The refill is not user activity: the opened hook stays quiet.
  CHECK(view["OPENED"].get<std::string>().empty());
}

TEST_CASE("a user's new untitled tab still fires the opened hook") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.script() != nullptr);
  // Make the outgoing buffer distinguishable so the handler can prove it
  // saw the NEW tab's focused doc: pre-rebind it would still read this one.
  REQUIRE(app.editor().on_text_input("outgoing"));
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    COUNT = 0
    LAST = "unset"
    SEEN_INDEX = -1
    SEEN_LINE = "?"
    otter.event.on("on_tab_opened", function(p)
      COUNT = COUNT + 1
      LAST = p or "?"
      SEEN_INDEX = otter.tab.active_index()
      SEEN_LINE = otter.buffer.line(0)
    end)
  )lua");
  run_command(app, "tab_new");
  CHECK(view["COUNT"].get<int>() == 1);
  CHECK(view["LAST"].get<std::string>().empty()); // untitled spelling
  // The hook fires AFTER the surfaces rebind (docs/phase14-tabs.md): the
  // active index is the appended tab and the focused doc is its empty
  // buffer, not the outgoing "outgoing" one.
  CHECK(view["SEEN_INDEX"].get<int>() == 1);
  CHECK(view["SEEN_LINE"].get<std::string>().empty());
}

TEST_CASE("on_before_quit vetoes a clean quit") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.script() != nullptr);
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    VETO_COUNT = 0
    otter.event.on("on_before_quit", function()
      VETO_COUNT = VETO_COUNT + 1
      return false
    end)
  )lua");
  run_command(app, "quit");
  CHECK(view["VETO_COUNT"].get<int>() == 1);
  CHECK_FALSE(app.quit_requested());
  CHECK(app.status_notice() == "A script blocked quitting");
}

TEST_CASE("the quit veto runs before the unsaved guard") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.script() != nullptr);
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    VETO = true
    VETO_COUNT = 0
    otter.event.on("on_before_quit", function()
      VETO_COUNT = VETO_COUNT + 1
      if VETO then return false end
    end)
  )lua");
  const std::string a = write_file("otter_tabs_quit_veto_dirty.txt", "alpha\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.editor().on_text_input("X")); // dirty
  run_command(app, "quit");
  CHECK(view["VETO_COUNT"].get<int>() == 1);
  CHECK_FALSE(app.quit_requested());
  CHECK(app.status_notice() == "A script blocked quitting");
  // Drop the veto message so the status lane's own text is observable.
  const auto *current = app.notifications().current();
  REQUIRE(current != nullptr);
  CHECK(app.dismiss_lua_message(current->id));
  view["VETO"] = false; // allow the next attempt
  run_command(app, "quit");
  CHECK(view["VETO_COUNT"].get<int>() == 2); // the veto still ran (and allowed)
  CHECK_FALSE(app.quit_requested());         // the unsaved guard blocked it
  CHECK(app.status_notice().starts_with("Unsaved changes"));
}

TEST_CASE("quit_forget bypasses the quit veto") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.script() != nullptr);
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    VETO_COUNT = 0
    otter.event.on("on_before_quit", function()
      VETO_COUNT = VETO_COUNT + 1
      return false
    end)
  )lua");
  const std::string a =
      write_file("otter_tabs_quit_forget_veto.txt", "alpha\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.editor().on_text_input("X")); // dirty
  run_command(app, "quit_forget");
  CHECK(app.quit_requested());               // the explicit escape hatch wins
  CHECK(view["VETO_COUNT"].get<int>() == 0); // the veto never ran
}

TEST_CASE("closing a tab with the strip x keeps the caret clickable") {
  REQUIRE(g_env);
  const auto make_doc = [](const char *name) {
    std::string text;
    for (int i = 0; i < 30; ++i)
      text += "line " + std::to_string(i) + "\n";
    return write_file(name, text.c_str());
  };
  // Control: without any close, a bottom click moves the caret — proves the
  // coordinates below are valid on this harness.
  {
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.load_file(make_doc("otter_tabs_click_ctl.txt")));
    otter::sdl::push_mouse_button(100.0f, 690.0f);
    push_quit_cmd();
    REQUIRE(app.run() == 0);
    CHECK(app.editor().cursor().line(app.document()) > 0);
  }
  // The bug: three tabs, close the middle one with the strip's ×, then a
  // body click on the surviving active tab must still move the caret.
  {
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.load_file(make_doc("otter_tabs_click_padding_a.txt")));
    REQUIRE(app.load_file(make_doc("otter_tabs_click_padding_b.txt")));
    REQUIRE(app.load_file(make_doc("otter_tabs_click_padding_c.txt")));
    REQUIRE(app.tab_count() == 3);
    // Geometry without the backend (tab_bar_items needs run()): the file
    // names below measure well past the 200px cap, so every live tab lays
    // at clamp(max)=200 and this mirror matches the press path.
    std::vector<otter::ui::Tab_bar_item> items(3);
    for (auto &item : items)
      item.width = otter::ui::kTabMaxWidth; // +42 pads, clamped to 200
    const otter::ui::Tab_bar_geometry geo = otter::ui::compute_tab_bar(
        otter::ui::Rect{0.0f, 0.0f, 4000.0f, 696.0f}, items);
    REQUIRE(geo.entries.size() == 3);
    const otter::ui::Rect &close = geo.entries[1].close;
    otter::sdl::push_mouse_button(close.x + close.w * 0.5f,
                                  close.y + close.h * 0.5f);
    otter::sdl::push_mouse_button(100.0f, 690.0f);
    push_quit_cmd();
    REQUIRE(app.run() == 0);
    CHECK(app.tab_count() == 2);
    CHECK(app.editor().cursor().line(app.document()) > 0);
  }
}

TEST_CASE("a button event's padding byte never overrides the modifier state") {
  REQUIRE(g_env);
  // Real SDL button events leave the padding byte uninitialized; a
  // nonzero stack value used to win over the global modifier state and
  // turned every plain click into an unmatchable <mouse-left>+junk chord
  // (the "clicks stop moving the caret" bug). A click must place the caret
  // no matter what the padding carries.
  App app;
  otter::test::hide_files_panel(app);
  std::string text;
  for (int i = 0; i < 30; ++i)
    text += "line " + std::to_string(i) + "\n";
  REQUIRE(app.load_file(write_file("otter_tabs_padding.txt", text.c_str())));
  SDL_Event event;
  SDL_zero(event);
  event.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
  event.button.button = SDL_BUTTON_LEFT;
  event.button.down = true;
  event.button.clicks = 1;
  event.button.x = 100.0f;
  event.button.y = 690.0f;
  event.button.padding = 149; // the garbage that killed clicks in the wild
  SDL_PushEvent(&event);
  push_quit_cmd();
  REQUIRE(app.run() == 0);
  CHECK(app.editor().cursor().line(app.document()) > 0);
}

TEST_CASE("vim C-w splits create and close editor panes") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(
      write_file("otter_tabs_split.txt", "alpha\nbeta\ngamma\n")));
  CHECK(app.editor_pane_count() == 1);
  // Before the first geometry pass the rects are empty; the split must
  // still register (the next layout pass sizes it).
  run_command(app, "window_split_right");
  CHECK(app.editor_pane_count() == 2);
  run_command(app, "window_split_down");
  CHECK(app.editor_pane_count() == 3);
  run_command(app, "window_next"); // cycles onto the primary pane
  // The primary closes like any other pane (ruling 2026-12-06): the next
  // pane's whole shell re-seats into the vector front, so the anchors
  // (primary_pane(), editor_view_, editor_container_) follow it, and the
  // closing contents run the normal close path.
  run_command(app, "window_close");
  CHECK(app.editor_pane_count() == 2);
  CHECK(text_of(app.document()) == "alpha\nbeta\ngamma\n"); // the shell anchors the survivor
  run_command(app, "window_close");
  CHECK(app.editor_pane_count() == 1);
  // Only one pane remains: closing the LAST pane is still refused.
  run_command(app, "window_close");
  CHECK(app.editor_pane_count() == 1);

  // Placement (left/up) and spatial focus commands share the same model.
  run_command(app, "window_split_left");
  CHECK(app.editor_pane_count() == 2);
  run_command(app, "window_split_up");
  CHECK(app.editor_pane_count() == 3);
  run_command(app, "window_focus_left");
  run_command(app, "window_focus_down");
  run_command(app, "window_focus_up");
  run_command(app, "window_focus_right");
  CHECK(app.editor_pane_count() == 3);
  // The focus dance may have landed anywhere: step off the primary pane if
  // a close is refused (the cycle always reaches a closable pane).
  while (app.editor_pane_count() > 1) {
    run_command(app, "window_next");
    run_command(app, "window_close");
  }
  CHECK(app.editor_pane_count() == 1);
}

TEST_CASE("each pane owns its tab list; a shared buffer outlives one pane") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("otter_tabs_pane_a.txt", "alpha\n");
  const std::string b = write_file("otter_tabs_pane_b.txt", "beta\n");
  REQUIRE(app.load_file(a));
  run_command(app, "window_split_right");
  CHECK(app.tab_count() == 1);
  CHECK(text_of(app.document()) == "alpha\n");

  // The right (focused) pane opens its own second tab.
  REQUIRE(app.load_file(b));
  CHECK(app.tab_count() == 2);
  CHECK(app.active_tab_index() == 1);
  CHECK(text_of(app.document()) == "beta\n");

  // The left pane still lists only `a` and shows it.
  run_command(app, "window_next");
  CHECK(app.tab_count() == 1);
  CHECK(text_of(app.document()) == "alpha\n");

  // Opening `b` here adds a SECOND VIEW of the existing buffer.
  REQUIRE(app.load_file(b));
  CHECK(app.tab_count() == 2);
  CHECK(text_of(app.document()) == "beta\n");
  REQUIRE(app.editor().on_text_input("X"));

  // Independent active tabs: switching the right pane to `a` leaves the
  // left pane on `b`.
  run_command(app, "window_next");
  CHECK(app.tab_count() == 2);
  REQUIRE(app.switch_tab(0));
  CHECK(text_of(app.document()) == "alpha\n");
  run_command(app, "window_next");
  CHECK(text_of(app.document()) == "Xbeta\n");

  // Closing the clean `a` on the left leaves the right pane's view of the
  // same buffer alive (the dirty `b` stays active here).
  REQUIRE(app.close_tab(0));
  CHECK(app.tab_count() == 1);
  CHECK(text_of(app.document()) == "Xbeta\n");
  run_command(app, "window_next");
  CHECK(text_of(app.document()) == "alpha\n"); // the shared `a` survived
  REQUIRE(app.switch_tab(1));
  CHECK(text_of(app.document()) == "Xbeta\n");
}

TEST_CASE("an edit in one pane shifts the other pane's caret") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("otter_tabs_pane_shift.txt", "abcdef\n");
  REQUIRE(app.load_file(a));
  run_command(app, "window_split_right");
  // The new (right) pane starts at the shared caret; park it at byte 6.
  REQUIRE(app.editor().select_range(6, 6));
  CHECK(app.editor().cursor().byte() == 6);
  // Edit at byte 0 from the left pane: the right pane's caret shifts by 2.
  run_command(app, "window_next");
  REQUIRE(app.editor().select_range(0, 0));
  REQUIRE(app.editor().on_text_input("XY"));
  CHECK(app.editor().cursor().byte() == 2);
  run_command(app, "window_next");
  CHECK(app.editor().cursor().byte() == 8);
}

TEST_CASE("tabs reorder and move between panes") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("otter_tabs_move_a.txt", "alpha\n");
  const std::string b = write_file("otter_tabs_move_b.txt", "beta\n");
  const std::string c = write_file("otter_tabs_move_c.txt", "gamma\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.load_file(b));              // left: [a, b]
  run_command(app, "window_split_right"); // right: [a, b], focused
  run_command(app, "window_next");        // left
  REQUIRE(app.load_file(c));              // left: [a, b, c]

  // Reorder inside the left pane: move `a` to the end.
  REQUIRE(app.move_tab_to_pane(0, "editor", 2));
  CHECK(app.tab_count() == 3);
  CHECK(text_of(app.tab_document(0)) == "beta\n");
  CHECK(text_of(app.tab_document(1)) == "gamma\n");
  CHECK(text_of(app.tab_document(2)) == "alpha\n");

  // Move `c` to the right pane. With the single-tab split carry, the
  // right pane lists [b]; the drop appends c and focuses it.
  REQUIRE(app.move_tab_to_pane(1, "editor-2", 2));
  CHECK(app.tab_count() == 2); // right: [b, c]
  CHECK(text_of(app.tab_document(0)) == "beta\n");
  CHECK(text_of(app.tab_document(1)) == "gamma\n");
  CHECK(app.session_path() == c); // the moved tab is active in the target
  run_command(app, "window_next");
  CHECK(app.tab_count() == 2); // left: [b, a]
  CHECK(text_of(app.tab_document(0)) == "beta\n");
  CHECK(text_of(app.tab_document(1)) == "alpha\n");
}

TEST_CASE("viewport group mirrors scroll across panes of one buffer") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  std::string text;
  for (int i = 0; i < 300; ++i)
    text += "line " + std::to_string(i) + "\n";
  REQUIRE(
      app.load_file(write_file("otter_tabs_viewport_group.txt", text.c_str())));
  run_command(app, "window_split_right"); // focus right, same buffer
  run_command(app, "viewport_sync_toggle");
  for (int i = 0; i < 5; ++i)
    run_command(app, "scroll_line_down");
  CHECK(app.editor_panel_at(1).first_line() > 0);
  CHECK(app.editor_panel_at(0).first_line() ==
        app.editor_panel_at(1).first_line());

  run_command(app, "viewport_sync_toggle"); // off
  run_command(app, "scroll_line_down");
  CHECK(app.editor_panel_at(0).first_line() !=
        app.editor_panel_at(1).first_line());
}

TEST_CASE("closing a tab sheds its parked scroll anchors") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string f1 = write_file("otter_tabs_anchor_shed_a.txt", "alpha\n");
  const std::string f2 = write_file("otter_tabs_anchor_shed_b.txt", "beta\n");
  REQUIRE(app.load_file(f1));
  run_command(app, "window_split_right"); // B=[f1] (its anchor is seeded)
  CHECK(app.parked_anchor_count() == 1);
  REQUIRE(app.load_file(f2)); // the open parks every pane's f1 anchor
  CHECK(app.parked_anchor_count() == 2);
  run_command(app, "tab_switch:0"); // back to f1 in B; parks f2
  CHECK(app.parked_anchor_count() == 3);
  run_command(app, "tab_close"); // active f1 closes: both panes shed it
  CHECK(app.parked_anchor_count() == 1);
  run_command(app, "tab_close"); // f2's last view: B empties and closes
  CHECK(app.parked_anchor_count() == 0);
  CHECK(app.editor_pane_count() == 1);
}

TEST_CASE("closing a pane drops its tabs' watcher registrations") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("otter_tabs_pane_watch_a.txt", "one\n");
  const std::string b = write_file("otter_tabs_pane_watch_b.txt", "two\n");
  REQUIRE(app.load_file(a));
  const bool watching = !app.watched_path().empty();
  run_command(app, "window_split_right"); // focus the secondary pane
  REQUIRE(app.load_file(b));              // opens in the focused pane
  if (watching) {
    CHECK(std::string_view(app.watched_path())
              .find("otter_tabs_pane_watch_b.txt") != std::string_view::npos);
    run_command(app, "window_close"); // the pane's tabs lose their watch
    CHECK(std::string_view(app.watched_path())
              .find("otter_tabs_pane_watch_b.txt") == std::string_view::npos);
  }
}

TEST_CASE("a close shared by another pane skips the card; the last holder asks") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("otter_tabs_card_focus_a.txt", "alpha\n");
  const std::string b = write_file("otter_tabs_card_focus_b.txt", "beta\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.editor().on_text_input("X")); // dirty in the primary pane
  run_command(app, "window_split_right");   // B carries a (single-tab carry)
  REQUIRE(app.load_file(b));                // B = [a, b], active b
  run_command(app, "window_next");          // focus A, whose tab 0 is `a`

  // A's list drops `a`, but B still holds it: the buffer survives the
  // close, so no card runs (only the LAST holder prompts).
  REQUIRE(app.close_tab(0));
  CHECK(app.find_tab_by_path(a) != nullptr); // alive in B
  CHECK(read_file(a) == "alpha\n");          // the dirty bytes stay unsaved
  CHECK(app.editor_pane_count() == 2);

  // Now close it where B holds it -- the LAST holder: the card runs there.
  run_command(app, "window_next");      // focus B
  REQUIRE(app.switch_tab(0)); // make a B's active tab
  REQUIRE_FALSE(app.close_tab(0)); // the card
  app.popup_run_action(1);         // Don't save
  push_quit_cmd(); // the loop lands the decline, the close, then quits
  REQUIRE(app.run() == 0);
  CHECK(read_file(a) == "alpha\n");          // no write
  CHECK(app.find_tab_by_path(a) == nullptr);  // gone
  CHECK(app.find_tab_by_path(b) != nullptr);  // b survives in pane B
}

TEST_CASE("closing a pane sheds its tabs' parked scroll anchors") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("otter_tabs_pane_shed_a.txt", "alpha\n");
  const std::string b = write_file("otter_tabs_pane_shed_b.txt", "beta\n");
  REQUIRE(app.load_file(a));
  run_command(app, "window_split_right"); // B = [a] (its anchor is seeded)
  REQUIRE(app.load_file(b));              // opens in B; parks A's a-anchor
  CHECK(app.parked_anchor_count() == 2);
  run_command(app, "window_close"); // B closes; b dies (B was its last view)
  // a still lives in A, so its parked anchor survives; b's anchor and B's
  // whole map go with the pane.
  CHECK(app.parked_anchor_count() == 1);
  CHECK(app.editor_pane_count() == 1);
}

TEST_CASE("closing a tab keeps a sibling pane live scroll") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  std::string big;
  for (int i = 0; i < 300; ++i)
    big += "line " + std::to_string(i) + "\n";
  const std::string a =
      write_file("otter_tabs_sibling_scroll_a.txt", big.c_str());
  const std::string b =
      write_file("otter_tabs_sibling_scroll_b.txt", big.c_str());
  REQUIRE(app.load_file(a));
  run_command(app, "window_split_right"); // B = [a]
  REQUIRE(app.load_file(b));              // B = [a, b], active b
  app.editor_panel_at(1).scroll_rows(40);
  run_command(app, "window_next"); // focus A
  run_command(app, "tab_close");   // a closes in A (still shared with B)
  // The rebind must skip the already-bound B view: its live scroll and
  // caches survive instead of resetting to the split-time parked anchor.
  CHECK(app.editor_panel_at(1).first_line() == 40);
  CHECK(app.editor_pane_count() == 2);
}

TEST_CASE("the parked tab anchor mirrors the focused pane") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  std::string big;
  for (int i = 0; i < 300; ++i)
    big += "row " + std::to_string(i) + "\n";
  const std::string a = write_file("otter_tabs_mirror_a.txt", big.c_str());
  const std::string b = write_file("otter_tabs_mirror_b.txt", big.c_str());
  REQUIRE(app.load_file(a));
  run_command(app, "window_split_right"); // B = [a]
  REQUIRE(app.load_file(b));              // B = [a, b], active b
  app.editor_panel_at(1).scroll_rows(40);
  run_command(app, "tab_switch:0"); // B switches to a; parks b with B's anchor
  run_command(app, "window_next");  // focus A
  REQUIRE(app.load_file(b));        // second view of b in A; slot 0 seeds
                                    // from Tab::scroll
  CHECK(app.editor_panel_at(0).first_line() == 40);
}

TEST_CASE("moving the primary pane only tab away refills it") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("otter_tabs_primary_move_a.txt", "alpha\n");
  REQUIRE(app.load_file(a));
  run_command(app, "window_split_right"); // B = [a]
  run_command(app, "window_next");        // focus the primary pane
  // Moving the only tab out must refill the primary (the shell anchors
  // editor_view_/editor_container_/session home on it), never leave it
  // with a null active tab (the old code crashed draw() here).
  REQUIRE(app.move_tab_to_pane(0, "editor-2", 0));
  CHECK(app.editor_pane_count() == 2);
  // The refilled primary owns the focus; its fresh tab attaches cleanly.
  push_quit_cmd(); // the backend lives once run() started (pump needs it)
  REQUIRE(app.run() == 0);
  app.pump_frame_for_test(); // draw with the refilled primary: no crash
  CHECK(app.editor_pane_count() == 2);
  CHECK(app.editor_panel_at(0).first_line() == 0);
}

TEST_CASE("dragging a tab to a split tombstones the orphan slots") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("otter_tabs_orphan_slot_a.txt", "alpha\n");
  const std::string b = write_file("otter_tabs_orphan_slot_b.txt", "beta\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.load_file(b));              // primary = [a, b], active b
  run_command(app, "window_split_right"); // B = [a, b] (slots cloned)
  run_command(app, "window_next");        // the drag arms on the PRIMARY
  // Drag-to-edge split from the primary: with the single-tab carry the
  // new pane lists ONLY b, so `a` has no view at the new pane's slot --
  // nothing to tombstone there. The primary's slot-1 clone of a stays
  // legitimate (the primary pane still shows a).
  app.split_with_tab(app.find_tab_by_path(b), ui::Split_direction::row, false);
  const otter::app::Tab *orphan = app.find_tab_by_path(a);
  REQUIRE(orphan != nullptr);
  CHECK(app.editor_pane_count() == 3);
  CHECK(orphan->editor.selections(2).empty());
  CHECK(orphan->editor.selections(1).empty());
}

TEST_CASE("active-tab neighbour rules across reorder and cross-pane moves") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("otter_tabs_pin_a.txt", "alpha\n");
  const std::string b = write_file("otter_tabs_pin_b.txt", "beta\n");
  const std::string c = write_file("otter_tabs_pin_c.txt", "gamma\n");
  const std::string d = write_file("otter_tabs_pin_d.txt", "delta\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.load_file(b));
  REQUIRE(app.load_file(c));              // left: [a, b, c], active c(2)
  REQUIRE(app.load_file(d));              // left: [a, b, c, d], active d(3)
  run_command(app, "tab_switch:1");       // active b

  // 1. Same-pane reorder: the moved tab becomes active (the insertion
  //    index wins). Move a(0) -> 3: [b, c, d, a], active a(3).
  REQUIRE(app.move_tab_to_pane(0, "editor", 3));
  CHECK(app.active_tab_index() == 3);
  CHECK(text_of(app.tab_document(3)) == "alpha\n");

  // 2. Moving the ACTIVE tab: it stays active wherever it lands.
  //    Move a(3) -> 0: [a, b, c, d], active a(0).
  REQUIRE(app.move_tab_to_pane(3, "editor", 0));
  CHECK(app.active_tab_index() == 0);
  CHECK(text_of(app.tab_document(0)) == "alpha\n");

  // 3. Moving a background tab to the end still activates it.
  //    Move b(1) -> 3: [a, c, d, b], active b(3).
  REQUIRE(app.move_tab_to_pane(1, "editor", 3));
  CHECK(app.active_tab_index() == 3);
  CHECK(text_of(app.tab_document(3)) == "beta\n");

  // 4. Cross-pane move of a BACKGROUND tab: the destination activates the
  //    moved tab and takes the focus.
  run_command(app, "window_split_right"); // right = [b] (the active tab only)
  run_command(app, "window_next");        // focus left
  REQUIRE(app.move_tab_to_pane(1, "editor-2", 0)); // move c(1) to the right
  // The right pane carried only the active tab at the split: c lands at
  // index 0 and the move activates it.
  CHECK(app.active_tab_index() == 0);
  CHECK(text_of(app.tab_document(0)) == "gamma\n");
  // 5. Scroll round-trip through switches in this pane (the pin for the
  //    anchor rules that Pane_tabs will own).
  std::string big;
  for (int i = 0; i < 200; ++i)
    big += "row " + std::to_string(i) + "\n";
  const std::string e = write_file("otter_tabs_pin_e.txt", big.c_str());
  REQUIRE(app.load_file(e));              // focused pane gains e, active e
  app.editor_panel_at(1).scroll_rows(40);
  REQUIRE(app.editor_panel_at(1).first_line() == 40);
  REQUIRE(app.switch_tab(0));             // away to the pane's first tab
  CHECK(app.editor_panel_at(1).first_line() == 0);
  REQUIRE(app.switch_tab(app.tab_count() - 1));
  CHECK(app.editor_panel_at(1).first_line() == 40); // and back again
}

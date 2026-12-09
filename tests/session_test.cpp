// Session persistence (stage 14 F4): the v2 JSON under
// config_dir()/workspaces/<hash of the workspace root>.json. Every case
// drives App's public seams: save_session / restore_session (called
// explicitly — main() is the production caller), service_session_save
// (time-injected throttle) and session_file_path (the location seam).
//
// Per-case isolation: the session file is keyed by the workspace root's
// hash, so each case pins OTTER_ROOT to its own fresh directory inside the
// one config dir the suite pins up front.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

#include "app/app.h"
#include "app/session.h"
#include "app_helper.h"
#include "env_helper.h"
#include "file/file.h"
#include "script/script.h"
#include "ui/editor_view.h"

#include <sol/sol.hpp>

using otter::app::App;
using otter::app::session_file_for_root;
using otter::test::read_file;

namespace {

const bool g_env = [] {
  const bool ok = otter::test::headless_app_env("otter_session_test_data");
  // Session files live under the CONFIG dir (headless_app_env pins only
  // the data dir), so pin it away from the developer's real one. Then opt
  // in: this suite is the one that exercises the session file, and it
  // calls app.restore_session() explicitly per case.
  const std::string config =
      otter::test::fresh_temp_dir("otter_session_test_config");
  otter::test::set_env_var("OTTER_CONFIG_DIR", config.c_str());
  otter::test::unset_env_var("OTTER_NO_SESSION");
  return ok;
}();

// A per-case workspace root: fresh, existing (set_workspace validates it)
// and pinned as OTTER_ROOT before the case constructs its App.
std::string make_root(const char *name) {
  const std::string dir = otter::test::fresh_temp_dir(name);
  std::filesystem::create_directories(dir);
  otter::test::set_env_var("OTTER_ROOT", dir.c_str());
  return dir;
}

// A fixture file inside the case's root, written through the shared
// helper: the session stores absolute paths (the file may live anywhere;
// inside the root keeps each case's debris in one directory).
std::string write_in(const std::string &root, const char *name,
                     const std::string &text) {
  return otter::test::write_file(
      (std::filesystem::path(root) / name).string().c_str(), text.c_str());
}

} // namespace

TEST_CASE("round trip: tabs, cursors, selection and scroll") {
  REQUIRE(g_env);
  const std::string root = make_root("otter_session_roundtrip_root");
  std::string long_text;
  for (int i = 0; i < 200; ++i)
    long_text += "line " + std::to_string(i) + "\n";
  const std::string a = write_in(root, "a.txt", long_text);
  const std::string b = write_in(root, "b.txt", "one\ntwo\nthree\n");
  {
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.load_file(a));
    REQUIRE(app.editor().select_range(0, 3));
    app.editor_panel().scroll_rows(40);
    REQUIRE(app.load_file(b)); // parks a: its scroll + selection survive
    // b's caret onto the third line (byte 8 = "three" line start).
    REQUIRE(app.editor().select_range(8, 8));
    CHECK(app.save_session());
  }
  {
    App app;
    otter::test::hide_files_panel(app);
    app.restore_session();
    CHECK(app.tab_count() == 2);
    CHECK(app.active_tab_index() == 1);
    CHECK(app.session_path() == b);
    // No redundant write right after a restore; the switches below are
    // real activity and mark again, so this runs first.
    CHECK_FALSE(app.service_session_save(2000));
    REQUIRE(app.switch_tab(0));
    CHECK(app.editor().has_selection());
    const auto [first, second] = app.editor().selection_range();
    CHECK(first == 0);
    CHECK(second == 3);
    CHECK(app.editor_panel().first_line() == 40); // the scroll came back
    REQUIRE(app.switch_tab(1));
    CHECK_FALSE(app.editor().has_selection());
    CHECK(app.editor().cursor().line(app.document()) ==
          2); // byte authority re-derived
    // Restore is not user activity: recent.json stays empty.
    CHECK(app.recent_files().size() == 0);
  }
}

TEST_CASE("a fresh launch's untitled tab is not persisted") {
  REQUIRE(g_env);
  make_root("otter_session_fresh_root");
  {
    App app; // the constructor's one clean untitled tab
    otter::test::hide_files_panel(app);
    CHECK(app.save_session());
    const auto data =
        otter::app::parse_session(read_file(app.session_file_path()));
    REQUIRE(data.has_value());
    REQUIRE(data->panes.size() == 1);
    CHECK(data->panes.front().tabs.empty()); // no row resurrects Untitled
  }
  {
    App app;
    otter::test::hide_files_panel(app);
    app.restore_session(); // zero rows: the seed untitled stays
    CHECK(app.tab_count() == 1);
    CHECK(app.session_path().empty());
    CHECK(app.tab_display_name(0) == "Untitled");
  }
}

TEST_CASE("the writer skips clean untitled tabs; dirty ones keep their row") {
  REQUIRE(g_env);
  const std::string root = make_root("otter_session_skip_root");
  const std::string a = write_in(root, "a.txt", "alpha\n");
  {
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.load_file(a)); // replaces the constructor's clean untitled
    otter::test::run_command(app, "tab_new"); // clean untitled at index 1
    REQUIRE(app.tab_count() == 2);
    REQUIRE(app.tab_path(1).empty());
    REQUIRE_FALSE(app.tab_dirty(1));
    CHECK(app.save_session());
    const auto data =
        otter::app::parse_session(read_file(app.session_file_path()));
    REQUIRE(data.has_value());
    REQUIRE(data->panes.size() == 1);
    REQUIRE(data->panes.front().tabs.size() == 1); // only a's row survives
    CHECK(data->panes.front().tabs.front().path == a);
  }
  {
    App app;
    otter::test::hide_files_panel(app);
    app.restore_session();
    CHECK(app.tab_count() == 1);
    CHECK(app.session_path() == a);
  }
}

TEST_CASE("layout weights survive the session round trip") {
  REQUIRE(g_env);
  // Pure unit level first: serialize→parse of a hand-built tree.
  {
    otter::app::Session_data data;
    data.layout = otter::app::Session_layout{
        .kind = otter::app::Session_layout::Kind::split,
        .direction = "row"};
    data.layout.children = {
        otter::app::Session_layout{.kind = otter::app::Session_layout::Kind::leaf,
                                   .panel_id = "files",
                                   .weight = 1.0f},
        otter::app::Session_layout{.kind = otter::app::Session_layout::Kind::split,
                                   .direction = "column",
                                   .weight = 4.0f,
                                   .children = {
                                       otter::app::Session_layout{.kind = otter::app::Session_layout::Kind::leaf, .panel_id = "editor", .weight = 3.0f},
                                       otter::app::Session_layout{.kind = otter::app::Session_layout::Kind::leaf, .panel_id = "terminal", .weight = 1.0f},
                                       otter::app::Session_layout{.kind = otter::app::Session_layout::Kind::leaf, .panel_id = "output", .weight = 1.0f}}}};
    data.panes.push_back({}); // parse needs >=1 pane to accept the file
    auto bytes = otter::app::serialize_session(data);
    CHECK(bytes.find("weight\": 4.0") != std::string::npos); // the write side
    CHECK(bytes.find("weight\": 3.0") != std::string::npos);
    auto parsed = otter::app::parse_session(bytes);
    REQUIRE(parsed.has_value());
    REQUIRE(parsed->layout.children.size() == 2);
    CHECK(parsed->layout.children[1].weight == 4.0f);
    REQUIRE(parsed->layout.children[1].children.size() == 3);
    CHECK(parsed->layout.children[1].children[0].weight == 3.0f);
  }
  const std::string root = make_root("otter_session_weights_root");
  const std::string a = write_in(root, "a.txt", "alpha\n");
  {
    App app; // the default tree: files 1.0 | column 4.0 (editor 3/1/1)
    otter::test::hide_files_panel(app);
    CHECK(app.panel_layout().children()[1].weight() == 4.0f);
    REQUIRE(app.save_session());
    const auto data =
        otter::app::parse_session(read_file(app.session_file_path()));
    REQUIRE(data.has_value());
    REQUIRE(data->layout.children.size() == 2);
    CHECK(data->layout.children[0].panel_id == "files");
    CHECK(data->layout.children[0].weight == 1.0f);
    CHECK(data->layout.children[1].weight == 4.0f);
  }
  {
    // The relaunch restores the file and re-saves it (quit flush): the
    // weights must come back unchanged. The old reader had no float branch,
    // so every restore flattened the tree to all-1.0 and the saved dock
    // ratio (files 1:4) was never restorable — the files dock always came
    // back at 50%.
    App app;
    otter::test::hide_files_panel(app);
    app.restore_session();
    CHECK(app.panel_layout().children()[1].weight() == 4.0f);
    CHECK(app.save_session());
    const auto data =
        otter::app::parse_session(read_file(app.session_file_path()));
    REQUIRE(data.has_value());
    REQUIRE(data->layout.children.size() == 2);
    CHECK(data->layout.children[0].weight == 1.0f);
    CHECK(data->layout.children[1].weight == 4.0f);
  }
}

TEST_CASE("enumerate_workspace_sessions lists v3 files newest-first") {
  REQUIRE(g_env);
  // Enumeration reads the CONFIG dir, which the suite shares: re-pin a
  // fresh config for exactly this case, then restore the suite's pin.
  const char *suite_config = std::getenv("OTTER_CONFIG_DIR");
  const std::string config = otter::test::fresh_temp_dir("otter_enum_config");
  otter::test::set_env_var("OTTER_CONFIG_DIR", config.c_str());

  // No workspaces dir yet: empty result, not an error.
  CHECK(otter::app::enumerate_workspace_sessions().empty());

  const auto make_dir = [](const char *name) {
    const std::string dir = otter::test::fresh_temp_dir(name);
    std::filesystem::create_directories(dir);
    return dir;
  };
  const std::string root_old = make_dir("otter_enum_root_old");
  const std::string root_new = make_dir("otter_enum_root_new");

  const auto write_fixture = [](const std::string &root,
                                std::vector<std::size_t> tabs_per_pane,
                                int age_hours) {
    otter::app::Session_data data;
    data.workspace_root = root;
    for (const std::size_t count : tabs_per_pane) {
      otter::app::Session_pane pane;
      pane.id = "editor";
      pane.tabs.assign(count, otter::app::Session_tab{});
      data.panes.push_back(std::move(pane));
    }
    const std::string file = otter::app::session_file_for_root(root);
    std::filesystem::create_directories(
        std::filesystem::path(file).parent_path());
    {
      std::ofstream out(file, std::ios::binary | std::ios::trunc);
      out << otter::app::serialize_session(data);
    }
    const auto stamp = std::filesystem::file_time_type::clock::now() -
                       std::chrono::hours(age_hours);
    std::filesystem::last_write_time(std::filesystem::path(file), stamp);
  };
  write_fixture(root_old, {2}, 24);   // a day old, 2 tabs
  write_fixture(root_new, {1, 3}, 0); // now, 2 panes -> 4 tabs

  const auto entries = otter::app::enumerate_workspace_sessions();
  REQUIRE(entries.size() == 2);
  CHECK(entries[0].root == root_new);
  CHECK(entries[0].tab_count == 4);
  CHECK(entries[1].root == root_old);
  CHECK(entries[1].tab_count == 2);
  CHECK(entries[0].mtime_ms >= entries[1].mtime_ms);
  CHECK_FALSE(entries[0].path.empty());

  // Corrupt bytes and a non-v3 file are skipped, not fatal.
  const std::string root_bad = make_dir("otter_enum_unit");
  {
    std::ofstream out(otter::app::session_file_for_root(root_bad),
                      std::ios::binary | std::ios::trunc);
    out << "not json {{{";
  }
  {
    std::ofstream out(otter::app::session_file_for_root(root_bad),
                      std::ios::binary | std::ios::trunc);
    out << "{\"version\": 1, \"workspace_root\": \"x\", \"tabs\": []}";
  }
  CHECK(otter::app::enumerate_workspace_sessions().size() == 2);

  otter::test::set_env_var("OTTER_CONFIG_DIR", suite_config);
}

TEST_CASE("session saves are gated while the dashboard is active") {
  REQUIRE(g_env);
  otter::test::unset_env_var("OTTER_NO_DASHBOARD");
  const std::string root = make_root("otter_dash_gate_root");
  const std::string a = write_in(root, "a.txt", "dashboard-gate\n");
  std::string file;
  {
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.load_file(a));
    REQUIRE(app.save_session());
    file = app.session_file_path();
  }
  const std::string before = read_file(file);
  {
    App app;
    app.enter_dashboard(false);
    REQUIRE(app.dashboard_active());
    CHECK_FALSE(app.save_session());
  }
  // The scope exit flushed nothing: the saved rows are untouched.
  CHECK(read_file(file) == before);
  otter::test::set_env_var("OTTER_NO_DASHBOARD", "1");
}

TEST_CASE("the dashboard startup does not auto-restore the session") {
  REQUIRE(g_env);
  otter::test::unset_env_var("OTTER_NO_DASHBOARD");
  const std::string root = make_root("otter_dash_no_restore_root");
  const std::string a = write_in(root, "a.txt", "no-restore\n");
  {
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.load_file(a));
    REQUIRE(app.save_session());
  }
  {
    // The dashboard launch: NO auto-restore; the seed tab stays and the
    // session file keeps its rows for the explicit resume.
    App app;
    app.enter_dashboard(false);
    CHECK(app.dashboard_active());
    CHECK(app.tab_count() == 1);
    CHECK(app.session_path().empty());
  }
  const auto data = otter::app::parse_session(
      read_file(otter::app::session_file_for_root(root)));
  REQUIRE(data.has_value());
  REQUIRE(data->panes.size() == 1);
  CHECK(data->panes.front().tabs.size() == 1);
  CHECK(data->panes.front().tabs.front().path == a);
  otter::test::set_env_var("OTTER_NO_DASHBOARD", "1");
}

TEST_CASE("apply_workspace_session resumes the same workspace in place") {
  REQUIRE(g_env);
  otter::test::unset_env_var("OTTER_NO_DASHBOARD");
  const std::string root = make_root("otter_apply_same_root");
  const std::string a = write_in(root, "a.txt", "alpha\n");
  const std::string b = write_in(root, "b.txt", "beta\n");
  std::string file;
  {
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.load_file(a));
    REQUIRE(app.load_file(b));
    REQUIRE(app.save_session());
    file = app.session_file_path();
  }
  {
    App app;
    otter::test::hide_files_panel(app);
    app.enter_dashboard(false);
    REQUIRE(app.dashboard_active());
    REQUIRE(app.apply_workspace_session(file));
    CHECK_FALSE(app.dashboard_active());
    CHECK(app.tab_count() == 2);
    CHECK(app.session_path() == b);
    REQUIRE(app.panel_layout().children().size() == 2);
    CHECK(app.panel_layout().children()[1].weight() == 4.0f);
  }
  otter::test::set_env_var("OTTER_NO_DASHBOARD", "1");
}

TEST_CASE("apply_workspace_session switches to the target workspace") {
  REQUIRE(g_env);
  otter::test::unset_env_var("OTTER_NO_DASHBOARD");
  const std::string root_a = make_root("otter_apply_cross_a");
  const std::string fa = write_in(root_a, "a.txt", "alpha\n");
  std::string file_a;
  {
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.load_file(fa));
    REQUIRE(app.save_session());
    file_a = app.session_file_path();
  }
  const std::string root_b = make_root("otter_apply_cross_b");
  const std::string fb = write_in(root_b, "b.txt", "beta\n");
  {
    App app;
    otter::test::hide_files_panel(app);
    app.enter_dashboard(false);
    REQUIRE(app.dashboard_active());
    REQUIRE(app.apply_workspace_session(file_a));
    CHECK(app.session_path() == fa);
    CHECK(app.session_file_path() == file_a);
  }
  otter::test::set_env_var("OTTER_NO_DASHBOARD", "1");
}

TEST_CASE("a dirty workspace blocks the resume behind a modal card") {
  REQUIRE(g_env);
  otter::test::unset_env_var("OTTER_NO_DASHBOARD");
  const std::string root = make_root("otter_apply_dirty_root");
  const std::string a = write_in(root, "a.txt", "alpha\n");
  std::string file;
  {
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.load_file(a));
    REQUIRE(app.editor().on_text_input("scratch"));
    REQUIRE(app.save_session());
    file = app.session_file_path();
  }
  {
    App app;
    otter::test::hide_files_panel(app);
    app.enter_dashboard(false);
    REQUIRE(app.dashboard_active());
    // The dirty work happens IN this app: the resume closes every tab, so
    // the card must gate it here, not in some earlier lifetime.
    REQUIRE(app.load_file(a));
    REQUIRE(app.editor().on_text_input("scratch"));
    CHECK_FALSE(app.apply_workspace_session(file));
    CHECK(app.popup_count() == 1);
    app.discard_all_unsaved();
    REQUIRE(app.apply_workspace_session(file));
    CHECK_FALSE(app.dashboard_active());
    CHECK(app.tab_count() == 1);
  }
  otter::test::set_env_var("OTTER_NO_DASHBOARD", "1");
}

TEST_CASE("a resume refuses corrupt files and missing roots") {
  REQUIRE(g_env);
  otter::test::unset_env_var("OTTER_NO_DASHBOARD");
  const std::string root = make_root("otter_apply_refuse_root");
  const std::string a = write_in(root, "a.txt", "alpha\n");
  std::string file;
  {
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.load_file(a));
    REQUIRE(app.save_session());
    file = app.session_file_path();
  }
  {
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out << "not json {{{";
  }
  {
    App app;
    otter::test::hide_files_panel(app);
    app.enter_dashboard(false);
    REQUIRE(app.dashboard_active());
    CHECK_FALSE(app.apply_workspace_session(file));
    CHECK(app.dashboard_active());
    CHECK(app.tab_count() == 1);
    CHECK(app.tab_count() == 1);
  }
  {
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out << "{\"version\": 3, \"workspace_root\": \"/otter-missing-xyz\", "
        << "\"focused_pane\": \"editor\", "
        << "\"layout\": {\"type\": \"leaf\", \"panel\": \"editor\"}, "
        << "\"panes\": [{\"id\": \"editor\", \"active_tab\": 0, \"tabs\": []}]}";
  }
  {
    App app;
    otter::test::hide_files_panel(app);
    app.enter_dashboard(false);
    CHECK_FALSE(app.apply_workspace_session(file));
    CHECK(app.dashboard_active());
  }
  otter::test::set_env_var("OTTER_NO_DASHBOARD", "1");
}

TEST_CASE("an invalid layout tree falls back to the default layout") {
  REQUIRE(g_env);
  const std::string root = make_root("otter_session_badtree_root");
  const std::string a = write_in(root, "a.txt", "alpha\n");
  std::string file;
  {
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.load_file(a));
    REQUIRE(app.save_session());
    file = app.session_file_path();
  }
  // Rename the files leaf to an unknown panel: the validator fails and
  // apply must reset to the DEFAULT tree. On the dashboard the current
  // tree is the dashboard leaf — keeping the current tree (the old
  // behavior) would strand it there forever.
  {
    std::string bytes = read_file(file);
    const std::size_t at = bytes.find("\"files\"");
    REQUIRE(at != std::string::npos);
    bytes.replace(at, 7, "\"ghost\"");
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out << bytes;
  }
  App app;
  otter::test::hide_files_panel(app);
  app.restore_session();
  CHECK(app.tab_count() == 1);
  CHECK(app.session_path() == a);
  // The default tree came back: files | column, weights intact.
  REQUIRE(app.panel_layout().children().size() == 2);
  CHECK(app.panel_layout().children()[0].panel_id() == "files");
  CHECK(app.panel_layout().children()[1].weight() == 4.0f);
}

TEST_CASE("the emitted active-tab index survives untitled tabs left of the "
          "active one") {
  REQUIRE(g_env);
  const std::string root = make_root("otter_session_emitted_root");
  const std::string a = write_in(root, "a.txt", "alpha\n");
  const std::string b = write_in(root, "b.txt", "beta\n");
  const std::string c = write_in(root, "c.txt", "gamma\n");
  {
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.load_file(a));
    // A DIRTY untitled tab at index 1: a clean one would be replaced by
    // the next open instead of holding its slot in the tab list.
    otter::test::run_command(app, "tab_new");
    REQUIRE(app.editor().on_text_input("scratch"));
    REQUIRE(app.load_file(b));
    REQUIRE(app.load_file(c));
    REQUIRE(app.switch_tab(2)); // b active, untitled sits left of it
    CHECK(app.save_session());
  }
  {
    App app;
    otter::test::hide_files_panel(app);
    app.restore_session();
    // Raw index 2 would activate c; the emitted index (1) reactivates b.
    // v3 preserves the DIRTY untitled row: a, untitled, b, c.
    CHECK(app.tab_count() == 4);
    CHECK(app.session_path() == b);
  }
}

TEST_CASE("a missing file is skipped; the active tab clamps") {
  REQUIRE(g_env);
  const std::string root = make_root("otter_session_missing_root");
  const std::string a = write_in(root, "a.txt", "alpha\n");
  const std::string b = write_in(root, "b.txt", "beta\n");
  {
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.load_file(a));
    REQUIRE(app.load_file(b));
    CHECK(app.save_session());
  }
  REQUIRE(std::filesystem::remove(b));
  {
    App app;
    otter::test::hide_files_panel(app);
    app.restore_session();
    CHECK(app.tab_count() == 1);
    CHECK(app.active_tab_index() == 0);
    CHECK(app.session_path() == a);
  }
}

TEST_CASE("a caret beyond a truncated file clamps to byte_length") {
  REQUIRE(g_env);
  const std::string root = make_root("otter_session_clamp_root");
  const std::string a = write_in(root, "a.txt", "hello\n"); // 6 bytes
  {
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.load_file(a));
    REQUIRE(app.editor().select_range(6, 6));
    CHECK(app.save_session());
  }
  { // the file shrank since the save
    std::ofstream out(a, std::ios::binary | std::ios::trunc);
    out << "he";
  }
  {
    App app;
    otter::test::hide_files_panel(app);
    app.restore_session();
    CHECK(app.tab_count() == 1);
    CHECK(app.document().byte_length() == 2);
    CHECK(app.editor().selection_range().first == 2);
    CHECK(app.editor().cursor().line(app.document()) == 0);
  }
}

TEST_CASE("a corrupt session file starts fresh, without throwing") {
  REQUIRE(g_env);
  const std::string root = make_root("otter_session_corrupt_root");
  const std::string a = write_in(root, "a.txt", "alpha\n");
  std::string file;
  {
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.load_file(a));
    REQUIRE(app.save_session());
    file = app.session_file_path();
  }
  {
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out << "this is not json {{{";
  }
  App app;
  otter::test::hide_files_panel(app);
  app.restore_session();
  CHECK(app.tab_count() == 1);
  CHECK(app.session_path().empty());
  CHECK(app.document().byte_length() == 0);
}

TEST_CASE("a truncated session file starts fresh, without throwing") {
  REQUIRE(g_env);
  const std::string root = make_root("otter_session_truncated_root");
  const std::string a = write_in(root, "a.txt", "alpha\n");
  std::string file;
  {
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.load_file(a));
    REQUIRE(app.save_session());
    file = app.session_file_path();
  }
  const std::string bytes = read_file(file);
  REQUIRE(bytes.size() > 4);
  {
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out << bytes.substr(0, bytes.size() / 2);
  }
  App app;
  otter::test::hide_files_panel(app);
  app.restore_session();
  CHECK(app.tab_count() == 1);
  CHECK(app.session_path().empty());
}

TEST_CASE("a session file of another version starts fresh") {
  REQUIRE(g_env);
  const std::string root = make_root("otter_session_version_root");
  const std::string a = write_in(root, "a.txt", "alpha\n");
  std::string file;
  {
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.load_file(a));
    REQUIRE(app.save_session());
    file = app.session_file_path();
  }
  // Rewind the version: no v1 writer ever shipped, so a v1 file can only
  // be hand-made or a future-writer bug — parse refuses it whole.
  std::string bytes = read_file(file);
  const std::string gate = "\"version\": 3";
  const std::size_t at = bytes.find(gate);
  REQUIRE(at != std::string::npos);
  bytes.replace(at, gate.size(), "\"version\": 1");
  {
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out << bytes;
  }
  App app;
  otter::test::hide_files_panel(app);
  app.restore_session();
  CHECK(app.tab_count() == 1);
  CHECK(app.session_path().empty());
}

TEST_CASE("the 1 s throttle: mark now, write only after the window") {
  REQUIRE(g_env);
  const std::string root = make_root("otter_session_throttle_root");
  const std::string a = write_in(root, "a.txt", "alpha\n");
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(a)); // marks the session dirty
  const std::string file = app.session_file_path();
  CHECK_FALSE(app.service_session_save(0));
  std::error_code ec;
  CHECK_FALSE(std::filesystem::exists(file, ec));
  CHECK(app.service_session_save(1001));
  CHECK(std::filesystem::exists(file, ec));
}

TEST_CASE("a close writes the session immediately, no service tick") {
  REQUIRE(g_env);
  const std::string root = make_root("otter_session_close_root");
  const std::string a = write_in(root, "a.txt", "alpha\n");
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(a));
  const std::string file = app.session_file_path();
  std::error_code ec;
  CHECK_FALSE(std::filesystem::exists(file, ec));
  REQUIRE(app.close_tab(0)); // clean close: teardown runs
  CHECK(std::filesystem::exists(file, ec));
}

TEST_CASE("the same root maps to one file; a different root to another") {
  REQUIRE(g_env);
  make_root("otter_session_hash_first");
  const std::string path_of_first = [&] {
    App app;
    return app.session_file_path();
  }();
  CHECK_FALSE(path_of_first.empty());
  const std::string same_again = [&] {
    App app; // the same OTTER_ROOT: the same workspace, the same hash
    return app.session_file_path();
  }();
  CHECK(same_again == path_of_first);
  make_root("otter_session_hash_second");
  const std::string path_of_second = [&] {
    App app; // a different root must key a different file
    return app.session_file_path();
  }();
  CHECK(path_of_second != path_of_first);
}

TEST_CASE("no temp file survives a save (atomicity)") {
  REQUIRE(g_env);
  const std::string root = make_root("otter_session_atomic_root");
  const std::string a = write_in(root, "a.txt", "alpha\n");
  std::filesystem::path workspaces;
  {
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.load_file(a));
    REQUIRE(app.save_session());
    workspaces = std::filesystem::path(app.session_file_path()).parent_path();
  }
  bool temp_seen = false;
  std::error_code ec;
  for (const auto &entry :
       std::filesystem::directory_iterator(workspaces, ec)) {
    if (entry.path().filename().string().find(otter::file::kTemp_infix) !=
        std::string::npos)
      temp_seen = true;
  }
  CHECK_FALSE(temp_seen);
}

TEST_CASE("an explicit open of a restored path switches, never duplicates") {
  REQUIRE(g_env);
  const std::string root = make_root("otter_session_dedupe_root");
  const std::string a = write_in(root, "a.txt", "alpha\n");
  const std::string b = write_in(root, "b.txt", "beta\n");
  {
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.load_file(a));
    REQUIRE(app.load_file(b));
    CHECK(app.save_session());
  }
  {
    App app;
    otter::test::hide_files_panel(app);
    app.restore_session();
    REQUIRE(app.tab_count() == 2);
    REQUIRE(app.load_file(a)); // argv semantics: already restored -> switch
    CHECK(app.active_tab_index() == 0);
    CHECK(app.tab_count() == 2);
    CHECK(app.session_path() == a);
  }
}

TEST_CASE("the save_session command writes the file like the seam") {
  REQUIRE(g_env);
  const std::string root = make_root("otter_session_command_root");
  const std::string a = write_in(root, "a.txt", "alpha\n");
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.load_file(a));
  const std::string file = app.session_file_path();
  std::error_code ec;
  CHECK_FALSE(std::filesystem::exists(file, ec));
  otter::test::run_command(app, "save_session");
  CHECK(std::filesystem::exists(file, ec));
}

TEST_CASE("an empty-path row restores as a fresh untitled tab") {
  REQUIRE(g_env);
  const std::string root = make_root("otter_session_untitled_row_root");
  const std::string a = write_in(root, "a.txt", "alpha\n");
  std::string file;
  {
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.load_file(a));
    REQUIRE(app.save_session());
    file = app.session_file_path();
  }
  // Hand-write a session (the writer never emits these rows) whose FIRST
  // row is untitled and whose active row IS that untitled row: the
  // untitled tab must exist after restore and the active index must count
  // it. The path goes through a JSON-escape pass — a raw Windows path's
  // "\t" would otherwise parse as a tab and the row would restore as
  // missing.
  {
    std::string escaped;
    for (const char c : a) {
      if (c == '\\' || c == '"')
        escaped += '\\';
      escaped += c;
    }
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out << "{\n"
        << "  \"last_active_tab\": 0,\n"
        << "  \"focused_pane\": \"editor\",\n"
        << "  \"layout\": {\"type\": \"leaf\", \"panel\": \"editor\"},\n"
        << "  \"panes\": [\n"
        << "    {\"id\": \"editor\", \"active_tab\": 0, \"tabs\": [\n"
        << "      {\"path\": \"\"},\n"
        << "      {\"path\": \"" << escaped << "\"}\n"
        << "    ]}\n"
        << "  ],\n"
        << "  \"version\": 3\n"
        << "}\n";
  }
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
  app.restore_session();
  // The fresh-start tab plays the untitled slot; a.txt lands after it.
  CHECK(app.tab_count() == 2);
  CHECK(app.active_tab_index() == 0);
  CHECK(app.session_path().empty());
  // The restore's untitled row is a replay, not a user open.
  CHECK(view["OPENED"].get<std::string>().empty());
}

TEST_CASE("OTTER_WORKSPACE names the startup workspace ahead of OTTER_ROOT") {
  REQUIRE(g_env);
  const std::string ws = otter::test::fresh_temp_dir("otter_session_ws_env");
  std::filesystem::create_directories(ws);
  const std::string other =
      otter::test::fresh_temp_dir("otter_session_ws_other");
  std::filesystem::create_directories(other);
  otter::test::set_env_var("OTTER_WORKSPACE", ws.c_str());
  otter::test::set_env_var("OTTER_ROOT", other.c_str());
  {
    App app;
    CHECK(app.session_file_path() == session_file_for_root(ws));
    CHECK(app.session_file_path() != session_file_for_root(other));
  }
  otter::test::unset_env_var("OTTER_WORKSPACE");
}

// -- F5: the session hooks ---------------------------------------------------

TEST_CASE("session hooks: saved on the explicit save, restored once with "
          "the count") {
  REQUIRE(g_env);
  const std::string root = make_root("otter_session_hooks_root");
  const std::string a = write_in(root, "a.txt", "alpha\n");
  const std::string b = write_in(root, "b.txt", "beta\n");
  {
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.script() != nullptr);
    sol::state_view view(app.script()->lua_state()->raw());
    view.safe_script(R"lua(
      SAVED = 0
      SAVED_PATH = ""
      otter.event.on("on_session_saved", function(p)
        SAVED = SAVED + 1
        SAVED_PATH = p
      end)
    )lua");
    REQUIRE(app.load_file(a));
    REQUIRE(app.load_file(b));
    REQUIRE(app.save_session());
    CHECK(view["SAVED"].get<int>() == 1);
    CHECK(view["SAVED_PATH"].get<std::string>() == app.session_file_path());
  }
  {
    // The restore fires the restored hook ONCE, after the final active
    // tab is in place, with the tab count a handler will see — and the
    // per-tab opened hook stays silent through the restore's open pass.
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.script() != nullptr);
    sol::state_view view(app.script()->lua_state()->raw());
    view.safe_script(R"lua(
      RESTORED = 0
      RESTORED_COUNT = -1
      OPENED = ""
      otter.event.on("on_session_restored", function(n)
        RESTORED = RESTORED + 1
        RESTORED_COUNT = n
      end)
      otter.event.on("on_tab_opened", function(p)
        OPENED = OPENED .. "|" .. (p or "?")
      end)
    )lua");
    // The restored count now comes back from the seam itself (two rows
    // produced tabs).
    CHECK(app.restore_session() == 2);
    CHECK(view["RESTORED"].get<int>() == 1);
    CHECK(view["RESTORED_COUNT"].get<int>() == 2);
    CHECK(view["OPENED"].get<std::string>().empty()); // restore suppresses
    CHECK(app.tab_count() == 2);
    CHECK(app.active_tab_index() == 1); // last_active_tab remap
    CHECK(app.session_path() == b);
  }
}

TEST_CASE("a corrupt session file restores nothing and fires no hook") {
  REQUIRE(g_env);
  const std::string root = make_root("otter_session_hooks_corrupt_root");
  const std::string a = write_in(root, "a.txt", "alpha\n");
  const std::string session_file = [&] {
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.load_file(a));
    REQUIRE(app.save_session());
    return app.session_file_path();
  }();
  {
    // Corrupt the file directly at its exact path.
    std::ofstream out(session_file, std::ios::binary | std::ios::trunc);
    REQUIRE(out);
    out << "{ not json";
  }
  {
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.script() != nullptr);
    sol::state_view view(app.script()->lua_state()->raw());
    view.safe_script(R"lua(
      RESTORED = 0
      otter.event.on("on_session_restored", function() RESTORED = RESTORED + 1 end)
    )lua");
    CHECK(app.restore_session() == 0);
    CHECK(view["RESTORED"].get<int>() == 0);
    CHECK(app.tab_count() == 1);
    CHECK(app.session_path().empty());
  }
}

TEST_CASE("a close fires closed first, then saved") {
  REQUIRE(g_env);
  const std::string root = make_root("otter_session_hooks_order_root");
  const std::string a = write_in(root, "a.txt", "alpha\n");
  App app;
  otter::test::hide_files_panel(app);
  REQUIRE(app.script() != nullptr);
  sol::state_view view(app.script()->lua_state()->raw());
  view.safe_script(R"lua(
    ORDER = ""
    otter.event.on("on_session_saved", function() ORDER = ORDER .. "saved;" end)
    otter.event.on("on_tab_closed", function() ORDER = ORDER .. "closed;" end)
  )lua");
  REQUIRE(app.load_file(a));
  REQUIRE(app.close_tab(0));
  // teardown_tab: the closed hook fires BEFORE the tab's resources die
  // (the handler still sees the tab listed), while save_session (and its
  // saved hook) lands after the tab is gone — the observed order is
  // closed -> saved, per the hook contract.
  CHECK(view["ORDER"].get<std::string>() == "closed;saved;");
}

// -- F5: otter.session from Lua (item 21's success-path round trip) --------

TEST_CASE("otter.session round-trips from Lua") {
  REQUIRE(g_env);
  const std::string root = make_root("otter_session_lua_roundtrip");
  const std::string a = write_in(root, "a.txt", "alpha\n");

  // Save from Lua and prove the file landed under the expected path.
  // One pair of evaluators above both scopes — the lambdas would otherwise
  // repeat byte-identically per sol::state_view.
  const auto lua_bool = [](sol::state_view &view, const std::string &code) {
    const sol::protected_function_result r =
        view.safe_script(code, sol::script_pass_on_error);
    REQUIRE_MESSAGE(r.valid(), code);
    return r.get<bool>();
  };
  const auto lua_string = [](sol::state_view &view, const std::string &code) {
    const sol::protected_function_result r =
        view.safe_script(code, sol::script_pass_on_error);
    REQUIRE_MESSAGE(r.valid(), code);
    return r.get<std::string>();
  };
  {
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.script() != nullptr);
    sol::state_view view(app.script()->lua_state()->raw());
    REQUIRE(app.load_file(a));
    CHECK(lua_bool(view, "return otter.session.save()"));
    const std::string file = app.session_file_path();
    CHECK(!file.empty());
    CHECK(std::filesystem::exists(file));
    CHECK(lua_string(view, "return otter.session.path()") == file);
  }
  // A fresh app restores from Lua (true — one row produced a tab), then
  // clears the file and finds nothing left to restore (false).
  {
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.script() != nullptr);
    sol::state_view view(app.script()->lua_state()->raw());
    CHECK(lua_bool(view, "return otter.session.restore()"));
    CHECK(app.tab_count() == 1);
    CHECK(app.session_path() == a);
    CHECK(lua_bool(view, "return otter.session.clear()"));
    CHECK_FALSE(std::filesystem::exists(app.session_file_path()));
    CHECK_FALSE(lua_bool(view, "return otter.session.restore()"));
  }
}

TEST_CASE("v3 restores panes, per-pane tabs and a shared buffer") {
  REQUIRE(g_env);
  const std::string root = make_root("otter_session_panes_root");
  const std::string a = write_in(root, "a.txt", "alpha\n");
  const std::string b = write_in(root, "b.txt", "beta\n");
  {
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.load_file(a));
    otter::test::run_command(app, "window_split_right");
    REQUIRE(app.load_file(b));                    // right pane: [a, b]
    otter::test::run_command(app, "window_next"); // left pane
    REQUIRE(app.load_file(b));                    // second view of b: [a, b]
    CHECK(app.editor_pane_count() == 2);
    CHECK(app.tab_count() == 2);
    CHECK(app.save_session());
  }
  {
    App app;
    otter::test::hide_files_panel(app);
    CHECK(app.restore_session() >= 2);
    CHECK(app.editor_pane_count() == 2);
    // Focus was saved on the left pane (active b).
    CHECK(app.tab_count() == 2);
    CHECK(app.session_path() == b);
    const auto *shared = &app.document();
    otter::test::run_command(app, "window_next"); // right pane
    CHECK(app.tab_count() == 2);
    CHECK(app.session_path() == b);
    // The same Buffer path in both panes restores as one shared Document.
    CHECK(&app.document() == shared);
  }
}

TEST_CASE("an invalid v3 layout degrades to a single-pane restore") {
  REQUIRE(g_env);
  const std::string root = make_root("otter_session_degrade_root");
  const std::string a = write_in(root, "a.txt", "alpha\n");
  std::string bbody;
  for (int i = 0; i < 30; ++i)
    bbody += "beta " + std::to_string(i) + "\n";
  const std::string b = write_in(root, "b.txt", bbody.c_str());
  const std::string session_file = [&] {
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.load_file(a));
    otter::test::run_command(app, "window_split_right");
    REQUIRE(app.load_file(b));
    app.editor_panel_at(1).scroll_rows(3); // saved scroll for the b row
    REQUIRE(app.save_session());
    return app.session_file_path();
  }();
  {
    // Rewrite the layout tree to name a pane the file never lists: the
    // restore must not leave invisible leftover panes.
    std::ifstream in(session_file);
    REQUIRE(in);
    std::string body((std::istreambuf_iterator<char>(in)),
                     std::istreambuf_iterator<char>());
    // The first "editor-2" after the "layout" key is the layout's leaf;
    // renaming it breaks the tree, while focused_pane stays intact.
    const auto layout_at = body.find("\"layout\"");
    REQUIRE(layout_at != std::string::npos);
    const std::string needle = "\"editor-2\"";
    const auto at = body.find(needle, layout_at);
    REQUIRE(at != std::string::npos);
    body.replace(at, needle.size(), "\"editor-9\"");
    std::ofstream out(session_file, std::ios::binary | std::ios::trunc);
    REQUIRE(out);
    out << body;
  }
  {
    App app;
    otter::test::hide_files_panel(app);
    // Every tab row still restores, into the primary pane.
    CHECK(app.restore_session() >= 2);
    CHECK(app.editor_pane_count() == 1);
    CHECK(app.tab_count() >= 2);
    CHECK(app.session_path() == b);
    // The degraded rows keep their saved view state (D5): b lands in the
    // primary pane at its saved scroll, not at byte 0.
    CHECK(app.editor_panel_at(0).first_line() == 3);
  }
}

TEST_CASE("a deeply nested session layout degrades instead of overflowing") {
  REQUIRE(g_env);
  const std::string root = make_root("otter_session_deep_root");
  const std::string a = write_in(root, "a.txt", "alpha\n");
  const std::string session_file = [&] {
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.load_file(a));
    REQUIRE(app.save_session());
    return app.session_file_path();
  }();
  {
    // Rewrite the layout tree into a 100-deep split chain: parse_layout
    // must cap its recursion instead of overflowing the stack, and the
    // restore must degrade to the single-pane layout.
    std::ifstream in(session_file);
    REQUIRE(in);
    std::string body((std::istreambuf_iterator<char>(in)),
                     std::istreambuf_iterator<char>());
    const auto layout_at = body.find("\"layout\"");
    REQUIRE(layout_at != std::string::npos);
    const std::string open_item =
        "{\"type\":\"split\",\"dir\":\"row\",\"weight\":0.5,\"children\":[";
    const std::string close_item =
        ",{\"type\":\"leaf\",\"panel\":\"editor\",\"weight\":0.5}]}";
    std::string chain;
    std::string closers;
    for (int i = 0; i < 100; ++i) {
      chain += open_item;
      closers = close_item + closers;
    }
    body = body.substr(0, layout_at + 9) + chain + body.substr(layout_at + 9);
    const auto panes_at = body.find("\"panes\"", layout_at);
    REQUIRE(panes_at != std::string::npos);
    const auto comma_at = body.rfind(',', panes_at);
    REQUIRE(comma_at != std::string::npos);
    body.insert(comma_at, closers);
    std::ofstream out(session_file, std::ios::binary | std::ios::trunc);
    REQUIRE(out);
    out << body;
  }
  {
    App app;
    otter::test::hide_files_panel(app);
    CHECK(app.restore_session() >= 1);
    CHECK(app.editor_pane_count() == 1);
  }
}

TEST_CASE("a skipped read-only tab keeps the saved active row aligned") {
  REQUIRE(g_env);
  const std::string root = make_root("otter_session_generated_active_root");
  const std::string a = write_in(root, "a.txt", "a\n");
  const std::string b = write_in(root, "b.txt", "b\n");
  {
    App app;
    otter::test::hide_files_panel(app);
    REQUIRE(app.open_buffer_text("a/generated (HEAD)", "x\n", true));
    REQUIRE(app.load_file(a)); // appends: the generated tab is not a
                               // placeholder to consume
    REQUIRE(app.load_file(b));
    REQUIRE(app.switch_tab(2)); // a.txt active, with b.txt after it
    CHECK(app.tab_path(2) == a);
    CHECK(app.save_session());

    const auto data =
        otter::app::parse_session(read_file(app.session_file_path()));
    REQUIRE(data.has_value());
    REQUIRE(data->panes.size() == 1);
    const auto &pane = data->panes.front();
    REQUIRE(pane.tabs.size() == 2); // the generated row and the seed are gone
    CHECK(pane.tabs[0].path == a);
    CHECK(pane.tabs[1].path == b);
    // The live index was 2 (a.txt); in the filtered rows that is row 0.
    CHECK(pane.active_tab == 0);
  }
  {
    App app;
    otter::test::hide_files_panel(app);
    app.restore_session();
    CHECK(app.tab_count() == 2);
    CHECK(app.active_tab_index() == 0);
    CHECK(app.session_path() == a);
  }
}

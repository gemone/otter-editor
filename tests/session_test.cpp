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

#include <filesystem>
#include <fstream>
#include <string>

#include "app/app.h"
#include "app/session.h"
#include "app_helper.h"
#include "env_helper.h"
#include "file/file.h"
#include "ui/editor_view.h"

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
    CHECK(app.editor().cursor().line() == 2); // byte authority re-derived
    // Restore is not user activity: recent.json stays empty.
    CHECK(app.recent_files().size() == 0);
  }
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
    CHECK(app.tab_count() == 3);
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
    CHECK(app.editor().cursor().line() == 0);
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
  const std::string gate = "\"version\": 2";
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
        << "  \"tabs\": [\n"
        << "    {\"path\": \"\"},\n"
        << "    {\"path\": \"" << escaped << "\"}\n"
        << "  ],\n"
        << "  \"version\": 2\n"
        << "}\n";
  }
  App app;
  otter::test::hide_files_panel(app);
  app.restore_session();
  // The fresh-start tab plays the untitled slot; a.txt lands after it.
  CHECK(app.tab_count() == 2);
  CHECK(app.active_tab_index() == 0);
  CHECK(app.session_path().empty());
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

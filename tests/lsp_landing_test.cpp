// Per-tab LSP landing: the judge/latch/promote unit. Every case injects a
// parsed response through App::land_lsp_response (no server, no window):
// the active tab lands through the shared body immediately, a background
// tab latches a Tab::Lsp_latch that switch-in promotes, and a moved
// revision, a moved caret (completion) or a dead tab id drops the response.
//
// Every case drives App's public seams directly (land_lsp_response,
// switch_tab, find_tab_by_path, tab_document_mutable); the loop (app.run)
// never runs.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <string>

#include "app/app.h"
#include "app_helper.h"
#include "document_helpers.h"
#include "env_helper.h"

using otter::app::App;
using otter::app::Tab;
using otter::test::write_file;

namespace {

const bool g_env = otter::test::headless_app_env("otter_lsp_landing_test_data");

using Kind = Tab::Lsp_latch::Kind;

// A hover response carrying `text`, requested at the caret-adjacent
// keyboard anchor unless overridden.
Tab::Lsp_latch hover_latch(const char *text, float x = -1.0f, float y = -1.0f) {
  Tab::Lsp_latch latch;
  latch.kind = Kind::hover;
  latch.text = text;
  latch.x = x;
  latch.y = y;
  return latch;
}

// A completion response: two items to insert, anchored at `anchor`, judged
// against `caret`.
Tab::Lsp_latch completion_latch(std::size_t anchor, std::size_t caret) {
  Tab::Lsp_latch latch;
  latch.kind = Kind::completion;
  latch.items = {{"one", {}, {}, "one", 0, 1}, {"two", {}, {}, "two", 0, 1}};
  latch.anchor = anchor;
  latch.caret = caret;
  return latch;
}

} // namespace

TEST_CASE("an active tab lands the response immediately") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("otter_lsp_landing_active.txt", "hello\n");
  REQUIRE(app.load_file(a));
  Tab *const t = app.find_tab_by_path(a);
  REQUIRE(t != nullptr);
  const App::Lsp_stamp stamp = app.lsp_stamp();
  REQUIRE(app.lsp_stamp_tab(stamp) == t);

  // Hover: the panel opens with the parsed text at the parked anchor.
  app.land_lsp_response(hover_latch("int main"), stamp);
  CHECK(app.hover_popup_open());
  CHECK(app.hover_popup_text() == "int main");

  // Completion: the panel carries the items at the request-time caret.
  const std::size_t caret = t->editor.cursor().byte_offset(t->doc);
  app.land_lsp_response(completion_latch(0, caret), stamp);
  CHECK(app.completion_popup_open());
  CHECK(app.completion_popup_size() == 2);

  // Definition, the same-file shape (request URI == target URI): the
  // landing converts the LSP positions against the CURRENT document and
  // selects the range instead of navigating.
  Tab::Lsp_latch definition;
  definition.kind = Kind::definition;
  definition.request_uri = "file:///x";
  definition.target_uri = "file:///x";
  definition.target_start = {0, 2};
  definition.target_end = {0, 4};
  app.land_lsp_response(definition, stamp);
  // select_range puts the caret at the range's active end.
  CHECK(t->editor.cursor().byte_offset(t->doc) == 4);
}

TEST_CASE("a background tab latches and switch-in promotes exactly once") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("otter_lsp_landing_bg.txt", "hello\n");
  const std::string b = write_file("otter_lsp_landing_bg_b.txt", "world\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.load_file(b)); // b active, a in the background
  Tab *const ta = app.find_tab_by_path(a);
  REQUIRE(ta != nullptr);
  const App::Lsp_stamp stamp{ta->id, ta->doc.revision()};

  // The response for the background tab parks in its latch; no App-level
  // panel may appear for another buffer's data.
  app.land_lsp_response(hover_latch("background hover"), stamp);
  CHECK_FALSE(app.hover_popup_open());
  REQUIRE(ta->lsp_latch.has_value());
  CHECK(ta->lsp_latch->kind == Kind::hover);

  // Switch-in promotes: the panel appears (activate_tab runs the promotion
  // after the surfaces rebind and the external-change resolve), the latch
  // is consumed.
  REQUIRE(app.switch_tab(0));
  CHECK(app.hover_popup_open());
  CHECK(app.hover_popup_text() == "background hover");
  CHECK_FALSE(ta->lsp_latch.has_value());

  // Exactly once: switching away drops the panel, and the re-switch finds
  // no latch to promote — the panel stays closed.
  REQUIRE(app.switch_tab(1));
  CHECK_FALSE(app.hover_popup_open());
  REQUIRE(app.switch_tab(0));
  CHECK_FALSE(app.hover_popup_open());
}

TEST_CASE("a response for edited bytes drops") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("otter_lsp_landing_stale.txt", "one\n");
  const std::string b = write_file("otter_lsp_landing_stale_b.txt", "two\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.load_file(b)); // b active, a in the background
  Tab *const ta = app.find_tab_by_path(a);
  REQUIRE(ta != nullptr);
  const std::uint64_t r0 = ta->doc.revision();

  // A background edit bumped the revision before the response lands: the
  // judge drops it at land time — nothing latches.
  app.tab_document_mutable(0).insert(0, "x");
  app.land_lsp_response(hover_latch("stale"), {ta->id, r0});
  CHECK_FALSE(app.hover_popup_open());
  CHECK_FALSE(ta->lsp_latch.has_value());

  // The active tab's staleness rule is the same judge: a response stamped
  // before an edit does not land after it.
  const App::Lsp_stamp before = app.lsp_stamp();
  app.document().insert(0, "y");
  app.land_lsp_response(hover_latch("stale active"), before);
  CHECK_FALSE(app.hover_popup_open());
}

TEST_CASE("a whole-buffer replace drops the latch at switch-in") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("otter_lsp_landing_settext.txt", "one\n");
  const std::string b = write_file("otter_lsp_landing_settext_b.txt", "two\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.load_file(b)); // b active, a in the background
  Tab *const ta = app.find_tab_by_path(a);
  REQUIRE(ta != nullptr);
  const App::Lsp_stamp stamp{ta->id, ta->doc.revision()};
  app.land_lsp_response(hover_latch("pre-reload"), stamp);
  REQUIRE(ta->lsp_latch.has_value());

  // The watcher-reload adopt shape: the buffer is replaced wholesale
  // (set_text), bumping the revision between latch and switch-in. The
  // promotion judges by the CURRENT revision and drops.
  app.tab_document_mutable(0).set_text("replaced\n");
  REQUIRE(app.switch_tab(0));
  CHECK_FALSE(app.hover_popup_open());
  CHECK_FALSE(ta->lsp_latch.has_value());
}

TEST_CASE("a response for an unknown tab id drops") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("otter_lsp_landing_ghost.txt", "one\n");
  REQUIRE(app.load_file(a));
  Tab *const t = app.find_tab_by_path(a);
  REQUIRE(t != nullptr);
  const App::Lsp_stamp stamp = app.lsp_stamp();
  const App::Lsp_stamp ghost{999, stamp.revision}; // a tab id that never was
  app.land_lsp_response(hover_latch("ghost"), ghost);
  CHECK_FALSE(app.hover_popup_open());
  CHECK(app.find_tab_by_id(999) == nullptr);
  CHECK_FALSE(t->lsp_latch.has_value());
}

TEST_CASE("completion drops when the caret moved") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("otter_lsp_landing_caret.txt", "hello\n");
  const std::string b = write_file("otter_lsp_landing_caret_b.txt", "world\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.load_file(b)); // b active, a in the background
  Tab *const t = app.find_tab_by_path(a);
  REQUIRE(t != nullptr);

  // Active: the judge drops a mismatched caret even with a fresh stamp.
  const std::size_t caret = t->editor.cursor().byte_offset(t->doc);
  app.land_lsp_response(completion_latch(0, caret + 1), app.lsp_stamp());
  CHECK_FALSE(app.completion_popup_open());

  // Background: the latch stores the request-time caret; a caret that
  // moved while the tab sat in the background drops at switch-in.
  const std::size_t caret_a = t->editor.cursor().byte_offset(t->doc);
  const App::Lsp_stamp stamp{t->id, t->doc.revision()};
  app.land_lsp_response(completion_latch(0, caret_a), stamp);
  REQUIRE(t->lsp_latch.has_value());
  static_cast<void>(
      t->editor.select_range(caret_a + 1, caret_a + 1)); // move the caret
  REQUIRE(app.switch_tab(0));
  CHECK_FALSE(app.completion_popup_open());
  CHECK_FALSE(t->lsp_latch.has_value());
}

TEST_CASE("a late response for a closed tab's id drops") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("otter_lsp_landing_close.txt", "hello\n");
  const std::string b = write_file("otter_lsp_landing_close_b.txt", "world\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.load_file(b)); // b active, a in the background
  Tab *const ta = app.find_tab_by_path(a);
  REQUIRE(ta != nullptr);
  const App::Lsp_stamp stamp{ta->id, ta->doc.revision()};

  // A hover latches for the background tab; then the tab itself closes:
  // the latch dies with the Tab object and the id never resolves again.
  app.land_lsp_response(hover_latch("doomed"), stamp);
  REQUIRE(ta->lsp_latch.has_value());

  REQUIRE(app.close_tab(0));
  CHECK(app.find_tab_by_id(stamp.tab_id) == nullptr);
  CHECK(app.tab_count() == 1);
  CHECK_FALSE(app.hover_popup_open());
  // The late response for the dead id drops instead of landing anywhere.
  app.land_lsp_response(hover_latch("late"), stamp);
  CHECK_FALSE(app.hover_popup_open());
}

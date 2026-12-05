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
#include "key_helpers.h"
#include "platform/uri.h"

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
  const otter::app::detail::Lsp_stamp stamp = app.lsp_stamp();
  REQUIRE(app.lsp_stamp_tab(stamp) == t);

  // Hover: the panel opens with the parsed text at the parked anchor.
  app.land_lsp_response(hover_latch("int main"), stamp);
  CHECK(app.hover_popup_open());
  CHECK(app.hover_popup_text() == "int main");

  // Completion: the panel carries the items at the request-time caret.
  const std::size_t caret = t->editor.cursor().byte();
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
  CHECK(t->editor.cursor().byte() == 4);
}

TEST_CASE("format, code-action and signature latches land on the active tab") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a =
      write_file("otter_lsp_landing_edit.txt", "hello world\n");
  REQUIRE(app.load_file(a));
  Tab *const t = app.find_tab_by_path(a);
  REQUIRE(t != nullptr);
  const otter::app::detail::Lsp_stamp stamp = app.lsp_stamp();
  const auto text = [&] {
    return app.document().text_in_range(0, app.document().byte_length());
  };

  // Formatting: one TextEdit applied as one undo group.
  Tab::Lsp_latch format;
  format.kind = Kind::format;
  otter::lsp::File_edits file;
  otter::lsp::File_edits::Edit edit;
  edit.start = {0, 6};
  edit.end = {0, 11};
  edit.new_text = "there";
  file.edits.push_back(edit);
  format.workspace_edits.push_back(file);
  app.land_lsp_response(format, stamp);
  CHECK(text() == "hello there\n");
  REQUIRE(t->editor.undo());
  CHECK(text() == "hello world\n");

  // Code actions: the picker opens with the parsed rows, carrying the
  // request-time revision for the apply check.
  const otter::app::detail::Lsp_stamp after_undo = app.lsp_stamp();
  Tab::Lsp_latch code_action;
  code_action.kind = Kind::code_action;
  code_action.revision = after_undo.revision;
  otter::lsp::Code_action action;
  action.title = "Add include";
  action.kind = "quickfix";
  action.command = "clangd.applyFix";
  code_action.code_actions.push_back(action);
  app.land_lsp_response(code_action, after_undo);
  CHECK(app.code_action_popup_open());
  CHECK(app.code_action_popup_size() == 1);

  // Signature help: a non-empty response opens the sticky tooltip; an empty
  // one closes it.
  Tab::Lsp_latch signature;
  signature.kind = Kind::signature;
  signature.caret = t->editor.cursor().byte();
  signature.signature_text = "foo(int x)";
  const otter::app::detail::Lsp_stamp signature_stamp = app.lsp_stamp();
  app.land_lsp_response(signature, signature_stamp);
  CHECK(app.signature_popup_open());
  CHECK(app.signature_popup_text() == "foo(int x)");
  // A moved caret drops the response (arrows bump no revision): the panel
  // keeps the old text instead of showing another argument slot's signature.
  signature.caret += 1;
  signature.signature_text = "stale(int y)";
  app.land_lsp_response(signature, app.lsp_stamp());
  CHECK(app.signature_popup_text() == "foo(int x)");
  signature.caret -= 1; // back on the request caret: the empty answer lands
  signature.signature_text.clear();
  app.land_lsp_response(signature, app.lsp_stamp());
  CHECK_FALSE(app.signature_popup_open());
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
  const otter::app::detail::Lsp_stamp stamp{ta->id, ta->doc.revision()};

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
  const otter::app::detail::Lsp_stamp before = app.lsp_stamp();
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
  const otter::app::detail::Lsp_stamp stamp{ta->id, ta->doc.revision()};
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
  const otter::app::detail::Lsp_stamp stamp = app.lsp_stamp();
  const otter::app::detail::Lsp_stamp ghost{999, stamp.revision}; // a tab id that never was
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
  const std::size_t caret = t->editor.cursor().byte();
  app.land_lsp_response(completion_latch(0, caret + 1), app.lsp_stamp());
  CHECK_FALSE(app.completion_popup_open());

  // Background: the latch stores the request-time caret; a caret that
  // moved while the tab sat in the background drops at switch-in.
  const std::size_t caret_a = t->editor.cursor().byte();
  const otter::app::detail::Lsp_stamp stamp{t->id, t->doc.revision()};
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
  const otter::app::detail::Lsp_stamp stamp{ta->id, ta->doc.revision()};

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

TEST_CASE("references land as a band; a same-file hit jumps; stale lists drop") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a =
      write_file("otter_lsp_refs_a.txt", "alpha one\nbeta two\n");
  const std::string b = write_file("otter_lsp_refs_b.txt", "gamma\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.load_file(b)); // b is active; a sits in the background
  Tab *const tb = app.find_tab_by_path(b);
  REQUIRE(tb != nullptr);
  const otter::app::detail::Lsp_stamp stamp = app.lsp_stamp(); // b's identity + revision

  Tab::Lsp_latch refs;
  refs.kind = Kind::references;
  refs.request_uri = otter::platform::path_to_uri(b);
  refs.refs = {{otter::platform::path_to_uri(a), {0, 0}, {0, 5}},
               {otter::platform::path_to_uri(b), {0, 0}, {0, 5}}};
  app.land_lsp_response(refs, stamp);
  REQUIRE(app.references_band_open());
  CHECK(app.references_band_size() == 2);
  // Rows start as cheap path:line labels; the snippets (and their syntax
  // colors) enrich a couple per service tick, so no frame blocks on IO.
  CHECK(app.references_band_row(0).find(":1") != std::string::npos);
  CHECK(app.references_band_row(1).find("gamma") == std::string::npos);
  app.service_frame_for_test(); // two rows enriched
  CHECK(app.references_band_row(1).find("gamma") != std::string::npos);

  // The peek floats the selected hit's window (open targets read through
  // the line index; the highlight marks the hit line).
  CHECK(app.references_peek_open());
  CHECK(app.references_peek_title() == app.references_band_row(0));
  CHECK(app.references_peek_highlight() == 0);
  CHECK(app.references_peek_line(0) == "alpha one");

  // Enter on the active file's hit: an immediate select_range jump, and a
  // jump dismisses the list.
  app.references_move(1);
  CHECK(app.references_peek_open());
  CHECK(app.references_peek_title() == app.references_band_row(1));
  CHECK(app.references_peek_line(0) == "gamma");
  CHECK(app.references_band_selected() == 1);
  app.references_accept();
  CHECK_FALSE(app.references_band_open());
  CHECK_FALSE(app.references_peek_open());
  CHECK(tb->editor.cursor().byte() == 5); // the range's active end

  // Revision drift: reopen the list, edit the requesting doc, then accept —
  // the list cannot be trusted anymore and closes without jumping.
  app.land_lsp_response(refs, stamp);
  REQUIRE(app.references_band_open());
  REQUIRE(app.editor().on_text_input("X"));
  app.references_accept();
  CHECK_FALSE(app.references_band_open());
}

TEST_CASE("the peek colors its window for a known language") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("otter_lsp_peek_color.cpp",
                                   "int helper() { return 1; }\n"
                                   "int user() { return helper(); }\n");
  REQUIRE(app.load_file(a));
  const otter::app::detail::Lsp_stamp stamp = app.lsp_stamp();
  Tab::Lsp_latch refs;
  refs.kind = Kind::references;
  refs.request_uri = otter::platform::path_to_uri(a);
  refs.refs = {{otter::platform::path_to_uri(a), {0, 4}, {0, 10}},
               {otter::platform::path_to_uri(a), {0, 4}, {0, 10}}};
  app.land_lsp_response(refs, stamp);
  REQUIRE(app.references_peek_open());
  CHECK(app.references_peek_line(0) == "int helper() { return 1; }");
  // A cpp target carries captures: the scratch parse produced draw segments
  // (a .txt target would stay plain by design).
  CHECK(app.references_peek_segment_count() > 0);
}

TEST_CASE("a same-file definition jump lands with the caret in view") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  std::string text;
  for (int i = 0; i < 200; ++i)
    text += "line " + std::to_string(i) + "\n";
  const std::string a =
      write_file("otter_lsp_def_jump_a.txt", text.c_str());
  REQUIRE(app.load_file(a));
  const otter::app::detail::Lsp_stamp stamp = app.lsp_stamp();
  Tab::Lsp_latch definition;
  definition.kind = Kind::definition;
  definition.request_uri = otter::platform::path_to_uri(a);
  definition.target_uri = otter::platform::path_to_uri(a);
  definition.target_start = {150, 0};
  definition.target_end = {150, 4};
  app.land_lsp_response(definition, stamp);
  CHECK(app.editor().cursor().line(app.document()) == 150);
  // The landing pulls the viewport itself: a definition below the fold must
  // show immediately, not on the next keypress.
  CHECK(app.viewport().first_line() > 100);
}

TEST_CASE("a press selects the band row under the pointer") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a =
      write_file("otter_lsp_click_a.txt", "one\ntwo\nthree\n");
  REQUIRE(app.load_file(a));
  const otter::app::detail::Lsp_stamp stamp = app.lsp_stamp();
  Tab::Lsp_latch refs;
  refs.kind = Kind::references;
  refs.request_uri = otter::platform::path_to_uri(a);
  refs.refs = {{otter::platform::path_to_uri(a), {0, 0}, {0, 3}},
               {otter::platform::path_to_uri(a), {1, 0}, {1, 3}},
               {otter::platform::path_to_uri(a), {2, 0}, {2, 3}}};
  app.land_lsp_response(refs, stamp);
  REQUIRE(app.references_band_open());
  CHECK(app.references_band_selected() == 0);
  // The pointer lands on the THIRD row (index 2). Geometry mirrors the
  // draw: header at band_top+5, rows one line lower each, +2 breathing.
  const float line_h = 22.0f; // the headless font's line height
  const float band_top = 696.0f - ((3.0f + 1.0f) * line_h + 10.0f);
  const float rows_top = band_top + 5.0f + line_h + 2.0f;
  otter::sdl::push_mouse_button(100.0f, rows_top + 2.5f * line_h);
  // The references state (a redirect) owns the keyboard: the C-x C-c chord
  // would die there, so quit through the SDL event instead.
  otter::sdl::push_quit();
  REQUIRE(app.run() == 0);
  CHECK(app.references_band_selected() == 2);
}

TEST_CASE("a cross-file references jump lands with the caret in view") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  std::string a_text;
  for (int i = 0; i < 200; ++i)
    a_text += "alpha line " + std::to_string(i) + "\n";
  const std::string a = write_file("otter_lsp_refs_jump_a.txt", a_text.c_str());
  const std::string b = write_file("otter_lsp_refs_jump_b.txt", "beta\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.load_file(b)); // b is active; the hits live in a
  const otter::app::detail::Lsp_stamp stamp = app.lsp_stamp();
  Tab::Lsp_latch refs;
  refs.kind = Kind::references;
  refs.request_uri = otter::platform::path_to_uri(b);
  refs.refs = {{otter::platform::path_to_uri(a), {150, 0}, {150, 5}},
               {otter::platform::path_to_uri(a), {151, 0}, {151, 5}}};
  app.land_lsp_response(refs, stamp);
  REQUIRE(app.references_band_open());
  app.references_move(1); // pick the line-151 hit
  app.references_accept();
  CHECK_FALSE(app.references_band_open());
  // One service frame drains the queued jump (the loop's own call site is
  // quit-gated, so a queued quit would end run() before the drain).
  app.service_frame_for_test();
  CHECK(app.session_path() == a); // the jump switched to the target's tab
  CHECK(app.editor().cursor().line(app.document()) == 151);
  // The landing pulls the viewport: without it the file opens at its top
  // and the caret sits a screen below the fold ("the jump did nothing").
  CHECK(app.viewport().first_line() > 100);
}

TEST_CASE("a background tab's references latch promotes on switch-in") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("otter_lsp_refs_bg_a.txt", "one\n");
  const std::string b = write_file("otter_lsp_refs_bg_b.txt", "two\n");
  REQUIRE(app.load_file(a));
  const otter::app::detail::Lsp_stamp stamp = app.lsp_stamp(); // a is the requester
  REQUIRE(app.load_file(b));                    // b becomes active

  Tab::Lsp_latch refs;
  refs.kind = Kind::references;
  refs.request_uri = otter::platform::path_to_uri(a);
  refs.refs = {{otter::platform::path_to_uri(a), {0, 0}, {0, 3}},
               {otter::platform::path_to_uri(b), {0, 0}, {0, 3}}};
  app.land_lsp_response(refs, stamp); // a is a background tab: latch only
  CHECK_FALSE(app.references_band_open());
  REQUIRE(app.switch_tab(0)); // promote exactly once
  CHECK(app.references_band_open());
  CHECK(app.references_band_size() == 2);
}

TEST_CASE("a rename is one undo across files, and redo re-applies") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a =
      write_file("otter_lsp_txn_a.txt", "alpha one\n");
  const std::string c =
      write_file("otter_lsp_txn_c.txt", "alpha gamma\n");
  REQUIRE(app.load_file(a));
  const otter::app::detail::Lsp_stamp stamp = app.lsp_stamp();
  Tab::Lsp_latch rename;
  rename.kind = Kind::rename;
  rename.workspace_edits = {
      {otter::platform::path_to_uri(a), {{{0, 0}, {0, 5}, "zulu"}}},
      {otter::platform::path_to_uri(c), {{{0, 0}, {0, 5}, "zulu"}}},
  };
  app.land_lsp_response(rename, stamp);
  REQUIRE(app.references_band_open()); // the rename confirms before touching anything
  otter::test::run_command(app, "rename_apply");
  REQUIRE(app.document().text_in_range(0, app.document().byte_length()) ==
          "zulu one\n");

  const auto disk_text = [&](const std::string &path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
  };
  REQUIRE(disk_text(c) == "zulu gamma\n");

  // One plain undo reverts EVERY file of the rename, not just this tab.
  otter::test::run_command(app, "undo");
  CHECK(app.document().text_in_range(0, app.document().byte_length()) ==
        "alpha one\n");
  CHECK(disk_text(c) == "alpha gamma\n");
  // And redo re-applies every file.
  otter::test::run_command(app, "redo");
  CHECK(app.document().text_in_range(0, app.document().byte_length()) ==
        "zulu one\n");
  CHECK(disk_text(c) == "zulu gamma\n");
}

TEST_CASE("an edit after the rename falls back to the tab's own history") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a =
      write_file("otter_lsp_txn_fb_a.txt", "alpha one\n");
  const std::string c =
      write_file("otter_lsp_txn_fb_c.txt", "alpha gamma\n");
  REQUIRE(app.load_file(a));
  const otter::app::detail::Lsp_stamp stamp = app.lsp_stamp();
  Tab::Lsp_latch rename;
  rename.kind = Kind::rename;
  rename.workspace_edits = {
      {otter::platform::path_to_uri(a), {{{0, 0}, {0, 5}, "zulu"}}},
      {otter::platform::path_to_uri(c), {{{0, 0}, {0, 5}, "zulu"}}},
  };
  app.land_lsp_response(rename, stamp);
  REQUIRE(app.references_band_open()); // the rename confirms before touching anything
  otter::test::run_command(app, "rename_apply");
  // An edit invalidates the transaction: undo reverts the EDIT, and the
  // rename (and its disk file) stay as applied.
  REQUIRE(app.editor().on_text_input("X"));
  otter::test::run_command(app, "undo");
  CHECK(app.document().text_in_range(0, app.document().byte_length()) ==
        "zulu one\n");
  std::ifstream in(c, std::ios::binary);
  std::ostringstream buffer;
  buffer << in.rdbuf();
  CHECK(buffer.str() == "zulu gamma\n");
}

TEST_CASE("the gR confirm is the references band in rename mode") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a =
      write_file("otter_lsp_rdlg_a.txt", "alpha one\nbeta alpha\n");
  const std::string c = write_file("otter_lsp_rdlg_c.txt", "alpha gamma\n");
  REQUIRE(app.load_file(a));
  const otter::app::detail::Lsp_stamp stamp = app.lsp_stamp();
  Tab::Lsp_latch rename;
  rename.kind = Kind::rename;
  rename.rename_to = "zulu";
  rename.rename_from = "alpha";
  rename.workspace_edits = {
      {otter::platform::path_to_uri(a),
       {{{0, 0}, {0, 5}, "zulu"}, {{1, 5}, {1, 10}, "zulu"}}},
      {otter::platform::path_to_uri(c), {{{0, 0}, {0, 5}, "zulu"}}},
  };
  app.land_lsp_response(rename, stamp);
  REQUIRE(app.references_band_open());
  // The rows ARE the occurrences the rename rewrites, grr-style path:line:col
  // (an unopened file included).
  REQUIRE(app.references_band_size() == 3);
  CHECK(app.references_band_row(0).find("rdlg_a.txt:1:1") != std::string::npos);
  CHECK(app.references_band_row(1).find("rdlg_a.txt:2:6") != std::string::npos);
  CHECK(app.references_band_row(2).find("rdlg_c.txt:1:1") != std::string::npos);
  // The peek shows the selected occurrence with the new name in place.
  REQUIRE(app.references_peek_open());
  CHECK(app.references_peek_title().find("rdlg_a.txt:1") != std::string::npos);
  CHECK(app.references_peek_line(app.references_peek_highlight()) ==
        "zulu one");
  // A hit on line > 0 splices at its column, not at the end of the line.
  otter::test::run_command(app, "references_next");
  CHECK(app.references_band_selected() == 1);
  CHECK(app.references_peek_title().find("rdlg_a.txt:2") != std::string::npos);
  CHECK(app.references_peek_line(app.references_peek_highlight()) ==
        "beta zulu");
  otter::test::run_command(app, "references_next");
  CHECK(app.references_band_selected() == 2);
  CHECK(app.references_peek_title().find("rdlg_c.txt:1") != std::string::npos);
  CHECK(app.references_peek_line(app.references_peek_highlight()) ==
        "zulu gamma");
  // Enter (rename_apply) is the confirm: the band closes, edits land.
  otter::test::run_command(app, "rename_apply");
  CHECK_FALSE(app.references_band_open());
  CHECK(app.document().text_in_range(0, app.document().byte_length()) ==
        "zulu one\nbeta zulu\n");
  std::ifstream in(c, std::ios::binary);
  std::ostringstream buffer;
  buffer << in.rdbuf();
  CHECK(buffer.str() == "zulu gamma\n");
}

TEST_CASE("a rename skips a file whose text drifted from the old name") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a = write_file("otter_lsp_drift_a.txt", "alpha one\n");
  const std::string b = write_file("otter_lsp_drift_b.txt", "alpha beta\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.load_file(b));
  const otter::app::detail::Lsp_stamp stamp = app.lsp_stamp(); // b is active
  Tab::Lsp_latch rename;
  rename.kind = Kind::rename;
  rename.rename_to = "zulu";
  rename.rename_from = "alpha";
  rename.workspace_edits = {
      {otter::platform::path_to_uri(a), {{{0, 0}, {0, 5}, "zulu"}}},
      {otter::platform::path_to_uri(b), {{{0, 0}, {0, 5}, "zulu"}}},
  };
  app.land_lsp_response(rename, stamp);
  REQUIRE(app.references_band_open());
  // The band is up; b drifts (an edit in front of the recorded range).
  Tab *const tb = app.find_tab_by_path(b);
  REQUIRE(tb != nullptr);
  REQUIRE(tb->editor.on_text_input("X"));
  otter::test::run_command(app, "rename_apply");
  // a renamed; b's range now reads "Xalph", so the file is skipped whole.
  CHECK(app.find_tab_by_path(a)->doc.text_in_range(
            0, app.find_tab_by_path(a)->doc.byte_length()) == "zulu one\n");
  CHECK(tb->doc.text_in_range(0, tb->doc.byte_length()) == "Xalpha beta\n");
}

TEST_CASE("rename writes files no tab holds") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a =
      write_file("otter_lsp_rename_disk_a.txt", "alpha one\n");
  const std::string c =
      write_file("otter_lsp_rename_disk_c.txt", "alpha gamma\n");
  REQUIRE(app.load_file(a));
  const otter::app::detail::Lsp_stamp stamp = app.lsp_stamp();
  Tab::Lsp_latch rename;
  rename.kind = Kind::rename;
  rename.workspace_edits = {
      {otter::platform::path_to_uri(a), {{{0, 0}, {0, 5}, "zulu"}}},
      {otter::platform::path_to_uri(c), {{{0, 0}, {0, 5}, "zulu"}}},
  };
  app.land_lsp_response(rename, stamp);
  REQUIRE(app.references_band_open()); // the rename confirms before touching anything
  otter::test::run_command(app, "rename_apply");
  // The open tab renamed in place; the tabless file renamed on disk via the
  // atomic write — and no tab appeared for it.
  CHECK(app.document().text_in_range(0, app.document().byte_length()) ==
        "zulu one\n");
  CHECK(app.tab_count() == 1);
  std::ifstream in(c, std::ios::binary);
  std::ostringstream buffer;
  buffer << in.rdbuf();
  CHECK(buffer.str() == "zulu gamma\n");
}

TEST_CASE("rename applies to open tabs as one undo record per file") {
  REQUIRE(g_env);
  App app;
  otter::test::hide_files_panel(app);
  const std::string a =
      write_file("otter_lsp_rename_a.txt", "alpha one\nalpha two\n");
  const std::string b = write_file("otter_lsp_rename_b.txt", "alpha beta\n");
  REQUIRE(app.load_file(a));
  REQUIRE(app.load_file(b));
  Tab *const ta = app.find_tab_by_path(a);
  REQUIRE(ta != nullptr);
  const otter::app::detail::Lsp_stamp stamp = app.lsp_stamp(); // b is active

  Tab::Lsp_latch rename;
  rename.kind = Kind::rename;
  rename.workspace_edits = {
      {otter::platform::path_to_uri(a),
       {{{0, 0}, {0, 5}, "zulu"}, {{1, 0}, {1, 5}, "zulu"}}},
      {otter::platform::path_to_uri(b), {{{0, 0}, {0, 5}, "zulu"}}},
  };
  app.land_lsp_response(rename, stamp);
  REQUIRE(app.references_band_open()); // the rename confirms before touching anything
  otter::test::run_command(app, "rename_apply");
  CHECK(ta->doc.text_in_range(0, ta->doc.byte_length()) ==
        "zulu one\nzulu two\n");
  CHECK(app.document().text_in_range(0, app.document().byte_length()) ==
        "zulu beta\n");
  // One undo record restores BOTH occurrences in file a.
  REQUIRE(ta->editor.undo());
  CHECK(ta->doc.text_in_range(0, ta->doc.byte_length()) ==
        "alpha one\nalpha two\n");
}

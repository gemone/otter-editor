// The git panel content: row geometry, wheel scrolling that does not snap
// back to the selection, header-skipping activation and rect-local press
// hit-testing. A recording backend gives the view a real line height and
// text metrics without SDL.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <string>
#include <string_view>
#include <vector>

#include "render/render.h"
#include "ui/git_view.h"

namespace {

class Recording_backend final : public otter::render::Backend {
public:
  struct Text_run {
    float x;
    float y;
    std::string text;
    otter::render::Color color;
  };

  void clear(otter::render::Color) override {}
  void draw_rect(float, float, float, float,
                 otter::render::Color) override {}
  void draw_text(float x, float y, std::string_view text,
                 otter::render::Color color) override {
    texts.push_back({x, y, std::string(text), color});
  }
  void present() override {}
  float line_height() const override { return line_height_; }
  float text_ascent() const override { return 0.0f; }
  float measure_text(std::string_view text) const override {
    return static_cast<float>(text.size()) * 6.0f;
  }

  float line_height_ = 10.0f;
  std::vector<Text_run> texts;
};

otter::ui::Git_view::Row file_row(std::string text, std::string path) {
  otter::ui::Git_view::Row row;
  row.text = std::move(text);
  row.path = std::move(path);
  row.index = 'M';
  return row;
}

otter::ui::Git_view::Row header_row(std::string text) {
  otter::ui::Git_view::Row row;
  row.header = true;
  row.text = std::move(text);
  return row;
}

// A view with one header and `files` modified rows, rendered once so the
// geometry fields exist.
otter::ui::Git_view make_view(Recording_backend &backend, std::size_t files,
                              float height = 100.0f) {
  otter::ui::Git_view view("git");
  view.set_tabs({"Status"});
  std::vector<otter::ui::Git_view::Row> rows;
  rows.push_back(header_row("Unstaged (" + std::to_string(files) + ")"));
  for (std::size_t i = 0; i < files; ++i) {
    const std::string name = "f" + std::to_string(i) + ".txt";
    rows.push_back(file_row(" M " + name, name));
  }
  view.set_rows(std::move(rows));
  otter::ui::Chrome chrome;
  otter::ui::Rect rect{0.0f, 40.0f, 300.0f, height}; // non-zero y: local math
  view.render(backend, rect, chrome);
  return view;
}

} // namespace

TEST_CASE("git view: wheel scrolling past the selection survives a frame") {
  Recording_backend backend;
  auto view = make_view(backend, 30);
  // The first paint revealed the first file row (index 1).
  CHECK(view.selected() == 1);
  CHECK(view.first_row() == 0);

  view.scroll_down();
  view.scroll_down();
  view.scroll_down();
  CHECK(view.first_row() == 3);
  // A repaint must not snap the window back to the selection.
  otter::ui::Chrome chrome;
  view.render(backend, {0.0f, 40.0f, 300.0f, 100.0f}, chrome);
  CHECK(view.first_row() == 3);
  CHECK(view.selected() == 1);
}

TEST_CASE("git view: a moved selection scrolls into view once") {
  Recording_backend backend;
  auto view = make_view(backend, 30);
  for (int i = 0; i < 15; ++i)
    view.list_next();
  CHECK(view.selected() == 16);
  otter::ui::Chrome chrome;
  view.render(backend, {0.0f, 40.0f, 300.0f, 100.0f}, chrome);
  // 8 rows fit (100 - 14 = 86 / 10); the window ends on the selection.
  CHECK(view.first_row() >= view.selected() - 8);
  CHECK(view.first_row() <= view.selected());

  // Scrolling away afterwards is preserved (the selection did not change).
  const std::size_t parked = view.first_row();
  view.scroll_up();
  view.render(backend, {0.0f, 40.0f, 300.0f, 100.0f}, chrome);
  CHECK(view.first_row() == parked - 1);
}

TEST_CASE("git view: press hit-testing is rect-local and clamps to rows") {
  Recording_backend backend;
  auto view = make_view(backend, 3); // header + 3 file rows in 100px
  int activated = 0;
  std::string activated_path;
  view.set_activate([&](const otter::ui::Git_view::Row &row) {
    ++activated;
    activated_path = row.path;
  });

  // rows_top_ = line_height + 4 = 14; row 0 is y 14..24.
  view.on_mouse_press(5.0f, 15.0f, 1, 0); // the header: selects nothing
  CHECK(activated == 0);

  view.on_mouse_press(5.0f, 25.0f, 1, 0); // row 1 (f0.txt)
  CHECK(activated == 1);
  CHECK(activated_path == "f0.txt");

  // A press below the painted rows (the last row starts at 14+30=44) is a
  // miss, not an activation of an undrawn row.
  view.on_mouse_press(5.0f, 60.0f, 1, 0);
  CHECK(activated == 1);

  // With the rect lower on screen, the hit must still use rect-local y.
  otter::ui::Chrome chrome;
  view.render(backend, {0.0f, 200.0f, 300.0f, 100.0f}, chrome);
  view.on_mouse_press(5.0f, 25.0f, 1, 0); // still row 1 locally
  CHECK(activated == 2);
}

TEST_CASE("git view: a press reports its clicks and reset clears the scroll") {
  Recording_backend backend;
  auto view = make_view(backend, 30);
  unsigned seen = 99;
  view.set_activate(
      [&](const otter::ui::Git_view::Row &) { seen = view.activate_clicks(); });

  view.on_mouse_press(5.0f, 25.0f, 1, 0); // row 1, single click
  CHECK(seen == 1);
  CHECK(view.activate_clicks() == 0); // the origin latch is per activation
  view.on_mouse_press(5.0f, 25.0f, 2, 0); // double click
  CHECK(seen == 2);

  // A tab switch parks the new material at the top.
  view.scroll_down();
  view.scroll_down();
  REQUIRE(view.first_row() == 2);
  view.reset_scroll();
  CHECK(view.first_row() == 0);
}

TEST_CASE("git view: rows survive a rebuild and long text is truncated") {
  Recording_backend backend;
  auto view = make_view(backend, 5);
  view.list_next(); // f0
  REQUIRE(view.selected() == 2); // header 0, f0 1 -> f1 2? list_next skips
  const std::string keep = view.rows()[view.selected()].path;

  // A rebuild with the same rows keeps the selection by path.
  std::vector<otter::ui::Git_view::Row> rows;
  rows.push_back(header_row("Unstaged (5)"));
  for (std::size_t i = 0; i < 5; ++i) {
    const std::string name = "f" + std::to_string(i) + ".txt";
    rows.push_back(file_row(" M " + name, name));
  }
  view.set_rows(std::move(rows));
  CHECK(view.rows()[view.selected()].path == keep);

  // A very long path draws a truncated line with the ellipsis.
  std::vector<otter::ui::Git_view::Row> long_rows;
  long_rows.push_back(header_row("Unstaged (1)"));
  long_rows.push_back(file_row(
      " M a/very/long/path/that/keeps/going/and/going/and/going.txt",
      "a/very/long/path/that/keeps/going/and/going/and/going.txt"));
  view.set_rows(std::move(long_rows));
  backend.texts.clear();
  otter::ui::Chrome chrome;
  view.render(backend, {0.0f, 0.0f, 120.0f, 100.0f}, chrome);
  bool ellipsized = false;
  for (const auto &run : backend.texts)
    if (run.text.find("\xe2\x80\xa6") != std::string::npos)
      ellipsized = true;
  CHECK(ellipsized);
}

TEST_CASE("git view: row_under maps the painted band rect-locally") {
  Recording_backend backend;
  // 40px tall: two rows fit, so scroll_down can move the window.
  auto view = make_view(backend, 20, 40.0f);
  // rows_top_ = line_height + 4 = 14; row 0 is local y 14..24.
  REQUIRE(view.row_under(15.0f).has_value()); // the header
  CHECK(*view.row_under(15.0f) == 0);
  CHECK(*view.row_under(25.0f) == 1); // f0.txt
  CHECK_FALSE(view.row_under(5.0f).has_value());  // the tab strip
  CHECK_FALSE(view.row_under(60.0f).has_value()); // past the painted rows

  // The mapping follows a scrolled window.
  view.scroll_down();
  REQUIRE(view.first_row() == 1);
  CHECK(*view.row_under(25.0f) == 2); // f1.txt

  // The rect's screen y never enters the math: re-render lower on screen and
  // the same local ys hit the same rows.
  otter::ui::Chrome chrome;
  view.render(backend, {0.0f, 200.0f, 300.0f, 40.0f}, chrome);
  CHECK(*view.row_under(25.0f) == 2);
}

TEST_CASE("git view: select_row takes file rows and refuses headers/out of range") {
  Recording_backend backend;
  auto view = make_view(backend, 3);
  REQUIRE(view.selected() == 1);

  CHECK_FALSE(view.select_row(0)); // a group header selects nothing
  CHECK(view.selected() == 1);
  CHECK_FALSE(view.select_row(99)); // out of range
  CHECK(view.selected() == 1);
  CHECK(view.select_row(2));
  CHECK(view.selected() == 2);
}

TEST_CASE("git view: active_tab_name lowercases the strip label") {
  Recording_backend backend;
  auto view = make_view(backend, 1);
  CHECK(view.active_tab_name() == "status");

  otter::ui::Git_view other("git");
  other.set_tabs({"Branches"});
  CHECK(other.active_tab_name() == "branches");
  other.set_active_tab(7); // out of range: no name
  CHECK(other.active_tab_name().empty());
}

TEST_CASE("git view: an unmerged row paints as a conflict verbatim") {
  Recording_backend backend;
  otter::ui::Git_view view("git");
  view.set_tabs({"Status"});
  std::vector<otter::ui::Git_view::Row> rows;
  rows.push_back(header_row("Conflicts (2)"));
  otter::ui::Git_view::Row both_added;
  both_added.text = "AA both.txt";
  both_added.path = "both.txt";
  both_added.index = 'A';
  both_added.worktree = 'A';
  both_added.unmerged = true;
  rows.push_back(both_added);
  otter::ui::Git_view::Row both_unmerged;
  both_unmerged.text = "UU plain.txt";
  both_unmerged.path = "plain.txt";
  both_unmerged.index = 'U';
  both_unmerged.worktree = 'U';
  both_unmerged.unmerged = true;
  rows.push_back(both_unmerged);
  view.set_rows(std::move(rows));
  otter::ui::Chrome chrome;
  view.render(backend, {0.0f, 0.0f, 300.0f, 100.0f}, chrome);

  const otter::render::Color *added = nullptr;
  const otter::render::Color *unmerged = nullptr;
  for (const auto &run : backend.texts) {
    if (run.text == "AA")
      added = &run.color;
    if (run.text == "UU")
      unmerged = &run.color;
  }
  REQUIRE(added != nullptr);
  REQUIRE(unmerged != nullptr);
  CHECK(added->r == unmerged->r);
  CHECK(added->g == unmerged->g);
  CHECK(added->b == unmerged->b);
}

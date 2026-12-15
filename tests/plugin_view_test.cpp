// The plugin manager content: sectioned rows, header-skipping navigation,
// selection by plugin id, activation delivery, and press hit-testing against
// the row geometry a recording backend establishes.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <string>
#include <string_view>
#include <vector>

#include "render/render.h"
#include "ui/plugin_view.h"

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

otter::ui::Plugin_view::Row header_row(std::string label) {
  otter::ui::Plugin_view::Row row;
  row.label = std::move(label);
  row.action = -1;
  return row;
}

otter::ui::Plugin_view::Row plugin_row(std::string label, std::string id,
                                       bool enabled) {
  otter::ui::Plugin_view::Row row;
  row.label = std::move(label);
  row.id = std::move(id);
  row.action = 0;
  row.enabled = enabled;
  return row;
}

otter::ui::Plugin_view::Row trust_row() {
  otter::ui::Plugin_view::Row row;
  row.label = "Trust this workspace";
  row.action = 1;
  return row;
}

std::vector<otter::ui::Plugin_view::Row> sample_rows() {
  std::vector<otter::ui::Plugin_view::Row> rows;
  rows.push_back(header_row("Plugins"));
  rows.push_back(plugin_row("Plugin A", "user-plugin:a", true));
  rows.push_back(plugin_row("Plugin B", "user-plugin:b", false));
  rows.push_back(header_row("Workspace trust"));
  rows.push_back(trust_row());
  return rows;
}

} // namespace

TEST_CASE("plugin view: navigation skips headers and wraps") {
  otter::ui::Plugin_view view("plugins");
  view.set_rows(sample_rows());

  // set_rows parks on the first selectable row past the leading header.
  CHECK(view.selected() == 1);

  view.list_next();
  CHECK(view.selected() == 2);

  // The next step jumps over the second header to the trust row.
  view.list_next();
  CHECK(view.selected() == 4);

  // Wrapping forward skips the leading header and lands on A.
  view.list_next();
  CHECK(view.selected() == 1);

  // Wrapping backward skips the leading header and lands on the trust row.
  view.list_prev();
  CHECK(view.selected() == 4);
}

TEST_CASE("plugin view: select_id and activation deliver the row") {
  otter::ui::Plugin_view view("plugins");
  auto rows = sample_rows();
  rows[0].id = "section-plugins";
  view.set_rows(std::move(rows));

  CHECK(view.select_id("user-plugin:b"));
  CHECK(view.selected() == 2);

  // Missing ids and section headers are not selectable.
  CHECK_FALSE(view.select_id("no-such-plugin"));
  CHECK(view.selected() == 2);
  CHECK_FALSE(view.select_id("section-plugins"));
  CHECK(view.selected() == 2);

  std::string activated_id;
  bool activated_enabled = true;
  int activations = 0;
  view.set_activate([&](const otter::ui::Plugin_view::Row &row) {
    ++activations;
    activated_id = row.id;
    activated_enabled = row.enabled;
  });

  view.list_activate();
  CHECK(activations == 1);
  CHECK(activated_id == "user-plugin:b");
  CHECK_FALSE(activated_enabled);
}

TEST_CASE("plugin view: empty rows make list operations safe no-ops") {
  otter::ui::Plugin_view view("plugins");
  int activations = 0;
  view.set_activate(
      [&](const otter::ui::Plugin_view::Row &) { ++activations; });

  view.list_next();
  view.list_prev();
  view.list_activate();
  CHECK_FALSE(view.select_id("user-plugin:a"));

  CHECK(view.selected() == 0);
  CHECK(activations == 0);
}

TEST_CASE("plugin view: press hit-testing maps painted rows and skips headers") {
  Recording_backend backend;
  otter::ui::Plugin_view view("plugins");
  view.set_rows(sample_rows());

  otter::ui::Chrome chrome;
  const otter::ui::Rect rect{0.0f, 40.0f, 300.0f, 120.0f};
  view.render(backend, rect, chrome);
  // The press hit-test receives RECT-LOCAL coordinates (App subtracts the
  // panel rect origin); with line height 10 the rows band starts at
  // 6 + 2 * 10 = 26 local, and row i paints at 26 + 10 * i.
  std::vector<std::string> ids;
  std::vector<int> actions;
  view.set_activate([&](const otter::ui::Plugin_view::Row &row) {
    ids.push_back(row.id);
    actions.push_back(row.action);
  });

  // Row 1 (Plugin A) spans local y 36..46.
  CHECK(view.on_mouse_press(10.0f, 26.0f + 1.5f * 10.0f, 1, 0));
  REQUIRE(ids.size() == 1);
  CHECK(ids[0] == "user-plugin:a");
  CHECK(actions[0] == 0);
  CHECK(view.selected() == 1);

  // Row 0 is the "Plugins" header: it selects nothing and activates nothing.
  CHECK_FALSE(view.on_mouse_press(10.0f, 26.0f + 0.5f * 10.0f, 1, 0));
  CHECK(ids.size() == 1);
  CHECK(view.selected() == 1);

  // The five rows end at local 26 + 5 * 10 = 76; a press below them but
  // still inside the rect is a miss, not an activation of an undrawn row.
  CHECK_FALSE(view.on_mouse_press(10.0f, 26.0f + 5.5f * 10.0f, 1, 0));
  CHECK(ids.size() == 1);
  CHECK(view.selected() == 1);

  // Row 4 (the trust row) spans local y 66..76 and activates with an empty
  // id and action 1.
  CHECK(view.on_mouse_press(10.0f, 26.0f + 4.5f * 10.0f, 1, 0));
  REQUIRE(ids.size() == 2);
  CHECK(ids[1].empty());
  CHECK(actions[1] == 1);
  CHECK(view.selected() == 4);
}

TEST_CASE("plugin view: a press before the first render is a safe no-op") {
  otter::ui::Plugin_view view("plugins");
  view.set_rows(sample_rows());
  int activations = 0;
  view.set_activate(
      [&](const otter::ui::Plugin_view::Row &) { ++activations; });

  // No render has supplied line_h_, rows_top_ or viewport_rows_ yet, so any
  // press must bail out without touching the selection or activating a row.
  CHECK_FALSE(view.on_mouse_press(10.0f, 0.0f, 1, 0));
  CHECK_FALSE(view.on_mouse_press(10.0f, 20.0f, 1, 0));
  CHECK_FALSE(view.on_mouse_press(10.0f, 81.0f, 1, 0));
  CHECK(activations == 0);
  CHECK(view.selected() == 1);
}

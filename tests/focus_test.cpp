// Panel registry + focus cycling: ids, visibility, kind lookup and the
// focus-change hook. No rendering: the Panel forwards every content call to a
// fake Widget, so this suite never links SDL/render.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "ui/focus_manager.h"
#include "ui/panel.h"
#include "ui/widget.h"

#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using otter::ui::Focus_manager;
using otter::ui::Panel;
using otter::ui::Widget_kind;

// The smallest content a panel can host: records focus notifications and a
// fixed kind. render/on_mouse_press keep the Widget defaults.
class Fake_widget final : public otter::ui::Widget {
public:
  explicit Fake_widget(Widget_kind kind) : kind_(kind) {}

  Widget_kind kind() const override { return kind_; }
  void render(otter::render::Backend &, const otter::ui::Rect &,
              const otter::ui::Chrome &) override {}
  void on_focus_changed(bool) override { ++focus_events; }

  int focus_events = 0;

private:
  Widget_kind kind_;
};

Panel *add(Focus_manager &focus, const char *id, Widget_kind kind) {
  auto panel = std::make_unique<Panel>(id, std::make_unique<Fake_widget>(kind));
  Panel *raw = panel.get();
  REQUIRE(focus.register_panel(std::move(panel)) == raw);
  return raw;
}

} // namespace

TEST_CASE("the first registered panel takes focus") {
  Focus_manager focus;
  Panel *editor = add(focus, "editor", Widget_kind::editor);
  add(focus, "files", Widget_kind::filetree);
  CHECK(focus.focus() == editor);
  CHECK(focus.focus()->id() == "editor");
}

TEST_CASE("focus by id rejects unknown and hidden panels") {
  Focus_manager focus;
  add(focus, "editor", Widget_kind::editor);
  Panel *files = add(focus, "files", Widget_kind::filetree);
  CHECK(focus.set_focus("files"));
  CHECK(focus.focus() == files);

  CHECK_FALSE(focus.set_focus("missing"));
  files->set_visible(false);
  CHECK_FALSE(focus.set_focus("files"));
  // Visibility changed outside the manager: the caller syncs, and focus
  // leaves the now-hidden panel.
  focus.sync_focus_after_visibility_change();
  CHECK(focus.focus()->id() == "editor");
}

TEST_CASE("focus cycling skips hidden panels") {
  Focus_manager focus;
  add(focus, "editor", Widget_kind::editor);
  Panel *files = add(focus, "files", Widget_kind::filetree);
  Panel *output = add(focus, "output", Widget_kind::output);
  files->set_visible(false);

  CHECK(focus.focus_next());
  CHECK(focus.focus() == output);
  CHECK(focus.focus_next());
  CHECK(focus.focus()->id() == "editor");
  CHECK(focus.focus_prev());
  CHECK(focus.focus() == output);
}

TEST_CASE("kind lookup finds the editor without hard-coding its id") {
  Focus_manager focus;
  add(focus, "left", Widget_kind::filetree);
  add(focus, "main", Widget_kind::editor);
  CHECK(focus.find_by_kind(Widget_kind::editor)->id() == "main");
  CHECK(focus.find_by_kind(Widget_kind::output) == nullptr);
}

TEST_CASE("a duplicate id is refused") {
  Focus_manager focus;
  add(focus, "editor", Widget_kind::editor);
  auto duplicate = std::make_unique<Panel>(
      "editor", std::make_unique<Fake_widget>(Widget_kind::output));
  CHECK(focus.register_panel(std::move(duplicate)) == nullptr);
  CHECK(focus.all_panels().size() == 1);
}

TEST_CASE("unregistering the focused panel moves focus to the next visible") {
  Focus_manager focus;
  Panel *editor = add(focus, "editor", Widget_kind::editor);
  add(focus, "files", Widget_kind::filetree);
  CHECK(focus.focus() == editor);

  focus.unregister_panel("editor");
  CHECK(focus.focus() != nullptr);
  CHECK(focus.focus()->id() == "files");
  CHECK(focus.find("editor") == nullptr);
}

TEST_CASE("hiding the focused panel moves focus") {
  Focus_manager focus;
  Panel *editor = add(focus, "editor", Widget_kind::editor);
  add(focus, "files", Widget_kind::filetree);
  editor->set_visible(false);
  focus.sync_focus_after_visibility_change();
  CHECK(focus.focus()->id() == "files");
}

TEST_CASE("hiding the focused panel advances to the next visible panel") {
  Focus_manager focus;
  add(focus, "a", Widget_kind::filetree);
  Panel *b = add(focus, "b", Widget_kind::editor);
  add(focus, "c", Widget_kind::output);
  REQUIRE(focus.set_focus("b"));
  b->set_visible(false);
  focus.sync_focus_after_visibility_change();
  // Registration order is a, b, c: focus advances PAST the hidden b to c,
  // not back to the first visible panel (a).
  CHECK(focus.focus()->id() == "c");
}

TEST_CASE("cycling with nothing focused starts at the first visible panel") {
  Focus_manager focus;
  Panel *editor = add(focus, "editor", Widget_kind::editor);
  Panel *files = add(focus, "files", Widget_kind::filetree);
  // Hide every panel so the sync leaves nothing focused, then show both
  // without re-focusing: cycle must test the FIRST registered panel first
  // (offset 0), not skip to the second.
  editor->set_visible(false);
  files->set_visible(false);
  focus.sync_focus_after_visibility_change();
  REQUIRE(focus.focus() == nullptr);
  editor->set_visible(true);
  files->set_visible(true);

  CHECK(focus.focus_next());
  CHECK(focus.focus() == editor);
  // Reset to "nothing focused" to exercise the backwards direction too.
  editor->set_visible(false);
  files->set_visible(false);
  focus.sync_focus_after_visibility_change();
  REQUIRE(focus.focus() == nullptr);
  editor->set_visible(true);
  files->set_visible(true);
  CHECK(focus.focus_prev());
  CHECK(focus.focus() == editor);
}

TEST_CASE(
    "unregistering the focused panel reports its id as the transition from") {
  Focus_manager focus;
  add(focus, "editor", Widget_kind::editor);
  add(focus, "files", Widget_kind::filetree);
  std::vector<std::pair<std::string, std::string>> transitions;
  focus.set_change_hook([&](std::string_view from, std::string_view to) {
    transitions.emplace_back(std::string(from), std::string(to));
  });
  focus.unregister_panel("editor");
  REQUIRE(transitions.size() == 1);
  CHECK(transitions[0].first == "editor");
  CHECK(transitions[0].second == "files");
}

TEST_CASE("unregistering the last focused panel reports it and clears focus") {
  Focus_manager focus;
  add(focus, "editor", Widget_kind::editor);
  std::vector<std::pair<std::string, std::string>> transitions;
  focus.set_change_hook([&](std::string_view from, std::string_view to) {
    transitions.emplace_back(std::string(from), std::string(to));
  });
  focus.unregister_panel("editor");
  CHECK(focus.focus() == nullptr);
  // No visible replacement still fires the transition, with no new target.
  REQUIRE(transitions.size() == 1);
  CHECK(transitions[0].first == "editor");
  CHECK(transitions[0].second.empty());
}

TEST_CASE("focus changes fire the hook with the old and new ids") {
  Focus_manager focus;
  add(focus, "editor", Widget_kind::editor);
  add(focus, "files", Widget_kind::filetree);
  std::vector<std::pair<std::string, std::string>> transitions;
  focus.set_change_hook([&](std::string_view from, std::string_view to) {
    transitions.emplace_back(std::string(from), std::string(to));
  });
  CHECK(focus.set_focus("files"));
  CHECK(focus.set_focus("files")); // no change, no event
  REQUIRE(transitions.size() == 1);
  CHECK(transitions[0].first == "editor");
  CHECK(transitions[0].second == "files");
  CHECK(focus.focus()->id() == "files");
}

TEST_CASE("unregister_panel returns the same object with ownership moved out") {
  Focus_manager focus;
  Panel *editor = add(focus, "editor", Widget_kind::editor);
  add(focus, "files", Widget_kind::filetree);

  const std::unique_ptr<Panel> parked = focus.unregister_panel("editor");
  REQUIRE(parked.get() == editor);
  CHECK(focus.find("editor") == nullptr);
}

TEST_CASE("unregister_panel with an unknown id returns nullptr and leaves "
          "the registry and focus alone") {
  Focus_manager focus;
  add(focus, "editor", Widget_kind::editor);
  add(focus, "files", Widget_kind::filetree);

  CHECK(focus.unregister_panel("missing") == nullptr);
  CHECK(focus.all_panels().size() == 2);
  CHECK(focus.focus()->id() == "editor");
}

TEST_CASE("the returned panel outlives unregister: a fresh same-id panel "
          "registers without collision") {
  Focus_manager focus;
  add(focus, "files", Widget_kind::filetree);
  Panel *editor = add(focus, "editor", Widget_kind::editor);
  add(focus, "output", Widget_kind::output);

  const std::unique_ptr<Panel> parked = focus.unregister_panel("editor");
  REQUIRE(parked.get() == editor);

  auto fresh = std::make_unique<Panel>(
      "editor", std::make_unique<Fake_widget>(Widget_kind::editor));
  Panel *fresh_raw = fresh.get();
  REQUIRE(focus.register_panel(std::move(fresh)) == fresh_raw);
  CHECK(focus.find("editor") == fresh_raw);

  // The parked panel remains a usable object while the registry already
  // carries the fresh same-id replacement.
  CHECK(parked->id() == "editor");
  CHECK(parked->kind() == Widget_kind::editor);
  parked->set_visible(false);
  CHECK_FALSE(parked->visible());
}

TEST_CASE("destroying the parked panel disturbs neither the registry nor "
          "the change hook") {
  Focus_manager focus;
  add(focus, "files", Widget_kind::filetree);
  Panel *editor = add(focus, "editor", Widget_kind::editor);
  add(focus, "output", Widget_kind::output);
  REQUIRE(focus.set_focus("editor"));

  std::vector<std::pair<std::string, std::string>> transitions;
  focus.set_change_hook([&](std::string_view from, std::string_view to) {
    transitions.emplace_back(std::string(from), std::string(to));
  });

  std::unique_ptr<Panel> parked = focus.unregister_panel("editor");
  REQUIRE(parked.get() == editor);
  // Unregistering the focused panel fired the editor->output transition.
  REQUIRE(transitions.size() == 1);

  parked.reset();

  // Destruction lands after the migration; the registry carries only the
  // survivors, focus sits on output, and the hook stays silent.
  CHECK(focus.all_panels().size() == 2);
  CHECK(focus.find("editor") == nullptr);
  CHECK(focus.focus()->id() == "output");
  CHECK(transitions.size() == 1);
}

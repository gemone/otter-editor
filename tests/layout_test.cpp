// Layout tree: weights, visibility, integer edges and ratio editing. Pure
// math — no panel, no window.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "ui/layout.h"

#include <string>
#include <unordered_map>
#include <vector>

using otter::ui::Layout_node;
using otter::ui::Panel_rect;
using otter::ui::Rect;
using otter::ui::Split_direction;

namespace {

Layout_node leaf(const char *id, float weight) {
  return Layout_node::leaf(id, weight);
}

Rect rect_of(const std::unordered_map<std::string, Rect> &rects,
             const char *id) {
  const auto it = rects.find(id);
  REQUIRE(it != rects.end());
  return it->second;
}

bool all_visible(std::string_view) { return true; }

} // namespace

TEST_CASE("a leaf fills its bounds") {
  const Layout_node tree = leaf("editor", 1.0f);
  std::unordered_map<std::string, Rect> rects;
  tree.compute_rects({0.0f, 0.0f, 800.0f, 600.0f}, all_visible, rects);
  REQUIRE(rects.size() == 1);
  CHECK(rect_of(rects, "editor").w == 800.0f);
  CHECK(rect_of(rects, "editor").h == 600.0f);
}

TEST_CASE("row splits divide the width and share the full height") {
  Layout_node tree = Layout_node::split(
      Split_direction::row, {leaf("files", 1.0f), leaf("editor", 3.0f)});
  std::unordered_map<std::string, Rect> rects;
  tree.compute_rects({0.0f, 10.0f, 400.0f, 100.0f}, all_visible, rects);
  CHECK(rect_of(rects, "files").x == 0.0f);
  CHECK(rect_of(rects, "files").w == 100.0f);
  CHECK(rect_of(rects, "editor").x == 100.0f);
  CHECK(rect_of(rects, "editor").w == 300.0f);
  CHECK(rect_of(rects, "editor").h == 100.0f);
}

TEST_CASE("column splits stack and nested trees nest") {
  Layout_node main = Layout_node::split(
      Split_direction::column, {leaf("editor", 3.0f), leaf("output", 1.0f)});
  main.set_weight(3.0f); // a container carries its own share of the row
  Layout_node tree = Layout_node::split(Split_direction::row,
                                        {leaf("files", 1.0f), std::move(main)});
  std::unordered_map<std::string, Rect> rects;
  tree.compute_rects({0.0f, 0.0f, 400.0f, 400.0f}, all_visible, rects);
  CHECK(rect_of(rects, "files").w == 100.0f);
  CHECK(rect_of(rects, "editor").y == 0.0f);
  CHECK(rect_of(rects, "editor").h == 300.0f);
  CHECK(rect_of(rects, "editor").w == 300.0f);
  CHECK(rect_of(rects, "output").y == 300.0f);
  CHECK(rect_of(rects, "output").h == 100.0f);
}

TEST_CASE("hidden children do not reserve space") {
  Layout_node tree =
      Layout_node::split(Split_direction::row,
                         {leaf("a", 1.0f), leaf("b", 1.0f), leaf("c", 1.0f)});
  std::unordered_map<std::string, Rect> rects;
  tree.compute_rects(
      {0.0f, 0.0f, 400.0f, 100.0f},
      [](std::string_view id) { return id != "b"; }, rects);
  CHECK(rects.count("b") == 0);
  CHECK(rect_of(rects, "a").w == 200.0f);
  CHECK(rect_of(rects, "c").x == 200.0f);
  CHECK(rect_of(rects, "c").w == 200.0f);
}

TEST_CASE("one visible child takes the whole split") {
  Layout_node tree = Layout_node::split(Split_direction::row,
                                        {leaf("a", 1.0f), leaf("b", 1.0f)});
  std::unordered_map<std::string, Rect> rects;
  tree.compute_rects(
      {5.0f, 0.0f, 300.0f, 50.0f},
      [](std::string_view id) { return id == "b"; }, rects);
  CHECK(rect_of(rects, "b").x == 5.0f);
  CHECK(rect_of(rects, "b").w == 300.0f);
}

TEST_CASE("a tiny weight is lifted to the minimum share") {
  Layout_node tree = Layout_node::split(
      Split_direction::row, {leaf("tiny", 0.0f), leaf("big", 1.0f)});
  std::unordered_map<std::string, Rect> rects;
  tree.compute_rects({0.0f, 0.0f, 1000.0f, 100.0f}, all_visible, rects);
  CHECK(rect_of(rects, "tiny").w == doctest::Approx(50.0f).epsilon(0.01));
}

TEST_CASE("edges are contiguous integers with no gaps") {
  Layout_node tree =
      Layout_node::split(Split_direction::row,
                         {leaf("a", 1.0f), leaf("b", 1.0f), leaf("c", 1.0f)});
  std::unordered_map<std::string, Rect> rects;
  tree.compute_rects({0.0f, 0.0f, 100.0f, 10.0f}, all_visible, rects);
  const Rect a = rect_of(rects, "a");
  const Rect b = rect_of(rects, "b");
  const Rect c = rect_of(rects, "c");
  CHECK(a.x == 0.0f);
  CHECK(a.w == 34.0f);
  CHECK(b.x == a.x + a.w);
  CHECK(b.w == 33.0f);
  CHECK(c.x == b.x + b.w);
  CHECK(c.w == 33.0f);
  CHECK(c.x + c.w == 100.0f);
}

TEST_CASE("a split narrower than its children still gives each a pixel") {
  Layout_node tree =
      Layout_node::split(Split_direction::row,
                         {leaf("a", 1.0f), leaf("b", 1.0f), leaf("c", 1.0f)});
  std::unordered_map<std::string, Rect> rects;
  tree.compute_rects({0.0f, 0.0f, 3.0f, 10.0f}, all_visible, rects);
  CHECK(rect_of(rects, "a").w == 1.0f);
  CHECK(rect_of(rects, "b").w == 1.0f);
  CHECK(rect_of(rects, "c").w == 1.0f);
}

TEST_CASE("set_panel_ratio adjusts the target's weight around its siblings") {
  Layout_node tree = Layout_node::split(
      Split_direction::row, {leaf("files", 1.0f), leaf("editor", 1.0f)});
  REQUIRE(tree.set_panel_ratio("files", 0.25f));
  std::unordered_map<std::string, Rect> rects;
  tree.compute_rects({0.0f, 0.0f, 400.0f, 100.0f}, all_visible, rects);
  CHECK(rect_of(rects, "files").w == 100.0f);
  CHECK(rect_of(rects, "editor").w == 300.0f);

  CHECK_FALSE(tree.set_panel_ratio("missing", 0.5f));
  CHECK_FALSE(tree.set_panel_ratio("files", 0.0f));  // below the minimum
  CHECK_FALSE(tree.set_panel_ratio("files", 0.99f)); // above the maximum
}

TEST_CASE("set_panel_ratio reaches nested leaves") {
  Layout_node tree = Layout_node::split(
      Split_direction::row,
      {leaf("files", 1.0f),
       Layout_node::split(Split_direction::column,
                          {leaf("editor", 1.0f), leaf("output", 1.0f)})});
  REQUIRE(tree.set_panel_ratio("output", 0.2f));
  std::unordered_map<std::string, Rect> rects;
  tree.compute_rects({0.0f, 0.0f, 400.0f, 400.0f}, all_visible, rects);
  CHECK(rect_of(rects, "output").h == doctest::Approx(80.0f).epsilon(0.01));
}

TEST_CASE("an all-hidden nested split does not reserve a parent share") {
  Layout_node tree = Layout_node::split(
      Split_direction::row,
      {Layout_node::split(Split_direction::column,
                          {leaf("editor", 1.0f), leaf("output", 1.0f)}),
       leaf("files", 1.0f)});
  std::unordered_map<std::string, Rect> rects;
  tree.compute_rects(
      {0.0f, 0.0f, 400.0f, 100.0f},
      [](std::string_view id) { return id == "files"; }, rects);
  REQUIRE(rects.size() == 1);
  CHECK(rect_of(rects, "files").x == 0.0f);
  CHECK(rect_of(rects, "files").w == 400.0f);
}

TEST_CASE("ordered traversal is pre-order paint order and matches the map") {
  Layout_node tree = Layout_node::split(
      Split_direction::row,
      {leaf("files", 1.0f),
       Layout_node::split(Split_direction::column,
                          {leaf("editor", 2.0f), leaf("output", 1.0f)})});
  const Rect bounds{0.0f, 0.0f, 400.0f, 400.0f};
  std::unordered_map<std::string, Rect> rects;
  std::vector<Panel_rect> ordered;
  tree.compute_rects(bounds, all_visible, rects);
  tree.compute_panels(bounds, all_visible, ordered);

  REQUIRE(ordered.size() == 3);
  // Pre-order: the row's first leaf, then the nested column top to bottom.
  CHECK(ordered[0].id == "files");
  CHECK(ordered[1].id == "editor");
  CHECK(ordered[2].id == "output");
  // The ordered result is the same geometry the map reports.
  for (const Panel_rect &entry : ordered) {
    REQUIRE(rects.count(entry.id) == 1);
    const Rect expected = rects.at(entry.id);
    CHECK(entry.rect.x == expected.x);
    CHECK(entry.rect.y == expected.y);
    CHECK(entry.rect.w == expected.w);
    CHECK(entry.rect.h == expected.h);
  }
}

TEST_CASE("ordered traversal omits hidden leaves but keeps paint order") {
  Layout_node tree =
      Layout_node::split(Split_direction::row,
                         {leaf("a", 1.0f), leaf("b", 1.0f), leaf("c", 1.0f)});
  std::vector<Panel_rect> ordered;
  tree.compute_panels(
      {0.0f, 0.0f, 300.0f, 10.0f},
      [](std::string_view id) { return id != "b"; }, ordered);
  REQUIRE(ordered.size() == 2);
  CHECK(ordered[0].id == "a");
  CHECK(ordered[1].id == "c");
  CHECK(ordered[0].rect.w == 150.0f);
  CHECK(ordered[1].rect.x == 150.0f);

  // A hidden root leaf takes no part either (it never passes the child
  // filter), so a single-leaf layout can be hidden like any other.
  const Layout_node root = leaf("solo", 1.0f);
  root.compute_panels(
      {0.0f, 0.0f, 10.0f, 10.0f}, [](std::string_view) { return false; },
      ordered);
  CHECK(ordered.empty());
}

TEST_CASE("separators: a two-leaf row gets one 1px seam on the next child") {
  const Layout_node tree = Layout_node::split(
      Split_direction::row, {leaf("files", 1.0f), leaf("editor", 3.0f)});
  std::unordered_map<std::string, Rect> rects;
  tree.compute_rects({0.0f, 0.0f, 400.0f, 100.0f}, all_visible, rects);
  std::vector<Rect> seams;
  tree.separators({0.0f, 0.0f, 400.0f, 100.0f}, all_visible, seams);

  REQUIRE(seams.size() == 1);
  CHECK(seams[0].x == rect_of(rects, "editor").x); // on the next child's edge
  CHECK(seams[0].x == 100.0f);
  CHECK(seams[0].y == 0.0f);
  CHECK(seams[0].w == 1.0f);
  CHECK(seams[0].h == 100.0f);
}

TEST_CASE("separators: a hidden middle child leaves one seam and no outer "
          "stroke") {
  const Layout_node tree =
      Layout_node::split(Split_direction::row,
                         {leaf("a", 1.0f), leaf("b", 1.0f), leaf("c", 1.0f)});
  const auto visible = [](std::string_view id) { return id != "b"; };
  std::unordered_map<std::string, Rect> rects;
  tree.compute_rects({0.0f, 0.0f, 400.0f, 100.0f}, visible, rects);
  std::vector<Rect> seams;
  tree.separators({0.0f, 0.0f, 400.0f, 100.0f}, visible, seams);

  REQUIRE(seams.size() == 1);
  CHECK(seams[0].x == rect_of(rects, "c").x);
  CHECK(seams[0].x == 200.0f);
  // No stroke at the outer window edge.
  CHECK(seams[0].x != 400.0f);
  CHECK(seams[0].h == 100.0f);
}

TEST_CASE("separators: nested splits seam at the container edge") {
  Layout_node main = Layout_node::split(
      Split_direction::column, {leaf("editor", 3.0f), leaf("output", 1.0f)});
  main.set_weight(4.0f);
  const Layout_node tree = Layout_node::split(
      Split_direction::row, {leaf("files", 1.0f), std::move(main)});
  const Rect bounds{0.0f, 0.0f, 400.0f, 400.0f};
  std::unordered_map<std::string, Rect> rects;
  tree.compute_rects(bounds, all_visible, rects);
  std::vector<Rect> seams;
  tree.separators(bounds, all_visible, seams);

  REQUIRE(seams.size() == 2);
  // The root row seam, on the nested column's leading edge.
  CHECK(seams[0].x == rect_of(rects, "editor").x);
  CHECK(seams[0].x == 80.0f);
  CHECK(seams[0].y == 0.0f);
  CHECK(seams[0].w == 1.0f);
  CHECK(seams[0].h == 400.0f);
  // The column seam starts at the container edge (80), never the window edge.
  CHECK(seams[1].x == 80.0f);
  CHECK(seams[1].y == rect_of(rects, "output").y);
  CHECK(seams[1].y == 300.0f);
  CHECK(seams[1].w == 320.0f);
  CHECK(seams[1].h == 1.0f);
}

TEST_CASE("separators: a single visible child yields no seam") {
  const Layout_node tree = Layout_node::split(
      Split_direction::row, {leaf("a", 1.0f), leaf("b", 1.0f)});
  std::vector<Rect> seams(1, Rect{9.0f, 9.0f, 9.0f, 9.0f}); // must be cleared
  tree.separators(
      {0.0f, 0.0f, 400.0f, 100.0f},
      [](std::string_view id) { return id == "a"; }, seams);
  CHECK(seams.empty());
}

TEST_CASE("separators: a single-child parent still recurses into its child") {
  Layout_node tree = Layout_node::split(
      Split_direction::row,
      {leaf("a", 1.0f),
       Layout_node::split(Split_direction::column,
                          {leaf("editor", 3.0f), leaf("output", 1.0f)})});
  std::vector<Rect> seams;
  tree.separators(
      {0.0f, 0.0f, 400.0f, 400.0f},
      [](std::string_view id) { return id != "a"; }, seams);

  REQUIRE(seams.size() == 1);
  CHECK(seams[0].x == 0.0f);
  CHECK(seams[0].y == 300.0f);
  CHECK(seams[0].w == 400.0f);
  CHECK(seams[0].h == 1.0f);
}

TEST_CASE("seam_at finds the boundary and reports both sides") {
  Layout_node tree = Layout_node::split(
      Split_direction::row, {leaf("files", 1.0f), leaf("editor", 1.0f)});
  Layout_node::Seam_hit hit;
  REQUIRE(tree.seam_at({0.0f, 0.0f, 400.0f, 100.0f}, all_visible, 200.0f, 50.0f,
                       3.0f, hit));
  CHECK(hit.split == &tree);
  CHECK(hit.before_index == 0);
  CHECK(hit.after_index == 1);
  CHECK(hit.before.w == 200.0f);
  CHECK(hit.after.x == 200.0f);
  CHECK_FALSE(tree.seam_at({0.0f, 0.0f, 400.0f, 100.0f}, all_visible, 100.0f,
                           50.0f, 3.0f, hit));
}

TEST_CASE("dragging a seam reweights only the pair") {
  Layout_node tree =
      Layout_node::split(Split_direction::row,
                         {leaf("a", 1.0f), leaf("b", 1.0f), leaf("c", 1.0f)});
  Layout_node::Seam_hit hit;
  REQUIRE(tree.seam_at({0.0f, 0.0f, 300.0f, 100.0f}, all_visible, 100.0f, 50.0f,
                       3.0f, hit));
  CHECK(hit.before_index == 0);
  CHECK(hit.after_index == 1);
  REQUIRE(
      tree.set_pair_weights(hit.before_index, hit.after_index, 2.0f * 0.7f));
  std::unordered_map<std::string, Rect> rects;
  tree.compute_rects({0.0f, 0.0f, 300.0f, 100.0f}, all_visible, rects);
  CHECK(rect_of(rects, "a").w == 140.0f);
  CHECK(rect_of(rects, "b").w == 60.0f);
  CHECK(rect_of(rects, "c").w == 100.0f);
}

TEST_CASE("seam_at reaches seams inside a nested split") {
  Layout_node tree = Layout_node::split(
      Split_direction::row,
      {leaf("files", 1.0f),
       Layout_node::split(Split_direction::column,
                          {leaf("top", 1.0f), leaf("bottom", 1.0f)})});
  Layout_node::Seam_hit hit;
  REQUIRE(tree.seam_at({0.0f, 0.0f, 400.0f, 200.0f}, all_visible, 300.0f,
                       100.0f, 3.0f, hit));
  CHECK(hit.before_index == 0);
  CHECK(hit.after_index == 1);
  CHECK(hit.before.h == 100.0f);
}

TEST_CASE("split_leaf grows a leaf into a two-pane split") {
  Layout_node tree = Layout_node::split(
      Split_direction::row, {leaf("files", 1.0f), leaf("editor", 3.0f)});
  REQUIRE(tree.split_leaf("editor", "editor-2", Split_direction::row));

  std::unordered_map<std::string, Rect> rects;
  tree.compute_rects({0.0f, 0.0f, 800.0f, 600.0f}, all_visible, rects);
  CHECK(rect_of(rects, "files").w == 200.0f);
  CHECK(rect_of(rects, "editor").x == 200.0f);
  CHECK(rect_of(rects, "editor").w == 300.0f);
  CHECK(rect_of(rects, "editor-2").x == 500.0f);
  CHECK(rect_of(rects, "editor-2").w == 300.0f);
  CHECK(rect_of(rects, "editor").h == 600.0f);

  // Closing the new pane collapses the split back to the original leaf.
  REQUIRE(tree.remove_leaf("editor-2"));
  rects.clear();
  tree.compute_rects({0.0f, 0.0f, 800.0f, 600.0f}, all_visible, rects);
  CHECK(rect_of(rects, "editor").w == 600.0f);
  CHECK_FALSE(tree.split_leaf("nope", "x", Split_direction::column));
}

TEST_CASE("split_leaf handles a root leaf and a stacked direction") {
  Layout_node tree = leaf("editor", 1.0f);
  REQUIRE(tree.split_leaf("editor", "editor-2", Split_direction::column));

  std::unordered_map<std::string, Rect> rects;
  tree.compute_rects({0.0f, 0.0f, 400.0f, 200.0f}, all_visible, rects);
  CHECK(rect_of(rects, "editor").h == 100.0f);
  CHECK(rect_of(rects, "editor-2").y == 100.0f);
  CHECK(rect_of(rects, "editor-2").h == 100.0f);
  CHECK(rect_of(rects, "editor").w == 400.0f);
}

TEST_CASE("split_leaf new_first puts the new pane before the original") {
  Layout_node tree = leaf("editor", 1.0f);
  REQUIRE(tree.split_leaf("editor", "editor-2", Split_direction::row,
                          /*new_first=*/true));
  std::unordered_map<std::string, Rect> rects;
  tree.compute_rects({0.0f, 0.0f, 400.0f, 100.0f}, all_visible, rects);
  CHECK(rect_of(rects, "editor-2").x == 0.0f);
  CHECK(rect_of(rects, "editor-2").w == 200.0f);
  CHECK(rect_of(rects, "editor").x == 200.0f);
  CHECK(rect_of(rects, "editor").w == 200.0f);
}

TEST_CASE("split nesting depth counts split levels") {
  Layout_node tree = leaf("editor", 1.0f);
  CHECK(tree.depth() == 0);
  REQUIRE(tree.split_leaf("editor", "editor-2", Split_direction::row));
  CHECK(tree.depth() == 1);
  REQUIRE(tree.split_leaf("editor-2", "editor-3", Split_direction::column));
  CHECK(tree.depth() == 2);
}

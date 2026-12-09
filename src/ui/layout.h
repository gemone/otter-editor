// Layout as data: a tree of row/column splits with weighted leaves. The
// tree is built from the Lua `otter.layout.set` spec (or the C++ default)
// and only computes rectangles — panels, visibility and painting live
// elsewhere.

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace otter::ui {

struct Rect {
  float x = 0.0f;
  float y = 0.0f;
  float w = 0.0f;
  float h = 0.0f;

  bool contains(float px, float py) const {
    return px >= x && px < x + w && py >= y && py < y + h;
  }
  bool empty() const { return w <= 0.0f || h <= 0.0f; }
};

// One visible leaf's rectangle, in traversal order. The id is a copy (not a
// view into the tree) so a caller may keep the list across tree rebuilds.
struct Panel_rect {
  std::string id;
  Rect rect;
};

// "row" lays children left to right; "column" stacks them top to bottom.
// The names describe the arrangement, not the cut, so there is no
// horizontal/vertical ambiguity.
enum class Split_direction : std::uint8_t { row, column };

class Layout_node {
public:
  Layout_node() = default;

  static Layout_node leaf(std::string panel_id, float weight = 1.0f);
  static Layout_node split(Split_direction direction,
                           std::vector<Layout_node> children);

  bool is_leaf() const { return children_.empty(); }
  const std::string &panel_id() const { return panel_id_; }
  Split_direction direction() const { return direction_; }
  std::span<const Layout_node> children() const { return children_; }

  // Share of the parent split. Weights need not sum to anything: each
  // split normalizes over its visible children.
  float weight() const { return weight_; }
  void set_weight(float weight) { weight_ = weight; }
  bool set_child_weights(std::span<const float> weights);

  // Set this tree's `panel_id` share to `ratio` of its DIRECT parent: the
  // target weight is derived from ALL sibling weights (hidden ones
  // included), so the whole split would normalize to exactly `ratio`.
  // compute_into(), however, renormalizes over VISIBLE children only — with
  // a hidden sibling the visible share is therefore larger than `ratio`.
  // False when the id is absent or the ratio is outside
  // [kMinRatio, 1 - kMinRatio].
  bool set_panel_ratio(std::string_view panel_id, float ratio);

  // Remove the leaf naming `panel_id` and collapse any split left with a
  // single child. False when the id is absent or the tree's only leaf IS the
  // id (an empty layout is not representable).
  bool remove_leaf(std::string_view panel_id);

  // Replace the leaf naming `panel_id` with a two-child split holding the
  // original panel and `new_id`. `new_first` places the new pane before the
  // original (split left/up); otherwise after it (split right/down). The new
  // split takes the leaf's weight; both children start at 1:1. False when the
  // id is absent. Used by the editor's C-w s/v pane split.
  bool split_leaf(std::string_view panel_id, std::string new_id,
                  Split_direction direction, bool new_first = false);

  // Split nesting depth (a leaf is 0, a split of leaves is 1). The editor's
  // stage-16 pane split refuses to grow past its configured limit.
  std::size_t depth() const;

  // True when any leaf in this subtree names `id`. A wholesale layout swap
  // (otter.layout.set) uses it to retire App-wired panels the new tree
  // omits.
  bool contains_leaf(std::string_view id) const;

  // Fill `out` with each visible leaf's rectangle. Hidden leaves do not
  // take part at all: the remaining siblings grow proportionally.
  using Visible = std::function<bool(std::string_view)>;
  void compute_rects(Rect bounds, const Visible &visible,
                     std::unordered_map<std::string, Rect> &out) const;

  // The same rectangles as compute_rects, as a PRE-ORDER list of visible
  // leaves: paint order (first painted first, so the last entry is
  // topmost). Both entry points share one core, so they cannot disagree.
  void compute_panels(Rect bounds, const Visible &visible,
                      std::vector<Panel_rect> &out) const;

  // One seam plus the drag target behind it: the split that owns the seam
  // and the child indices on both sides (indices into children(), hidden
  // children included). before/after are the current visible rects.
  struct Seam_hit {
    Layout_node *split = nullptr;
    std::size_t before_index = 0;
    std::size_t after_index = 0;
    Rect before;
    Rect after;
  };

  // Find a seam within `slop` pixels of (x, y). Non-const: the hit points
  // back into this tree so a drag can rewrite the two adjacent weights.
  bool seam_at(Rect bounds, const Visible &visible, float x, float y,
               float slop, Seam_hit &out);

  // Reweight two adjacent children while keeping their combined share, so
  // dragging one seam never changes another split's proportions.
  bool set_pair_weights(std::size_t before, std::size_t after,
                        float before_weight);

  // Fill `out` (cleared first) with one 1px rect per boundary between
  // ADJACENT visible children of every split: n-1 seams for n visible
  // children, none at the outer window edge. A seam sits on the FOLLOWING
  // child's leading pixel, so children stay contiguous (no gap, no double
  // stroke) and the preceding child's trailing overlay scrollbar is never
  // overpainted. A nested split contributes its own inner seams, measured
  // inside its own rect (so they start at the container edge, never the
  // window edge).
  void separators(Rect bounds, const Visible &visible,
                  std::vector<Rect> &out) const;

  static constexpr float kMinRatio = 0.05f;

private:
  // One visible child after the weight/clamp/integer-width pass, paired with
  // the rect it was placed in. Shared by compute_into and separators so the
  // seams cannot drift off the panel edges.
  struct Placed {
    const Layout_node *node;
    Rect rect;
    std::size_t index = 0; // position in children_, hidden ones included
  };

  std::vector<Placed> place(Rect bounds, const Visible &visible) const;
  void collect_separators(Rect bounds, const Visible &visible,
                          std::vector<Rect> &out) const;

  void compute_into(Rect bounds, const Visible &visible,
                    std::vector<Panel_rect> &out) const;

  // The remove_leaf collapse, shared by both of its removal loops so the
  // self-aliasing hazard is handled (and commented) exactly once.
  void collapse_to_survivor();

  std::string panel_id_; // empty for a split
  Split_direction direction_ = Split_direction::row;
  float weight_ = 1.0f;
  std::vector<Layout_node> children_;
};

} // namespace otter::ui

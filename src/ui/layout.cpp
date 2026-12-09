#include "ui/layout.h"

#include <algorithm>
#include <cmath>

namespace otter::ui {

namespace {

// A split child takes a share only if it still paints something: a nested
// split whose leaves are ALL hidden would otherwise reserve its weight and
// leave a blank gap next to the visible siblings.
bool has_visible_leaf(const Layout_node &node,
                      const Layout_node::Visible &visible) {
  if (node.is_leaf())
    return visible(node.panel_id());
  for (const Layout_node &child : node.children()) {
    if (has_visible_leaf(child, visible))
      return true;
  }
  return false;
}

} // namespace

Layout_node Layout_node::leaf(std::string panel_id, float weight) {
  Layout_node node;
  node.panel_id_ = std::move(panel_id);
  node.weight_ = weight;
  return node;
}

Layout_node Layout_node::split(Split_direction direction,
                               std::vector<Layout_node> children) {
  Layout_node node;
  node.direction_ = direction;
  node.children_ = std::move(children);
  return node;
}

bool Layout_node::set_child_weights(std::span<const float> weights) {
  if (weights.size() != children_.size())
    return false;
  for (std::size_t i = 0; i < children_.size(); ++i)
    children_[i].weight_ = std::max(0.0f, weights[i]);
  return true;
}

bool Layout_node::set_panel_ratio(std::string_view panel_id, float ratio) {
  if (ratio < kMinRatio || ratio > 1.0f - kMinRatio)
    return false;
  for (Layout_node &child : children_) {
    if (child.panel_id_ == panel_id && child.is_leaf()) {
      float others = 0.0f;
      for (const Layout_node &sibling : children_) {
        if (&sibling != &child)
          others += std::max(0.0f, sibling.weight_);
      }
      // r = w / (w + others)  =>  w = r / (1 - r) * others
      child.weight_ = ratio / (1.0f - ratio) * others;
      return true;
    }
    if (!child.is_leaf() && child.set_panel_ratio(panel_id, ratio))
      return true;
  }
  return false;
}

// A split left with exactly one child becomes that child. The survivor
// moves OUT of children_ before the assignment into *this: the defaulted
// Layout_node move starts with children_ = std::move(other.children_), and
// libc++'s vector move-assign deallocates this->children_'s old buffer
// BEFORE it reads the source's begin/end — so a direct
// `*this = std::move(children_.front())` reads the survivor's members out
// of the very buffer it just freed. Plain lanes never notice (libc++ reads
// freed-but-intact bytes; libstdc++ swaps pointers instead of
// free-then-steal), so the macOS ASan lane was the bug's only detector: it
// aborted the panel-lifecycle test case with SIGABRT. Moving the survivor
// into a local first means the buffer freed during the assignment no
// longer contains the source.
void Layout_node::collapse_to_survivor() {
  if (children_.size() != 1)
    return;
  Layout_node survivor = std::move(children_.front());
  // The survivor takes the SPLIT's place in the parent, so it inherits the
  // split's weight — otherwise closing one pane would silently shrink the
  // remaining one against its siblings.
  survivor.weight_ = weight_;
  *this = std::move(survivor);
}

std::size_t Layout_node::depth() const {
  if (is_leaf())
    return 0;
  std::size_t deepest = 0;
  for (const Layout_node &child : children_)
    deepest = std::max(deepest, child.depth());
  return deepest + 1;
}

bool Layout_node::contains_leaf(std::string_view id) const {
  if (is_leaf())
    return panel_id_ == id;
  for (const Layout_node &child : children_)
    if (child.contains_leaf(id))
      return true;
  return false;
}

bool Layout_node::split_leaf(std::string_view panel_id, std::string new_id,
                             Split_direction direction, bool new_first) {
  const auto make_replacement = [&] {
    Layout_node original = leaf(std::string(panel_id), 1.0f);
    Layout_node fresh = leaf(new_id, 1.0f);
    std::vector<Layout_node> children;
    if (new_first) {
      children.push_back(std::move(fresh));
      children.push_back(std::move(original));
    } else {
      children.push_back(std::move(original));
      children.push_back(std::move(fresh));
    }
    return split(direction, std::move(children));
  };
  if (is_leaf()) {
    if (panel_id_ != panel_id)
      return false;
    Layout_node replacement = make_replacement();
    replacement.weight_ = weight_;
    *this = std::move(replacement);
    return true;
  }
  for (Layout_node &child : children_) {
    if (child.is_leaf() && child.panel_id_ == panel_id) {
      Layout_node replacement = make_replacement();
      replacement.weight_ = child.weight_;
      child = std::move(replacement);
      return true;
    }
    if (!child.is_leaf() &&
        child.split_leaf(panel_id, new_id, direction, new_first))
      return true;
  }
  return false;
}

bool Layout_node::remove_leaf(std::string_view panel_id) {
  if (is_leaf())
    return false; // the root leaf cannot go: an empty layout is invalid
  for (auto it = children_.begin(); it != children_.end(); ++it) {
    if (it->is_leaf() && it->panel_id_ == panel_id) {
      children_.erase(it);
      collapse_to_survivor();
      return true;
    }
  }
  for (auto &child : children_) {
    if (child.remove_leaf(panel_id)) {
      collapse_to_survivor();
      return true;
    }
  }
  return false;
}

void Layout_node::compute_rects(
    Rect bounds, const Visible &visible,
    std::unordered_map<std::string, Rect> &out) const {
  std::vector<Panel_rect> ordered;
  compute_panels(bounds, visible, ordered);
  out.clear();
  out.reserve(ordered.size());
  for (const Panel_rect &entry : ordered)
    out[entry.id] = entry.rect;
}

void Layout_node::compute_panels(Rect bounds, const Visible &visible,
                                 std::vector<Panel_rect> &out) const {
  out.clear();
  compute_into(bounds, visible, out);
}

void Layout_node::compute_into(Rect bounds, const Visible &visible,
                               std::vector<Panel_rect> &out) const {
  if (is_leaf()) {
    // A root that is itself a leaf never goes through the child filter, so
    // honor visibility here too: hidden leaves take no part anywhere.
    if (visible(panel_id_))
      out.push_back({panel_id_, bounds});
    return;
  }

  // place() owns the spacing maths; this walk only turns its rectangles into
  // leaves in pre-order. separators() recomputes the same deterministic
  // rectangles (same weights, same integer-edge rounding), so the seams always
  // sit exactly on the panel edges.
  for (const Placed &placed : place(bounds, visible))
    placed.node->compute_into(placed.rect, visible, out);
}

void Layout_node::separators(Rect bounds, const Visible &visible,
                             std::vector<Rect> &out) const {
  out.clear();
  collect_separators(bounds, visible, out);
}

void Layout_node::collect_separators(Rect bounds, const Visible &visible,
                                     std::vector<Rect> &out) const {
  if (is_leaf())
    return;
  const std::vector<Placed> placed = place(bounds, visible);
  const bool row = direction_ == Split_direction::row;
  // One stroke per boundary between adjacent visible children, on the
  // FOLLOWING child's leading pixel: the preceding child's trailing edge
  // (where an overlay scrollbar lives) is never covered, and the pair stays
  // contiguous. A zero-width child has no leading pixel to own the stroke.
  for (std::size_t i = 1; i < placed.size(); ++i) {
    const Rect &next = placed[i].rect;
    if (row) {
      if (next.w <= 0.0f || bounds.h <= 0.0f)
        continue;
      out.push_back({next.x, bounds.y, 1.0f, bounds.h});
    } else {
      if (next.h <= 0.0f || bounds.w <= 0.0f)
        continue;
      out.push_back({bounds.x, next.y, bounds.w, 1.0f});
    }
  }
  // Recurse into every placed child with its own rect, so a nested split's
  // seams live inside the container (never at the outer window edge) and a
  // single-visible-child parent still exposes its child's inner seams.
  for (const Placed &child : placed)
    child.node->collect_separators(child.rect, visible, out);
}

bool Layout_node::seam_at(Rect bounds, const Visible &visible, float x, float y,
                          float slop, Seam_hit &out) {
  if (is_leaf())
    return false;
  const std::vector<Placed> placed = place(bounds, visible);
  const bool row = direction_ == Split_direction::row;
  for (std::size_t i = 1; i < placed.size(); ++i) {
    const Rect &before = placed[i - 1].rect;
    const Rect &after = placed[i].rect;
    if (row) {
      if (after.w <= 0.0f || bounds.h <= 0.0f)
        continue;
      if (std::abs(x - after.x) <= slop && y >= bounds.y - slop &&
          y < bounds.y + bounds.h + slop) {
        out = {this, placed[i - 1].index, placed[i].index, before, after};
        return true;
      }
    } else {
      if (after.h <= 0.0f || bounds.w <= 0.0f)
        continue;
      if (std::abs(y - after.y) <= slop && x >= bounds.x - slop &&
          x < bounds.x + bounds.w + slop) {
        out = {this, placed[i - 1].index, placed[i].index, before, after};
        return true;
      }
    }
  }
  for (const Placed &child : placed) {
    // A seam inside a nested split belongs to that split's own weights.
    if (const_cast<Layout_node *>(child.node)
            ->seam_at(child.rect, visible, x, y, slop, out))
      return true;
  }
  return false;
}

bool Layout_node::set_pair_weights(std::size_t before, std::size_t after,
                                   float before_weight) {
  if (before >= children_.size() || after >= children_.size() ||
      before == after)
    return false;
  const float sum = std::max(0.0f, children_[before].weight_) +
                    std::max(0.0f, children_[after].weight_);
  before_weight = std::clamp(before_weight, 0.0f, sum);
  children_[before].weight_ = before_weight;
  children_[after].weight_ = sum - before_weight;
  return true;
}

std::vector<Layout_node::Placed>
Layout_node::place(Rect bounds, const Visible &visible) const {
  std::vector<Placed> out;
  if (is_leaf())
    return out;

  // Visible children only: a hidden leaf neither takes space nor shifts
  // the others' relative weights (they renormalize over what remains).
  std::vector<const Layout_node *> shown;
  std::vector<std::size_t> shown_index;
  shown.reserve(children_.size());
  shown_index.reserve(children_.size());
  for (std::size_t i = 0; i < children_.size(); ++i) {
    const Layout_node &child = children_[i];
    // Skip hidden leaves AND subtrees with no visible leaf at all, so an
    // all-hidden nested panel does not occupy a parent weight share.
    if (!has_visible_leaf(child, visible))
      continue;
    shown.push_back(&child);
    shown_index.push_back(i);
  }
  if (shown.empty())
    return out;
  if (shown.size() == 1) {
    out.push_back({shown.front(), bounds, shown_index.front()});
    return out;
  }

  std::vector<double> weights(shown.size());
  double total = 0.0;
  for (std::size_t i = 0; i < shown.size(); ++i) {
    weights[i] = std::max(0.0f, shown[i]->weight_);
    total += weights[i];
  }
  if (total <= 0.0) {
    std::fill(weights.begin(), weights.end(), 1.0);
    total = static_cast<double>(shown.size());
  }
  // Minimum share: 5% of the split, lowered when crowded (more than 20
  // visible children cannot each have 5%). A child below the floor is
  // pinned there and the rest rescale into what remains, so the floor is
  // an exact share rather than "5% of the pre-clamp total".
  const double minimum =
      std::min<double>(kMinRatio, 1.0 / static_cast<double>(shown.size()));
  std::vector<double> shares(shown.size(), 0.0);
  std::vector<bool> pinned(shown.size(), false);
  double remaining = 1.0;
  double sum_free = total;
  for (bool changed = true; changed && sum_free > 0.0;) {
    changed = false;
    for (std::size_t i = 0; i < shown.size(); ++i) {
      if (pinned[i])
        continue;
      if (remaining * weights[i] / sum_free < minimum) {
        pinned[i] = true;
        remaining -= minimum;
        sum_free -= weights[i];
        changed = true;
      }
    }
  }
  for (std::size_t i = 0; i < shown.size(); ++i) {
    if (pinned[i])
      shares[i] = minimum;
    else if (sum_free > 0.0)
      shares[i] = remaining * weights[i] / sum_free;
    else
      shares[i] = 1.0 / static_cast<double>(shown.size());
  }
  const bool row = direction_ == Split_direction::row;
  const float origin = row ? bounds.x : bounds.y;
  const float length = row ? bounds.w : bounds.h;
  const int pixels = static_cast<int>(std::max(0.0f, length));

  // Integer widths: floor each share, then hand the remainder to the
  // largest fractions. Contiguous edges follow from the widths, so there is
  // never a 1px gap or overlap between siblings.
  std::vector<int> widths(shown.size(), 0);
  std::vector<std::pair<double, std::size_t>> fractions;
  fractions.reserve(shown.size());
  int assigned = 0;
  for (std::size_t i = 0; i < shown.size(); ++i) {
    const double exact = static_cast<double>(pixels) * shares[i];
    widths[i] = static_cast<int>(std::floor(exact));
    assigned += widths[i];
    fractions.emplace_back(exact - static_cast<double>(widths[i]), i);
  }
  // Deterministic tie-break by index: equal fractions must hand the leftover
  // pixels to the same sibling everywhere (std::sort leaves equal keys in an
  // unspecified order), or the layout wobbles across standard libraries.
  std::sort(fractions.begin(), fractions.end(),
            [](const auto &a, const auto &b) {
              if (a.first != b.first)
                return a.first > b.first;
              return a.second < b.second;
            });
  for (int r = pixels - assigned; r > 0; --r)
    ++widths[fractions[(pixels - assigned - r) % fractions.size()].second];

  // A panel with zero pixels would silently disappear; steal one from the
  // widest sibling while the split is wide enough to give everyone a pixel.
  if (pixels >= static_cast<int>(shown.size())) {
    for (std::size_t i = 0; i < widths.size(); ++i) {
      if (widths[i] != 0)
        continue;
      std::size_t widest = 0;
      for (std::size_t j = 1; j < widths.size(); ++j) {
        if (widths[j] > widths[widest])
          widest = j;
      }
      if (widths[widest] < 2)
        break;
      --widths[widest];
      ++widths[i];
    }
  }

  out.reserve(shown.size());
  int edge = 0;
  for (std::size_t i = 0; i < shown.size(); ++i) {
    Rect child = bounds;
    if (row) {
      child.x = origin + static_cast<float>(edge);
      child.w = static_cast<float>(widths[i]);
    } else {
      child.y = origin + static_cast<float>(edge);
      child.h = static_cast<float>(widths[i]);
    }
    out.push_back({shown[i], child, shown_index[i]});
    edge += widths[i];
  }
  return out;
}

} // namespace otter::ui

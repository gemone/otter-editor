#include "ui/focus_manager.h"

#include <algorithm>

namespace otter::ui {

Panel *Focus_manager::register_panel(std::unique_ptr<Panel> panel) {
  if (!panel || find(panel->id()) != nullptr)
    return nullptr;
  Panel *raw = panel.get();
  panels_.push_back(std::move(panel));
  rebuild_view();
  if (focused_ == nullptr && raw->visible())
    apply_focus(raw);
  return raw;
}

std::unique_ptr<Panel> Focus_manager::unregister_panel(std::string_view id) {
  const auto it =
      std::find_if(panels_.begin(), panels_.end(),
                   [&](const auto &panel) { return panel->id() == id; });
  if (it == panels_.end())
    return nullptr;
  const bool was_focused = it->get() == focused_;
  const std::size_t slot = static_cast<std::size_t>(it - panels_.begin());
  Panel *replacement = nullptr;
  if (was_focused) {
    for (std::size_t step = 1; step < panels_.size(); ++step) {
      Panel *candidate = panels_[(slot + step) % panels_.size()].get();
      if (candidate->visible()) {
        replacement = candidate;
        break;
      }
    }
  }
  // Keep the outgoing panel alive until focus has moved: apply_focus derives
  // the transition's `from` id (and notifies the outgoing panel) through
  // focused_, so the object must outlive the erase. The moved-out owner IS
  // the return value: the caller picks the destruction point (the focus
  // migration below runs with the object alive; a caller executing on the
  // panel itself parks the return and destroys it outside the callback).
  std::unique_ptr<Panel> removed = std::move(*it);
  panels_.erase(it);
  rebuild_view();
  if (!was_focused)
    return removed;
  if (replacement != nullptr) {
    apply_focus(replacement);
  } else {
    // No visible replacement: focus becomes "nothing". Route through
    // apply_focus so the transition still fires on_focus_changed(false) and
    // the change hook reports the removed panel's id as `from`.
    apply_focus(nullptr);
  }
  return removed;
}

Panel *Focus_manager::find(std::string_view id) const {
  for (const auto &panel : panels_) {
    if (panel->id() == id)
      return panel.get();
  }
  return nullptr;
}

Panel *Focus_manager::find_by_kind(Widget_kind kind) const {
  for (const auto &panel : panels_) {
    if (panel->kind() == kind)
      return panel.get();
  }
  return nullptr;
}

Panel *Focus_manager::focus() const { return focused_; }

bool Focus_manager::set_focus(std::string_view id) {
  Panel *panel = find(id);
  if (panel == nullptr || !panel->visible())
    return false;
  apply_focus(panel);
  return true;
}

bool Focus_manager::focus_next() { return cycle(1); }

bool Focus_manager::focus_prev() { return cycle(-1); }

bool Focus_manager::cycle(int step) {
  if (panels_.empty())
    return false;
  std::size_t start = 0;
  if (focused_ != nullptr) {
    for (std::size_t i = 0; i < panels_.size(); ++i) {
      if (panels_[i].get() == focused_) {
        start = i;
        break;
      }
    }
  }
  const std::size_t count = panels_.size();
  // With a focus, the cycle starts just past it (the focus itself is the last
  // candidate, so a lone visible panel re-focuses itself). With NO focus,
  // "starts at the first visible one" (the header contract) means testing the
  // first registered panel first — offset 0, not 1 (which would skip it).
  const std::size_t begin = focused_ != nullptr ? 1 : 0;
  const std::size_t end = focused_ != nullptr ? count : count - 1;
  for (std::size_t offset = begin; offset <= end; ++offset) {
    const std::size_t index =
        (start + count + (step > 0 ? offset : count - offset)) % count;
    Panel *candidate = panels_[index].get();
    if (candidate->visible()) {
      apply_focus(candidate);
      return true;
    }
  }
  return false;
}

void Focus_manager::sync_focus_after_visibility_change() {
  if (focused_ != nullptr && focused_->visible())
    return;
  // With nothing focused there is no slot to advance from, so "the first
  // visible panel" is the whole contract. With a hidden focused panel, walk
  // forward from its slot (wrapping) exactly like unregister_panel, so focus
  // lands on the NEXT visible panel rather than the first registered one.
  if (focused_ == nullptr) {
    for (const auto &panel : panels_) {
      if (panel->visible()) {
        apply_focus(panel.get());
        return;
      }
    }
    apply_focus(nullptr);
    return;
  }
  std::size_t slot = 0;
  for (std::size_t i = 0; i < panels_.size(); ++i) {
    if (panels_[i].get() == focused_) {
      slot = i;
      break;
    }
  }
  for (std::size_t step = 1; step < panels_.size(); ++step) {
    Panel *candidate = panels_[(slot + step) % panels_.size()].get();
    if (candidate->visible()) {
      apply_focus(candidate);
      return;
    }
  }
  apply_focus(nullptr);
}

void Focus_manager::rebuild_view() {
  panels_view_.clear();
  panels_view_.reserve(panels_.size());
  for (const auto &panel : panels_)
    panels_view_.push_back(panel.get());
}

void Focus_manager::apply_focus(Panel *next) {
  if (next == focused_)
    return;
  Panel *previous = focused_;
  focused_ = next;
  if (previous != nullptr)
    previous->on_focus_changed(false);
  if (next != nullptr)
    next->on_focus_changed(true);
  if (change_hook_) {
    change_hook_(previous != nullptr ? previous->id() : std::string_view{},
                 next != nullptr ? next->id() : std::string_view{});
  }
}

} // namespace otter::ui

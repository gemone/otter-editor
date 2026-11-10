// Panel registry and focus. Focus is a panel id, never a modal state: the
// normal/insert state machine keeps running underneath while the keyboard
// belongs to (say) the file list, so returning to the editor needs no
// state restore.

#pragma once

#include <functional>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

#include "ui/panel.h"
#include "ui/widget.h"

namespace otter::ui {

class Focus_manager {
public:
  Focus_manager() = default;
  Focus_manager(const Focus_manager &) = delete;
  Focus_manager &operator=(const Focus_manager &) = delete;

  // Registration order defines the focus cycling order.
  Panel *register_panel(std::unique_ptr<Panel> panel);
  // Removes the panel; focus moves to the next visible one when it was
  // focused.
  void unregister_panel(std::string_view id);

  Panel *find(std::string_view id) const;
  Panel *find_by_kind(Widget_kind kind) const;
  std::span<Panel *const> all_panels() const { return panels_view_; }

  Panel *focus() const;
  // False for an unknown or hidden panel.
  bool set_focus(std::string_view id);
  // Cycle through VISIBLE panels in registration order; nothing focused
  // starts at the first visible one.
  bool focus_next();
  bool focus_prev();

  void set_change_hook(
      std::function<void(std::string_view, std::string_view)> hook) {
    change_hook_ = std::move(hook);
  }

  // A panel was hidden or shown: when the focused panel disappears, focus
  // moves to the next visible one.
  void sync_focus_after_visibility_change();

private:
  bool cycle(int step);
  void rebuild_view();
  void apply_focus(Panel *next);

  std::vector<std::unique_ptr<Panel>> panels_;
  std::vector<Panel *> panels_view_;
  Panel *focused_ = nullptr;
  std::function<void(std::string_view, std::string_view)> change_hook_;
};

} // namespace otter::ui

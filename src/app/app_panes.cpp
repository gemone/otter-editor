#include "app/app.h"
#include "app/progress.h"
#include "app/session.h"
#include "document/property.h"
#include "editor/wrap.h"
#include "file/file.h"
#include "file/operations.h"
#include "history/blake3.h"
#include "history/linear_history.h"
#include "history/paths.h"
#include "history/payload_store.h"
#include "history/transaction.h"
#include "keymap/default_bindings.h"
#include "log/log.h"
#include "lsp/features.h"
#include "lsp/position.h"
#include "platform/config.h"
#include "platform/file_stat.h"
#include "platform/heap.h"
#include "platform/mmap.h"
#include "platform/uri.h"
#include "render/render.h"
#include "script/loader.h"
#include "script/mode_manager.h"
#include "script/script.h"
#include "terminal/terminal_view.h"
#include "ui/bind_defaults.h"
#include "ui/editor_view.h"
#include "ui/file_tree_view.h"
#include "ui/list_view.h"
#include "ui/metrics.h"
#include "ui/output_view.h"
#include "ui/placeholder_view.h"
#include "ui/text_fit.h"
#include <cstdio>
#include <cstdlib>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <system_error>
#include <vector>

#include "app/app_internal.h"

namespace otter::app {
using namespace detail;

editor::Viewport &App::viewport() {
  // The body owns the live line cache; no caller runs before the panel
  // exists (constructor-end restore and tests both follow construction).
  return editor_view_->viewport();
}

// -- editor panes (C-w s / C-w v) -------------------------------------------

App::Editor_pane *App::pane_for_panel(ui::Panel *panel) const {
  if (panel == nullptr)
    return nullptr;
  for (const auto &pane : editor_panes_)
    if (pane->container == panel)
      return pane.get();
  return nullptr;
}

App::Editor_pane *App::pane_at(float x, float y) const {
  return pane_for_panel(panel_at(x, y));
}

std::optional<std::size_t> App::pane_index_of_tab(std::uint64_t tab_id) const {
  const auto find_in =
      [tab_id](const Editor_pane *pane) -> std::optional<std::size_t> {
    if (pane == nullptr)
      return std::nullopt;
    for (std::size_t i = 0; i < pane->tabs.size(); ++i)
      if (pane->tabs[i]->id == tab_id)
        return i;
    return std::nullopt;
  };
  if (auto found = find_in(focused_editor_pane()))
    return found;
  for (const auto &pane : editor_panes_)
    if (auto found = find_in(pane.get()))
      return found;
  return std::nullopt;
}

App::Editor_pane *App::focused_editor_pane() const {
  if (Editor_pane *pane = pane_for_panel(focus_manager_.focus()))
    return pane;
  // Focus sits on a non-editor panel: the last focused editor still owns
  // the body commands (scroll keys, IME anchors) they address.
  if (focused_pane_ != nullptr)
    return focused_pane_;
  return editor_panes_.empty() ? nullptr : editor_panes_.front().get();
}

App::Editor_pane &App::primary_pane() const { return *editor_panes_.front(); }

ui::Editor_view &App::active_editor_view() {
  Editor_pane *pane = focused_editor_pane();
  return *(pane != nullptr ? pane->view : editor_view_);
}

void App::sync_focused_pane_slot() {
  Editor_pane *pane = pane_for_panel(focus_manager_.focus());
  if (pane == nullptr)
    return;
  focused_pane_ = pane;
  if (Tab *tab = pane->tab())
    tab->editor.set_active_view(pane->view_slot);
}

void App::sync_editor_focus() {
  sync_focused_pane_slot(); // the slot-only half resolves the pane + view
  Editor_pane *pane = focused_pane_;
  if (pane == nullptr)
    return;
  Tab *next = pane->tab();
  if (next == nullptr)
    return;
  next->editor.set_active_view(pane->view_slot);
  if (next == syntax_tab_)
    return;
  // Focus moved to a pane showing another buffer: the single live parse moves
  // with it.
  if (syntax_tab_ != nullptr)
    syntax_.park(syntax_tab_->id, syntax_tab_->doc);
  syntax_tab_ = next;
  open_syntax_for(*next);
  if (script_)
    script_->set_focused_doc(&next->doc);
  update_title();
  search_.highlights_dirty = true;
  layout_dirty_ = true;
}

void App::rebind_editor_panes(bool force) {
  for (auto &pane : editor_panes_) {
    Tab *t = pane->tab();
    if (t == nullptr)
      continue;
    // An already-bound pane keeps its live state: attach() drops the
    // line/wrap caches and resets the scroll to the parked anchor, which
    // would throw away a sibling pane's position even when nothing changed
    // for it. finish_buffer_swap and session restore pass force=true (the
    // same Document streams new bytes; restored anchors must land even
    // though the open pass already attached the view).
    if (!force && pane->view->is_bound_to(t->doc, t->editor, pane->view_slot))
      continue;
    // A pane's slot id is per VIEW and per TAB: the tab may never have
    // shown this pane, so the slot is created from its home caret here.
    t->editor.ensure_view(pane->view_slot);
    // Every slot reads its own pane's map (park_editor_panes keeps it
    // current; the session restore writes it before this attach). No
    // second scroll truth on the tab.
    editor::Visual_row anchor{};
    if (auto it = pane->scroll_by_tab.find(t->id);
        it != pane->scroll_by_tab.end()) {
      anchor = it->second;
    }
    pane->view->attach(t->doc, t->editor, pane->view_slot, anchor);
    pane->search_highlight_first_line = static_cast<std::size_t>(-1);
  }
  sync_focused_pane_slot();
}

void App::park_editor_panes() {
  for (auto &pane : editor_panes_) {
    if (Tab *t = pane->tab())
      pane->scroll_by_tab[t->id] = pane->view->scroll_anchor();
  }
}

void App::for_each_pane_view(const std::function<void(ui::Editor_view &)> &fn) {
  for (const auto &pane : editor_panes_)
    fn(*pane->view);
}

void App::clone_view_config(ui::Editor_view &dst) {
  dst.set_padding(editor_view_->padding());
  dst.set_wrap_enabled(editor_view_->wrap_enabled());
  dst.set_tab_width(editor_view_->tab_width());
  dst.set_whitespace(editor_view_->whitespace());
  dst.set_caret_style(editor_view_->caret_style());
}

App::Editor_pane *App::build_editor_pane(const std::string &id,
                                         editor::Editor::View_id slot,
                                         document::Document &doc,
                                         editor::Editor &editor) {
  auto view = std::make_unique<ui::Editor_view>(doc, editor, slot);
  ui::Editor_view *view_ptr = view.get();
  clone_view_config(*view_ptr);
  auto panel = std::make_unique<ui::Panel>(id, std::move(view));
  ui::Panel *container = focus_manager_.register_panel(std::move(panel));
  if (container == nullptr)
    return nullptr; // caller rolls back its own split/seed bookkeeping
  auto pane = std::make_unique<Editor_pane>();
  pane->id = id;
  pane->pane_no = ++next_pane_no_;
  pane->container = container;
  pane->view = view_ptr;
  pane->view_slot = slot;
  editor_panes_.push_back(std::move(pane));
  return editor_panes_.back().get();
}

App::Editor_pane *App::create_editor_pane(const std::string &id,
                                          editor::Editor::View_id slot) {
  Tab *seed = tabs_.empty() ? nullptr : tabs_.front().get();
  if (seed == nullptr) {
    free_view_slots_.push_back(slot);
    return nullptr;
  }
  Editor_pane *pane = build_editor_pane(id, slot, seed->doc, seed->editor);
  if (pane == nullptr) {
    // Duplicate id (otter.session.restore run twice): the Panel died inside
    // register_panel; refuse and return the slot to the free list instead of
    // burning the id (a high orphan slot inflates every shown tab's views_).
    status_notice_ = "A pane with this id already exists";
    free_view_slots_.push_back(slot);
    return nullptr;
  }
  return pane;
}

void App::split_editor_pane(ui::Split_direction direction, bool new_first) {
  if (blocked_in_render("split panes"))
      return;
  Editor_pane *source = focused_editor_pane();
  if (source == nullptr)
    return;
  constexpr std::size_t kMaxEditorPanes = 16;
  if (editor_panes_.size() >= kMaxEditorPanes) {
    status_notice_ = "Too many editor panes";
    return;
  }
  constexpr std::size_t kMaxSplitDepth = 8;
  if (panel_layout_.depth() >= kMaxSplitDepth) {
    status_notice_ = "Split nesting too deep";
    return;
  }
  // Minimum usable pane before the split: 20 characters wide (side by side)
  // or four text rows (stacked). A window that cannot host two usable panes
  // refuses instead of squeezing both into unusable slivers.
  const ui::Rect &rect = source->container->rect();
  // An empty rect means the layout has not run yet (a command issued before
  // the first geometry pass): allow the split and let the next pass size it.
  if (!rect.empty() && direction == ui::Split_direction::row &&
      rect.w < 160.0f) {
    status_notice_ = "Window too narrow to split";
    return;
  }
  const float row_h = backend_ != nullptr ? backend_->line_height() : 16.0f;
  if (!rect.empty() && direction == ui::Split_direction::column &&
      rect.h < 4.0f * row_h) {
    status_notice_ = "Window too short to split";
    return;
  }

  // The layout split FIRST: the id comes from a monotonic serial, so a
  // duplicate registration cannot follow a successful split, and a failed
  // split leaves no half-built pane to roll back.
  const std::string id = "editor-" + std::to_string(next_editor_pane_serial_++);
  if (!panel_layout_.split_leaf(source->id, id, direction, new_first)) {
    status_notice_ = "Cannot split this editor pane";
    return;
  }
  // The slot comes from the free list (a closed pane's id is reused); the
  // copied tab list below re-clones the state so a reused id cannot
  // resurrect a dead pane's caret.
  const editor::Editor::View_id slot = allocate_pane_view_slot();
  Tab &t = tab();
  // View configuration is a view setting: the new pane starts with the
  // primary body's current padding/wrap/markers (the Lua knobs address the
  // primary body, so panes created later inherit its configuration).
  Editor_pane *pane = build_editor_pane(id, slot, t.doc, t.editor);
  if (pane == nullptr) {
    // Unreachable with the serial id, but a failed registration must roll
    // the layout split back instead of leaving a leaf without a panel.
    static_cast<void>(panel_layout_.remove_leaf(id));
    free_view_slots_.push_back(slot);
    status_notice_ = "Cannot split this editor pane";
    return;
  }
  // The split carries ONLY the active tab (ruling 2026-12-06): the new
  // pane starts where the source's keyboard is — a fresh :split — and the
  // two groups diverge from there. The rest of the source's group stays.
  pane->tabs.assign_single(source->tabs.entries[source->tabs.active]);
  // The carried tab starts the reused slot from the SOURCE pane's current
  // view state (a stale tombstone must not resurface).
  for (Tab *shown : pane->tabs)
    shown->editor.copy_view_state(source->view_slot, slot);
  // The new pane shows the same top row as the source (spec: inherit the
  // current cursor and scroll position).
  pane->scroll_by_tab[t.id] = source->view->scroll_anchor();
  layout_dirty_ = true;
  search_.highlights_dirty = true;
  // Focus moves to the new pane: the hook makes its slot the active one
  // (already active here) and the keyboard follows.
  focus_manager_.set_focus(id);
  status_notice_ = direction == ui::Split_direction::row
                       ? (new_first ? "Split left" : "Split right")
                       : (new_first ? "Split up" : "Split down");
}

void App::close_focused_editor_pane() {
  if (blocked_in_render("close a pane"))
      return;
  Editor_pane *pane = focused_editor_pane();
  if (pane == nullptr || editor_panes_.size() <= 1) {
    status_notice_ = "Cannot close the last editor pane";
    return;
  }
  if (pane->view_slot == 0) {
    // The primary pane CAN close (ruling 2026-12-06): the anchors are the
    // SHELL's -- the vector front (primary_pane()), editor_view_ and
    // editor_container_ -- so the next pane's whole shell takes the front
    // and the closing contents run the normal close path from the other
    // slot. No view state moves: tab lists and view slots travel with
    // their shell; ids, the layout leaf and the focus follow.
    std::swap(editor_panes_[0], editor_panes_[1]);
    editor_view_ = editor_panes_[0]->view;
    editor_container_ = editor_panes_[0]->container;
    pane = editor_panes_[1].get(); // the closing shell; rescanned below
  }
  std::size_t index = 0;
  for (std::size_t i = 0; i < editor_panes_.size(); ++i)
    if (editor_panes_[i].get() == pane) {
      index = i;
      break;
    }
  Editor_pane *neighbour =
      editor_panes_[index + 1 < editor_panes_.size() ? index + 1 : index - 1]
          .get();
  // A pane close drops the pane's tabs. Refuse when that would silently
  // throw away bytes no other pane shows: the user must close those tabs
  // through the normal dirty-close card first.
  const std::vector<Tab *> closing_tabs = pane->tabs.entries;
  const auto held_elsewhere = [&](const Tab *tab) {
    for (const auto &candidate : editor_panes_) {
      if (candidate.get() == pane)
        continue;
      for (Tab *held : candidate->tabs)
        if (held == tab)
          return true;
    }
    return false;
  };
  for (Tab *tab : closing_tabs) {
    if (held_elsewhere(tab))
      continue;
    if (unsaved(*tab) || tab->editor.has_pending_edit_job() ||
        save_in_flight_for(*tab)) {
      status_notice_ = "Pane has unsaved tabs — close them first";
      return;
    }
  }
  // The pane record dies with the vector erase below; capture everything the
  // cleanup needs first — including the keep/drop classification, so no
  // step after the erase compares against the dangling `pane` pointer.
  const std::string pane_id = pane->id;
  const editor::Editor::View_id freed_slot = pane->view_slot;
  const std::uint64_t dead_pane_no = pane->pane_no;
  ui::Editor_view *dead_view = pane->view;
  std::vector<Tab *> dying_tabs;
  for (Tab *tab : closing_tabs)
    if (!held_elsewhere(tab))
      dying_tabs.push_back(tab);
  // Move focus BEFORE the panel dies: unregister would otherwise migrate it
  // to an arbitrary visible panel.
  focus_manager_.set_focus(neighbour->id);
  panel_layout_.remove_leaf(pane_id);
  std::unique_ptr<ui::Panel> dead = focus_manager_.unregister_panel(pane_id);
  editor_panes_.erase(editor_panes_.begin() +
                      static_cast<std::ptrdiff_t>(index));
  free_view_slots_.push_back(freed_slot);
  if (focused_pane_ == pane)
    focused_pane_ = neighbour;
  if (mouse_pane_ == pane)
    mouse_pane_ = nullptr;
  if (scrollbar_view_ == dead_view)
    scrollbar_view_ = nullptr;
  // Buffers only this pane showed die with it (a shared buffer survives in
  // the panes that still show it). destroy_tab_entry carries the full
  // identity cleanup (watcher/reopen, buffer close, caches, anchors, live
  // parse, registry erase) so this copy cannot drift from teardown_tab's.
  for (Tab *tab : dying_tabs)
    destroy_tab_entry(*tab, /*record_recently_closed=*/true,
                      /*close_live_parse=*/true, /*remove_registry=*/true);
  // Closed panes' cache rows key on a pane_no that is never reused, so no
  // invalidation path can ever match them again: drop them here.
  for (auto it = syntax_cache_.begin(); it != syntax_cache_.end();) {
    if (it->first.pane_no == dead_pane_no)
      it = syntax_cache_.erase(it);
    else
      ++it;
  }
  // The command may run inside a Lua callback: park the panel and let the
  // frame seam destroy it outside every script entry point.
  if (dead)
    panel_graveyard_.push_back(std::move(dead));
  if (tabs_.empty())
    open_fresh_tab(Tab_origin::refill);
  save_session();
  layout_dirty_ = true;
  search_.highlights_dirty = true;
  status_notice_ = "Pane closed";
}

// The dashboard-resume teardown: back to the constructor's shape — one
// primary pane, one clean untitled tab, the default layout and panel
// visibility. Closes run through the public seam so hooks, watcher and job
// cleanup fire; false when a hook vetoed (the resume aborts — a
// mid-teardown veto leaves the earlier closes standing, reported honestly).
bool App::teardown_to_fresh_state() {
  end_seam_drag();
  // Extra panes collapse first: each close drops its tabs through the same
  // seam; their dirty state was answered by the caller's card.
  while (editor_panes_.size() > 1) {
    const std::size_t before = editor_panes_.size();
    Editor_pane *extra = nullptr;
    for (const auto &pane : editor_panes_)
      if (pane->view_slot != 0) {
        extra = pane.get();
        break;
      }
    if (extra == nullptr)
      return false;
    if (!focus_manager_.set_focus(extra->id))
      return false;
    close_focused_editor_pane();
    if (editor_panes_.size() >= before)
      return false; // refused: the resume aborts
  }
  if (!focus_manager_.set_focus(primary_pane().id))
    return false;
  // Tabs close through the public seam (hook vetoes abort the resume).
  while (primary_pane().tabs.size() > 1)
    if (!close_tab(0))
      return false;
  Tab *last = primary_pane().tabs.front();
  if (last->session.has_path() || unsaved(*last)) {
    if (!close_tab(0))
      return false; // the refill invariant seeds the fresh untitled
  }
  set_panel_visible("files", true);
  set_panel_visible("terminal", false);
  set_panel_visible("output", false);
  // Through the guarded seam: a replaced tree that omits a lazily docked
  // panel must clear its placement latch and hide it, or the next toggle
  // would show a panel with no leaf.
  set_panel_layout(make_default_panel_layout());
  return true;
}

App::Editor_pane *App::pane_for_tab(std::uint64_t tab_id) const {
  for (const auto &pane : editor_panes_)
    for (Tab *tab : pane->tabs)
      if (tab->id == tab_id)
        return pane.get();
  return nullptr;
}

editor::Editor::View_id App::allocate_pane_view_slot() {
  // Closed panes return their slot to the free list (bounded arena); a
  // reused id is a tombstone in every tab's editor until the next
  // ensure_view/copy_view_state refills it.
  if (!free_view_slots_.empty()) {
    const editor::Editor::View_id slot = free_view_slots_.back();
    free_view_slots_.pop_back();
    return slot;
  }
  return next_view_slot_++;
}

void App::invalidate_syntax_cache(std::uint64_t tab_id) {
  for (const auto &pane : editor_panes_)
    syntax_cache_.erase({pane->pane_no, tab_id});
}

std::size_t App::parked_anchor_count() const {
  std::size_t total = 0;
  for (const auto &pane : editor_panes_)
    total += pane->scroll_by_tab.size();
  return total;
}

void App::sync_viewport_group() {
  Editor_pane *src = focused_editor_pane();
  if (src == nullptr || src->tab() == nullptr || src->container == nullptr)
    return;
  const editor::Visual_row anchor = src->view->scroll_anchor();
  for (const auto &pane : editor_panes_) {
    if (pane.get() == src || pane->container == nullptr ||
        !pane->container->visible() || pane->container->rect().empty() ||
        pane->tab() != src->tab())
      continue;
    pane->view->set_scroll_anchor(anchor);
    pane->scroll_by_tab[src->tab()->id] = anchor;
  }
}

void App::focus_next_editor_pane() {
  if (editor_panes_.size() <= 1)
    return;
  Editor_pane *current = focused_editor_pane();
  std::size_t index = 0;
  for (std::size_t i = 0; i < editor_panes_.size(); ++i)
    if (editor_panes_[i].get() == current) {
      index = i;
      break;
    }
  const std::size_t next = (index + 1) % editor_panes_.size();
  focus_manager_.set_focus(editor_panes_[next]->id);
}

bool App::move_tab_to_pane(std::size_t index, std::string_view target_pane,
                           std::size_t at) {
  if (blocked_in_render("move tabs"))
      return false;
  Editor_pane *src = focused_editor_pane();
  if (src == nullptr || index >= src->tabs.size())
    return false;
  Editor_pane *dst = nullptr;
  for (const auto &pane : editor_panes_)
    if (pane->id == target_pane) {
      dst = pane.get();
      break;
    }
  if (dst == nullptr)
    return false;
  Tab *tab = src->tabs[index];
  // Park the outgoing anchors before the lists move (a drag drop counts
  // as an explicit switch; the outgoing tab keeps its parked position).
  park_active_tab();
  if (dst == src) {
    // Same pane: reorder. `at` is the insertion index AFTER removal; the
    // moved tab becomes active (activate_tab owns the flip AND the
    // outgoing parse park — setting the index first would make the
    // outgoing equal the incoming and skip the park).
    at = std::min(at, src->tabs.size());
    src->tabs.reorder(index, at);
    activate_tab(at); // full surface rewiring (syntax/LSP/hooks)
    note_session_change();
    return true;
  }
  // Remove from the source pane (a shared buffer stays alive in the panes
  // that still show it).
  src->tabs.erase_at(index);
  // A destination that already shows the buffer just activates that view;
  // otherwise the tab is inserted at the drop index (which selects it).
  if (const std::size_t held = dst->tabs.index_of_ptr(tab);
      held != Pane_tabs::npos) {
    dst->tabs.active = held;
  } else {
    dst->tabs.insert_at(tab, at);
  }
  if (src->tabs.empty()) {
    // The source ran out of tabs: refill (primary/last pane) or close it.
    refill_or_close_emptied_pane(*src);
  }
  focus_manager_.set_focus(dst->id);
  if (!dst->tabs.empty())
    activate_tab(std::min(dst->tabs.active, dst->tabs.size() - 1));
  note_session_change();
  return true;
}

// An emptied pane either refills (primary or last pane: the shell anchors
// editor_view_/editor_container_/session home on them) or closes. Both
// drag-out paths route through this seam so the primary pane is never left
// without a live tab.
void App::refill_or_close_emptied_pane(Editor_pane &pane) {
  focus_manager_.set_focus(pane.id);
  if (pane.view_slot == 0 || editor_panes_.size() == 1) {
    // The primary pane never closes: a fresh untitled buffer takes over.
    open_fresh_tab(Tab_origin::refill);
    return;
  }
  close_focused_editor_pane();
}

void App::split_with_tab(Tab *tab, ui::Split_direction direction,
                         bool new_first) {
  Editor_pane *src = focused_editor_pane();
  if (src == nullptr || tab == nullptr)
    return;
  std::size_t index = src->tabs.size();
  for (std::size_t i = 0; i < src->tabs.size(); ++i)
    if (src->tabs[i] == tab) {
      index = i;
      break;
    }
  if (index == src->tabs.size())
    return;
  // Park before the split copies the lists (the outgoing tab keeps its
  // live anchor; the split itself must not scroll anything).
  park_active_tab();
  const std::size_t before = editor_panes_.size();
  split_editor_pane(direction, new_first);
  if (editor_panes_.size() <= before)
    return; // refused (size/depth)
  Editor_pane *dst = focused_editor_pane();
  if (dst == nullptr || dst == src)
    return;
  // The split copied src's list; the new pane keeps only the dragged tab.
  src->tabs.erase_at(index);
  dst->tabs.assign_single(tab);
  // The split copied the whole list and cloned every tab's view state into
  // the new slot; the new pane keeps only the dragged tab. Tombstone the
  // orphans' cloned slot entries so a later slot reuse cannot resurrect a
  // stale caret from this drag (destroy_view leaves an empty slot that
  // ensure_view refills from the home state).
  for (Tab *orphan : src->tabs)
    if (orphan != tab)
      orphan->editor.destroy_view(dst->view_slot);
  if (src->tabs.empty()) {
    // The source ran out of tabs: refill (primary/last pane) or close it.
    refill_or_close_emptied_pane(*src);
  }
  focus_manager_.set_focus(dst->id);
  activate_tab(0);
  note_session_change();
}

App::Tab_drop_target App::tab_drop_target_at(float x, float y) const {
  Tab_drop_target out;
  if (!tab_drag_.armed || !tab_drag_.dragging)
    return out;
  Editor_pane *src = nullptr;
  for (const auto &candidate : editor_panes_)
    if (candidate->id == tab_drag_.pane_id)
      src = candidate.get();
  if (src == nullptr)
    return out; // the arming pane died mid-drag
  Editor_pane *target = pane_at(x, y);
  if (src == nullptr || target == nullptr || target->container == nullptr)
    return out;
  const ui::Rect &rect = target->container->rect();
  if (rect.empty() || !rect.contains(x, y))
    return out;
  const float strip_h = std::min(rect.h, ui::kTabBarHeight);
  const bool on_strip = y < rect.y + strip_h;
  out.pane = target;
  if (target == src) {
    if (!on_strip)
      return out; // a same-pane drop outside the strip is a no-op
    // Reorder: insert before the first tab whose centre is right of x.
    std::size_t at = src->tabs.size();
    float line_x = rect.x;
    const ui::Tab_bar_geometry geo = tab_bar_geometry(*src);
    for (const ui::Tab_bar_entry &entry : geo.entries) {
      if (x < entry.tab.x + entry.tab.w * 0.5f) {
        at = entry.index;
        line_x = entry.tab.x;
        break;
      }
      line_x = entry.tab.x + entry.tab.w;
    }
    out.kind = Tab_drop_target::Kind::reorder;
    out.index = at;
    out.preview = ui::Rect{line_x - 1.0f, rect.y, 2.0f, strip_h};
    return out;
  }
  if (on_strip) {
    out.kind = Tab_drop_target::Kind::move;
    out.preview = rect;
    return out;
  }
  // Another pane's body: the outer 20% of an edge creates a split with the
  // dragged tab; the middle moves the tab into the target pane.
  const float fx = (x - rect.x) / rect.w;
  const float fy = (y - rect.y) / rect.h;
  constexpr float kEdge = 0.2f;
  if (fx <= kEdge) {
    out.kind = Tab_drop_target::Kind::split_left;
    out.preview = ui::Rect{rect.x, rect.y, rect.w * 0.5f, rect.h};
  } else if (fx >= 1.0f - kEdge) {
    out.kind = Tab_drop_target::Kind::split_right;
    out.preview =
        ui::Rect{rect.x + rect.w * 0.5f, rect.y, rect.w * 0.5f, rect.h};
  } else if (fy <= kEdge) {
    out.kind = Tab_drop_target::Kind::split_up;
    out.preview = ui::Rect{rect.x, rect.y, rect.w, rect.h * 0.5f};
  } else if (fy >= 1.0f - kEdge) {
    out.kind = Tab_drop_target::Kind::split_down;
    out.preview =
        ui::Rect{rect.x, rect.y + rect.h * 0.5f, rect.w, rect.h * 0.5f};
  } else {
    out.kind = Tab_drop_target::Kind::move;
    out.preview = rect;
  }
  return out;
}

void App::draw_tab_drop_preview(render::Backend &backend) {
  const Tab_drop_target target = tab_drop_target_at(pointer_x_, pointer_y_);
  if (target.kind == Tab_drop_target::Kind::none)
    return;
  const render::Color accent = ui::resolve_color(
      &applied_theme_.styles, "panel.focus", ui::kPanelFocusAccent);
  if (target.kind == Tab_drop_target::Kind::reorder) {
    backend.draw_rect(target.preview.x, target.preview.y, target.preview.w,
                      target.preview.h, accent);
    return;
  }
  // A translucent wash plus a 2px outline marks the move/split landing area.
  backend.draw_rect(target.preview.x, target.preview.y, target.preview.w,
                    target.preview.h,
                    render::Color{accent.r, accent.g, accent.b, 48});
  constexpr float kBorder = 2.0f;
  backend.draw_rect(target.preview.x, target.preview.y, target.preview.w,
                    kBorder, accent);
  backend.draw_rect(target.preview.x,
                    target.preview.y + target.preview.h - kBorder,
                    target.preview.w, kBorder, accent);
  backend.draw_rect(target.preview.x, target.preview.y, kBorder,
                    target.preview.h, accent);
  backend.draw_rect(target.preview.x + target.preview.w - kBorder,
                    target.preview.y, kBorder, target.preview.h, accent);
}

void App::drop_tab_drag(float x, float y) {
  if (!tab_drag_.armed)
    return;
  Editor_pane *src = nullptr;
  for (const auto &candidate : editor_panes_)
    if (candidate->id == tab_drag_.pane_id)
      src = candidate.get();
  if (src == nullptr)
    return; // the arming pane died mid-drag: the drag is void
  if (src == nullptr)
    return;
  std::size_t index = src->tabs.size();
  for (std::size_t i = 0; i < src->tabs.size(); ++i)
    if (src->tabs[i]->id == tab_drag_.tab_id) {
      index = i;
      break;
    }
  if (index == src->tabs.size())
    return;
  Tab *tab = src->tabs[index];
  const Tab_drop_target target = tab_drop_target_at(x, y);
  switch (target.kind) {
  case Tab_drop_target::Kind::none:
    return;
  case Tab_drop_target::Kind::reorder: {
    std::size_t at = target.index;
    if (at > index)
      --at; // original-list insertion -> after-removal index
    move_tab_to_pane(index, src->id, at);
    return;
  }
  case Tab_drop_target::Kind::move:
    move_tab_to_pane(index, target.pane->id, target.pane->tabs.size());
    return;
  case Tab_drop_target::Kind::split_left:
    split_with_tab(tab, ui::Split_direction::row, /*new_first=*/true);
    return;
  case Tab_drop_target::Kind::split_right:
    split_with_tab(tab, ui::Split_direction::row, /*new_first=*/false);
    return;
  case Tab_drop_target::Kind::split_up:
    split_with_tab(tab, ui::Split_direction::column, /*new_first=*/true);
    return;
  case Tab_drop_target::Kind::split_down:
    split_with_tab(tab, ui::Split_direction::column, /*new_first=*/false);
    return;
  }
}

void App::focus_editor_pane_dir(Pane_focus_dir dir) {
  Editor_pane *source = focused_editor_pane();
  if (source == nullptr || source->container == nullptr)
    return;
  const ui::Rect &from = source->container->rect();
  if (from.empty())
    return;
  const float from_cx = from.x + from.w * 0.5f;
  const float from_cy = from.y + from.h * 0.5f;
  Editor_pane *best = nullptr;
  float best_score = 0.0f;
  for (const auto &pane : editor_panes_) {
    if (pane.get() == source || pane->container == nullptr ||
        !pane->container->visible() || pane->container->rect().empty())
      continue;
    const ui::Rect &rect = pane->container->rect();
    const float cx = rect.x + rect.w * 0.5f;
    const float cy = rect.y + rect.h * 0.5f;
    bool in_dir = false;
    float primary = 0.0f;
    switch (dir) {
    case Pane_focus_dir::left:
      in_dir = cx < from_cx;
      primary = from_cx - cx;
      break;
    case Pane_focus_dir::right:
      in_dir = cx > from_cx;
      primary = cx - from_cx;
      break;
    case Pane_focus_dir::up:
      in_dir = cy < from_cy;
      primary = from_cy - cy;
      break;
    case Pane_focus_dir::down:
      in_dir = cy > from_cy;
      primary = cy - from_cy;
      break;
    }
    if (!in_dir || primary <= 1.0f)
      continue;
    const float cross =
        dir == Pane_focus_dir::left || dir == Pane_focus_dir::right
            ? std::abs(cy - from_cy)
            : std::abs(cx - from_cx);
    // Straight-ahead beats diagonal: the cross-axis distance weighs double.
    const float score = primary + 2.0f * cross;
    if (best == nullptr || score < best_score) {
      best = pane.get();
      best_score = score;
    }
  }
  if (best != nullptr)
    focus_manager_.set_focus(best->id);
}

void App::wire_tab(Tab &t) {
  t.editor.set_journal_payload_cache_bytes(history_cache_bytes_);
  // (B3, ruling 7) The indent ask-point answers along the focused mode
  // stack; no engine, nil or an error → -1 → the Editor's built-in default
  // (copy the previous line's blanks).
  t.editor.set_indent_provider([this, doc = &t.doc](std::size_t line,
                                                    std::size_t prev_line) {
    return script_ == nullptr ? -1
                              : script_->indent_columns(*doc, line, prev_line);
  });
  // The listener names its own tab by address. The editor body's caches
  // belong to the ACTIVE view and are guarded; the per-buffer pieces (the
  // LSP didChange and the mergeable hook) always run. A background tab has
  // no line cache of its own any more: the next attach() rebinds the body
  // and drops the old window, so there is nothing to invalidate here.
  t.doc.set_change_listener([this, &t](const document::Change &c) {
    // Other views of this buffer (split panes) ride the change: their byte
    // cursors shift with the edit while the active view is already updated
    // by the edit path.
    t.editor.adjust_inactive_views(c);
    invalidate_syntax_cache(t.id); // the cached spans describe old bytes
    const bool active = &t == &tab();
    if (active) {
      // Every pane showing this tab owns a line cache and a wrap cache over
      // the same document; all of them see the edit before anything queries
      // line text again.
      for (const auto &pane : editor_panes_)
        if (pane->tab() == &t)
          pane->view->on_document_change(c);
      syntax_.consume(c, t.doc);
    }
    lsp_.on_document_changed(t.doc);
    // The document changed under the search: mark the stored offsets stale
    // and let the idle deadline re-scan (a burst of typing must not restart
    // the whole-document scan once per keystroke). The visible window's
    // highlights are repainted from the live bytes on the next frame (draw()
    // honours search_.highlights_dirty before it paints), so they never lag
    // the edit — and the flag collapses a burst of sub-edits into one scan.
    // NO jump here: a pending selection would close the editor's undo group
    // mid-batch.
    if (active) {
      search_jump_pending_ = false;
      search_jump_record_ = false;
      if (search_.query) {
        // Re-arm on every edit: the rescan must wait for the typing to STOP
        // (arming once would rescan mid-burst, once per window). A clock
        // read per sub-edit is noise beside the edit itself.
        search_.rescan_due = std::chrono::steady_clock::now() +
                             std::chrono::milliseconds(search_.rescan_delay_ms);
        search_.highlights_dirty = true;
      }
    }
    // // The mergeable edit hook (ruling 4): no arguments, once per frame.
    if (script_)
      script_->hooks().queue("on_text_change");
  });
}

std::optional<std::size_t> App::index_of_tab(std::uint64_t id) const {
  for (std::size_t i = 0; i < tabs_.size(); ++i)
    if (tabs_[i]->id == id)
      return i;
  return std::nullopt;
}

// The identity compare the single-document open_document_is made:
// equivalent() first, so a relative session path, a symlink or a Windows
// 8.3 alias still match; the lexical absolute forms only when the target is
// already gone (or the compare failed for another reason).
std::vector<Tab *> App::tabs_holding(const std::filesystem::path &path) const {
  std::vector<Tab *> out;
  const std::string want = watch_key(path);
  for (const auto &t : tabs_) {
    if (!t->session.has_path())
      continue;
    const std::filesystem::path open(t->session.path());
    // The common case first (same spelling): a string compare, no syscalls.
    if (!want.empty() && watch_key(open) == want) {
      out.push_back(t.get());
      continue;
    }
    // The identity compare resolves symlinks, Windows 8.3 aliases and other
    // spellings of one file.
    std::error_code ec;
    if (std::filesystem::equivalent(open, path, ec))
      out.push_back(t.get());
  }
  return out;
}

Tab *App::find_tab_by_path(const std::string &path) const {
  const auto holders = tabs_holding(std::filesystem::path(path));
  return holders.empty() ? nullptr : holders.front();
}

Tab *App::find_tab_by_key(const std::string &key) const {
  if (key.empty())
    return nullptr;
  for (const auto &candidate : tabs_)
    if (candidate->session.has_path() &&
        watch_key(std::filesystem::path(candidate->session.path())) == key)
      return candidate.get();
  return nullptr;
}

// Async LSP responses re-find their requesting tab by this: the monotonic
// id outlives switches, and a closed tab's id never resolves again (the
// latch dies with the Tab object, so a close needs no cleanup pass).
Tab *App::find_tab_by_id(const std::uint64_t id) const {
  for (const auto &candidate : tabs_)
    if (candidate->id == id)
      return candidate.get();
  return nullptr;
}

// A rename/move on disk of an open file: every tab holding it adopts the
// new name and the watch registration moves. True when the ACTIVE tab was
// among them (the title and status line follow).
bool App::tabs_follow_rename(const std::vector<Tab *> &holders,
                             const std::filesystem::path &old_path,
                             const std::string &new_text) {
  if (holders.empty())
    return false;
  const Tab *active = &tab();
  bool active_followed = false;
  for (Tab *holder : holders) {
    // The registration was made under the tab's own spelling of the name
    // (an alias may differ from the operation's).
    unwatch_key(watch_key(std::filesystem::path(holder->session.path())));
    holder->session.adopt(new_text);
    active_followed |= holder == active;
  }
  rewatch_path(path_string(old_path).value_or(std::string{}), new_text);
  note_session_change();
  return active_followed;
}

bool App::any_tab_busy() const {
  for (const auto &t : tabs_)
    if (t->editor.has_pending_edit_job())
      return true;
  return false;
}

bool App::save_in_flight_for(const Tab &t) const {
  return save_ != nullptr && save_->owner == &t;
}

bool App::reload_blocked() const {
  return tab_busy(active_tab_index()) || active_streaming_edit();
}

// A close cannot touch this tab yet: the ACTIVE tab adds its streaming edit
// (a paste or replay drives the shared surfaces) to a background tab's cut
// job or save. Byte-for-byte the guard close_tab and the discard answer
// applied inline before this helper existed.
bool App::close_blocked(std::size_t index) const {
  return index == active_tab_index() ? reload_blocked() : tab_busy(index);
}

bool App::load_file(const std::string &path) {
  // The active tab's progressive paste (and its queued input, the replay
  // of a big jump) is driven by the ACTIVE editor: switching away from it
  // would replay the old buffer's queued keys into the new one. Refuse
  // until it drains, like the single-document flow did. A cut job or a
  // save is no obstacle: each keeps writing its own buffer.
  if (refuse_if_streaming())
    return false;
  // Content takes the window: any open path that reaches load_file while
  // the startup dashboard owns the layout (file manager, fuzzy, recent
  // files, drag-drop) first hands the window back to the default tree.
  // Without this, the file loads into an invisible tab behind the dashboard
  // while the focus moves to the hidden editor — the window looks frozen
  // (the field report). The resume batch clears the flag before its seed
  // loads, so it never takes this branch mid-apply.
  if (dashboard_active_)
    exit_dashboard_to_default();
  // A file already open in THIS pane switches to its tab; one open only in
  // another pane opens a second view here (stage 16: the same buffer may be
  // shown by several panes); otherwise the file opens in a NEW tab.
  if (const Tab *found = find_tab_by_path(path)) {
    Editor_pane *pane = focused_editor_pane();
    for (std::size_t i = 0; i < pane->tabs.size(); ++i) {
      if (pane->tabs[i]->id == found->id)
        return i == pane->tabs.active || switch_tab(i);
    }
    // Not in this pane: add the existing buffer as a second view here.
    Tab *shared = find_tab_by_id(found->id);
    if (shared == nullptr)
      return false;
    pane->tabs.push_back(shared);
    // Hand the buffer's last-seen anchor over: the map is per pane, so a
    // view opened in another pane starts where the buffer was last seen.
    if (!pane->scroll_by_tab.contains(shared->id))
      for (const auto &holder : editor_panes_)
        if (holder.get() != pane)
          if (const auto it = holder->scroll_by_tab.find(shared->id);
              it != holder->scroll_by_tab.end()) {
            pane->scroll_by_tab[shared->id] = it->second;
            break;
          }
    // The outgoing active tab parks before the second view activates
    // (this direct activate_tab bypasses the switch_tab park).
    park_active_tab();
    activate_tab(pane->tabs.size() - 1);
    return true;
  }
  return open_tab(path);
}

bool App::read_for_open(const std::string &path, file::File_session &session,
                        std::string &content,
                        std::shared_ptr<const platform::Mapped_file> &mapped,
                        std::optional<platform::File_stat> &loaded_stat) {
  // Sweep once per process, on the first open: the sweep is a startup
  // cleanup, so re-scanning the whole temp dir on every open is pure
  // waste (a 100k-entry temp dir would tax every file open). A plain
  // static bool, no atomics: App is single-threaded, so read_for_open
  // never runs concurrently. The namespaces are disjoint, so the sweep's
  // position is not correctness-bearing — the unconditional own-pid skip
  // makes any call site safe. The latch lives here, not inside the sweep
  // itself, so the sweep stays re-runnable (the tests drive it directly).
  static bool swept = false;
  if (!swept) {
    swept = true;
    history::sweep_orphan_payloads();
  }
  file::recover_interrupted_save(path);
  // The loaded baseline at-or-before the bytes: a rewrite racing the read
  // then looks newer than what was consumed, so the next status install
  // errs toward a stale notice rather than silently missing the change.
  // Follows symlinks: the reader opens the target, so its metadata is the
  // baseline (platform::stat itself is lstat semantics).
  loaded_stat = platform::stat_follow(std::filesystem::path(path));
  std::error_code size_ec;
  const auto file_size = std::filesystem::file_size(path, size_ec);
  const bool stream_open = !size_ec && file_size >= stream_threshold_;
  // Map (streaming) or read (heap) BEFORE anything touches a live buffer: a
  // failure must leave it untouched. The heap read makes `session` adopt
  // the path; a streamed one adopts it in finish_buffer_swap.
  if (stream_open) {
    auto opened = platform::Mapped_file::open(path);
    if (!opened) {
      const std::string why = platform::message(opened.error());
      log_.warning("open failed: " + why);
      post_message(Severity::error, "Open failed — " + why);
      return false;
    }
    mapped = std::make_shared<const platform::Mapped_file>(std::move(*opened));
    return true;
  }
  auto loaded = session.load(path);
  if (!loaded) {
    const std::string why = file::message(loaded.error());
    log_.warning("open failed: " + why);
    post_message(Severity::error, "Open failed — " + why);
    return false;
  }
  content = std::move(*loaded);
  return true;
}

bool App::open_tab(const std::string &path) {
  std::string content;
  std::shared_ptr<const platform::Mapped_file> mapped;
  std::optional<platform::File_stat> loaded_stat;
  file::File_session session;
  if (!read_for_open(path, session, content, mapped, loaded_stat))
    return false;

  // An untitled, clean active tab is a placeholder — the startup seed, or
  // the fresh one after closing the last tab: the file takes its place
  // instead of leaving an empty "Untitled" behind it. Otherwise the
  // outgoing tab keeps its place and the new tab becomes active BEFORE the
  // open flow runs: every accessor and hook in it resolves to the new
  // buffer. The scratch session carries the heap read's path adoption.
  const bool pane_empty = focused_editor_pane()->tabs.empty();
  const bool placeholder = !pane_empty && !tab().restored_placeholder &&
                           !tab().session.has_path() && !doc_dirty() &&
                           // A generated read-only buffer is content, not
                           // an empty scratch slot: opening a file must
                           // append, never consume the diff side.
                           !tab().editor.read_only();
  if (!placeholder) {
    // An empty pane has no outgoing buffer to park: append straight in.
    if (!pane_empty) {
      park_active_tab();
      // The outgoing tab's parse survives the swap: switching back to this
      // tab resumes it instead of reparsing (finish_buffer_swap's close()
      // would otherwise discard it).
      syntax_.park(tab().id, tab().doc);
    }
    append_tab();
  }
  tab().session = std::move(session);
  finish_buffer_swap(path, std::move(content), std::move(mapped),
                     std::move(loaded_stat));
  // The opened hook fires only when a NEW tab was appended — a
  // placeholder-replacement (the startup seed) reuses the existing slot,
  // so nothing "opened" — and never while the session restore replays its
  // open pass (on_session_restored covers the batch; without the gate the
  // every-tab hooks would fire during startup, before any handler could
  // have registered). One policy body: note_tab_opened.
  if (!placeholder)
    note_tab_opened(Tab_origin::user_open, path);
  return true;
}

// Adopt `content` (heap) or `mapped` (streaming) as the ACTIVE tab's buffer
// and run the full open wiring.
void App::finish_buffer_swap(
    const std::string &path, std::string content,
    std::shared_ptr<const platform::Mapped_file> mapped,
    std::optional<platform::File_stat> loaded_stat) {
  Tab &t = tab();
  // Captured before open_mapped consumes the pointer: the journal decision
  // below depends on HOW the buffer opened, not on the (then empty) handle.
  const bool streamed = mapped != nullptr;
  drop_buffer_surfaces();
  // A file-backed buffer is always editable, except while G-L3's smart
  // checkout/merge edit lock is on (the swap must not slip an editable
  // buffer under the stashed operation).
  t.editor.set_read_only(git_edit_lock_);
  // The bytes are about to be replaced wholesale, so even a latched
  // response that somehow survived the swaps in between can never answer
  // for the new body — the belt-and-braces reset (the latch normally only
  // ever exists on a background tab, and this runs for the active one).
  t.lsp_latch.reset();
  // The scroll position and the caches over the old bytes go with them.
  for (const auto &pane : editor_panes_) {
    pane->view->viewport().drop_all();
    // Only THIS tab's anchor dies with its bytes; the other tabs' saved
    // anchors must survive a buffer swap.
    pane->scroll_by_tab.erase(t.id);
  }
  t.editor.reset();
  // the old grammar must not parse the new content while set_text streams
  // its change events; the extension-selected grammar opens afterwards.
  // The swap is a dying buffer: its parse must not linger in the park cache
  // either (the same tab id will resume a stale tree of bytes that are no
  // longer on screen), so the entry goes with it.
  syntax_.close();
  syntax_.evict(t.id);
  invalidate_syntax_cache(t.id);
  // For a buffer being replaced this is the close side for the outgoing
  // body — the B1 lifecycle, before the bytes are replaced. A brand-new
  // tab's document was never opened, so the pair is a no-op there.
  close_document(t.doc);
  t.history_deferred_dir.clear();
  // The body rebinds to this tab BEFORE the bytes land (attach drops the
  // old buffer's anchor and wrap cache), so the change listener's
  // on_document_change sees the right buffer while set_text streams.
  rebind_editor_panes(/*force=*/true);

  if (mapped) {
    t.session.adopt(path);
    t.doc.open_mapped(std::move(mapped));
  } else {
    t.doc.set_text(content);
  }
  // The old document released its mapping with the buffer swap; a file an
  // earlier save renamed aside can now be removed (stale ones too).
  try_remove_aside();
  std::error_code stale_ec;
  std::filesystem::remove(path + ".otter-old", stale_ec);

  // The undo journal is keyed by the absolute path and anchored to the
  // file identity plus 4 MiB block hashes. A metadata match restores
  // without reading the file; otherwise the journal verifies the blocks
  // its replay touches. A streamed file with no journal yet keeps its RAM
  // journal and attaches it on the first save.
  const std::string undo_dir = history::undo_dir_for(path);
  std::optional<history::Error> history_error;
  bool anchor_discarded = false;
  bool weak_base = false;
  if (!undo_dir.empty()) {
    const bool has_journal = std::filesystem::exists(
        std::filesystem::path(undo_dir) / "manifest.json");
    if (streamed && !has_journal) {
      t.history_deferred_dir = undo_dir;
    } else {
      history::Anchor_witness witness;
      // A stat failure leaves an empty identity; the journal then relies
      // on its block hashes (or the strong hash for string anchors).
      if (auto meta = platform::file_metadata(path); meta)
        witness.meta = *meta;
      // The witness outlives this frame: it names the tab's document by
      // address, never through the active-tab accessor (the tab may be in
      // the background by the time a verification runs).
      document::Document *doc = &t.doc;
      witness.block_hash = [doc](std::uint64_t index,
                                 history::Block_digest &out) {
        return history::hash_document_block(*doc, index, out);
      };
      witness.strong_hash = [doc] { return history::document_hash(*doc); };
      if (auto opened = t.editor.open_history(undo_dir, witness); !opened) {
        history_error = opened.error();
      } else {
        anchor_discarded = t.editor.anchor_discarded();
        weak_base = t.editor.weak_base();
      }
    }
  }
  open_syntax_for(t);
  // The manager matches the extension itself and declines quietly when no
  // server is configured for this file type.
  lsp_.on_document_opened(t.doc, path);
  // The script engine opens the buffer under its identity: mode selection
  // by extension, `for` triggers, and the focused-document pointer the
  // otter.buffer sugar resolves through.
  if (script_) {
    script_->on_document_opened(t.doc, path);
    script_->set_focused_doc(&t.doc);
    // (B2) The open/load hooks (path argument), after the engine's own
    // open flow (mode selection, `for` triggers) — the task's order.
    static_cast<void>(emit_script_hook(*this, "on_open", path));
    static_cast<void>(emit_script_hook(*this, "on_load", path));
  }
  status_notice_.clear();
  history_error_noted_ = false; // a new buffer, a new journal
  note_history_error(history_error);
  if (!history_error) {
    if (anchor_discarded)
      post_message(Severity::warn,
                   "Disk file changed outside Otter — undo history reset");
    else if (weak_base)
      log_.warning(
          "undo history: weak base (identity differs, checked blocks match)");
  }
  // The metadata captured when the bytes were read (A4: at-or-before the
  // read): the status-install re-check (App::recheck_stale_tabs) compares it
  // against the disk to spot a rewrite no watcher event named.
  t.loaded_stat = std::move(loaded_stat);
  // The buffer now names this file: watch it (the session adopted the path
  // on both the heap and the streaming open paths).
  watch_path(path);
  note_recent_file(path);
  update_title();
  layout_dirty_ = true;
  note_session_change();
}

// The ACTIVE buffer's transient surfaces. Dropped before a buffer swap and
// before a switch alike: they answer for the bytes that are leaving.
void App::drop_buffer_surfaces() {
  cancel_replace_all();
  cancel_search_nav();
  drop_search_results();
  search_.highlights_dirty = true;
  // Requests for the old buffer may still be in flight; their responses are
  // judged per-tab by identity + revision (land_lsp_response) and cannot
  // reach the new document, so only the panels — which belong to the old
  // buffer too — reset here.
  close_lsp_panels();
  completion_request_.clear();
  hover_request_.clear();
  format_request_.clear();
  code_action_request_.clear();
  signature_request_.clear();
  pending_scroll_ = 0.0f;
}

void App::open_syntax_for(Tab &t, bool park_outgoing) {
  // One parse state: reopen for the buffer that is now visible (streamed
  // documents parse only a viewport window, so this stays cheap; heap
  // documents parse fully here). The close() disposes the OUTGOING buffer's
  // live parse on paths that never park it (buffer swap, the fresh-tab
  // rebind); a switch parked it in activate_tab already, so this is a no-op
  // there.
  // A live parse for this same tab is already the view state: closing and
  // re-parsing the whole buffer for zero visible change hitches the frame
  // (drag reorder/split drop lands here). finish_buffer_swap closes without
  // nulling syntax_tab_, so a swapped buffer still fails active() and
  // reopens for the streamed bytes.
  if (syntax_tab_ == &t && syntax_.active())
    return;
  if (park_outgoing) {
    // The draw pass visits panes in turn: the outgoing pane's parse is
    // parked, not disposed, so its pane resumes it next frame.
    if (syntax_tab_ != nullptr)
      syntax_.park(syntax_tab_->id, syntax_tab_->doc);
  } else {
    syntax_.close();
  }
  syntax_tab_ = &t;
  if (!t.session.has_path())
    return;
  const auto lang = syntax::language_for_path(t.session.path());
  if (lang.empty())
    return;
  // The tab's own park survives switches: resume it when the revision and
  // the language still match (tree, query, generation and span memoization
  // ride with the entry). A miss — a background edit bumped the revision,
  // the extension now selects another grammar, or nothing was parked —
  // falls through to the cold open below.
  if (syntax_.resume(t.id, t.doc, lang))
    return;
  if (auto opened = syntax_.open(lang, t.doc); !opened)
    log_.warning("syntax highlighting unavailable: " +
                 syntax::message(opened.error()));
}

Tab &App::append_tab() {
  tabs_.push_back(std::make_unique<Tab>());
  // The monotonic identity the veto ask's re-validation re-locates by
  // (see Tab::id — pointer identity breaks on allocator reuse).
  tabs_.back()->id = ++next_tab_id_;
  Tab *created = tabs_.back().get();
  // The first construction happens before any pane exists; the primary
  // pane adopts the initial registry entry when it is created.
  if (Editor_pane *pane = focused_editor_pane()) {
    pane->tabs.push_back(created);
    pane->tabs.active = pane->tabs.size() - 1;
  }
  wire_tab(*created);
  return *created;
}

void App::park_active_tab() {
  // Every pane's anchor belongs to the outgoing tab. Tab::scroll mirrors
  // the FOCUSED pane's anchor (session doc §4): with panes open the
  // primary usually shows another buffer, and the v2/single-pane compat
  // consumers of Tab::scroll read this value back on the next activation.
  park_editor_panes(); // every pane's map carries the outgoing anchors
  tab().editor.end_typing_run();
}

// The surfaces that belong to the active buffer all move at once: the
// editor body rebinds (its scroll anchor comes with it), the single syntax
// parse reopens for the new buffer, the LSP/search/replace-all state of the
// outgoing buffer drops, the script focus follows.
void App::rebind_active_surfaces() {
  drop_buffer_surfaces();

  Tab &t = tab();
  rebind_editor_panes();
  open_syntax_for(t);
  if (script_)
    script_->set_focused_doc(&t.doc);
  status_notice_.clear();
  update_title();
  layout_dirty_ = true;
}

void App::activate_tab(std::size_t index) {
  Editor_pane *pane = focused_editor_pane();
  if (pane == nullptr || index >= pane->tabs.size())
    return;
  Tab *incoming = pane->tabs[index];
  // No early "same index" return: the close path removes the active entry
  // and its neighbour can land on the SAME numeric index, yet the pane's
  // attached buffer is the dead one — the rebind below is what re-attaches
  // the surfaces, so it must always run.
  // Park the OUTGOING tab's parse before the pane's active entry flips: the
  // cache keys by tab id, so read the still-current pane tab.
  if (Tab *outgoing = pane->tab(); outgoing != nullptr && outgoing != incoming)
    syntax_.park(outgoing->id, outgoing->doc);
  pane->tabs.active = index;
  // A manual strip window dies on any activation: the target must be
  // visible without a wheel chase.
  pane->strip_first = 0;
  rebind_active_surfaces();
  static_cast<void>(resolve_external_change());
  // Strictly after resolve_external_change: a watcher reload already
  // bumped the revision by now, so the promotion judges the POST-resolve
  // state and a latched response predating the reload drops instead of
  // landing on the reloaded bytes.
  promote_lsp_landing(*incoming);
  note_session_change();
}

// An edit the ACTIVE editor streams frame by frame: a progressive paste,
// a history jump's replay, or the input queued behind a paste. All three
// are driven through tab().editor, so leaving the tab mid-stream would
// replay its queued keys into the next one.
bool App::active_streaming_edit() const {
  return tab().editor.paste_active() || tab().editor.history_replay_active() ||
         !paste_queue_.empty();
}

// The streaming-edit refusal of the open family (load_file, tab_new,
// tab_reopen), one wording for the one state. Each caller places the guard
// where its own flow needs it: tab_reopen before it consumes the reopen
// entry, tab_new never routes through load_file.
bool App::refuse_if_streaming() {
  if (!active_streaming_edit())
    return false;
  status_notice_ = kStreaming_open_notice;
  return true;
}

bool App::switch_tab(std::size_t index) {
  Editor_pane *pane = focused_editor_pane();
  if (pane == nullptr || index >= pane->tabs.size() ||
      index == pane->tabs.active)
    return false;
  if (active_streaming_edit()) {
    status_notice_ = "Finishing the edit... switch again when it drains";
    return false;
  }
  park_active_tab();
  const std::size_t old_index = pane->tabs.active;
  activate_tab(index);
  // The switched hook fires at the END of switch_tab only — never from
  // activate_tab, whose callers include the close path (a close that
  // activates a neighbour is a closure, not a switch) and the session
  // restore's activation remap. The args are the 0-based indices, per the
  // documented contract: a plugin re-switches with
  // otter.tab.switch_to(new_index), which speaks indices, not paths.
  static_cast<void>(
      emit_script_hook(*this, "on_tab_switched", old_index, index));
  return true;
}

// The live watcher policy, replayed for a tab that was in the background
// when the watcher fired: a dirty buffer keeps its edits and only says so;
// a clean one adopts the disk content silently and puts the caret back
// where it was when the position still exists.
bool App::resolve_external_change() {
  Tab &t = tab();
  if (t.external_change == Tab::External_change::none)
    return false;
  const Tab::External_change kind = t.external_change;
  t.external_change = Tab::External_change::none;
  // G-L3's edit lock freezes every buffer for the stash/operation window:
  // re-arm the latch and let the first tick after the release adopt it.
  if (git_edit_lock_) {
    t.external_change = kind;
    return false;
  }
  if (announce_change(kind))
    return true;
  // The adopt re-reads the buffer in place; while an edit or the tab's own
  // save is busy the latch stays and the service tick resolves it.
  if (reload_blocked()) {
    t.external_change = kind;
    return false;
  }
  const std::string path = t.session.path();
  // A failed read keeps the buffer and said so once; nothing retries it.
  return !path.empty() && adopt_external_content(path);
}

// The last tab's teardown and tab_new share one shape: a fresh untitled
// tab takes over and every surface rebinds to it (append_tab alone leaves
// editor_view_ attached to the outgoing buffer). The user_new opened hook
// fires only AFTER the rebind: a handler must see THIS tab's focused
// doc/mode stack, not the outgoing tab's (docs/phase14-tabs.md). The
// policy body keeps the restore/refill suppression.
void App::open_fresh_tab(Tab_origin origin) {
  append_tab();
  rebind_active_surfaces();
  note_tab_opened(origin, std::string_view{});
}

// A generated buffer (a diff side, V4) is a NEW tab: the active tab is
// never consumed. Only the body wiring runs; every path-keyed side effect
// (journal, watcher, recent files, session row, LSP binding, streaming) is
// skipped because the session has no path. The latch goes on before the
// bytes land so no event can interleave an edit into the generated body.
bool App::open_buffer_text(std::string name, std::string text,
                           bool read_only) {
  if (refuse_if_streaming())
    return false;
  // Content takes the window: a generated buffer must not load behind the
  // startup dashboard (the same field-report shape as load_file).
  if (dashboard_active_)
    exit_dashboard_to_default();
  park_active_tab();
  // The outgoing buffer's parse survives the switch (open_tab's park).
  if (syntax_tab_ != nullptr)
    syntax_.park(syntax_tab_->id, syntax_tab_->doc);
  append_tab();
  Tab &t = tab();
  t.editor.set_read_only(read_only || git_edit_lock_);
  t.session.adopt_title(std::move(name));
  // Rebind the body BEFORE set_text streams its change events, exactly like
  // finish_buffer_swap: no pane may observe the new bytes through an old
  // attachment. open_syntax_for resolves a pathless buffer to plain text.
  rebind_active_surfaces();
  t.doc.set_text(text);
  t.doc.mark_clean();
  note_tab_opened(Tab_origin::user_open, std::string_view{});
  return true;
}

bool App::document_read_only(const document::Document &doc) const {
  // The latch lives on the per-buffer Editor (one per tab, shared by every
  // pane showing the buffer). Resolving by document identity also covers a
  // script holding a background buffer's handle.
  for (const auto &tab : tabs_)
    if (&tab->doc == &doc)
      return tab->editor.read_only();
  return false;
}

// G-L3's edit lock: latch every open buffer read-only for the smart
// checkout/merge window, remembering each tab's prior state by id. The lock
// also blocks save_file and Lua doc writes (both consult read_only), and
// does not touch the workspace-level read_only_ latch.
bool App::git_set_edit_lock(bool on) {
  if (on) {
    if (git_edit_lock_)
      return true;
    git_edit_lock_prior_.clear();
    git_edit_lock_prior_.reserve(tabs_.size());
    for (const auto &tab : tabs_) {
      // The interactive commit message waits on the user, never on the
      // smart-checkout lock: freezing it would deadlock the flow.
      if (is_git_editor_tab(tab->id))
        continue;
      git_edit_lock_prior_.emplace_back(tab->id, tab->editor.read_only());
      tab->editor.set_read_only(true);
    }
    git_edit_lock_ = true;
    return true;
  }
  if (!git_edit_lock_)
    return true;
  for (const auto &tab : tabs_) {
    // A tab opened while locked has no prior entry: a file-backed buffer
    // becomes editable again, a generated (pathless) read-only buffer stays
    // read-only.
    bool restored = tab->session.has_path() ? false : tab->editor.read_only();
    for (const auto &[id, prior] : git_edit_lock_prior_) {
      if (id != tab->id)
        continue;
      restored = prior;
      break;
    }
    tab->editor.set_read_only(restored);
  }
  git_edit_lock_prior_.clear();
  git_edit_lock_ = false;
  return true;
}

// The one opened-hook policy (see open_fresh_tab/open_tab): the restore's
// replay is silent because on_session_restored covers the batch, and the
// startup seed / a last-close refill are not user activity. Only the user's
// explicit open/new reaches the hook.
void App::note_tab_opened(Tab_origin origin, std::string_view path) {
  if (restoring_session_ ||
      (origin != Tab_origin::user_open && origin != Tab_origin::user_new))
    return;
  static_cast<void>(
      emit_script_hook(*this, "on_tab_opened", std::string(path)));
}

bool App::close_tab(std::size_t index) {
  Editor_pane *pane = focused_editor_pane();
  if (pane == nullptr || index >= pane->tabs.size())
    return false;
  // Busy BEFORE dirty: the card must not offer Save on a tab whose cut job
  // or save has to finish anyway (the answer could land long after the
  // press — busy wins over the card), and a queued retry-save on the same
  // tab would otherwise turn a refused close into a confirmed one.
  if (close_blocked(index)) {
    status_notice_ = kBusy_close_notice;
    return false;
  }
  // The target's identity for the post-ask re-validation: the monotonic
  // tab id, captured BEFORE the ask. The ask runs Lua synchronously, so
  // nothing about the frame is trustworthy when it returns — and pointer
  // identity is unsound across an erase+append inside one ask (the fresh
  // untitled replacement can land at the recycled address, where a
  // pointer match would close the WRONG tab; the re-entrancy test caught
  // exactly that).
  const std::uint64_t target_id = pane->tabs[index]->id;
  const std::string closing_pane_id = pane->id;
  // The script veto sits AFTER busy so a veto can never mask a mechanical
  // refusal, and BEFORE the unsaved check/card so the user never answers a
  // close a script will refuse anyway. Card-confirmed closes do not pass
  // here again (they reach teardown_tab directly), so a veto can never
  // override a decision the user already made; teardown_tab must not fire
  // the ask either (a double ask would put the veto after the user's
  // answer).
  if (!tab_close_ask_active_) {
    tab_close_ask_active_ = true;
    // emit_script_hook answers TRUE on a boolean-false stop (the veto).
    const bool vetoed =
        emit_script_hook(*this, "on_before_tab_close", tab_path(index));
    tab_close_ask_active_ = false;
    if (vetoed) {
      status_notice_ = "A script blocked closing this tab";
      return false;
    }
    // Re-validate frame safety (the ask flag suppresses nested ASKS only):
    // the ask ran Lua, and a handler may have closed tabs through
    // otter.tab.close — THIS one (the nested close completed the whole
    // teardown while this frame still runs; continuing would operate on a
    // dead tab and tear it down twice) or a lower-indexed one (index now
    // names a different tab). Re-locate the target BY ID in this pane and
    // run every remaining step on the fresh index; if the id is gone, the
    // nested close already handled it.
    // The ask ran Lua: a handler may have closed THIS pane itself, which
    // would leave `pane` dangling — re-resolve by id before its tab list.
    Editor_pane *ask_pane = nullptr;
    for (const auto &candidate : editor_panes_)
      if (candidate->id == closing_pane_id)
        ask_pane = candidate.get();
    if (ask_pane == nullptr)
      return false; // the pane (and its tabs) closed inside the ask
    pane = ask_pane;
    std::optional<std::size_t> fresh;
    for (std::size_t i = 0; i < pane->tabs.size(); ++i)
      if (pane->tabs[i]->id == target_id)
        fresh = i;
    if (!fresh)
      return false;
    index = *fresh;
  }
  // The on_tab_closed re-entry latch (see tab_closing_): a handler closing
  // the already-closing tab inside the closed hook would recurse
  // teardown → hook → teardown forever. Refused quietly; a handler closing
  // a DIFFERENT tab still nests cleanly.
  if (tab_closing_ == pane->tabs[index])
    return false;
  Tab &t = *pane->tabs[index];
  // A buffer another pane's list still holds is not going anywhere: only
  // the LAST holder runs the unsaved prompt (ruling 2026-12-06). Busy is
  // checked above regardless — a shared tab's running job still blocks.
  bool last_holder = true;
  for (const auto &other : editor_panes_)
    if (other.get() != pane && other->tabs.holds_id(t.id))
      last_holder = false;
  if (last_holder && unsaved(t)) {
    // An untitled dirty tab has no file to save onto (the card's Save would
    // have nothing to write; the save-as flow is a deliberate scope cut),
    // so it keeps the plain refusal.
    if (!t.session.has_path()) {
      status_notice_ = "Unsaved changes — save before closing the tab";
      return false;
    }
    open_close_confirm(t);
    return false;
  }
  return teardown_tab(target_id);
}

// The buffer-identity close side shared by finish_buffer_swap (a replaced
// buffer) and teardown_tab (a closed tab): the LSP session closes and every
// Lua-held doc object goes inert before the bytes are replaced or the tab's
// objects die.
void App::close_document(document::Document &doc) {
  lsp_.on_document_closed(doc);
  if (script_)
    script_->on_document_closed(doc);
}

// The teardown half of close_tab. The guards stay up in close_tab: the
// confirmed close (Save/Don't save) already validated busy/dirty when the
// card was built and re-checks at run time, and duplicating them here would
// silently re-route a confirmed Don't save back into the card. The
// recently-closed entry lands BEFORE the erase, while session.path() is
// still alive.
// The shared tab-destruction tail: watcher + reopen entry (gated), the
// buffer-identity close, the syntax window cache, the parked scroll anchors
// (tab ids are never reused, so a dead id's anchor is dead weight), the
// live parse when this tab owned it, and the registry erase. Every path
// that destroys a Tab funnels through here so a future per-tab resource
// cannot be missed in one copy.
void App::destroy_tab_entry(Tab &tab, bool record_recently_closed,
                            bool close_live_parse, bool remove_registry) {
  // A dying interactive-editor tab answers the git helper FIRST (accept or
  // reject) while its document still lives. It is also never a reopen
  // candidate: the session directory is temporary and gone with the job.
  const bool git_editor_tab = is_git_editor_tab(tab.id);
  if (git_editor_tab && remove_registry)
    finish_git_editor_tab(tab);
  if (record_recently_closed && !git_editor_tab && tab.session.has_path()) {
    const std::string key =
        watch_key(std::filesystem::path(tab.session.path()));
    if (!key.empty()) {
      recently_closed_.touch(key);
      unwatch_key(key);
    }
  }
  // The buffer-identity close (LSP didClose, Lua doc handles inert)
  // runs only when the LAST view of the buffer dies: a tab another
  // pane still shows keeps its open-document identity (hover,
  // goto-def, diagnostics and the Lua doc handles stay live for the
  // surviving pane).
  if (remove_registry)
    close_document(tab.doc);
  syntax_.evict(tab.id);
  invalidate_syntax_cache(tab.id);
  for (const auto &candidate : editor_panes_)
    candidate->scroll_by_tab.erase(tab.id);
  if (syntax_tab_ == &tab) {
    if (close_live_parse)
      syntax_.close();
    syntax_tab_ = nullptr;
  }
  if (remove_registry) {
    for (std::size_t i = 0; i < tabs_.size(); ++i)
      if (tabs_[i].get() == &tab) {
        tabs_.erase(tabs_.begin() + static_cast<std::ptrdiff_t>(i));
        break;
      }
  }
}
bool App::teardown_tab(std::uint64_t tab_id) {
  Tab *found = find_tab_by_id(tab_id);
  if (found == nullptr)
    return false;
  if (blocked_in_render("close a tab"))
      return false;;
  // The pane that owns this close: the focused one when it lists the tab,
  // otherwise the first pane that does (a card can answer after focus moved).
  Editor_pane *pane = nullptr;
  std::size_t index = 0;
  const auto locate = [&](Editor_pane *candidate) {
    if (candidate == nullptr)
      return false;
    for (std::size_t i = 0; i < candidate->tabs.size(); ++i)
      if (candidate->tabs[i]->id == tab_id) {
        pane = candidate;
        index = i;
        return true;
      }
    return false;
  };
  if (!locate(focused_editor_pane())) {
    for (const auto &candidate : editor_panes_)
      if (locate(candidate.get()))
        break;
  }
  if (pane == nullptr)
    return false;
  Tab &t = *found;
  // The dying tab's identity for the post-hook re-location (same shape as
  // close_tab's post-ask re-validation): the hook runs Lua while this tab
  // is still listed, so a handler can close a LOWER-indexed tab through
  // otter.tab.close and shift the erase index onto a neighbour (or past
  // the end). Id, not pointer — the erase+append in a nested teardown can
  // recycle the address (see Tab::id).
  const std::uint64_t dying_id = t.id;
  // Interactive-editor tabs answer their git helper in destroy_tab_entry and
  // must never enter the reopen list (their session directory is temporary;
  // the tab->job mapping or the deferred-close id marks them here).
  const bool git_editor_tab = is_git_editor_tab(t.id);
  if (t.session.has_path() && !git_editor_tab) {
    // The watch_key form doubles as the reopen entry: absolute +
    // lexically_normal is exactly what load_file accepts. RecencyLog's
    // dedupe is global — a re-close moves the path to the newest slot —
    // and it caps the list by itself; an empty key (unrepresentable path)
    // is not recorded, it never was openable text.
    const std::string key = watch_key(std::filesystem::path(t.session.path()));
    if (!key.empty())
      recently_closed_.touch(key);
    unwatch_key(key);
  }
  // The closed hook fires here — per the hook contract ("after the
  // confirmation, before the actual close") the tab is still listed and
  // its doc still answers, so a handler sees the full tab. Handlers that
  // close the dying tab again are refused by close_tab's tab_closing_
  // latch (same-tab re-entry would recurse teardown → hook → teardown).
  tab_closing_ = &t;
  const std::string teardown_pane_id = pane->id;
  // The hook argument comes from the LOCATED tab: `index` belongs to the
  // pane found above, which is not necessarily the focused one (a diff
  // pair's side can sit in a background pane) — tab_path() reads the
  // focused pane and would index a different tab list.
  static_cast<void>(emit_script_hook(
      *this, "on_tab_closed",
      t.session.has_path() ? t.session.path() : std::string{}));
  tab_closing_ = nullptr;
  // Re-locate after the hook ran Lua (see dying_id): a handler may have
  // closed THIS pane (window_close), which would leave `pane` dangling.
  Editor_pane *hook_pane = nullptr;
  for (const auto &candidate : editor_panes_)
    if (candidate->id == teardown_pane_id)
      hook_pane = candidate.get();
  if (hook_pane == nullptr)
    return true; // the pane closed with its tabs; the teardown completed
  pane = hook_pane;
  std::optional<std::size_t> erase_at;
  for (std::size_t i = 0; i < pane->tabs.size(); ++i)
    if (pane->tabs[i]->id == dying_id)
      erase_at = i;
  if (!erase_at)
    return false;    // unreachable while the latch holds; refuse defensively
  index = *erase_at; // re-seated after the hook re-location (nested closes
                     // shift it)
  bool held_elsewhere = false;
  for (const auto &candidate : editor_panes_) {
    if (candidate.get() == pane)
      continue;
    for (Tab *tab : candidate->tabs)
      if (tab->id == dying_id)
        held_elsewhere = true;
  }
  // Buffer-identity teardown BEFORE the tab's objects die (see
  // close_document). held_elsewhere was computed above (the scan skips the
  // owner pane, hoisted out of the registry erase's reach); it only decides
  // the registry erase inside the helper.
  const bool was_active = index == pane->tabs.active;
  destroy_tab_entry(t, /*record_recently_closed=*/false,
                    /*close_live_parse=*/was_active &&
                        pane == focused_editor_pane(),
                    /*remove_registry=*/!held_elsewhere);
  // A pane close removes the VIEW; the buffer survives while another pane
  // still shows it (stage 16: closing a tab belongs to the pane).
  pane->tabs.erase_at(index);
  try_remove_aside();

  if (pane->tabs.empty()) {
    if (pane->view_slot == 0) {
      // The primary pane never empties and never closes (it anchors the
      // shell): a fresh untitled buffer takes over even while other panes
      // are open, so the pane always keeps a live tab to show.
      focus_manager_.set_focus(pane->id);
      open_fresh_tab(Tab_origin::refill);
      save_session();
      return true;
    }
    if (editor_panes_.size() > 1) {
      // Stage 16: a pane's last tab closes the pane.
      focus_manager_.set_focus(pane->id);
      close_focused_editor_pane();
      save_session();
      return true;
    }
    // The one pane never empties: a fresh untitled buffer takes over (a
    // refill, not a user open — the opened hook stays quiet).
    focus_manager_.set_focus(pane->id);
    open_fresh_tab(Tab_origin::refill);
  } else if (was_active && pane == focused_editor_pane()) {
    // The neighbour takes the keyboard (the closing index clamps to the
    // last tab).
    activate_tab(pane->tabs.active);
  }
  if (tabs_.empty())
    open_fresh_tab(Tab_origin::refill);
  // A close writes the session immediately: no service tick runs between a
  // close and a crash, and the next launch would otherwise reopen the tab
  // the user just closed.
  save_session();
  // One closed hook for every close path: the direct seam, the card's
  // Don't save, and the card's Save (whose completion reaches here from
  // service_save). The hook itself fired above, before the tab's
  // resources died.
  return true;
}

// The dirty close's decision card. Modal (open_action_popup forces it): Esc
// and C-g decline through the popup layer's `no` (unset here = cancel), the
// declared keys s/d/c answer their rows, digits 1..3 pick slots. The card's
// actions outlive close_tab's stack frame, and pointer identity is unsound
// across an erase+append (a recycled address can land on a later tab), so
// the actions capture the tab's monotonic id BEFORE the popup opens and
// relocate by it at answer time. A fresh card also resets the tab's pending
// close-after-save intent: the user is making a new decision, which
// supersedes whatever a previous failed close-save still had pending.
void App::open_close_confirm(Tab &t) {
  t.close_after_save = false;
  const std::uint64_t owner_id = t.id;
  Popup_action save_row("Save",
                        [this, owner_id] { close_confirm_save(owner_id); });
  save_row.key = "s";
  Popup_action discard_row(
      "Don't save", [this, owner_id] { close_confirm_discard(owner_id); });
  discard_row.key = "d";
  Popup_action cancel_row("Cancel", [] {});
  cancel_row.key = "c";
  open_action_popup(
      "Close tab", t.session.path() + " has unsaved changes",
      {std::move(save_row), std::move(discard_row), std::move(cancel_row)},
      Severity::warn);
}

// The shared activate-before-save validation of the two actions that start
// a save outside save_file (the retry card and the close card's Save
// answer). Guards ordered so a refusal never changes the active tab: busy
// and the save slot first, only then the switch. The streaming check is
// the predicate close_tab applied before the card — the modal card makes
// it unreachable today, kept as the cheap invariant since callbacks bypass
// close_tab's guards.
bool App::activate_for_save(std::size_t index) {
  if (tab_busy(index) || save_) {
    status_notice_ = kSaving_in_progress_notice;
    return false;
  }
  if (index == active_tab_index() && active_streaming_edit()) {
    status_notice_ = "Finishing the edit... save again when it drains";
    return false;
  }
  if (index != active_tab_index() && !switch_tab(index))
    return false; // refused: switch_tab already said why
  return true;
}

// The Save/Don't-save card can be answered after the focus moved, so its
// two actions resolve the owner BY TAB ID (the index-based helpers above
// address the focused pane's list — the wrong list once focus changed).
bool App::activate_for_save_by_id(std::uint64_t tab_id) {
  Tab *t = find_tab_by_id(tab_id);
  Editor_pane *owner = pane_for_tab(tab_id);
  if (t == nullptr || owner == nullptr)
    return false;
  if (t->editor.has_pending_edit_job() || save_ || save_in_flight_for(*t)) {
    status_notice_ = kSaving_in_progress_notice;
    return false;
  }
  std::size_t index = 0;
  for (std::size_t i = 0; i < owner->tabs.size(); ++i)
    if (owner->tabs[i]->id == tab_id)
      index = i;
  if (owner == focused_editor_pane() && index == owner->tabs.active &&
      active_streaming_edit()) {
    status_notice_ = "Finishing the edit... save again when it drains";
    return false;
  }
  if (owner != focused_editor_pane())
    focus_manager_.set_focus(owner->id);
  if (owner->tabs.active != index && !switch_tab(index))
    return false; // refused: switch_tab already said why
  return true;
}

// The card's Save answer (the confirmed intent rides ON the tab —
// close_after_save — and service_save consumes it once the outcome is
// known; activate_for_save_by_id may switch tabs and run user Lua, so the
// owner is re-located by its id after the switch).
void App::close_confirm_save(std::uint64_t owner_id) {
  if (!activate_for_save_by_id(owner_id))
    return; // gone or refused: the card answer is inert
  // activate_for_save may switch tabs, and switch_tab runs on_tab_switched
  // (user Lua), which can close the owner: re-locate it by its monotonic id
  // before touching it again.
  const auto current = index_of_tab(owner_id);
  if (!current)
    return;
  // Copy the path: start_save's on_before_save veto is user Lua too and can
  // tear the owner down, so the string must not alias the tab.
  const std::string path = tabs_[*current]->session.path();
  tabs_[*current]->close_after_save = true;
  if (!start_save(path, /*save_as=*/false)) {
    // The on_before_save veto posted its own notice; the tab stays and the
    // pending close intent goes with the refused save (re-located for the
    // same hook reason).
    if (const auto still = index_of_tab(owner_id))
      tabs_[*still]->close_after_save = false;
  }
}

// Don't save: close now, without touching the journal (the tab's editor and
// its undo history die with it). The busy re-check is the one reachable
// race — a queued-ahead retry-save card answered while ours waited promotes
// this card onto a tab that just gained an in-flight save.
void App::close_confirm_discard(std::uint64_t owner_id) {
  // The busy gate is id-based: a card answered after the focus moved must
  // check the OWNER tab, not whichever tab the focused pane lists at that
  // (pane-relative) index.
  if (close_blocked_by_id(owner_id)) {
    status_notice_ = kBusy_close_notice;
    return;
  }
  static_cast<void>(teardown_tab(owner_id));
}

bool App::close_blocked_by_id(std::uint64_t tab_id) const {
  const Tab *t = find_tab_by_id(tab_id);
  if (t == nullptr)
    return false;
  if (t->editor.has_pending_edit_job() || save_in_flight_for(*t))
    return true;
  // The streaming gate only applies to the buffer the FOCUSED pane shows:
  // a streaming paste drives the active view's surfaces; a background
  // pane's copy of the buffer has no stream to drain.
  const Editor_pane *focused = focused_editor_pane();
  if (focused != nullptr && focused->tab() != nullptr &&
      focused->tab()->id == tab_id)
    return active_streaming_edit();
  return false;
}

// -- tab commands (stage 14 F2): the layer the keys and M-x run ------------

void App::tab_next() {
  const std::size_t count = focused_editor_pane()->tabs.size();
  if (count == 0)
    return;
  static_cast<void>(
      switch_tab((focused_editor_pane()->tabs.active + 1) % count));
}

void App::tab_prev() {
  const std::size_t count = focused_editor_pane()->tabs.size();
  if (count == 0)
    return;
  static_cast<void>(
      switch_tab((focused_editor_pane()->tabs.active + count - 1) % count));
}

bool App::tab_new() {
  if (refuse_if_streaming())
    return false;
  park_active_tab();
  // A fresh untitled tab "opened" too (open_fresh_tab fires the hook for
  // user_new, after the surfaces rebind, with the empty path the bindings
  // and the label slot already use as the untitled spelling).
  open_fresh_tab(Tab_origin::user_new);
  return true;
}

void App::tab_close() {
  static_cast<void>(close_tab(focused_editor_pane()->tabs.active));
}

bool App::tab_reopen() {
  // Refuse BEFORE popping: a refused open keeps its entry so the next
  // reopen can try again once the streaming edit drained.
  if (refuse_if_streaming())
    return false;
  // Entry always consumed — a missing file posts "Open failed — why", an
  // already-open one switches (load_file), and repeated reopen walks back
  // through the list.
  const std::optional<std::string> key = recently_closed_.pop_newest();
  if (!key)
    return false; // nothing to reopen: silent, like an empty history
  return load_file(*key);
}

bool App::any_tab_dirty() const {
  for (const auto &t : tabs_)
    if (unsaved(*t))
      return true;
  return false;
}

bool App::any_history_broken() const {
  for (const auto &t : tabs_)
    if (t->editor.history_write_failed() || t->editor.history_degraded())
      return true;
  return false;
}

const document::Document &App::tab_document(std::size_t index) const {
  return focused_editor_pane()->tabs.at(index)->doc;
}

document::Document &App::tab_document_mutable(std::size_t index) {
  return focused_editor_pane()->tabs.at(index)->doc;
}

bool App::tab_dirty(std::size_t index) const {
  return unsaved(*focused_editor_pane()->tabs.at(index));
}

Tab::External_change App::tab_external_change(std::size_t index) const {
  return focused_editor_pane()->tabs.at(index)->external_change;
}

bool App::tab_busy(std::size_t index) const {
  const Tab &t = *focused_editor_pane()->tabs.at(index);
  return t.editor.has_pending_edit_job() || save_in_flight_for(t);
}

std::string App::tab_path(std::size_t index) const {
  const Tab &t = *focused_editor_pane()->tabs.at(index);
  return t.session.has_path() ? t.session.path() : std::string{};
}

std::pair<std::size_t, std::size_t> App::tab_cursor(std::size_t index) const {
  // 1-based for the Lua info rows (the doc methods count from 0, but the
  // info surface spells caret positions 1-based like the status bar).
  const Editor_pane *pane = focused_editor_pane();
  const Tab &t = *pane->tabs.at(index);
  const editor::Cursor &caret = t.editor.cursor(pane->view_slot);
  return {caret.line(t.doc) + 1, caret.char_col(t.doc) + 1};
}

// -- tab bar (stage 14 F3): the strip's data and the status segment --------

std::string App::tab_display_name(std::size_t index) const {
  // The session owns the naming rules (both separators, Windows
  // non-representable names, "Untitled"); this method is a thin test seam
  // over it. A bad index throws, same contract as tab_document.
  return focused_editor_pane()->tabs.at(index)->session.display_name();
}

std::string App::tab_status_text() const {
  // The status bar's passive segment: "<name>[ •] <i+1>/<n>", 1-based, the
  // bullet marking unsaved bytes. Pane-relative (the focused pane's list).
  const std::size_t index = active_tab_index();
  return tab_display_name(index) + (tab_dirty(index) ? " • " : " ") +
         std::to_string(index + 1) + "/" + std::to_string(tab_count());
}

std::vector<ui::Tab_bar_item> App::tab_bar_items() const {
  return tab_bar_items(*focused_editor_pane());
}

std::vector<ui::Tab_bar_item>
App::tab_bar_items(const Editor_pane &pane) const {
  // Snapshot the iteration bound at loop start: the per-tab ask runs Lua
  // (up to the frame budget each), and a handler may open/close tabs
  // mid-loop — a re-read size could shrink under the loop (an index past
  // the live size is UB), and a shifted list would silently retarget the
  // item at a different tab. The live size is re-checked per iteration.
  const std::size_t count = pane.tabs.size();
  std::vector<ui::Tab_bar_item> items;
  items.reserve(count);
  // No-slot fast path: one name-only registry scan per rebuild — the
  // common case (nothing registered tabbar.render) costs zero Lua work
  // per frame.
  const bool ask_labels =
      script_ != nullptr && script_->has_slot("tabbar.render");
  const bool focused_pane = &pane == focused_editor_pane();
  // One focused-mode-stack copy per rebuild, not per tab.
  const std::vector<std::string> mode_stack =
      ask_labels ? script_->focused_mode_stack() : std::vector<std::string>{};
  // One frame-wide memory-guard scope for the whole ask loop.
  if (ask_labels)
    script_->memory_guard().begin_frame(script::MemoryGuard::kTabBarTimeout);
  for (std::size_t i = 0; i < count; ++i) {
    if (i >= pane.tabs.size())
      break;
    const Tab &t = *pane.tabs[i];
    ui::Tab_bar_item item;
    item.name = t.session.display_name();
    item.modified = unsaved(t);
    item.active = i == pane.tabs.active;
    // tabbar.render replaces the per-tab LABEL TEXT only. The slot's
    // material reads the FOCUSED pane's list, so only that pane asks; a
    // secondary pane keeps its built-in titles rather than risk a label
    // from another list.
    if (ask_labels && focused_pane && i < ui::kTabMaxVisible &&
        !script_->memory_guard().frame_exhausted())
      label_for(i, item, mode_stack);
    item.width = backend_->measure_text(item.name);
    items.push_back(std::move(item));
  }
  if (ask_labels)
    script_->memory_guard().end_frame();
  return items;
}

// The one tab-strip row (spec §5.2/§7): built fresh from tabs_ at every
// use and feeding BOTH surfaces — the Lua info rows (the binder converts
// it into the table) and the tabbar.render ask's tab_info — so the two
// shapes cannot drift. The label ask's material is the list row itself.
script::Tabbar_material App::tabbar_material(std::size_t index) const {
  script::Tabbar_material row;
  row.index = index;
  row.path = tab_path(index);
  row.name = tab_display_name(index);
  row.modified = tab_dirty(index);
  row.language = std::string(syntax::language_for_path(row.path));
  const auto [line, col] = tab_cursor(index);
  row.cursor_line = line;
  row.cursor_col = col;
  row.is_active = index == active_tab_index();
  row.is_untitled = row.path.empty();
  return row;
}

// One tabbar.render ask, flattened out of tab_bar_items' loop: builds the
// 9-field row via tabbar_material and replaces item.name ONLY on a
// non-empty answer (the caller re-measures the width from the final
// text). The caller owns the slot check, the frame budget scope and the
// live-size re-check — label_for assumes all three.
void App::label_for(std::size_t index, ui::Tab_bar_item &item,
                    const std::vector<std::string> &mode_stack) const {
  script::Tabbar_material material = tabbar_material(index);
  if (std::string label = script_->tabbar_text(material, mode_stack);
      !label.empty())
    item.name = std::move(label);
}

// -- filetree.render asks (the file tree's draw-time name slot) -------------

// The three closures File_tree_view arms per render pass, mirroring
// tab_bar_items' shape one bar over. begin is the no-slot fast path: one
// name-only registry scan per pass — zero Lua work and zero allocations
// when nothing registered filetree.render — then ONE frame-wide budget
// scope for the whole pass (one 20 ms stall per pass, not one per row)
// and one focused-mode-stack copy hoisted for the closures (tab_bar_items'
// stack is a local; the closures cannot share locals). end closes the
// scope. decorate asks one row; a non-empty answer replaces the row's
// name text and the view re-fits the truncation from the final text.
// Mid-pass tree mutations are the view's own generation check (the view
// owns the snapshot; the pass stops reading the invalidated cache).
bool App::filetree_asks_begin() {
  filetree_asks_live_ =
      script_ != nullptr && script_->has_slot("filetree.render");
  if (!filetree_asks_live_)
    return false;
  filetree_mode_stack_ = script_->focused_mode_stack();
  script_->memory_guard().begin_frame(script::MemoryGuard::kFileTreeTimeout);
  return true;
}

void App::filetree_asks_end() {
  if (!filetree_asks_live_)
    return;
  filetree_asks_live_ = false;
  script_->memory_guard().end_frame();
}

std::optional<std::string> App::filetree_decorate(const ui::Filetree_row &row) {
  // The frame budget spent: the remaining rows keep their built-in names.
  if (!filetree_asks_live_ || script_ == nullptr ||
      script_->memory_guard().frame_exhausted())
    return std::nullopt;
  // The view's row arrives as-is: field-identical to what the engine
  // turns into the Lua table, so no per-row material copy.
  std::string answer = script_->filetree_text(row, filetree_mode_stack_);
  if (answer.empty())
    return std::nullopt;
  return answer;
}

// One installer for the two File_tree_view construction sites (the
// sidebar in the constructor and otter.panel.create's instance): the
// both-sites rule is structural, a third site cannot forget the asks.
void App::install_filetree_asks(ui::File_tree_view &view) {
  view.set_ask_begin([this] { return filetree_asks_begin(); });
  view.set_ask_end([this] { filetree_asks_end(); });
  view.set_decorate(
      [this](const ui::Filetree_row &row) { return filetree_decorate(row); });
  // A panel created after the snapshot settled inherits the mark provider
  // here; the active flip only walks the panels that already exist.
  if (git_marks_active_)
    git_apply_marks(view);
}

App::Editor_pane *App::strip_at(float x, float y) {
  for (const auto &pane : editor_panes_) {
    if (pane->container == nullptr || pane->container->rect().empty())
      continue;
    const ui::Rect &r = pane->container->rect();
    if (r.contains(x, y) &&
        y < r.y + std::min(r.h, ui::kTabBarHeight))
      return pane.get();
  }
  return nullptr;
}

ui::Tab_bar_geometry App::tab_bar_geometry(const Editor_pane &pane) const {
  return ui::compute_tab_bar(pane.container->rect(), tab_bar_items(pane),
                             pane.strip_first == 0
                                 ? std::nullopt
                                 : std::optional<std::size_t>(pane.strip_first));
}

ui::Rect App::editor_body_rect(const Editor_pane &pane) const {
  // The strip takes layout space at the panel's top; min() keeps a panel
  // shorter than the strip from yielding a negative body height.
  const ui::Rect &panel = pane.container->rect();
  const float strip = std::min(panel.h, ui::kTabBarHeight);
  return ui::Rect{panel.x, panel.y + strip, panel.w, panel.h - strip};
}

// quit_forget quits NOW, so a dirty background tab must not be dropped
// silently: its unsaved history is discarded explicitly, exactly like the
// active tab's.
void App::discard_all_unsaved() {
  for (const auto &t : tabs_) {
    if (auto discarded = t->editor.discard_unsaved_history(); !discarded)
      log_.warning("quit_forget: " + history::message(discarded.error()));
  }
}

bool App::open_path(const std::filesystem::path &path) {
  // path::string() can throw std::system_error on Windows when the native
  // path is not representable in the narrow encoding; the tree model's
  // to_name() guards the same conversion, so fail into a notice instead of
  // letting an exception escape the event loop.
  std::string name;
  try {
    name = path.string();
  } catch (const std::system_error &) {
    show_status_notice("Cannot open file: unrepresentable path");
    return false;
  }
  if (!load_file(name))
    return false;
  // A tree CLICK opens the file but keeps the tree focused (the user is
  // browsing; the next click or wheel must stay in the panel). Every other
  // activation path (fuzzy, file ops, open_recent) hands the keyboard back.
  if (!tree_click_open_) {
    if (Editor_pane *editor = focused_editor_pane())
      focus_manager_.set_focus(editor->container->id());
  }
  return true;
}

void App::save_file() {
  if (tab().editor.read_only()) {
    // A generated buffer has no path to save onto and must never reach the
    // save-as dialog: refuse with the one wording the seam promises.
    status_notice_ = "Read-only buffer";
    return;
  }
  if (tab().editor.has_pending_edit_job()) {
    status_notice_ = "Cutting... save when it finishes";
    return;
  }
  if (save_) {
    status_notice_ = kSaving_in_progress_notice;
    return;
  }
  if (!tab().session.has_path()) {
    // nothing to save over yet: route through save-as
    dialog_intent_ = detail::Dialog_intent::save_as;
    dialog_.show_save(*window_);
    return;
  }
  start_save(tab().session.path(), /*save_as=*/false);
}

void App::save_file_as(const std::string &path) {
  if (tab().editor.read_only()) {
    status_notice_ = "Read-only buffer";
    return;
  }
  if (tab().editor.has_pending_edit_job()) {
    status_notice_ = "Cutting... save when it finishes";
    return;
  }
  if (save_) {
    status_notice_ = kSaving_in_progress_notice;
    return;
  }
  start_save(path, /*save_as=*/true);
}

} // namespace otter::app
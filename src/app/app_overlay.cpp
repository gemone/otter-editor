#include "app/app.h"
#include "platform/fonts.h"
#include "app/progress.h"
#include "app/session.h"
#include "document/property.h"
#include "editor/wrap.h"
#include "file/file.h"
#include "file/operations.h"
#include "git/cache.h"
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
#include "platform/heap.h"
#include "platform/mmap.h"
#include "platform/uri.h"
#include "platform/path.h"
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

namespace {

// The pressed row's stable identity per git-panel tab: what a context-menu
// action must still find selected when it is picked (an async install may
// have rebuilt the rows and clamped the selection elsewhere meanwhile).
const std::string &git_row_identity(const ui::Git_view::Row &row,
                                    const std::string &tab) {
  if (tab == "status")
    return row.path;
  if (tab == "branches" || tab == "tags" || tab == "remotes")
    return row.name;
  return row.id;
}

std::string action_row_text(std::string_view tag, std::string_view label) {
  return "[" + std::string(tag) + "] " + std::string(label);
}


// The filter is edited like the fuzzy query: byte offsets never split a UTF-8
// sequence. `continuation(c)` is the keymap's lead-byte test.

} // namespace

std::string popup_action_row(std::size_t slot, std::string_view label) {
  return action_row_text(std::to_string(slot + 1), label);
}

std::string popup_action_key_rows(std::string_view key,
                                  std::string_view label) {
  return action_row_text(key, label);
}

std::string popup_action_hint(std::string_view label) {
  return "Enter: " + std::string(label) + "  Esc dismiss";
}

std::string popup_action_hint(std::string_view label, std::size_t count) {
  if (count > 1)
    return "Enter: " + std::string(label) +
           "  \xE2\x86\x91\xE2\x86\x93 select"
           "  Esc dismiss";
  return popup_action_hint(label);
}

Action_window popup_action_window(std::span<const Popup_action> actions,
                                  std::size_t selected) {
  Action_window window;
  if (actions.empty())
    return window;
  window.visible = std::min(actions.size(), kPopupActionVisible);
  // Keep the selection inside the window (the shared list-view rule, so the
  // reveal edge cannot drift from the panels).
  window.scroll =
      ui::list_view::scroll_to_show(0, std::min(selected, actions.size() - 1),
                                    actions.size(), window.visible);
  window.more_above = window.scroll > 0;
  window.more_below = window.scroll + window.visible < actions.size();
  window.rows.reserve(window.visible + 2);
  if (window.more_above)
    window.rows.push_back("\xE2\x86\x91 more");
  for (std::size_t i = window.scroll; i < window.scroll + window.visible; ++i) {
    const Popup_action &action = actions[i];
    // The number is the ABSOLUTE slot, so digits keep matching the rows the
    // card renders even while the window is scrolled.
    window.rows.push_back(
        action.key.empty() ? popup_action_row(i, action.label)
                           : popup_action_key_rows(action.key, action.label));
  }
  if (window.more_below)
    window.rows.push_back("\xE2\x86\x93 more");
  return window;
}

std::optional<Popup_anchor> parse_popup_anchor(std::string_view name) {
  for (const Anchor_name &row : kAnchor_names)
    if (row.name == name)
      return row.anchor;
  return std::nullopt;
}

std::string_view popup_anchor_name(Popup_anchor anchor) {
  for (const Anchor_name &row : kAnchor_names)
    if (row.anchor == anchor)
      return row.name;
  return "top-center";
}

// -- prompt / popup dialogs ------------------------------------------------

// The redirect openers share this supersede: an outgoing prompt routes its
// cancel exactly once (the data moves out first -- switch_to is idempotent
// for a same-state re-open, so on_exit would drop the callback), picker and
// card storage drops, LSP panels close (dispatch_key consults them before
// the redirect layer and would eat Esc/Enter), pending chords and IME
// preedit die. Callers install their storage between the two halves;
// open_popup keeps its own body (it queues instead of discarding).
void App::supersede_redirects() {
  if (prompt_) {
    detail::Prompt outgoing = std::move(*prompt_);
    prompt_.reset();
    if (outgoing.cancel)
      outgoing.cancel();
  }
  discard_popups();
  fuzzy_.reset();
  browser_.reset();
  close_lsp_panels();
  cancel_pending();
  clear_preedit();
}

// The switch half of the shared opener body: clear the emptied surface's
// state (so switch_back cannot return into nothing) and give the target
// the keyboard. False = the target refused (logged); the caller resets
// whatever it installed.
bool App::enter_redirect(std::string_view target) {
  clear_superseded_redirect(target);
  if (auto switched = states_.switch_to(std::string(target)); !switched) {
    log_.warning(std::string(target) + " switch failed: " +
                 keymap::state::message(switched.error()));
    return false;
  }
  return true;
}

bool App::open_prompt(detail::Prompt prompt) {
  if (prompt_cancel_in_flight_) {
    // Requested from a prompt's own cancel hook: the switch that is running
    // this exit would overwrite the new state, so it waits for the tick. A
    // second request displaces the parked one: its cancel runs so Lua can
    // release whatever it set up.
    if (pending_prompt_ && pending_prompt_->cancel)
      pending_prompt_->cancel();
    pending_prompt_ = std::move(prompt);
    return true;
  }
  supersede_redirects();
  prompt_ = std::move(prompt);
  if (!enter_redirect("prompt")) {
    prompt_.reset(); // never leave a dialog with no state to submit it
    return false;
  }
  return true;
}

bool App::open_text_prompt(std::string title, std::string initial,
                           std::function<void(const std::string &)> on_submit,
                           std::function<void()> on_cancel) {
  detail::Prompt prompt;
  prompt.title = std::move(title);
  prompt.line.buffer = std::move(initial);
  prompt.line.caret = prompt.line.buffer.size();
  prompt.submit = std::move(on_submit);
  prompt.cancel = std::move(on_cancel);
  return open_prompt(std::move(prompt));
}

void App::clear_pending_prompt() { pending_prompt_.reset(); }

void App::open_popup(detail::Popup popup) {
  // Parse the static body once, here (the sole queue entry): the draw path
  // then only walks runs. The stored body bytes are untouched.
  popup.markdown = render::parse_markdown(popup.body);
  // An ACTION card never supersedes a live prompt/M-x/picker: an async
  // failure (the save retry is the first caller) must not kill a half-typed
  // command line. It queues and the existing promote path takes over once
  // the surface closes. A confirm card keeps the older supersede behavior.
  if (popup.defer_while_redirect && echo_active()) {
    popups_.push_back(std::move(popup));
    popup_promote_pending_ = true;
    return;
  }
  // A non-modal card joins the same queue but never takes the keyboard: no
  // state switch, no focus/IME move. It draws as the front card until Esc or
  // a click dismisses it. A modal queued behind a non-modal front waits too:
  // that card still owns the one visible slot, and the modal takes the
  // keyboard only once it is dismissed (promote_queued_popup).
  if (!popup.modal || (!popups_.empty() && !popups_.front().modal)) {
    popups_.push_back(std::move(popup));
    return;
  }
  // A new dialog supersedes the OTHER redirect surfaces exactly like
  // open_prompt does: their cancel/no runs once, then they are dropped. A
  // live popup is not superseded — the new one queues behind it, so at most
  // one popup is ever visible/keyed.
  if (prompt_) {
    detail::Prompt outgoing = std::move(*prompt_);
    prompt_.reset();
    if (outgoing.cancel)
      outgoing.cancel();
  }
  fuzzy_.reset();
  close_lsp_panels();
  const bool live = popup_modal_active();
  popups_.push_back(std::move(popup));
  if (live)
    return; // "popup" already owns the keyboard; this one waits its turn
  cancel_pending();
  clear_preedit();
  if (!enter_redirect("popup")) {
    // Never leave a card with no state to dismiss it — but every queued
    // card still gets its decline callback exactly once.
    discard_popups();
  }
}

void App::dismiss_top_popup() {
  if (popups_.empty())
    return;
  detail::Popup outgoing = std::move(popups_.front());
  popups_.pop_front();
  if (outgoing.no)
    outgoing.no();
  // The menu's one-shot rows go with the card (see erase_menu_rows).
  erase_menu_rows(outgoing);
  // The state is already gone on this path (Esc, C-g, a focus click): the
  // next queued card must take the keyboard, or the remaining popups would
  // draw without any way to answer them and freeze the toast countdown.
  // Switching inside on_exit would transition mid-exit, so the next key
  // dispatch (or the service tick) performs it.
  if (popup_modal_active() && states_.active_name() != "popup")
    popup_promote_pending_ = true;
}

void App::discard_popups() {
  while (!popups_.empty())
    dismiss_top_popup();
}

detail::Popup App::take_front_popup() {
  detail::Popup outgoing = std::move(popups_.front());
  popups_.pop_front();
  // Leave the state BEFORE the callback (the popup_yes contract): the data is
  // already out, and the flag keeps the state's on_exit from declining the
  // popup that is now at the front.
  if (outgoing.modal && states_.active_name() == "popup") {
    popup_dismissing_ = true;
    switch_state_back();
    popup_dismissing_ = false;
  }
  return outgoing;
}

void App::popup_dismiss(bool accepted) {
  if (popups_.empty())
    return;
  detail::Popup outgoing = take_front_popup();
  if (accepted) {
    if (!outgoing.actions.empty()) {
      run_action(outgoing, selected_action(outgoing));
    } else if (outgoing.yes) {
      outgoing.yes();
    }
  } else if (outgoing.no) {
    outgoing.no();
  }
  // The menu's one-shot rows go with the card (see erase_menu_rows).
  erase_menu_rows(outgoing);
  // A queued modal becomes live: the front is the only card to show/key now.
  promote_queued_popup();
}

void App::popup_run_action(std::size_t index) {
  if (popups_.empty() || index >= popups_.front().actions.size())
    return; // out of range (or no action at all): the card stays live
  detail::Popup outgoing = take_front_popup();
  // Promote first so a queued card takes the keyboard even if the action
  // opens another surface.
  promote_queued_popup();
  // Exactly once: the card is out of the deque before its callback runs.
  run_action(outgoing, index);
  // The menu's one-shot rows go with the card — AFTER the run (the run must
  // still resolve its own ref), unlike the dismiss paths where the erase
  // lands right after the pop.
  erase_menu_rows(outgoing);
}

void App::run_action(const detail::Popup &outgoing, std::size_t index) {
  if (index >= outgoing.actions.size())
    return;
  const Popup_action &action = outgoing.actions[index];
  if (action.lua_ref != 0 && script_ != nullptr) {
    switch (script_->actions().run(action.lua_ref)) {
    case script::ActionRegistry::Outcome::ran:
      break;
    case script::ActionRegistry::Outcome::stale_generation: // reload path
    case script::ActionRegistry::Outcome::gone:             // rollback path
      log_.warning("stale action on card: " + outgoing.title);
      post_message(Severity::warn, std::string(kAction_unavailable_reloaded),
                   Message_options{.source = "lua"});
      break;
    }
    return;
  }
  if (action.run)
    action.run();
}

// The body rows a card draws: the newline split count clipped to what fits
// above the status bar (draw_popup's cap — the same 14px chrome rows and
// extra_rows math). popup_row_at mirrors the SAME clip: without it a long
// body would place the band at a different line than the drawer.
std::size_t popup_drawn_body_lines(std::size_t split_lines, bool modal,
                                   const Action_window &window, float line_h,
                                   float status_top) {
  const float extra_rows =
      (modal ? 2.0f : 1.0f) + static_cast<float>(window.rows.size());
  const float max_h = std::max(0.0f, status_top - kOverlayTop) - 14.0f;
  const auto max_rows =
      static_cast<std::size_t>(std::max(1.0f, max_h / line_h - extra_rows));
  return std::min(split_lines, max_rows);
}

std::optional<std::size_t> App::popup_row_at(float x, float y) const {
  if (popups_.empty() || !popup_rect_.contains(x, y))
    return std::nullopt;
  const detail::Popup &card = popups_.front();
  if (card.actions.empty())
    return std::nullopt;
  // The drawer's geometry: the title row sits at +6px, the body starts one
  // line lower plus a 4px gap, and the action rows begin 2px below the
  // body's last line (draw_popup). line_height is the render backend's
  // measure — the same value the card was laid out with. kPopupBandPad is
  // the 6+4+2 sum the drawer uses, and the body row count goes through the
  // SHARED clip helper, so a clipped body cannot shift the band.
  const float line_h = backend_ != nullptr ? backend_->line_height() : 0.0f;
  if (line_h <= 0.0f)
    return std::nullopt;
  // The body's drawn rows: the same split (an empty body reserves one row)
  // and the same clip the drawer applies.
  std::size_t split_lines = 1;
  for (const char c : card.body)
    if (c == '\n')
      ++split_lines;
  const Action_window window =
      popup_action_window(card.actions, card.action_selected);
  const float band_top =
      popup_rect_.y + kPopupBandPad +
      static_cast<float>(1 + popup_drawn_body_lines(split_lines, card.modal,
                                                    window, line_h,
                                                    layout_.status_top)) *
          line_h;
  const float offset = y - band_top;
  if (offset < 0.0f)
    return std::nullopt;
  std::size_t row = static_cast<std::size_t>(offset / line_h);
  // Map the drawn row to its absolute slot: the "↑ more" indicator (when
  // shown) occupies drawn row 0, then [scroll, scroll+visible) follows.
  if (window.more_above && row == 0)
    return std::nullopt;
  if (window.more_above)
    --row;
  if (row >= window.visible)
    return std::nullopt; // "↓ more" indicator, hint row, or past the band
  return window.scroll + row;
}

bool App::consume_press_away_card(float x, float y) {
  if (popups_.empty() || !popups_.front().dismiss_on_press_away)
    return false; // no live context menu: nothing consumes the press here
  if (const std::optional<std::size_t> row = popup_row_at(x, y)) {
    popup_run_action(*row);
    return true;
  }
  // A press away (or on the title/hint band): dismiss, and stop here so the
  // same press can never reopen the menu.
  popup_dismiss(false);
  return true;
}

void App::erase_menu_rows(const detail::Popup &card) {
  if (!card.dismiss_on_press_away || script_ == nullptr)
    return; // only a context menu's rows are one-shot
  script::ActionRegistry &registry = script_->actions();
  for (const Popup_action &action : card.actions)
    if (action.lua_ref != 0)
      registry.erase(action.lua_ref);
}

void App::prune_script_actions(bool announce) {
  if (script_ == nullptr)
    return; // no Lua refs can exist without the engine
  script::ActionRegistry &registry = script_->actions();
  const std::uint64_t generation = registry.generation();

  // Every stale ref on a card counts: one card may mix a reloaded ref with
  // one the rollback removed, and each reason gets its own warning.
  bool any_reloaded = false;
  bool any_removed = false;
  const auto drop = [&](const detail::Popup &card) {
    bool reloaded = false;
    bool removed = false;
    for (const Popup_action &action : card.actions) {
      if (action.lua_ref == 0 || registry.alive(action.lua_ref))
        continue;
      if (registry.generation_of(action.lua_ref) != generation)
        reloaded = true;
      else
        removed = true;
    }
    if (!reloaded && !removed)
      return false;
    any_reloaded |= reloaded;
    any_removed |= removed;
    log_.warning("action card dropped: " + card.title + " (" +
                 (reloaded ? "reloaded" : "removed") + ")");
    return true;
  };

  // The front leaves through take_front_popup() so the "popup" state exits
  // exactly as popup_dismiss does (its on_exit must not decline twice).
  if (!popups_.empty() && drop(popups_.front())) {
    detail::Popup outgoing = take_front_popup();
    // The dropped card's one-shot rows go with it (the erase validates the
    // ref, so a ref this very prune already reported stale erases nothing).
    erase_menu_rows(outgoing);
  }
  std::erase_if(popups_, [&](const detail::Popup &card) {
    const bool gone = drop(card);
    if (gone)
      erase_menu_rows(card);
    return gone;
  });

  // At most one message per reason; the centre's dedup collapses repeats.
  // A detection probe is quiet: its file body runs but always rolls back.
  if (announce) {
    if (any_reloaded)
      post_message(Severity::warn, std::string(kAction_unavailable_reloaded),
                   Message_options{.source = "lua"});
    if (any_removed)
      post_message(Severity::warn, std::string(kAction_unavailable_removed),
                   Message_options{.source = "lua"});
  }
  // A live modal card must own the keyboard. This covers both a dropped
  // front and a C++ card that survived the exit guard while restore put the
  // baseline state back: without the re-arm it would be drawn but unkeyed.
  if (!popups_.empty() && popup_modal_active() &&
      states_.active_name() != "popup")
    popup_promote_pending_ = true;
  if (popups_.empty() && states_.active_name() == "popup")
    switch_state_back();
}

std::size_t App::selected_action(const detail::Popup &card) {
  if (card.actions.empty())
    return 0;
  return std::min(card.action_selected, card.actions.size() - 1);
}

std::size_t App::popup_selected_action() const {
  if (popups_.empty())
    return 0;
  return selected_action(popups_.front());
}

std::size_t App::popup_action_count() const {
  return popups_.empty() ? 0 : popups_.front().actions.size();
}

std::vector<std::string> App::popup_action_labels() const {
  std::vector<std::string> labels;
  if (popups_.empty())
    return labels;
  labels.reserve(popups_.front().actions.size());
  for (const Popup_action &action : popups_.front().actions)
    labels.push_back(action.label);
  return labels;
}

bool App::handle_action_card_key(const key::Key &k) {
  // Only the LIVE card owns the keyboard; a deferred card (opened mid-M-x or
  // behind a prompt) must let the character reach that surface instead.
  if (!popup_modal_active() || states_.active_name() != "popup")
    return false;
  if (k.mods != key::mod_none)
    return false;
  // A declared key is a printable (letters lowercase; punctuation may arrive
  // shift-folded). Other keys keep their normal route, so digits never fight
  // the slots.
  if (k.code < 0x21 || k.code > 0x7E)
    return false;
  const detail::Popup &card = popups_.front();
  for (std::size_t i = 0; i < card.actions.size(); ++i) {
    const Popup_action &action = card.actions[i];
    if (!action.key.empty() &&
        static_cast<unsigned char>(action.key.front()) == k.code) {
      // Run first: closing the card switches states, and the switch's
      // sync_text_input would clear a swallow armed before it. Arm after so
      // the key's TEXT_INPUT cannot land in the document it returns to.
      popup_run_action(i);
      arm_swallow(k);
      return true;
    }
  }
  return false;
}

void App::move_action_selection(int delta) {
  if (popups_.empty() || popups_.front().actions.size() <= 1)
    return;
  detail::Popup &card = popups_.front();
  const std::size_t count = card.actions.size();
  const std::size_t current = std::min(card.action_selected, count - 1);
  card.action_selected =
      delta > 0 ? (current + 1) % count : (current + count - 1) % count;
}

void App::promote_queued_popup() {
  // A non-modal front owns no keyboard, so there is nothing to promote and
  // nothing to re-arm: the flag must not pin itself on such a queue.
  if (!popup_modal_active())
    return;
  if (states_.active_name() == "popup")
    return;
  // Another redirect surface (prompt, M-x, a picker) still owns the keyboard
  // — the user may be mid-typing. Switching to the card would run that
  // surface's on_exit (dropping its query) and record it as the state to
  // return to, so answering the card would land in a blank M-x/prompt.
  // Wait for it to close: dispatch_key and the service tick retry this.
  if (echo_active()) {
    popup_promote_pending_ = true;
    return;
  }
  if (auto switched = states_.switch_to("popup"); !switched)
    log_.warning("popup switch failed: " +
                 keymap::state::message(switched.error()));
}

bool App::popup_modal_active() const {
  return !popups_.empty() && popups_.front().modal;
}

detail::Popup App::make_card(std::string title, std::string body,
                          Severity severity, bool modal) {
  detail::Popup popup;
  popup.title = std::move(title);
  popup.body = std::move(body);
  popup.severity = severity;
  popup.modal = modal;
  return popup;
}

void App::open_modal_popup(std::string title, std::string body,
                           bool default_yes, std::function<void()> yes,
                           std::function<void()> no, Severity severity) {
  detail::Popup popup = make_card(std::move(title), std::move(body), severity, true);
  // A confirm card keeps the centred default (a destructive question should
  // not jump to a corner); message cards follow the configured anchor.
  popup.anchor = Popup_anchor::top_center;
  popup.default_yes = default_yes;
  popup.yes = std::move(yes);
  popup.no = std::move(no);
  popup.hint = popup_confirm_hint(default_yes);
  open_popup(std::move(popup));
}

void App::open_action_popup(std::string title, std::string body,
                            std::vector<Popup_action> actions,
                            Severity severity) {
  if (actions.size() > kPopupActionSlots) {
    log_.warning("action card truncated from " +
                 std::to_string(actions.size()) + " to " +
                 std::to_string(kPopupActionSlots) + " actions");
    actions.resize(kPopupActionSlots);
  }
  detail::Popup popup = make_card(std::move(title), std::move(body), severity, true);
  popup.anchor = popup_anchor_;
  // Actions require a decision: an action card is always modal and Enter
  // accepts. The accept path runs the HIGHLIGHTED row (action_selected), so
  // `yes` is not set for action cards — y/Enter share one code path.
  popup.default_yes = true;
  popup.defer_while_redirect = true;
  popup.actions = std::move(actions);
  // Only a confirm card keeps the stored hint; an action card derives it
  // per frame from the highlighted row (action_selected moves).
  if (popup.actions.empty())
    popup.hint = popup_confirm_hint(popup.default_yes);
  open_popup(std::move(popup));
}

// Enter in a prompt dialog (D2 lift): the data moves out FIRST so the
// state's on_exit cannot route a cancel for a dialog that is
// successfully submitting.
void App::prompt_submit() {
  if (!prompt_)
    return;
  detail::Prompt submitted = std::move(*prompt_);
  prompt_.reset();
  switch_state_back();
  if (submitted.submit)
    submitted.submit(submitted.line.buffer);
}

// The file tree's context-menu gesture (D2 lift of the filetree_menu
// command body; the card build lives in script/ beside the registries).
void App::open_filetree_menu() {
  if (script_ == nullptr)
    return; // no engine, no menu (built-ins may be absent)
  auto *panel = focused_file_tree();
  if (panel == nullptr)
    return; // the menu is a panel-layer gesture
  ui::Panel *slot = focus_manager_.focus();
  if (slot == nullptr)
    return;
  // The pointer must be inside the file-tree panel's rect (the panel
  // hit test, not pointer_y_ alone): a stale by-name invocation with
  // the pointer over the editor — or anywhere else — is a silent
  // no-op, and a menu can never open for a row the pointer is not over.
  ui::Panel *hit = hit_panel(pointer_x_, pointer_y_);
  if (hit == nullptr || hit != slot)
    return;
  // The row under the captured pointer (the press put it there); a
  // blank strip is a silent no-op.
  const float local_y = pointer_y_ - slot->rect().y;
  const auto row = panel->row_under(local_y);
  if (!row)
    return;
  const file::TreeNode &node = *file_tree().visible()[*row];
  // Depth reuses the view's own depth_at (the render pass's shared
  // computation, not a re-derived copy); the card build (info table,
  // filtering, the ActionRegistry wrapping, the truncation warning)
  // lives in script/ (ScriptEngine::build_menu) beside the registries.
  const script::Menu_build build = script_->build_menu(
      script::Menu_row{node.path, node.name, node.is_dir, node.is_symlink,
                       node.expanded, panel->depth_at(*row)},
      kPopupActionSlots);
  std::vector<Popup_action> card;
  card.reserve(build.rows.size());
  for (const script::Menu_action &menu : build.rows) {
    Popup_action row_action;
    row_action.label = menu.label;
    row_action.lua_ref = menu.ref;
    card.push_back(std::move(row_action));
  }
  open_context_menu(node.name, std::move(card));
}

// The git panel's context-menu gesture (G-V2c-1): the file tree's guards in
// the same order, then the active tab decides whether a card exists at all.
// A right press is a selection gesture: the pointer row becomes the selected
// row before the card opens, and only when a card actually opens, so the
// menu-less right-click (a tab with no registered rows, or no plugin) is a
// no-op.
void App::open_git_menu() {
  if (script_ == nullptr)
    return; // no engine, no menu
  ui::Git_view *view = focused_git_view();
  if (view == nullptr)
    return; // the menu is a panel-layer gesture
  ui::Panel *slot = focus_manager_.focus();
  if (slot == nullptr)
    return;
  // The pointer must be inside the focused panel's rect: a stale by-name
  // invocation with the pointer elsewhere is a silent no-op (the right-press
  // path focuses the panel under the pointer before dispatching).
  ui::Panel *hit = hit_panel(pointer_x_, pointer_y_);
  if (hit == nullptr || hit != slot)
    return;
  const auto row = view->row_under(pointer_y_ - slot->rect().y);
  if (!row)
    return; // the tab strip or the blank strip below the rows
  const std::vector<ui::Git_view::Row> &rows = view->rows();
  if (*row >= rows.size())
    return;
  // A COPY: build_git_menu reads live user Lua, and a metatable could run a
  // command that rebuilds the panel's rows out from under this reference.
  const ui::Git_view::Row pressed = rows[*row];
  if (pressed.header)
    return; // headers open nothing
  const std::string tab = view->active_tab_name();
  if (tab != "status" && tab != "branches" && tab != "tags" &&
      tab != "remotes" && tab != "history" && tab != "stash" &&
      tab != "worktrees")
    return; // no tab outside the strip builds a card
  const script::Git_menu_build build =
      script_->build_git_menu(tab, kPopupActionSlots);
  if (!build.skipped.empty()) {
    std::string names;
    for (const std::string &name : build.skipped) {
      if (!names.empty())
        names += ", ";
      names += name;
    }
    status_notice_ = "Git menu: unknown command " + names;
  }
  if (build.rows.empty())
    return; // nothing registered: never move the selection
  std::vector<Popup_action> card;
  card.reserve(build.rows.size());
  // The card outlives async installs that rebuild the rows: every row-bound
  // action re-checks that the selected row is still the one the card was
  // opened on, so Stage/Open never act on a clamped-away neighbor. Rows that
  // act on the whole tab (Stage all / Unstage all / Commit…) skip that check
  // — a 5 s status install must not fail them — while still re-checking the
  // tab, the repository binding and the command's liveness.
  const std::string expected_identity = git_row_identity(pressed, tab);
  // The cache generation bumps on bind / invalidate_status, never on a status
  // install: an agnostic row captured before a workspace rebind must not run
  // against the new repository.
  const std::uint64_t generation =
      git_cache_ != nullptr ? git_cache_->generation() : 0;
  for (const script::Git_menu_action &menu : build.rows) {
    Popup_action action;
    action.label = menu.label;
    // The command id is re-checked at pick time: a reload/rollback may have
    // retired it between open and pick.
    const command::CommandId id = menu.command;
    const bool row_agnostic = menu.row_agnostic;
    action.run = [this, id, tab, expected_identity, row_agnostic,
                  generation]() {
      ui::Git_view *current = git_panel_view();
      if (current == nullptr || current->active_tab_name() != tab) {
        status_notice_ = "Git row changed; reopen the menu";
        return;
      }
      if (row_agnostic) {
        const std::uint64_t now =
            git_cache_ != nullptr ? git_cache_->generation() : 0;
        if (now != generation) {
          status_notice_ = "Workspace changed; reopen the menu";
          return;
        }
      } else if (current->selected() >= current->rows().size() ||
                 git_row_identity(current->rows()[current->selected()], tab) !=
                     expected_identity) {
        status_notice_ = "Git row changed; reopen the menu";
        return;
      }
      if (commands_.get(id) == nullptr) {
        status_notice_ = "Git action is unavailable";
        return;
      }
      if (auto ran = commands_.execute(id); !ran)
        status_notice_ = "Git action failed";
    };
    card.push_back(std::move(action));
  }
  std::string title;
  if (tab == "status")
    title = pressed.path;
  else if (tab == "branches" || tab == "tags" || tab == "remotes")
    title = pressed.name;
  else if (tab == "history")
    title = pressed.id.substr(0, 7); // the short oid
  else
    title = pressed.id; // the stash ref / the worktree path
  if (title.empty())
    title = pressed.text;
  static_cast<void>(view->select_row(*row));
  open_context_menu(std::move(title), std::move(card));
}

void App::open_context_menu(std::string title,
                            std::vector<Popup_action> actions) {
  if (actions.empty())
    return;
  detail::Popup popup = make_card(std::move(title), /*body=*/std::string{},
                          Severity::info, /*modal=*/true);
  // The context menu draws at the pointer CAPTURED NOW — the anchor goes on
  // the card, so motion after open never moves it (the drawer reads
  // anchor_x/anchor_y, not the live pointer). Otherwise identical to an
  // action card (modal, Enter runs the highlighted row, defer-while-redirect,
  // dismisses on any press away from its rows).
  popup.anchor = Popup_anchor::pointer;
  popup.anchor_x = pointer_x_;
  popup.anchor_y = pointer_y_;
  popup.dismiss_on_press_away = true;
  popup.default_yes = true;
  popup.defer_while_redirect = true;
  popup.actions = std::move(actions);
  open_popup(std::move(popup));
}

std::uint64_t App::post_lua_action_message(Severity severity, std::string text,
                                           Message_options options,
                                           std::vector<Script_action> actions) {
  std::vector<Popup_action> rows;
  rows.reserve(actions.size());
  for (Script_action &action : actions) {
    Popup_action row;
    row.label = std::move(action.label);
    row.key = std::move(action.key);
    row.lua_ref = action.ref;
    rows.push_back(std::move(row));
  }
  // title = the message text, body = its detail — the same shape the C++
  // Save-failed card uses. Always modal (open_action_popup forces it) and
  // deferring (it must not kill a half-typed prompt).
  open_action_popup(text, options.detail, std::move(rows), severity);
  return notifications_.record(severity, std::move(text), std::move(options));
}

void App::open_nonmodal_popup(std::string title, std::string body,
                              Severity severity) {
  detail::Popup popup = make_card(std::move(title), std::move(body), severity, false);
  popup.anchor = popup_anchor_;
  open_popup(std::move(popup));
}

void App::clear_superseded_redirect(std::string_view target) {
  const std::string &active = states_.active_name();
  if (active.empty() || active == target)
    return;
  // "mx" is a redirect surface too (its echo line owns typing), even though it
  // predates the prompt/popup/fuzzy triad. Only these names are cleared; a
  // mode or plugin state is legitimately something to return to.
  if (active == "mx" || active == "prompt" || active == "popup" ||
      active == "fuzzy" || active == "browser" || active == "references")
    // Return to the state the redirect was opened FROM (normal/visual), not
    // to none: clearing to none would silently turn a modal config into
    // plain insert after the popup closes.
    switch_state_back();
}

render::Color App::separator_color() const {
  // Every 1px chrome edge (panel seams, band tops, overlay frames) shares
  // panel.separator; the legacy kSeparator keeps a theme that omits the name
  // looking as before.
  return ui::resolve_color(&applied_theme_.styles, "panel.separator",
                           kSeparator);
}

render::Color App::overlay_chrome(std::string_view key,
                                  render::Color fallback) const {
  return render::chrome_color(&applied_theme_.styles, "overlay", {}, key,
                              fallback);
}

// The band's height (the fuzzy popup only — the command line lives in the
// status row), so update_geometry's content pass and draw_band's own
// geometry can never disagree within a frame.
// How many list rows fit above the status bar for a panel with
// `chrome_rows` fixed rows (a query/title line, margins): a tiled or short
// window gets a shorter list instead of a band over the whole editor.
std::size_t App::panel_row_capacity(float line_h,
                                    std::size_t chrome_rows) const {
  if (backend_ == nullptr || line_h <= 0.0f)
    return 0;
  const float available = std::max(0.0f, layout_.status_top - 10.0f);
  const float per_band = (static_cast<float>(chrome_rows) + 1.0f) * line_h +
                         10.0f;
  if (per_band >= available)
    return 0;
  return static_cast<std::size_t>((available - per_band) / line_h) + 1;
}

// The visual budget on top of raw capacity: a band never grows past a
// third of the space above the status bar, whatever the row caps allow.
// Twelve fixed rows is half of a half-screen tile; "the panel took the
// window" is exactly what this prevents on small tiles, while a tall
// window still gets the full row caps (the fraction does not bite).
std::size_t App::panel_row_budget(float line_h, std::size_t chrome_rows) const {
  const std::size_t fits = panel_row_capacity(line_h, chrome_rows);
  if (fits == 0)
    return 0;
  const float available = std::max(0.0f, layout_.status_top - 10.0f);
  const float rows =
      std::floor(available / 3.0f / line_h - static_cast<float>(chrome_rows));
  const std::size_t third = rows < 1.0f ? 1 : static_cast<std::size_t>(rows);
  return std::min(fits, third);
}

float App::band_height() const {
  if (backend_ == nullptr)
    return 0.0f;
  const float line_h = backend_->line_height();
  // The prompt line renders IN the status row (a command line) and a modal
  // popup owns its own card, so neither reserves a band: the editor keeps
  // its height while they are up.
  if (fuzzy_) {
    const std::size_t capacity = panel_row_budget(line_h, 1);
    const std::size_t rows = std::min(fuzzy_->panel.rows.size(), capacity);
    const std::size_t band_rows = rows == 0 ? 2 : rows + 1;
    return static_cast<float>(band_rows) * line_h + 10.0f;
  }
  if (references_band_) {
    const std::size_t rows =
        std::min(references_band_->refs.size(), std::size_t{12});
    const float extra = references_band_->pending ? 2.0f : 1.0f;
    return (static_cast<float>(rows) + extra) * line_h + 10.0f;
  }
  return 0.0f;
}

float App::draw_band(float height) {
  const float win_w = static_cast<float>(window_->size().first);
  // A full-width band immediately above the status bar: these surfaces are
  // their own strip, never a floating card that could cover the tree. The
  // clamp keeps a tall band (the fuzzy rows) on screen in a short window.
  const float y = std::max(0.0f, layout_.status_top - height);
  backend_->draw_rect(0.0f, y, win_w, height,
                      overlay_chrome("background", kPanelBg));
  backend_->draw_rect(0.0f, y, win_w, 1.0f,
                      overlay_chrome("border", separator_color()));
  return y;
}

void App::draw_edit_line(float x, float y, float line_h,
                         std::string_view prefix, std::string_view text,
                         std::size_t caret) {
  // The IME composition renders between the caret's neighbours, like the
  // editor does; without it a CJK input is invisible until the commit arrives.
  const std::size_t caret_in_preedit =
      std::min(preedit_cursor_, preedit_.size());
  const std::string before(text.substr(0, caret));
  const std::string after(text.substr(caret));
  const std::string composed = std::string(prefix) + before + preedit_ + after;
  const std::size_t caret_at = prefix.size() + caret + caret_in_preedit;
  // A query longer than the row scrolls horizontally: keep the caret at the
  // right edge instead of letting the line (and the caret anchor) run past
  // the window. The leading "..." marks the hidden prefix.
  const float right = static_cast<float>(window_->size().first) - kMargin;
  const float avail = right - x;
  std::size_t start = 0;
  bool scrolled = false;
  if (avail > 0.0f && backend_->measure_text(composed) > avail) {
    const float ellipsis_w = backend_->measure_text("...");
    start = ui::text_fit::scroll_window_start(
        composed, caret_at, avail, ellipsis_w,
        [&](std::string_view text) { return backend_->measure_text(text); });
    scrolled = true;
  }
  const std::string shown =
      (scrolled ? std::string("...") : std::string{}) + composed.substr(start);
  backend_->draw_text(x, y, shown, overlay_chrome("text", kNoticeFg));
  // The caret bar sits at the byte offset, never just at the end; the same
  // prefix measure also anchors the IME candidates.
  const float caret_x =
      (scrolled ? backend_->measure_text("...") : 0.0f) +
      backend_->measure_text(
          std::string_view(composed).substr(start, caret_at - start));
  backend_->draw_rect(x + caret_x, y, 2.0f, line_h,
                      overlay_chrome("accent", {235, 235, 120, 255}));
  window_->set_text_input_area(static_cast<int>(x + caret_x),
                               static_cast<int>(y), 2,
                               static_cast<int>(backend_->text_ascent()));
}

// -- fuzzy file finder --------------------------------------------------------

void App::open_fuzzy() {
  const std::filesystem::path root = file_tree_.root();
  if (root.empty()) {
    show_status_notice("Fuzzy find: no file tree root");
    return;
  }
  supersede_redirects();
  detail::Fuzzy_popup popup;
  popup.root = root;
  // The list rides the generic container: refill = the finder's scored
  // search, accept = open + the captured unwind (below). The exit target
  // lives on the App so it survives the panel state's exit.
  fuzzy_return_state_ = states_.previous_mode();
  fuzzy_open_root_ = root;
  fuzzy_ = std::move(popup);
  fuzzy_->panel.refill = [this](detail::List_panel &p) {
    if (fuzzy_)
      fuzzy_refilter();
    p.selected = 0;
  };
  fuzzy_->panel.accept = [this](const detail::List_panel::Row &row) {
    fuzzy_accept_selected(row.label);
    return true;
  };
  // Rebuild when the root changed, no index exists yet, or a published index
  // is empty (an empty tree that later gains files must not stay stale until
  // restart). A rebuild while the popup is open is safe: the finder publishes
  // an immutable snapshot under a generation guard, and service_timers
  // refilters when the new generation lands. Skip while one is in flight so a
  // second open does not cancel a scan that is already running.
  if (!fuzzy_finder_.has_index() || fuzzy_finder_.root() != root ||
      (!fuzzy_finder_.building() && fuzzy_finder_.index_size() == 0))
    fuzzy_finder_.rebuild_index(root);
  fuzzy_->index_seen = fuzzy_finder_.index_ready();
  fuzzy_refilter();
  if (!enter_redirect("fuzzy")) {
    fuzzy_.reset(); // never leave storage with no state to dismiss it
  } else {
    // Capture the state to return to now, while it is still well defined.
    fuzzy_->return_state = states_.previous_mode();
  }
}

void App::fuzzy_refilter() {
  if (!fuzzy_)
    return;
  // search() copies the published snapshot under its own mutex and scores
  // outside it, so this stays synchronous and never blocks a rebuild. The
  // popup renders plain paths, so it skips the offset pass.
  fuzzy_->matches =
      fuzzy_finder_.search(fuzzy_->panel.query.buffer, 50, false);
  fuzzy_->panel.rows.clear();
  fuzzy_->panel.rows.reserve(fuzzy_->matches.size());
  for (std::size_t i = 0; i < fuzzy_->matches.size(); ++i) {
    const std::string &path = fuzzy_->matches[i].path;
    fuzzy_->panel.rows.push_back({i, path,
                                  backend_ != nullptr
                                      ? backend_->measure_text(path)
                                      : 0.0f});
  }
}

// The container's accept hook (fires after the popup state exits, with
// only the row): the label is the root-relative path; the root and the
// unwind target were captured at open on the App. A refused open (a dirty
// buffer, an unreadable path) has closed the finder -- its own notice
// explains why -- and the exit unwinds to the state captured at open.
void App::fuzzy_accept_selected(const std::string &relative) {
  const std::filesystem::path absolute =
      fuzzy_open_root_ / platform::path_from_utf8(relative);
  const std::string return_to = fuzzy_return_state_;
  const std::optional<std::string> narrow = path_string(absolute);
  if (!narrow) {
    show_status_notice("Cannot open: unrepresentable path");
    return;
  }
  if (!load_file(*narrow))
    return;
  fuzzy_.reset();
  if (states_.active_name() == "fuzzy") {
    if (return_to.empty()) {
      switch_state_off();
    } else if (auto switched = states_.switch_to(return_to); !switched) {
      log_.warning("fuzzy return failed: " +
                   keymap::state::message(switched.error()));
      switch_state_off();
    }
  }
  if (Editor_pane *editor = focused_editor_pane())
    focus_manager_.set_focus(editor->container->id());
}

void App::draw_fuzzy(float line_h) {
  if (!fuzzy_)
    return;
  const float win_w = static_cast<float>(window_->size().first);
  // One query line plus up to ten result rows, in the same full-width band
  // above the status bar. With no results the "indexing.../no matches" line
  // still needs a row of its own.
  const std::size_t rows =
      std::min(fuzzy_->panel.rows.size(),
               std::min(std::size_t{10}, panel_row_budget(line_h, 1)));
  const std::size_t band_rows = rows == 0 ? 2 : rows + 1;
  const float y = draw_band(static_cast<float>(band_rows) * line_h + 10.0f);

  // Query line: "Find in <root>: <before><preedit><after>". The root label is
  // fitted so a deep root can never push the caret (and the IME anchor) off
  // screen.
  std::string root_label;
  try {
    root_label = platform::path_to_utf8(fuzzy_->root.filename());
    if (root_label.empty())
      root_label = platform::path_to_utf8(fuzzy_->root);
  } catch (const std::exception &) {
    root_label = "<unrepresentable root>";
  }
  const std::string label =
      fit_status_text(*backend_, "Find in " + root_label + ": ", win_w * 0.5f);
  const float text_y = y + 5.0f;
  draw_edit_line(kMargin, text_y, line_h, label, fuzzy_->panel.query.buffer, fuzzy_->panel.query.caret);

  if (rows == 0) {
    // Distinguish a scan still running from a finished, empty answer.
    const std::string message =
        fuzzy_finder_.building() ? "indexing..." : "no matches";
    backend_->draw_text(kMargin, text_y + line_h + 2.0f, message,
                        overlay_chrome("text", kStatusFg));
    return;
  }
  // Keep the selection inside the visible window (the list_view reveal rule).
  const std::size_t selected = fuzzy_->panel.selected;
  const std::size_t first_row = selected >= rows ? selected - rows + 1 : 0;
  for (std::size_t i = 0; i < rows; ++i) {
    const std::size_t index = first_row + i;
    const float row_y = text_y + static_cast<float>(i + 1) * line_h + 2.0f;
    if (index == selected)
      backend_->draw_rect(0.0f, row_y, win_w, line_h,
                          overlay_chrome("selection", kCurrentLineBg));
    backend_->draw_text(kMargin, row_y,
                        fit_status_text(*backend_, fuzzy_->panel.rows[index].label,
                                        win_w - 2.0f * kMargin),
                        index == selected
                            ? overlay_chrome("text.selected", kLineNoCurFg)
                            : overlay_chrome("text", kStatusFg));
  }
  if (fuzzy_->panel.rows.size() > rows) {
    const std::string more =
        "+" + std::to_string(fuzzy_->panel.rows.size() - rows) + " more";
    const float more_w = backend_->measure_text(more);
    backend_->draw_text(win_w - kMargin - more_w, text_y, more,
                        overlay_chrome("dim", kLineNoFg));
  }
}

void App::open_browser(const std::filesystem::path &dir, detail::Browser_mode mode) {
  supersede_redirects();
  detail::Browser_popup popup;
  popup.mode = mode;
  if (!popup.model.set_dir(dir)) {
    show_status_notice("Cannot open " +
                       path_string(dir).value_or("<unrepresentable path>"));
    return;
  }
  browser_ = std::move(popup);
  browser_refilter();
  if (!enter_redirect("browser"))
    browser_.reset();
  else
    browser_return_state_ = states_.previous_mode();
}

void App::browser_refilter() {
  if (!browser_)
    return;
  browser_->visible.clear();
  browser_->panel.rows.clear();
  const bool filtering = !browser_->panel.query.buffer.empty();
  const bool dirs_only = browser_->mode != detail::Browser_mode::open_file;
  std::vector<Browser_hit> hits;
  std::vector<const file::Browser_entry *> parents;
  for (const file::Browser_entry &entry : browser_->model.entries()) {
    if (entry.name == "..") {
      // Unfiltered, ".." keeps its place at the top of the listing. While a
      // filter is active it moves to the END, so selection 0 is the first
      // real match and "type a name, Enter" acts on that entry instead of
      // silently climbing out of the directory.
      if (filtering)
        parents.push_back(&entry);
      else
        browser_->visible.push_back(&entry);
      continue;
    }
    // The directory modes list only what they act on: "open a directory" and
    // the workspace chooser never offer files.
    if (dirs_only && !entry.is_dir)
      continue;
    int score = 0;
    if (filtering &&
        !file::score_name(entry.name, browser_->panel.query.buffer, nullptr, &score))
      continue;
    hits.push_back({&entry, score});
  }
  // Directories first (they are the navigation), then the fuzzy ranking;
  // a stable sort preserves the model's case-insensitive name order on ties
  // and, with no filter, its entire order (every score is 0).
  std::stable_sort(hits.begin(), hits.end(),
                   [](const Browser_hit &a, const Browser_hit &b) {
                     if (a.entry->is_dir != b.entry->is_dir)
                       return a.entry->is_dir;
                     return a.score > b.score;
                   });
  for (const Browser_hit &hit : hits)
    browser_->visible.push_back(hit.entry);
  browser_->visible.insert(browser_->visible.end(), parents.begin(),
                           parents.end());
  // The rows mirror `visible` by index: id = the visible slot, label = the
  // entry name, width measured once here.
  browser_->panel.rows.reserve(browser_->visible.size());
  for (std::size_t i = 0; i < browser_->visible.size(); ++i) {
    const std::string &name = browser_->visible[i]->name;
    browser_->panel.rows.push_back(
        {i, name,
         backend_ != nullptr ? backend_->measure_text(name) : 0.0f});
  }
  // Any filter change re-anchors the selection on the first match; the typed
  // character is the intent, not where the selection happened to be.
  browser_->panel.selected = 0;
}

void App::browser_enter() {
  if (!browser_ || browser_->panel.selected >= browser_->visible.size())
    return;
  const file::Browser_entry entry = *browser_->visible[browser_->panel.selected];
  if (entry.is_dir) {
    if (!browser_->model.set_dir(entry.path)) {
      show_status_notice("Cannot open " +
                         path_string(entry.path).value_or(entry.name));
      return;
    }
    browser_->panel.query.buffer.clear();
    browser_->panel.query.caret = 0;
    browser_refilter();
    return;
  }
  // Files only exist in the open-file listing; the directory modes never
  // offer one (defensive: an entry list built before a mode change cannot
  // open a file by accident).
  if (browser_->mode != detail::Browser_mode::open_file)
    return;
  // Capture the exit target and path BEFORE load_file: its mode/open hooks may
  // switch states, and the browser state's on_exit clears browser_ on the way
  // out. The popup stays open when the load is refused (dirty/saving/IO), so
  // the user can pick another path.
  const std::string return_to = browser_return_state_;
  const std::optional<std::string> narrow = path_string(entry.path);
  if (!narrow) {
    show_status_notice("Cannot open: unrepresentable path");
    return;
  }
  if (!load_file(*narrow))
    return;
  browser_.reset();
  if (states_.active_name() == "browser") {
    if (return_to.empty()) {
      switch_state_off();
    } else if (auto switched = states_.switch_to(return_to); !switched) {
      log_.warning("browser return failed: " +
                   keymap::state::message(switched.error()));
      switch_state_off();
    }
  }
  if (Editor_pane *editor = focused_editor_pane())
    focus_manager_.set_focus(editor->container->id());
}

void App::browser_choose() {
  if (!browser_ || browser_->mode != detail::Browser_mode::choose_workspace)
    return;
  // The directory being VIEWED becomes the workspace: browsing is Enter, the
  // explicit "use this one" is Ctrl-Enter.
  const std::filesystem::path dir = browser_->model.dir();
  const std::string return_to = browser_return_state_;
  browser_.reset();
  if (states_.active_name() == "browser") {
    if (return_to.empty()) {
      switch_state_off();
    } else if (auto switched = states_.switch_to(return_to); !switched) {
      log_.warning("browser return failed: " +
                   keymap::state::message(switched.error()));
      switch_state_off();
    }
  }
  if (set_workspace(dir)) {
    show_status_notice("Workspace: " +
                       (workspace_root_string().empty()
                            ? std::string("<unrepresentable path>")
                            : workspace_root_string()));
  } else {
    show_status_notice("Cannot use " +
                       path_string(dir).value_or("<unrepresentable path>") +
                       " as the workspace");
  }
  if (Editor_pane *editor = focused_editor_pane())
    focus_manager_.set_focus(editor->container->id());
}

void App::browser_up() {
  if (!browser_)
    return;
  if (!browser_->model.up()) {
    show_status_notice("Already at the filesystem root");
    return;
  }
  browser_->panel.query.buffer.clear();
  browser_->panel.query.caret = 0;
  browser_refilter();
}

void App::browser_backspace() {
  if (!browser_)
    return;
  if (browser_->panel.query.buffer.empty()) {
    // Nothing to erase: Backspace is the "climb out" key, so an empty
    // directory is never a dead end.
    browser_up();
    return;
  }
  browser_->panel.query.erase_before();
  browser_refilter();
}

std::string App::browser_dir() const {
  if (!browser_)
    return {};
  return path_string(browser_->model.dir()).value_or("");
}

std::string App::browser_selected() const {
  if (!browser_ || browser_->panel.selected >= browser_->visible.size())
    return {};
  return browser_->visible[browser_->panel.selected]->name;
}

std::size_t App::browser_visible_size() const {
  return browser_ ? browser_->visible.size() : 0;
}

detail::List_panel *App::panel_of_active_state() {
  const std::string &name = states_.active_name();
  if (name == "mx")
    return &mx_panel_;
  if (name == "panel")
    return list_panel_ ? &list_panel_.value() : nullptr;
  if (name == "fuzzy")
    return fuzzy_ ? &fuzzy_->panel : nullptr;
  if (name == "browser")
    return browser_ ? &browser_->panel : nullptr;
  return nullptr; // prompt/cards/references keep their own shapes
}

void App::open_font_picker() {
  supersede_redirects();
  // The font panel = the generic container + a font-content plug-in: the
  // provider filters the scanned families by the live query (case-
  // insensitive substring), accept resolves and applies the family.
  auto stems = std::make_shared<std::vector<std::string>>();
  for (const std::string &f : platform::font_files())
    stems->push_back(
        platform::path_to_utf8(platform::path_from_utf8(f).stem()));
  std::sort(stems->begin(), stems->end());
  detail::List_panel panel;
  panel.refill = [stems, this](detail::List_panel &p) {
    std::string needle = p.query.buffer;
    std::transform(needle.begin(), needle.end(), needle.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    p.rows.clear();
    for (std::size_t i = 0; i < stems->size(); ++i) {
      std::string hay = (*stems)[i];
      std::transform(hay.begin(), hay.end(), hay.begin(),
                     [](unsigned char c) { return std::tolower(c); });
      if (needle.empty() || hay.find(needle) != std::string::npos) {
        p.rows.push_back({i, (*stems)[i],
                          backend_ != nullptr
                              ? backend_->measure_text((*stems)[i])
                              : 0.0f});
      }
    }
  };
  panel.accept = [this](const detail::List_panel::Row &row) {
    const auto file = platform::font_file_for(row.label, platform::font_files());
    if (file && apply_font(*file)) {
      status_notice_ = "Font: " + row.label;
      return true;
    }
    return false; // the caller's notice covers the failure
  };
  list_panel_ = std::move(panel);
  if (list_panel_->refill)
    list_panel_->refill(*list_panel_);
  if (!enter_redirect("panel"))
    list_panel_.reset();
}

// The picker panel's chrome: the query line plus the filtered rows -- the
// palette's band, one container for every panel content.
void App::draw_fontsel(float line_h) {
  if (!list_panel_)
    return;
  const float win_w = static_cast<float>(window_->size().first);
  const std::size_t rows =
      std::min(list_panel_->rows.size(),
               std::min(std::size_t{12}, panel_row_budget(line_h, 1)));
  const std::size_t band_rows = rows == 0 ? 2 : rows + 1;
  const float y = draw_band(static_cast<float>(band_rows) * line_h + 10.0f);
  const float text_y = y + 5.0f;
  draw_edit_line(kMargin, text_y, line_h, "Font: ", list_panel_->query.buffer,
                 list_panel_->query.caret);
  if (rows == 0) {
    backend_->draw_text(kMargin, text_y + line_h + 2.0f, "no matches",
                        overlay_chrome("text", kStatusFg));
    return;
  }
  const std::size_t selected = list_panel_->selected;
  const std::size_t first_row = selected >= rows ? selected - rows + 1 : 0;
  for (std::size_t i = 0; i < rows; ++i) {
    const std::size_t index = first_row + i;
    const detail::List_panel::Row &row = list_panel_->rows[index];
    const float row_y = text_y + static_cast<float>(i + 1) * line_h + 2.0f;
    if (index == selected)
      backend_->draw_rect(0.0f, row_y, win_w, line_h,
                          overlay_chrome("selection", kCurrentLineBg));
    backend_->draw_text(
        kMargin, row_y,
        fit_status_text(*backend_, row.label,
                        std::min(row.label_width + 40.0f, win_w - kMargin)),
        index == selected ? overlay_chrome("text.selected", kLineNoCurFg)
                          : overlay_chrome("text", kStatusFg));
  }
}

void App::draw_browser(float line_h) {
  if (!browser_)
    return;
  const float win_w = static_cast<float>(window_->size().first);
  const std::size_t rows =
      std::min(browser_->visible.size(),
               std::min(std::size_t{12}, panel_row_budget(line_h, 1)));
  const std::size_t band_rows = rows == 0 ? 2 : rows + 1;
  const float y = draw_band(static_cast<float>(band_rows) * line_h + 10.0f);

  // Directory line: "<mode> <path>: <filter>" with the caret in the filter.
  const char *prefix = "Open ";
  if (browser_->mode == detail::Browser_mode::open_directory)
    prefix = "Directory ";
  else if (browser_->mode == detail::Browser_mode::choose_workspace)
    prefix = "Workspace ";
  const std::string dir_label =
      fit_status_text(*backend_, prefix + browser_dir() + ": ", win_w * 0.6f);
  const float text_y = y + 5.0f;
  draw_edit_line(kMargin, text_y, line_h, dir_label, browser_->panel.query.buffer,
                 browser_->panel.query.caret);
  // The workspace-chooser hint owns the query row's right edge; the "+N
  // more" marker then sits left of it instead of painting over it.
  float right_reserve = 0.0f;
  if (browser_->mode == detail::Browser_mode::choose_workspace) {
    // The confirmation key is the only non-obvious part of the chooser.
    const std::string hint = "ctrl-enter: use this directory";
    const float hint_w = backend_->measure_text(hint);
    backend_->draw_text(win_w - kMargin - hint_w, text_y, hint,
                        overlay_chrome("dim", kLineNoFg));
    right_reserve = hint_w + 12.0f;
  }

  if (rows == 0) {
    backend_->draw_text(kMargin, text_y + line_h + 2.0f,
                        browser_->model.entries().empty() ? "empty directory"
                                                          : "no matches",
                        overlay_chrome("text", kStatusFg));
    return;
  }
  const std::size_t selected = browser_->panel.selected;
  const std::size_t first_row = selected >= rows ? selected - rows + 1 : 0;
  for (std::size_t i = 0; i < rows; ++i) {
    const std::size_t index = first_row + i;
    const file::Browser_entry &entry = *browser_->visible[index];
    const float row_y = text_y + static_cast<float>(i + 1) * line_h + 2.0f;
    if (index == selected)
      backend_->draw_rect(0.0f, row_y, win_w, line_h,
                          overlay_chrome("selection", kCurrentLineBg));
    // The type icon: the file manager shares the file tree's built-in
    // ui::Icon_map defaults, resolved through the theme per frame.
    const ui::Icon &icon = entry.is_dir ? browser_icons_.dir_icon(false)
                                        : browser_icons_.lookup(entry.name);
    const float icon_w = backend_->measure_text(icon.glyph);
    backend_->draw_text(kMargin, row_y, icon.glyph,
                        ui::resolve_color(&applied_theme_.styles, icon.style,
                                          overlay_chrome("text", kStatusFg)));
    std::string label = entry.name;
    if (entry.is_dir)
      label += "/";
    backend_->draw_text(
        kMargin + icon_w + 6.0f, row_y,
        fit_status_text(*backend_, label, win_w - 2.0f * kMargin - icon_w - 6.0f),
        index == selected ? overlay_chrome("text.selected", kLineNoCurFg)
                          : overlay_chrome("text", kStatusFg));
  }
  if (browser_->visible.size() > rows) {
    const std::string more =
        "+" + std::to_string(browser_->visible.size() - rows) + " more";
    const float more_w = backend_->measure_text(more);
    backend_->draw_text(win_w - kMargin - more_w - right_reserve, text_y, more,
                        overlay_chrome("dim", kLineNoFg));
  }
}

void App::draw_popup(float line_h) {
  popup_rect_ = {};
  if (popups_.empty())
    return;
  const detail::Popup &popup = popups_.front();
  // The card's width is the palette's cap; its origin comes from the
  // configured anchor (all popup cards share the one geometry helper).
  const float win_w = static_cast<float>(window_->size().first);
  const float panel_w = std::min(kOverlayWidth, win_w - 2.0f * kMargin);

  // The body was parsed once at open_popup; an empty body still parses to
  // one blank line, so a title-only card keeps its reserved row.
  const std::size_t body_count = popup.markdown.size();
  // The card must stay on screen: cap the body rows to what fits above the
  // status bar (a long body is clipped, not spilled over the editor). A
  // modal card also reserves its action rows and hint row; a non-modal one
  // does not. The action window is derived per frame: the highlight moves.
  // The cap goes through the shared clip helper (popup_row_at mirrors the
  // identical computation).
  const Action_window window =
      popup_action_window(popup.actions, popup.action_selected);
  const float extra_rows =
      (popup.modal ? 2.0f : 1.0f) + static_cast<float>(window.rows.size());
  const auto max_rows = static_cast<std::size_t>(popup_drawn_body_lines(
      body_count, popup.modal, window, line_h, layout_.status_top));
  const std::size_t shown_body = std::min(body_count, max_rows);
  const float panel_h =
      (static_cast<float>(shown_body) + extra_rows) * line_h + 14.0f;
  // The pointer anchor draws around the CAPTURED anchor (the context menu's
  // anchor_x/anchor_y — the pointer at open; motion since never moves the
  // card): clamp the card inside the content band like popup_origin_at
  // does, so a right-click near an edge keeps the card fully visible. The
  // pure helper is untouched (its signature has no pointer), so the nine
  // configured anchors keep their pinned geometry.
  Popup_origin origin;
  if (popup.anchor == Popup_anchor::pointer) {
    origin.x = std::clamp(popup.anchor_x, kMargin,
                          std::max(kMargin, win_w - panel_w - kMargin));
    origin.y =
        std::clamp(popup.anchor_y, kOverlayTop,
                   std::max(kOverlayTop, layout_.status_top - panel_h - 4.0f));
  } else {
    origin = popup_origin_at(popup.anchor, win_w, layout_.status_top, panel_w,
                             panel_h);
  }
  const float panel_x = origin.x;
  const float panel_y = origin.y;
  const float text_x = panel_x + kOverlayPad;
  // Store the drawn card: a non-modal card closes on a press inside it.
  popup_rect_ = {panel_x, panel_y, panel_w, panel_h};
  // The message-centre theme keys (docs/notifications.md §6): a theme that
  // omits them keeps the palette's exact pixels.
  const render::Color frame = overlay_chrome("border", separator_color());
  const render::Color background =
      overlay_chrome("background", kPanelBg);

  // 1px frame from two nested rects (as draw_mx_panel).
  backend_->draw_rect(panel_x, panel_y, panel_w, panel_h, frame);
  backend_->draw_rect(panel_x + 1.0f, panel_y + 1.0f, panel_w - 2.0f,
                      panel_h - 2.0f, background);

  // TextRenderer does not clip: fit each line to the card's inner width so a
  // long path or body line is ellipsized instead of painted over the editor.
  const float text_w = panel_w - 2.0f * kOverlayPad;
  const float title_y = panel_y + 6.0f;
  backend_->draw_text(text_x, title_y,
                      fit_status_text(*backend_, popup.title, text_w),
                      message_color(popup.severity));
  // A hairline under the title separates it from the body (the palette's
  // input separator).
  backend_->draw_rect(panel_x + 1.0f, title_y + line_h + 1.0f, panel_w - 2.0f,
                      1.0f, frame);
  const float body_y = title_y + line_h + 4.0f;
  for (std::size_t i = 0; i < shown_body; ++i)
    draw_markdown_line(*backend_, &applied_theme_.styles, text_x,
                       body_y + static_cast<float>(i) * line_h, line_h, text_w,
                       popup.markdown[i]);
  // Action window: optional "↑ more", the visible action rows (numbered by
  // their ABSOLUTE slot), optional "↓ more", then the hint. The selected row
  // mirrors the mx-panel style (the themed overlay selection across the
  // card's inner width). It sits between the body and the hint so a long
  // body is clipped, never the choices.
  const std::size_t selected = selected_action(popup);
  float row_y = body_y + static_cast<float>(shown_body) * line_h + 2.0f;
  std::size_t row = 0;
  if (window.more_above) {
    backend_->draw_text(text_x, row_y,
                        fit_status_text(*backend_, window.rows[row++], text_w),
                        overlay_chrome("dim", kLineNoFg));
    row_y += line_h;
  }
  for (std::size_t i = 0; i < window.visible; ++i) {
    const bool is_selected = window.scroll + i == selected;
    if (is_selected)
      backend_->draw_rect(panel_x + 1.0f, row_y, panel_w - 2.0f, line_h,
                          overlay_chrome("selection", kCurrentLineBg));
    backend_->draw_text(text_x, row_y,
                        fit_status_text(*backend_, window.rows[row++], text_w),
                        is_selected ? overlay_chrome("text.selected",
                                                    kLineNoCurFg)
                                    : overlay_chrome("text", kStatusFg));
    row_y += line_h;
  }
  if (window.more_below) {
    backend_->draw_text(text_x, row_y,
                        fit_status_text(*backend_, window.rows[row++], text_w),
                        overlay_chrome("dim", kLineNoFg));
    row_y += line_h;
  }
  // The hint names the visible default ([Y/n] vs [y/N]) and the universal
  // exit, or the highlighted Enter action plus the navigation hint when the
  // card has more than one. A non-modal card has no answer keys; it closes
  // on Esc or a click.
  if (popup.modal) {
    const std::string hint =
        popup.actions.empty() ? popup.hint
                              : popup_action_hint(popup.actions[selected].label,
                                                  popup.actions.size());
    backend_->draw_text(text_x, row_y, fit_status_text(*backend_, hint, text_w),
                        overlay_chrome("dim", kLineNoFg));
  }
}

void App::draw_mx_panel(float line_h) {
  const float win_w = static_cast<float>(window_->size().first);
  const float panel_w = std::min(kOverlayWidth, win_w - 2.0f * kMargin);
  const float panel_x = (win_w - panel_w) / 2.0f;
  const float panel_y = kOverlayTop;
  const std::size_t rows = std::min(mx_panel_.rows.size(), mx_max_visible_);
  const float panel_h = (static_cast<float>(rows) + 1.0f) * line_h + 10.0f;
  const float text_x = panel_x + kOverlayPad;
  // The palette's frame and input hairline share the themed chrome edge.
  const render::Color frame = overlay_chrome("border", separator_color());

  // 1px frame from two nested rects
  backend_->draw_rect(panel_x, panel_y, panel_w, panel_h, frame);
  backend_->draw_rect(panel_x + 1.0f, panel_y + 1.0f, panel_w - 2.0f,
                      panel_h - 2.0f, overlay_chrome("background", kPanelBg));
  backend_->set_clip(panel_x, panel_y, panel_w, panel_h);

  // Compose the query with the IME preedit at the caret (same as the prompt
  // and the editor) so a CJK composition is visible before it commits.
  // draw_edit_line also scrolls a query longer than the card horizontally,
  // keeping the caret (and the IME anchor) in view.
  const float query_y = panel_y + 6.0f;
  draw_edit_line(text_x, query_y, line_h, "M-x ", mx_panel_.query.buffer,
                 mx_panel_.query.caret);
  // a hairline under the query separates input from the candidates
  backend_->draw_rect(panel_x + 1.0f, query_y + line_h + 1.0f, panel_w - 2.0f,
                      1.0f, frame);

  for (std::size_t i = 0; i < rows; ++i) {
    const float y = query_y + static_cast<float>(i + 1) * line_h + 2.0f;
    // Widths are measured at refilter; the command resolves by id so a
    // candidate unregistered while the palette is open renders inert
    // instead of dereferencing a dangling pointer.
    const command::Command *cmd = commands_.get(mx_panel_.rows[i].id);
    if (cmd == nullptr)
      continue;
    if (i == mx_panel_.selected)
      backend_->draw_rect(panel_x + 1.0f, y, panel_w - 2.0f, line_h,
                          overlay_chrome("selection", kCurrentLineBg));
    const float name_room = panel_w - 2.0f * kOverlayPad - 16.0f;
    const std::string name = fit_status_text(*backend_, cmd->name, name_room);
    const float name_w = backend_->measure_text(name);
    backend_->draw_text(text_x, y, name,
                        i == mx_panel_.selected
                            ? overlay_chrome("text.selected", kLineNoCurFg)
                            : overlay_chrome("text", kStatusFg));
    const float desc_x = text_x + name_w + 16.0f;
    const float desc_room = panel_x + panel_w - kOverlayPad - desc_x;
    if (desc_room <= 0.0f)
      continue;
    const std::string desc =
        "  " + (cmd->description.empty() ? cmd->name : cmd->description);
    backend_->draw_text(desc_x, y, fit_status_text(*backend_, desc, desc_room),
                        overlay_chrome("dim", kLineNoFg));
  }
  if (mx_panel_.rows.empty()) {
    backend_->draw_text(text_x, query_y + line_h + 2.0f, "no match",
                        overlay_chrome("dim", kLineNoFg));
  } else if (mx_panel_.rows.size() > mx_max_visible_) {
    const std::string more =
        "+" + std::to_string(mx_panel_.rows.size() - mx_max_visible_) +
        " more  (C-n/C-p)";
    const float more_w = backend_->measure_text(more);
    backend_->draw_text(panel_x + panel_w - more_w - 10.0f, query_y, more,
                        overlay_chrome("dim", kLineNoFg));
  }
  backend_->clear_clip();
}

void App::draw_which_key(float line_h) {
  const keymap::Keymap *km = pending_keymap();
  if (!km || !km->has_pending())
    return;
  auto cands = km->candidates(km->pending());
  // commands can hide from the panel (visible_in_which_key=false); a
  // prefix-only candidate has no command and always shows
  const auto hidden = [this](const keymap::Keymap::Candidate &c) {
    if (!c.command)
      return false;
    const command::Command *cmd = commands_.get(*c.command);
    return cmd != nullptr && !cmd->visible_in_which_key;
  };
  cands.erase(std::remove_if(cands.begin(), cands.end(), hidden), cands.end());
  if (cands.empty())
    return;
  // Cap the card to the rows that fit between the top edge and the status
  // bar: a prefix with dozens of candidates must not start above the window.
  const std::size_t max_rows = std::max<std::size_t>(
      1, static_cast<std::size_t>(
             std::max(0.0f, layout_.status_top - 4.0f - kMargin) / line_h));
  const std::size_t shown = std::min(cands.size(), max_rows);
  const float panel_h = static_cast<float>(shown) * line_h + 8.0f;
  const float panel_y = layout_.status_top - panel_h - 4.0f;
  const float win_w = static_cast<float>(window_->size().first);
  const float panel_w = std::min(380.0f, win_w - 2.0f * kMargin);
  // The candidate card's top hairline uses the themed chrome edge.
  const render::Color edge = overlay_chrome("border", separator_color());
  backend_->draw_rect(kMargin - 8.0f, panel_y, panel_w, panel_h,
                      overlay_chrome("background", kPanelBg));
  backend_->draw_rect(kMargin - 8.0f, panel_y, panel_w, 1.0f, edge);
  backend_->set_clip(kMargin - 8.0f, panel_y, panel_w, panel_h);
  for (std::size_t i = 0; i < shown; ++i) {
    const float y = panel_y + 4.0f + static_cast<float>(i) * line_h;
    const std::string key_str = key::format_key(cands[i].next_key); // once
    backend_->draw_text(kMargin, y, key_str,
                        overlay_chrome("accent", kNoticeFg));
    std::string label;
    if (cands[i].command) {
      const std::string &desc = commands_.description_of(*cands[i].command);
      label = desc.empty() ? "command" : desc;
    } else {
      label = "… (" + std::to_string(cands[i].deeper_count) + " more)";
    }
    const float key_w = backend_->measure_text(key_str); // reuses key_str
    const float label_room = panel_w - key_w - 16.0f - 8.0f;
    if (label_room > 0.0f)
      backend_->draw_text(kMargin + key_w + 16.0f, y,
                          fit_status_text(*backend_, label, label_room),
                          overlay_chrome("text", kStatusFg));
  }
  backend_->clear_clip();
}

} // namespace otter::app
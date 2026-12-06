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

namespace {


void erase_at_caret(std::string &text, std::size_t &caret,
                    const auto &continuation) {
  if (caret >= text.size())
    return;
  std::size_t e = caret + 1;
  while (e < text.size() && continuation(text[e]))
    ++e;
  text.erase(caret, e - caret);
}

// -- the built-in command table ----------------------------------------------
// setup_keymap's rows are data: one table, one registration loop. The
// category is an enum — a typo'd string literal used to mint a phantom
// category silently — converted to the registry's free-form string at the
// single registration point (plugin commands keep their own strings).
enum class Cat {
  edit, clipboard, lsp, macro, file, search, nav, mouse, panel, list,
  view, history, tabs, app, fuzzy, references, browser,
};

const char *cat_name(Cat cat) {
  switch (cat) {
  case Cat::edit:
    return "edit";
  case Cat::clipboard:
    return "clipboard";
  case Cat::lsp:
    return "lsp";
  case Cat::macro:
    return "macro";
  case Cat::file:
    return "file";
  case Cat::search:
    return "search";
  case Cat::nav:
    return "nav";
  case Cat::mouse:
    return "mouse";
  case Cat::panel:
    return "panel";
  case Cat::list:
    return "list";
  case Cat::view:
    return "view";
  case Cat::history:
    return "history";
  case Cat::tabs:
    return "tabs";
  case Cat::app:
    return "app";
  case Cat::fuzzy:
    return "fuzzy";
  case Cat::references:
    return "references";
  case Cat::browser:
    return "browser";
  }
  return "app"; // unreachable; every enumerator returns
}

// One row of the table. `run` is built by the setup_keymap-local builders
// (ap/ed), so every row body names a method — no per-row lambdas.
struct Command_row {
  const char *name;
  const char *desc;
  Cat cat;
  std::function<void()> run;
};

} // namespace

void App::macro_record_key(const key::Key &k) {
  if (!macro_playing_)
    macro_book_.record_key(k);
}

void App::macro_record_text(const std::string &text) {
  if (!macro_playing_)
    macro_book_.record_text(text);
}

void App::macro_toggle_recording() {
  if (macro_book_.recording()) {
    const std::string name = macro_book_.recording_name();
    macro_book_.stop();
    status_notice_ = macro_book_.find(name) != nullptr
                         ? "Macro '" + name + "' recorded"
                         : "Macro discarded (no input)";
    return;
  }
  macro_book_.start("default");
  status_notice_ = "Recording macro 'default' — q stops";
}

void App::macro_start_recording(std::string name) {
  macro_book_.start(std::move(name));
  status_notice_ = "Recording macro '" + macro_book_.recording_name() + "'";
}

void App::macro_stop_recording() {
  if (macro_book_.recording())
    macro_book_.stop();
  else
    status_notice_ = "Not recording";
}

bool App::macro_play(std::string name, std::size_t repeat) {
  if (macro_book_.recording()) {
    status_notice_ = "Stop recording first";
    return false;
  }
  // A macro replayed from inside a macro (its own events contain @) must
  // not replace the live playback: that is an unbounded self-replay, not a
  // second macro.
  if (macro_playing_) {
    status_notice_ = "A macro is already playing";
    return false;
  }
  if (name.empty())
    name = macro_book_.last();
  const std::vector<Macro_event> *events = macro_book_.find(name);
  if (events == nullptr || events->empty()) {
    status_notice_ =
        name.empty() ? "No macro to play" : "No macro named '" + name + "'";
    return false;
  }
  macro_playback_ = *events;
  macro_playback_index_ = 0;
  macro_playback_repeat_ = std::max<std::size_t>(repeat, 1);
  macro_playback_name_ = std::move(name);
  macro_book_.set_last(macro_playback_name_);
  macro_playing_ = true;
  status_notice_ = "Playing macro '" + macro_playback_name_ + "'";
  return true;
}

void App::macro_play_last() { static_cast<void>(macro_play({}, 1)); }

void App::macro_repeat_last() {
  static_cast<void>(macro_play(macro_playback_name_, 1));
}

void App::macro_stop_playback() {
  macro_playing_ = false;
  macro_playback_.clear();
  macro_playback_index_ = 0;
  macro_playback_repeat_ = 0;
}

bool App::macro_tick() {
  if (!macro_playing_ || macro_playback_.empty())
    return false;
  std::size_t budget = kMacro_tick_events;
  while (budget-- > 0 && macro_playing_) {
    if (macro_playback_index_ >= macro_playback_.size()) {
      if (macro_playback_repeat_ > 1) {
        --macro_playback_repeat_;
        macro_playback_index_ = 0;
      } else {
        macro_stop_playback();
        break;
      }
    }
    const Macro_event event = macro_playback_[macro_playback_index_++];
    if (event.kind == Macro_event::Kind::key)
      dispatch_key(event.key);
    else
      handle_text_input(event.text);
    if (quit_requested_)
      macro_stop_playback();
  }
  return true;
}

std::vector<std::string> App::macro_names() const {
  return macro_book_.names();
}

void App::macro_clear() { macro_book_.clear(); }

bool App::macro_recording() const { return macro_book_.recording(); }

// gR: LSP rename when the buffer has a rename-capable server, the search
// replace flow otherwise (the pre-edit "replace" behavior, unchanged).
void App::replace_smart() {
  lsp::LspClient *client = lsp_.client_for(tab().doc);
  if (client != nullptr &&
      client->state() == lsp::LspClient::State::initialized &&
      client->capabilities().rename) {
    request_rename_prompt();
    return;
  }
  open_replace_prompt(false);
}

void App::setup_keymap() {
  // Row builders: a table row's body NAMES its call — `ap(&App::method[,
  // args...])` names an App method, `ed(&editor::Editor::method[, args...])`
  // names one on the ACTIVE tab's editor (resolved at invocation). The
  // builders live in member scope so the member pointers stay formable
  // here and the table below stays pure data.
  const auto ap = [this](auto fn, auto... args) -> std::function<void()> {
    return [this, fn, args...] { std::invoke(fn, this, args...); };
  };
  const auto ed = [this](auto fn, auto... args) -> std::function<void()> {
    return [this, fn, args...] { std::invoke(fn, tab().editor, args...); };
  };

  // -- editor primitives: one table, one registration loop -------------------
  const Command_row k_rows[] = {
      // motions: the Key_action names the editor's key vocabulary
      {"move_char_left", "Move left one character", Cat::edit,
       ed(&editor::Editor::on_key_action, editor::Key_action::left, false)},
      {"move_char_right", "Move right one character", Cat::edit,
       ed(&editor::Editor::on_key_action, editor::Key_action::right, false)},
      {"move_line_up", "Move up one line", Cat::edit,
       ed(&editor::Editor::on_key_action, editor::Key_action::up, false)},
      {"move_line_down", "Move down one line", Cat::edit,
       ed(&editor::Editor::on_key_action, editor::Key_action::down, false)},
      {"move_line_start", "Move to start of line", Cat::edit,
       ed(&editor::Editor::on_key_action, editor::Key_action::home, false)},
      {"move_line_end", "Move to end of line", Cat::edit,
       ed(&editor::Editor::on_key_action, editor::Key_action::end, false)},
      {"extend_char_left", "Extend selection left", Cat::edit,
       ed(&editor::Editor::on_key_action, editor::Key_action::left, true)},
      {"extend_char_right", "Extend selection right", Cat::edit,
       ed(&editor::Editor::on_key_action, editor::Key_action::right, true)},
      {"extend_line_up", "Extend selection up", Cat::edit,
       ed(&editor::Editor::on_key_action, editor::Key_action::up, true)},
      {"extend_line_down", "Extend selection down", Cat::edit,
       ed(&editor::Editor::on_key_action, editor::Key_action::down, true)},
      {"extend_line_start", "Extend selection to start of line", Cat::edit,
       ed(&editor::Editor::on_key_action, editor::Key_action::home, true)},
      {"extend_line_end", "Extend selection to end of line", Cat::edit,
       ed(&editor::Editor::on_key_action, editor::Key_action::end, true)},
      {"delete_char_back", "Delete the character before the caret", Cat::edit,
       ed(&editor::Editor::on_key_action, editor::Key_action::backspace, false)},
      {"delete_char_fwd", "Delete the character at the caret", Cat::edit,
       ed(&editor::Editor::on_key_action, editor::Key_action::del, false)},
      {"insert_newline", "Insert a newline", Cat::edit,
       ed(&editor::Editor::on_key_action, editor::Key_action::enter, false)},
      {"insert_tab", "Insert a tab (spaces)", Cat::edit,
       ed(&editor::Editor::on_key_action, editor::Key_action::tab, false)},
      // word / line / document movement
      {"move_word_forward", "Move to the next word start", Cat::edit,
       ed(&editor::Editor::move_word_forward, false)},
      {"move_word_backward", "Move to the previous word start", Cat::edit,
       ed(&editor::Editor::move_word_backward, false)},
      {"extend_word_forward", "Extend selection to the next word start",
       Cat::edit, ed(&editor::Editor::move_word_forward, true)},
      {"extend_word_backward", "Extend selection to the previous word start",
       Cat::edit, ed(&editor::Editor::move_word_backward, true)},
      {"move_word_end", "Move to the end of the word", Cat::edit,
       ed(&editor::Editor::move_word_end, false, false)},
      {"extend_word_end", "Extend selection to the word end", Cat::edit,
       ed(&editor::Editor::move_word_end, true, false)},
      // Vim ce/cw: the selection includes the word's last character.
      {"extend_word_end_inclusive",
       "Extend selection through the word's last character", Cat::edit,
       ed(&editor::Editor::move_word_end, true, true)},
      {"move_line_smart_start", "Move to the line's first non-blank", Cat::edit,
       ed(&editor::Editor::move_line_smart_start, false)},
      {"extend_line_smart_start",
       "Extend selection to the line's first non-blank", Cat::edit,
       ed(&editor::Editor::move_line_smart_start, true)},
      {"paste_before", "Paste before the caret / a line above",
       Cat::clipboard,
       [this] { tab().editor.paste_before(sdl::clipboard_text()); }},
      {"join_lines", "Join the next line into this one", Cat::edit,
       ed(&editor::Editor::join_lines)},
      {"select_char_backward", "Mark the character before the caret",
       Cat::edit, ed(&editor::Editor::select_char_backward)},
      {"move_doc_start", "Move to the start of the document", Cat::edit,
       ed(&editor::Editor::move_doc_start, false)},
      {"move_doc_end", "Move to the end of the document", Cat::edit,
       ed(&editor::Editor::move_doc_end, false)},
      {"extend_doc_start", "Extend selection to the document start", Cat::edit,
       ed(&editor::Editor::move_doc_start, true)},
      {"extend_doc_end", "Extend selection to the document end", Cat::edit,
       ed(&editor::Editor::move_doc_end, true)},
      {"select_line", "Mark whole lines from the cursor line (V)", Cat::edit,
       ed(&editor::Editor::select_line)},
      {"select_charwise", "Mark by characters (v)", Cat::edit,
       ed(&editor::Editor::select_charwise)},
      {"select_char_forward", "Mark the character at the caret", Cat::edit,
       ed(&editor::Editor::select_char_forward)},
      {"select_word_next",
       "Select the word / add its next occurrence (Ctrl+Shift+D)", Cat::edit,
       ed(&editor::Editor::select_word_next)},
      {"select_all", "Select the whole document", Cat::edit,
       ed(&editor::Editor::select_all)},
      // multi-cursor
      {"add_cursor_above", "Add a cursor on the line above", Cat::edit,
       ed(&editor::Editor::add_cursor_above)},
      {"add_cursor_below", "Add a cursor on the line below", Cat::edit,
       ed(&editor::Editor::add_cursor_below)},
      {"remove_last_cursor", "Retract the most recently added cursor",
       Cat::edit, ed(&editor::Editor::remove_last_cursor)},
      {"clear_extra_cursors", "Drop every cursor but the primary", Cat::edit,
       ed(&editor::Editor::clear_extra_cursors)},
      // deletions
      {"delete_to_line_end", "Delete to end of line (join at end of line)",
       Cat::edit, ed(&editor::Editor::delete_to_line_end)},
      {"delete_line", "Delete the current line", Cat::edit,
       ed(&editor::Editor::delete_line)},
      {"delete_word_forward", "Delete to the next word start", Cat::edit,
       ed(&editor::Editor::delete_word_forward)},
      {"delete_selection", "Delete the selection", Cat::edit,
       ed(&editor::Editor::delete_selection)},
      {"clear_selection", "Drop the selection, keep the caret", Cat::edit,
       ed(&editor::Editor::clear_selection)},
      // -- LSP features ----------------------------------------------------------
      {"lsp_completion", "Language server completion (Ctrl-Space)", Cat::lsp,
       ap(&App::lsp_request_completion)},
      {"lsp_goto_definition", "Jump to the definition (F12)", Cat::lsp,
       ap(&App::lsp_goto_definition)},
      {"lsp_find_references", "Find references (grr)", Cat::lsp,
       ap(&App::lsp_find_references)},
      {"lsp_rename", "Rename the symbol (LSP)", Cat::lsp,
       ap(&App::request_rename_prompt)},
      {"lsp_hover", "Show hover information", Cat::lsp,
       ap(&App::lsp_request_hover)},
      {"lsp_hover_or_diagnostic",
       "Show the diagnostic at the cursor, else hover (K)", Cat::lsp,
       ap(&App::lsp_hover_or_diagnostic)},
      {"lsp_format", "Format the document or the selected range (LSP)",
       Cat::lsp, ap(&App::lsp_request_format)},
      {"lsp_code_action", "Show the code actions at the cursor (LSP)",
       Cat::lsp, ap(&App::lsp_request_code_actions)},
      {"lsp_signature_help", "Show signature help (LSP)", Cat::lsp,
       ap(&App::lsp_request_signature_help, true)},
      // -- macros -----------------------------------------------------------------
      {"macro_toggle_recording", "Start or stop recording a macro (q)",
       Cat::macro, ap(&App::macro_toggle_recording)},
      {"macro_play_last", "Play the last recorded macro (@)", Cat::macro,
       ap(&App::macro_play_last)},
      {"macro_repeat_last", "Replay the last macro", Cat::macro,
       ap(&App::macro_repeat_last)},
      // -- search / replace --------------------------------------------------------
      {"search", "Search in the document", Cat::search,
       ap(&App::open_search_prompt)},
      {"search_next", "Select the next search match", Cat::search,
       ap(&App::search_move, true)},
      {"search_prev", "Select the previous search match", Cat::search,
       ap(&App::search_move, false)},
      {"search_select_all", "Select every search match", Cat::search,
       ap(&App::search_select_all)},
      {"search_whole_word", "Toggle whole-word search", Cat::search,
       ap(&App::toggle_whole_word_search)},
      {"search_regex", "Toggle regex (PCRE2) search", Cat::search,
       ap(&App::toggle_regex_search)},
      {"search_clear", "Clear the active search", Cat::search,
       ap(&App::clear_search)},
      {"replace", "Replace the current match", Cat::search,
       ap(&App::open_replace_prompt, false)},
      {"replace_all", "Replace every match", Cat::search,
       ap(&App::open_replace_prompt, true)},
      {"replace_smart", "Replace: LSP rename when the server supports it",
       Cat::lsp, ap(&App::replace_smart)},
      // -- navigation timeline -----------------------------------------------------
      {"nav_back", "Return to the previous jump position", Cat::nav,
       ap(&App::nav_back)},
      {"nav_forward", "Move forward to the next jump position", Cat::nav,
       ap(&App::nav_forward)},
      // Kept for configs and docs written against the LSP-only name.
      {"lsp_nav_back", "Return to the previous jump position", Cat::lsp,
       ap(&App::nav_back)},
      // -- tabs --------------------------------------------------------------------
      {"tab_next", "Switch to the next tab (wraps)", Cat::tabs,
       ap(&App::tab_next)},
      {"tab_prev", "Switch to the previous tab (wraps)", Cat::tabs,
       ap(&App::tab_prev)},
      {"tab_new", "Open a fresh untitled tab", Cat::tabs, ap(&App::tab_new)},
      {"tab_close", "Close the active tab", Cat::tabs, ap(&App::tab_close)},
      {"tab_reopen", "Reopen the most recently closed tab", Cat::tabs,
       ap(&App::tab_reopen)},
      // -- files -------------------------------------------------------------------
      {"save_file", "Save the current file", Cat::file, ap(&App::save_file)},
      {"save_session", "Save the session file now", Cat::file,
       ap(&App::save_session)},
      // -- app ---------------------------------------------------------------------
      {"quit", "Quit (unsaved changes block)", Cat::app,
       ap(&App::request_quit)},
      {"exit_state", "Leave the active mode (back to typing)", Cat::app,
       ap(&App::switch_state_off)},
      {"switch_back", "Return to the previous mode", Cat::app,
       ap(&App::switch_state_back)},
      {"mx_cancel", "M-x: dismiss without running", Cat::app,
       ap(&App::switch_state_back)},
      {"fuzzy_cancel", "Fuzzy: dismiss without opening", Cat::fuzzy,
       ap(&App::switch_state_back)},
      {"browser_cancel", "File manager: dismiss without opening",
       Cat::browser, ap(&App::switch_state_back)},
      {"prompt_cancel", "detail::Prompt: dismiss without submitting",
       Cat::app, ap(&App::switch_state_back)},
      {"popup_yes", "detail::Popup: accept", Cat::app,
       ap(&App::popup_dismiss, true)},
      {"popup_no", "detail::Popup: decline", Cat::app,
       ap(&App::popup_dismiss, false)},
      // -- references band (grr) ---------------------------------------------------
      {"references_next", "References: select the next hit", Cat::references,
       ap(&App::references_move, 1)},
      {"references_prev", "References: select the previous hit",
       Cat::references, ap(&App::references_move, -1)},
      {"references_accept",
       "References: open the selected hit (rename mode applies)",
       Cat::references, ap(&App::references_accept)},
      {"references_click", "References: select the row under the pointer",
       Cat::references, ap(&App::references_click)},
      {"references_cancel", "References: dismiss the list", Cat::references,
       ap(&App::references_close)},
      // -- gR confirm: the same band, in rename mode ------------------------------
      {"rename_apply", "Rename: apply the rename to every listed occurrence",
       Cat::references, ap(&App::rename_apply)},
      {"rename_cancel", "Rename: dismiss without changing anything",
       Cat::references, ap(&App::rename_cancel)},
      // -- file manager ------------------------------------------------------------
      {"browser_accept",
       "File manager: enter the directory / open the file", Cat::browser,
       ap(&App::browser_enter)},
      {"browser_choose", "Workspace chooser: use the viewed directory",
       Cat::browser, ap(&App::browser_choose)},
      {"browser_up", "File manager: go to the parent directory", Cat::browser,
       ap(&App::browser_up)},
      {"browser_backspace", "File manager: erase the filter (or go up)",
       Cat::browser, ap(&App::browser_backspace)},
      // -- fuzzy finder ------------------------------------------------------------
      {"fuzzy_find", "Find a file by fuzzy name (Ctrl-Shift-P)", Cat::fuzzy,
       ap(&App::open_fuzzy)},
      {"fuzzy_accept", "Fuzzy: open the selected file", Cat::fuzzy,
       ap(&App::fuzzy_accept_selected)},
  };
  // One loop turns the table into registry rows. A duplicate row name is
  // the registry's logged error; a bad category is impossible by
  // construction (the enum).
  for (const Command_row &row : k_rows)
    add_command(row.name, row.desc, cat_name(row.cat), row.run);
  add_command(
      "open_recent", "Switch to the most recent other file", "file", [this] {
        const std::string current = canon_path_or_same(tab().session.path());
        std::error_code exists_ec;
        bool attempted = false;
        for (std::size_t i = 0; i < recent_.size(); ++i) {
          const history::RecentFile *entry = recent_.from_end(i);
          if (!current.empty() && entry->path == current)
            continue;
          if (!std::filesystem::exists(entry->path, exists_ec) || exists_ec)
            continue; // vanished entry: try the next one
          // Copy before opening: a successful open touches the log (moves
          // the entry), which invalidates `entry`.
          const std::string candidate = entry->path;
          attempted = true;
          if (open_path(candidate))
            return;
          // The file exists but load_file refused (unsaved changes,
          // unreadable): its status line explains why — keep it and stop
          // instead of painting "No other recent file" over it.
          break;
        }
        if (!attempted)
          status_notice_ = "No other recent file";
      });
  // -- mouse -----------------------------------------------------------------
  // The pointer gesture commands read mouse_byte_ (set by the event
  // handler just before the keymap dispatch), so binding a click is the
  // same mechanism as binding a chord.
  add_command("mouse_click", "Place the caret at the pointer", "mouse",
              [this] { tab().editor.on_click(mouse_byte_); });
  add_command("mouse_extend_selection", "Extend the selection to the pointer",
              "mouse",
              [this] { tab().editor.on_click(mouse_byte_, /*extend=*/true); });
  add_command("mouse_add_cursor", "Add a cursor at the pointer", "mouse",
              [this] { tab().editor.add_cursor_at(mouse_byte_); });
  add_command("mouse_select_word", "Select the word at the pointer", "mouse",
              [this] { tab().editor.on_double_click(mouse_byte_); });
  add_command("mouse_select_line", "Select the line at the pointer", "mouse",
              [this] { tab().editor.on_triple_click(mouse_byte_); });
  add_command("mouse_block_select",
              "Begin a block (rect) selection at the pointer", "mouse", [this] {
                // The press only arms the gesture and records the anchor;
                // the rect materializes on the motion ticks. No editor call
                // at press, so the shift+click extend contract stays
                // untouched and the prior selection survives until the
                // first tick replaces it.
                block_drag_ = true;
                block_drag_hit_ = false;
                block_anchor_byte_ = mouse_byte_;
                const auto [line, col_byte] =
                    document().offset_to_line_col(mouse_byte_);
                block_anchor_line_ = line;
                const std::string_view text =
                    active_editor_view().viewport().line_text(line);
                const std::uint8_t tab = static_cast<std::uint8_t>(
                    std::clamp(editor_panel().tab_width(), 1u, 32u));
                block_anchor_col_ = editor::column_at_byte(
                    text, std::min(col_byte, text.size()), tab);
              });
  add_command(
      "filetree_menu", "Open the context menu for the row under the pointer",
      "mouse", [this] {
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
      });
  // -- panel focus ------------------------------------------------------------
  // Category "panel": execute() must not drag the careted body into view
  // while the keyboard belongs to another panel.
  add_command("focus_editor", "Focus the editor body", "panel", [this] {
    if (Editor_pane *panel = focused_editor_pane())
      focus_manager_.set_focus(panel->container->id());
  });
  add_command("focus_next_panel", "Focus the next visible panel", "panel",
              [this] { focus_manager_.focus_next(); });
  add_command("focus_prev_panel", "Focus the previous visible panel", "panel",
              [this] { focus_manager_.focus_prev(); });
  // -- editor panes: vim C-w s / C-w v --------------------------------------
  // s = split the focused pane into stacked halves (vim :split), v = side by
  // side (:vsplit). Every pane shows the active buffer; w cycles panes, q
  // closes the focused one (slot 0 / the last pane is never closed).
  add_command("window_split_right",
              "Split the focused editor pane side by side", "panel",
              [this] { split_editor_pane(ui::Split_direction::row); });
  add_command("window_split_left",
              "Split the focused editor pane, new pane on the left", "panel",
              [this] {
                split_editor_pane(ui::Split_direction::row, /*new_first=*/true);
              });
  add_command("window_split_down", "Split the focused editor pane stacked",
              "panel",
              [this] { split_editor_pane(ui::Split_direction::column); });
  add_command("window_split_up",
              "Split the focused editor pane, new pane above", "panel", [this] {
                split_editor_pane(ui::Split_direction::column,
                                  /*new_first=*/true);
              });
  add_command("window_next", "Focus the next editor pane", "panel",
              [this] { focus_next_editor_pane(); });
  add_command("window_focus_left", "Focus the editor pane to the left", "panel",
              [this] { focus_editor_pane_dir(Pane_focus_dir::left); });
  add_command("window_focus_right", "Focus the editor pane to the right",
              "panel",
              [this] { focus_editor_pane_dir(Pane_focus_dir::right); });
  add_command("window_focus_up", "Focus the editor pane above", "panel",
              [this] { focus_editor_pane_dir(Pane_focus_dir::up); });
  add_command("window_focus_down", "Focus the editor pane below", "panel",
              [this] { focus_editor_pane_dir(Pane_focus_dir::down); });
  add_command("window_close", "Close the focused editor pane", "panel",
              [this] { close_focused_editor_pane(); });
  // -- file tree list -------------------------------------------------------
  // Category "list": like "panel", execute() must not pull the editor caret
  // for a list move (the keyboard belongs to the sidebar). Every list
  // command resolves the FOCUSED panel and no-ops unless it is the tree.
  add_command("list_next", "Select the next file-tree row", "list", [this] {
    if (auto *panel = focused_file_tree())
      panel->list_next();
  });
  add_command("list_prev", "Select the previous file-tree row", "list", [this] {
    if (auto *panel = focused_file_tree())
      panel->list_prev();
  });
  add_command("list_activate", "Open the selected file or toggle a directory",
              "list", [this] {
                if (auto *panel = focused_file_tree())
                  panel->list_activate();
              });
  add_command("list_expand", "Expand the selected directory", "list", [this] {
    if (auto *panel = focused_file_tree())
      panel->list_expand();
  });
  add_command("list_collapse",
              "Collapse the selected directory, or jump to its parent", "list",
              [this] {
                if (auto *panel = focused_file_tree())
                  panel->list_collapse();
              });
  add_command("list_parent", "Select the parent directory", "list", [this] {
    if (auto *panel = focused_file_tree())
      panel->list_parent();
  });
  add_command("list_scroll_up", "Scroll the file tree up one row", "list",
              [this] {
                if (auto *panel = focused_file_tree())
                  panel->list_scroll_up();
              });
  add_command("list_scroll_down", "Scroll the file tree down one row", "list",
              [this] {
                if (auto *panel = focused_file_tree())
                  panel->list_scroll_down();
              });
  // -- file operations --------------------------------------------------------
  // Category "panel": like a focus move, an operation must not drag the body
  // caret into view. Defaults come from the focused tree selection or the
  // open document; a missing target is a notice, never a crash.
  add_command("file_new", "Create a file next to the selection", "panel",
              [this] { start_file_new(/*directory=*/false); });
  add_command("file_new_dir", "Create a directory next to the selection",
              "panel", [this] { start_file_new(/*directory=*/true); });
  add_command("file_rename", "Rename the selected file or directory", "panel",
              [this] { start_file_rename(); });
  add_command("file_delete", "Delete the selected file (with confirmation)",
              "panel", [this] { start_file_delete(); });
  add_command("file_copy", "Copy the selected file", "panel",
              [this] { start_file_copy(/*move=*/false); });
  add_command("file_move", "Move or rename the selected file", "panel",
              [this] { start_file_copy(/*move=*/true); });
  add_command("focus_files", "Focus the file tree", "panel", [this] {
    // The container is cached at construction; its own id is the focus key,
    // so there is no need to look "files" up in the focus manager first.
    if (file_tree_container_ == nullptr)
      return;
    if (set_panel_visible(file_tree_container_->id(), true))
      focus_manager_.set_focus(file_tree_container_->id());
  });
  add_command(
      "toggle_files_panel", "Show or hide the file tree", "panel", [this] {
        if (file_tree_container_ == nullptr)
          return;
        if (file_tree_container_->visible()) {
          set_panel_visible(file_tree_container_->id(), false);
        } else if (set_panel_visible(file_tree_container_->id(), true)) {
          focus_manager_.set_focus(file_tree_container_->id());
        }
      });
  // -- output log -------------------------------------------------------------
  // "panel"/"list" categories keep execute() from pulling the editor caret:
  // scrolling the log must never move the body view. The scroll commands act
  // on the content directly (the log is a singleton, not selection-driven);
  // visibility and the focus key belong to the container.
  add_command("toggle_output_panel", "Show or hide the output panel", "panel",
              [this] {
                if (output_container_ == nullptr)
                  return;
                // Any explicit toggle takes ownership of visibility: a later
                // append must not auto-reveal (and undo) the user's choice.
                output_auto_shown_ = true;
                if (output_container_->visible()) {
                  set_panel_visible(output_container_->id(), false);
                } else if (set_panel_visible(output_container_->id(), true)) {
                  focus_manager_.set_focus(output_container_->id());
                }
              });
  add_command("output_clear", "Clear the output panel", "list", [this] {
    if (output_view_ != nullptr)
      output_view_->clear();
  });
  add_command("output_scroll_up", "Scroll the output panel up one row", "list",
              [this] {
                if (output_view_ != nullptr)
                  output_view_->scroll_rows(-1);
              });
  add_command("output_scroll_down", "Scroll the output panel down one row",
              "list", [this] {
                if (output_view_ != nullptr)
                  output_view_->scroll_rows(1);
              });
  add_command("output_scroll_top", "Scroll the output panel to the top", "list",
              [this] {
                if (output_view_ != nullptr)
                  output_view_->scroll_to_top();
              });
  add_command("output_scroll_bottom", "Scroll the output panel to the tail",
              "list", [this] {
                if (output_view_ != nullptr)
                  output_view_->scroll_to_bottom();
              });
  // -- terminal ---------------------------------------------------------------
  // Lifecycle commands are "panel" (a focus move must not pull the editor
  // caret); view actions are "list" for the same reason. The panel key
  // layer binds the same names from builtin/default_keys.lua, so every one
  // is overridable.
  add_command("toggle_terminal_panel", "Show or hide the terminal panel",
              "panel", [this] {
                if (terminal_container_ == nullptr)
                  return;
                if (terminal_container_->visible())
                  set_panel_visible(terminal_container_->id(), false);
                else
                  static_cast<void>(terminal_open());
              });
  add_command("terminal_open", "Open, focus and start the terminal", "panel",
              [this] { static_cast<void>(terminal_open()); });
  add_command("terminal_close", "Terminate the shell and hide the terminal",
              "panel", [this] { static_cast<void>(terminal_close()); });
  add_command("terminal_restart", "Restart the terminal's shell", "panel",
              [this] {
                if (terminal_view_ != nullptr)
                  static_cast<void>(terminal_view_->restart());
              });
  add_command("terminal_copy", "Copy the terminal selection", "list", [this] {
    if (terminal_view_ != nullptr)
      terminal_view_->copy_selection();
  });
  add_command("terminal_paste", "Paste the clipboard into the terminal", "list",
              [this] {
                if (terminal_view_ != nullptr)
                  terminal_view_->paste_clipboard();
              });
  add_command("terminal_scroll_up", "Scroll the terminal view up", "list",
              [this] {
                if (terminal_view_ != nullptr)
                  terminal_view_->scroll_lines(3);
              });
  add_command("terminal_scroll_down", "Scroll the terminal view down", "list",
              [this] {
                if (terminal_view_ != nullptr)
                  terminal_view_->scroll_lines(-3);
              });
  add_command("terminal_scroll_page_up", "Scroll the terminal view a page up",
              "list", [this] {
                if (terminal_view_ != nullptr)
                  terminal_view_->scroll_page(1);
              });
  add_command("terminal_scroll_page_down",
              "Scroll the terminal view a page down", "list", [this] {
                if (terminal_view_ != nullptr)
                  terminal_view_->scroll_page(-1);
              });
  add_command("scroll_line_up", "Scroll the view up one line", "view", [this] {
    active_editor_view().scroll_rows(-1);
    after_view_scroll();
  });
  add_command("scroll_line_down", "Scroll the view down one line", "view",
              [this] {
                active_editor_view().scroll_rows(1);
                after_view_scroll();
              });
  add_command("scroll_half_up", "Scroll the view half a page up", "view",
              [this] {
                active_editor_view().scroll_rows(
                    -static_cast<int>(active_editor_view().visible_rows() / 2));
                after_view_scroll();
              });
  add_command("scroll_half_down", "Scroll the view half a page down", "view",
              [this] {
                active_editor_view().scroll_rows(
                    static_cast<int>(active_editor_view().visible_rows() / 2));
                after_view_scroll();
              });
  add_command("view_center", "Keep the cursor line centered in the view",
              "view", [this] {
                active_editor_view().center_on_caret();
                after_view_scroll();
              });
  // -- overlay scrollbar (view commands own the scroll position) -------------
  // Both press commands differ only in the axis; the App-owned pointer state
  // they jump to is read here. The bar gesture stays on the body it started
  // in, even if focus moves mid-drag.
  auto press_bar = [this](ui::Scroll_axis axis) {
    dragging_axis_ = axis;
    scrollbar_view_ = &active_editor_view();
    scrollbar_view_->scrollbar_press(axis, pointer_x_, pointer_y_);
    after_view_scroll();
  };
  add_command("scrollbar_press_vertical",
              "Jump the vertical bar thumb to the pointer", "view",
              [press_bar] { press_bar(ui::Scroll_axis::vertical); });
  add_command("scrollbar_press_horizontal",
              "Jump the horizontal bar thumb to the pointer", "view",
              [press_bar] { press_bar(ui::Scroll_axis::horizontal); });
  add_command("scrollbar_drag", "Drag the active scrollbar thumb", "view",
              [this] {
                if (dragging_axis_ == ui::Scroll_axis::none)
                  return;
                ui::Editor_view &view = scrollbar_view_ != nullptr
                                            ? *scrollbar_view_
                                            : active_editor_view();
                view.scrollbar_drag(pointer_x_, pointer_y_);
                after_view_scroll();
              });
  add_command("scrollbar_release", "End a scrollbar drag", "view",
              [this] { end_scrollbar_drag(); });
  // Horizontal keyboard scrolling (wrap off only); no default bindings,
  // but Lua can bind scroll_left/scroll_right/scroll_to_left.
  add_command("scroll_left", "Scroll left one column (no wrap)", "view",
              [this] {
                active_editor_view().scroll_columns(-1);
                after_view_scroll();
              });
  add_command("scroll_right", "Scroll right one column (no wrap)", "view",
              [this] {
                active_editor_view().scroll_columns(1);
                after_view_scroll();
              });
  add_command("scroll_to_left", "Scroll back to column 0 (no wrap)", "view",
              [this] {
                active_editor_view().scroll_columns_to(0);
                after_view_scroll();
              });
  // The horizontal bar only exists with soft wrap off, so this is the
  // reachable way in (M-x / Lua; intentionally no default chord). Setting
  // the flag is enough: update_geometry re-derives the wrap rules next frame
  // and Display_map clamps left_column to 0 when wrapping comes back. The
  // toggle applies to every pane so the split views stay consistent.
  add_command("toggle_wrap", "Toggle soft wrap", "view", [this] {
    const bool enabled = !active_editor_view().wrap_enabled();
    for_each_pane_view(
        [&](ui::Editor_view &view) { view.set_wrap_enabled(enabled); });
  });
  add_command("viewport_sync_toggle",
              "Synchronize scrolling across panes of the same buffer", "view",
              [this] {
                viewport_sync_ = !viewport_sync_;
                status_notice_ = viewport_sync_ ? "Pane scrolling synchronized"
                                                : "Pane scrolling independent";
                if (viewport_sync_)
                  sync_viewport_group();
              });

  // -- clipboard -------------------------------------------------------------
  // The editor's registers are the paste source; the system clipboard only
  // mirrors explicit copies/cuts when clipboard_sync is on (default off —
  // a 128 MiB cut once blew up SDL's UTF-16 conversion into a 2.88 GiB
  // footprint). Over the byte cap the sync skips with a notice.
  const auto sync_clipboard = [this](const std::string &text) {
    if (!clipboard_sync_)
      return;
    if (text.size() > clipboard_max_bytes_) {
      status_notice_ = "Clipboard sync skipped: text exceeds the "
                       "clipboard_max_bytes limit";
      return;
    }
    if (auto copied = sdl::set_clipboard_text(text); !copied)
      log_.warning(sdl::message(copied.error()));
  };
  add_command("copy_selection", "Copy the selection to the clipboard",
              "clipboard", [this, sync_clipboard] {
                if (const auto text = tab().editor.yank_selection())
                  sync_clipboard(*text);
              });
  add_command("cut_selection", "Cut the selection to the register", "clipboard",
              [this, sync_clipboard] {
                // The register part and the undo record stream straight
                // into the payload store; materializing is only needed
                // for the clipboard mirror, and only when sync is on.
                if (clipboard_sync_) {
                  if (const auto text = tab().editor.copy_selection())
                    sync_clipboard(*text);
                }
                tab().editor.delete_selection();
              });
  add_command("paste", "Paste the unnamed register at the caret", "clipboard",
              [this] { tab().editor.paste_unnamed(); });
  add_command(
      "yank_line", "Copy the current line to the clipboard", "clipboard",
      [this, sync_clipboard] { sync_clipboard(tab().editor.yank_line()); });
  add_command("paste_after",
              "Paste the unnamed register at/after the caret (line-wise below)",
              "clipboard", [this] { tab().editor.paste_unnamed_after(); });

  // -- history ----------------------------------------------------------------
  add_command("undo", "Undo the last edit", "history", [this] {
    // A rename is ONE user action across files: the transaction consumes
    // the undo first (and falls back when anything moved since).
    if (!consume_rename_txn(/*forward=*/false))
      tab().editor.undo();
    static_cast<void>(emit_script_hook(*this, "on_undo"));
  });
  add_command("redo", "Redo the undone edit", "history", [this] {
    if (!consume_rename_txn(/*forward=*/true))
      tab().editor.redo();
    static_cast<void>(emit_script_hook(*this, "on_redo"));
  });

  // -- files ------------------------------------------------------------------
  add_command("save_file_as", "Save to a chosen path", "file", [this] {
    dialog_intent_ = detail::Dialog_intent::save_as;
    dialog_.show_save(*window_);
  });
  // C-x C-f opens a file from the workspace ("current directory"), C-x C-d
  // opens that directory for browsing (directories only), and C-x C-p
  // switches the workspace. All three are the same redirect surface with a
  // different mode; the listing itself can still walk the whole filesystem.
  // The OS dialog is still reachable as open_file_dialog (M-x), and save-as
  // keeps using it.
  add_command(
      "open_file", "Open a file starting from the workspace", "file",
      [this] { open_browser(workspace_start(), detail::Browser_mode::open_file); });
  add_command("open_directory", "Open the current directory", "file", [this] {
    open_browser(workspace_start(), detail::Browser_mode::open_directory);
  });
  add_command("workspace_switch", "Switch the workspace to another directory",
              "file", [this] { workspace_switch(); });
  add_command("open_file_dialog", "Open a file (system dialog)", "file",
              [this] {
                dialog_intent_ = detail::Dialog_intent::open;
                dialog_.show_open(*window_);
              });

  // -- tabs -------------------------------------------------------------------
  // The commands are the layer the keys and M-x speak; the direct seams
  // (switch_tab/close_tab) stay the authority the tests drive. close_tab's
  // card is built in open_close_confirm; tab_close just carries the ACTIVE
  // index there.
  // ctrl-1..8 pick the exact slot; ctrl-9 is tab_last — beyond the eight
  // slots a keyboard can name, the wrap-around target keeps working at any
  // count.
  for (std::size_t slot = 0; slot < 8; ++slot) {
    add_command("tab_switch:" + std::to_string(slot),
                "Switch to tab " + std::to_string(slot + 1), "tabs",
                [this, slot] { static_cast<void>(switch_tab(slot)); });
  }
  add_command("tab_last", "Switch to the last tab", "tabs",
              [this] { static_cast<void>(switch_tab(tabs_.size() - 1)); });

  // -- app / modes
  // --------------------------------------------------------------
  add_command(
      "quit_forget", "Quit now, discarding unsaved changes", "app", [this] {
        if (any_tab_busy() || active_streaming_edit()) {
          // the streaming edits, a queued paste and every tab's cut job
          // must finish first: discarding now would strand a worker
          // mid-write
          quit_after_save_ = true;
          quit_forget_pending_ = true;
          status_notice_ = "Finishing the edit... will quit when it drains";
          return;
        }
        if (save_) {
          // The discard must land on the snapshot seq (the new
          // base), so it waits for the anchor; then quit.
          quit_after_save_ = true;
          quit_forget_after_save_ = true;
          status_notice_ = "Saving... will quit when it finishes";
          return;
        }
        // quit_forget is the explicit discard-and-quit escape hatch: it
        // deliberately BYPASSES on_before_quit (a veto must never trap the
        // user), so the quit lands regardless of what a script would answer.
        // The deferred branches above end in the same bypass once they drain.
        discard_all_unsaved();
        quit_requested_ = true;
      });
  // Esc's base rung: dismiss inward-out — cursors, selection, notice, a
  // non-modal popup, then the toast. Esc never quits; quitting is C-x C-c
  // (or M-x quit). A MODAL popup never reaches this command: the "popup"
  // redirect state owns Esc (popup_no). A NON-modal card owns Esc through
  // its own focus layer (dismiss_message_card), so this rung only sees the
  // key when no card is up.
  add_command("cancel", "Esc: clear extra cursors, selection or notice", "app",
              [this] {
                if (block_drag_) {
                  // A block drag in flight owns Esc: disarm and drop the
                  // preview marks before the cursor/selection rungs (the
                  // next motion tick would re-materialize them otherwise).
                  end_block_drag(false);
                  return;
                }
                if (tab().editor.clear_extra_cursors())
                  return;
                if (tab().editor.clear_selection())
                  return;
                if (!status_notice_.empty())
                  status_notice_.clear();
                // A non-modal card closes before its toast. Dismissing it may
                // expose a queued modal, which then takes the keyboard.
                if (!popups_.empty() && !popups_.front().modal) {
                  popup_dismiss(false);
                  return;
                }
                notifications_.dismiss_current();
              });
  // A non-modal message card is a focus level with its own minimal key
  // layer: its keys win while it is the front, everything else falls
  // through to the editor/mode. Modal cards own the keyboard through the
  // "popup" redirect state instead.
  add_command("dismiss_message_card", "Message card: close", "app", [this] {
    if (!popups_.empty() && !popups_.front().modal)
      popup_dismiss(false);
  });
  {
    constexpr ui::Binding kCard_bindings[] = {
        {"<esc>", "dismiss_message_card"},
        {"ctrl-g", "dismiss_message_card"},
    };
    ui::bind_defaults(message_card_keymap_, commands_, kCard_bindings);
  }
  add_command("open_mx", "Execute a command by name (M-x)", "app", [this] {
    // Like the prompt/fuzzy openers: the palette REPLACES the popup surface
    // (its on_exit declines the live card), so a queued card must not take
    // the keyboard back and draw over the palette.
    discard_popups();
    // An emptied "popup" state must not be recorded as the palette's return
    // target: Esc would land in a state with nothing to draw or answer.
    clear_superseded_redirect("mx");
    if (states_.find("mx")) {
      if (auto switched = states_.switch_to("mx"); !switched)
        log_.warning("mx switch failed: " +
                     keymap::state::message(switched.error()));
    }
  });
  // -- M-x echo line
  // --------------------------------------------------------------
  // UTF-8 continuation-byte test for the query caret math
  const auto mx_cont = [](char c) {
    return (static_cast<unsigned char>(c) & 0xC0) == 0x80;
  };
  add_command("mx_backspace", "M-x: erase the character before the caret",
              "app", [this, mx_cont] {
                if (mx_.caret == 0)
                  return;
                std::size_t b = mx_.caret;
                while (b > 0 && mx_cont(mx_.query[b - 1]))
                  --b;
                if (b > 0)
                  --b; // the lead byte
                mx_.query.erase(b, mx_.caret - b);
                mx_.caret = b;
                mx_refilter();
              });
  add_command("mx_delete", "M-x: erase the character at the caret", "app",
              [this, mx_cont] {
                if (mx_.caret >= mx_.query.size())
                  return;
                std::size_t e = mx_.caret + 1;
                while (e < mx_.query.size() && mx_cont(mx_.query[e]))
                  ++e;
                mx_.query.erase(mx_.caret, e - mx_.caret);
                mx_refilter();
              });
  add_command("mx_left", "M-x: move the query caret left", "app",
              [this, mx_cont] {
                if (mx_.caret == 0)
                  return;
                --mx_.caret;
                while (mx_.caret > 0 && mx_cont(mx_.query[mx_.caret]))
                  --mx_.caret;
              });
  add_command(
      "mx_right", "M-x: move the query caret right", "app", [this, mx_cont] {
        if (mx_.caret >= mx_.query.size())
          return;
        ++mx_.caret;
        while (mx_.caret < mx_.query.size() && mx_cont(mx_.query[mx_.caret]))
          ++mx_.caret;
      });
  add_command("mx_home", "M-x: query caret to start", "app",
              [this] { mx_.caret = 0; });
  add_command("mx_end", "M-x: query caret to end", "app",
              [this] { mx_.caret = mx_.query.size(); });
  add_command("mx_kill_to_end", "M-x: erase from the caret to the end", "app",
              [this] {
                mx_.query.erase(mx_.caret);
                mx_refilter();
              });
  add_command("mx_prev", "M-x: previous candidate", "app", [this] {
    if (mx_.selected > 0)
      --mx_.selected;
    else if (!mx_.filtered.empty())
      mx_.selected = mx_.filtered.size() - 1;
  });
  add_command("mx_next", "M-x: next candidate", "app", [this] {
    if (!mx_.filtered.empty())
      mx_.selected = (mx_.selected + 1) % mx_.filtered.size();
  });
  add_command("mx_confirm", "M-x: run the selected command", "app", [this] {
    if (mx_.selected >= mx_.filtered.size()) {
      switch_state_off(); // nothing to run: just leave
      return;
    }
    const command::CommandId id = mx_.filtered[mx_.selected].id;
    if (const command::Command *selected = commands_.get(id)) {
      command_history_.touch(selected->name);
      linear_history_throttle_.mark();
    }
    // exit BEFORE executing: the command may switch modes itself
    switch_state_back();
    execute(id);
  });

  // -- prompt / popup dialog commands ----------------------------------------
  // detail::Prompt editing mirrors the M-x caret math (UTF-8 aware, byte offsets).
  // Every command guards on prompt_: an overridden binding may fire late.
  add_command("prompt_backspace",
              "detail::Prompt: erase the character before the caret", "app",
              [this, mx_cont] {
                if (!prompt_ || prompt_->caret == 0)
                  return;
                detail::Prompt &p = *prompt_;
                std::size_t b = p.caret;
                while (b > 0 && mx_cont(p.buffer[b - 1]))
                  --b;
                if (b > 0)
                  --b; // the lead byte
                p.buffer.erase(b, p.caret - b);
                p.caret = b;
                notify_prompt_change();
              });
  add_command("prompt_delete", "detail::Prompt: erase the character at the caret",
              "app", [this, mx_cont] {
                if (!prompt_ || prompt_->caret >= prompt_->buffer.size())
                  return;
                detail::Prompt &p = *prompt_;
                std::size_t e = p.caret + 1;
                while (e < p.buffer.size() && mx_cont(p.buffer[e]))
                  ++e;
                p.buffer.erase(p.caret, e - p.caret);
                notify_prompt_change();
              });
  add_command("prompt_left", "detail::Prompt: move the caret left", "app",
              [this, mx_cont] {
                if (!prompt_ || prompt_->caret == 0)
                  return;
                detail::Prompt &p = *prompt_;
                --p.caret;
                while (p.caret > 0 && mx_cont(p.buffer[p.caret]))
                  --p.caret;
              });
  add_command("prompt_right", "detail::Prompt: move the caret right", "app",
              [this, mx_cont] {
                if (!prompt_ || prompt_->caret >= prompt_->buffer.size())
                  return;
                detail::Prompt &p = *prompt_;
                ++p.caret;
                while (p.caret < p.buffer.size() && mx_cont(p.buffer[p.caret]))
                  ++p.caret;
              });
  add_command("prompt_home", "detail::Prompt: caret to start", "app", [this] {
    if (prompt_)
      prompt_->caret = 0;
  });
  add_command("prompt_end", "detail::Prompt: caret to end", "app", [this] {
    if (prompt_)
      prompt_->caret = prompt_->buffer.size();
  });
  add_command("prompt_kill_to_end", "detail::Prompt: erase from the caret to the end",
              "app", [this] {
                if (prompt_) {
                  prompt_->buffer.erase(prompt_->caret);
                  notify_prompt_change();
                }
              });
  add_command("prompt_history_prev", "detail::Prompt: recall the previous entry", "app",
              [this] {
                if (!prompt_ || prompt_->history.empty())
                  return;
                detail::Prompt &p = *prompt_;
                if (p.history_index == 0)
                  p.draft = p.buffer;
                if (p.history_index < p.history.size())
                  ++p.history_index;
                p.buffer = p.history_index == 0
                               ? p.draft
                               : p.history[p.history_index - 1];
                p.caret = p.buffer.size();
                notify_prompt_change();
              });
  add_command(
      "prompt_history_next", "detail::Prompt: recall the next entry", "app", [this] {
        if (!prompt_ || prompt_->history_index == 0)
          return;
        detail::Prompt &p = *prompt_;
        --p.history_index;
        p.buffer =
            p.history_index == 0 ? p.draft : p.history[p.history_index - 1];
        p.caret = p.buffer.size();
        notify_prompt_change();
      });
  add_command("prompt_submit", "detail::Prompt: submit the edited text", "app", [this] {
    if (!prompt_)
      return;
    // Move the data out FIRST: the state's on_exit must not route a cancel
    // for a dialog that is successfully submitting.
    detail::Prompt submitted = std::move(*prompt_);
    prompt_.reset();
    switch_state_back();
    if (submitted.submit)
      submitted.submit(submitted.buffer);
  });
  // The popup commands route through popup_dismiss, which moves the live
  // popup out BEFORE leaving the state, so the state's on_exit (Esc/C-g and
  // any other exit) only runs the decline callback exactly once.
  add_command("popup_accept", "detail::Popup: choose the default answer", "app",
              [this] {
                // Enter takes the visible default ([Y/n] accepts, [y/N]
                // declines), so a destructive default still needs y. On an
                // action card it runs the highlighted row.
                if (!popups_.empty())
                  popup_dismiss(popups_.front().default_yes);
              });
  // Fixed action slots on an action card. A digit with no matching action is
  // a no-op (popup_run_action leaves the card live).
  for (std::size_t slot = 0; slot < kPopupActionSlots; ++slot) {
    const std::string n = std::to_string(slot + 1);
    add_command("popup_action_" + n, "detail::Popup: choose action " + n, "app",
                [this, slot] { popup_run_action(slot); });
  }
  // Selection navigation: a card with at most one action has nothing to
  // move; otherwise the highlight wraps so up/down never wedge.
  add_command("popup_action_next", "detail::Popup: select the next action", "app",
              [this] { move_action_selection(+1); });
  add_command("popup_action_prev", "detail::Popup: select the previous action", "app",
              [this] { move_action_selection(-1); });
  // The history card is a read-only view: one non-modal popup, no key
  // binding of its own (M-x only), so it never competes for the keyboard.
  add_command(
      "messages", "Messages: show the recent message history", "app", [this] {
        Messages_card card = history_card(notifications_.history());
        open_nonmodal_popup(std::move(card.title), std::move(card.body));
      });

  // -- state skeleton: only mx is engine-owned (the echo line mechanism).
  // normal/insert/visual are PLUGIN territory — see
  // src/script/builtin/modal_vim.lua.
  // None is active by default: zero states is the pure-Emacs baseline.
  keymap::state::State mx;
  mx.name = "mx";
  mx.display_name = "M-x";
  mx.text_input_policy = keymap::state::Text_input_policy::redirect;
  mx.on_enter = keymap::state::as_hook([this] {
    mx_.query.clear();
    mx_.caret = 0;
    mx_refilter();
  });
  mx.on_exit = keymap::state::as_hook([this] { mx_.query.clear(); });
  mx.on_text_input = keymap::state::as_text_hook([this](std::string_view text) {
    mx_.query.insert(mx_.caret, text);
    mx_.caret += text.size();
    mx_refilter();
  });
  if (auto added = states_.register_state(std::move(mx)); !added)
    log_.error("mx state registration failed: " +
               keymap::state::message(added.error()));

  // -- dialog states: reuse the redirect machinery ---------------------------
  // "prompt" edits a UTF-8 line (text_input redirect), "popup" is the yes/no
  // modal card whose keys live in its keymap. Both are redirect states on
  // purpose: a redirect owns the keyboard ahead of the panel layer, so a
  // prompt stays typable while the file list holds focus.
  keymap::state::State prompt;
  prompt.name = "prompt";
  prompt.display_name = "PROMPT";
  prompt.text_input_policy = keymap::state::Text_input_policy::redirect;
  prompt.on_exit = keymap::state::as_hook([this] {
    if (!prompt_)
      return;
    // Left the state without submitting (Esc, C-g, a focus click): route the
    // cancel callback once and drop the data.
    detail::Prompt open = std::move(*prompt_);
    prompt_.reset();
    if (open.cancel)
      open.cancel();
  });
  prompt.on_text_input =
      keymap::state::as_text_hook([this](std::string_view text) {
        if (!prompt_)
          return;
        prompt_->buffer.insert(prompt_->caret, text);
        prompt_->caret += text.size();
        notify_prompt_change();
      });
  if (auto added = states_.register_state(std::move(prompt)); !added)
    log_.error("prompt state registration failed: " +
               keymap::state::message(added.error()));

  keymap::state::State popup;
  popup.name = "popup";
  popup.display_name = "POPUP";
  popup.text_input_policy = keymap::state::Text_input_policy::redirect;
  popup.on_exit = keymap::state::as_hook([this] {
    // popup_dismiss() leaves the state itself; its data is already out and
    // the flag keeps this hook from declining the next queued popup.
    if (popup_dismissing_)
      return;
    // An exit that is not an accept is a decline: Esc, C-g or a focus click
    // runs the live popup's no callback once.
    dismiss_top_popup();
  });
  if (auto added = states_.register_state(std::move(popup)); !added)
    log_.error("popup state registration failed: " +
               keymap::state::message(added.error()));

  // -- fuzzy finder commands and state ---------------------------------------
  // Category "fuzzy": the popup owns the keyboard (a redirect state), so a
  // command must not drag the body caret into view. Every editing command
  // guards on fuzzy_: an overridden binding may fire after the popup closed.
  add_command("fuzzy_next", "Fuzzy: select the next match", "fuzzy", [this] {
    if (fuzzy_ && !fuzzy_->results.empty())
      fuzzy_->selected = (fuzzy_->selected + 1) % fuzzy_->results.size();
  });
  add_command("fuzzy_prev", "Fuzzy: select the previous match", "fuzzy",
              [this] {
                if (!fuzzy_ || fuzzy_->results.empty())
                  return;
                if (fuzzy_->selected > 0)
                  --fuzzy_->selected;
                else
                  fuzzy_->selected = fuzzy_->results.size() - 1;
              });
  add_command("fuzzy_backspace", "Fuzzy: erase the character before the caret",
              "fuzzy", [this, mx_cont] {
                if (!fuzzy_ || fuzzy_->caret == 0)
                  return;
                detail::Fuzzy_popup &p = *fuzzy_;
                std::size_t b = p.caret;
                while (b > 0 && mx_cont(p.query[b - 1]))
                  --b;
                if (b > 0)
                  --b; // the lead byte
                p.query.erase(b, p.caret - b);
                p.caret = b;
                fuzzy_refilter();
              });
  add_command("fuzzy_delete", "Fuzzy: erase the character at the caret",
              "fuzzy", [this, mx_cont] {
                if (!fuzzy_ || fuzzy_->caret >= fuzzy_->query.size())
                  return;
                detail::Fuzzy_popup &p = *fuzzy_;
                std::size_t e = p.caret + 1;
                while (e < p.query.size() && mx_cont(p.query[e]))
                  ++e;
                p.query.erase(p.caret, e - p.caret);
                fuzzy_refilter();
              });
  add_command("fuzzy_left", "Fuzzy: move the query caret left", "fuzzy",
              [this, mx_cont] {
                if (!fuzzy_ || fuzzy_->caret == 0)
                  return;
                detail::Fuzzy_popup &p = *fuzzy_;
                --p.caret;
                while (p.caret > 0 && mx_cont(p.query[p.caret]))
                  --p.caret;
              });
  add_command("fuzzy_right", "Fuzzy: move the query caret right", "fuzzy",
              [this, mx_cont] {
                if (!fuzzy_ || fuzzy_->caret >= fuzzy_->query.size())
                  return;
                detail::Fuzzy_popup &p = *fuzzy_;
                ++p.caret;
                while (p.caret < p.query.size() && mx_cont(p.query[p.caret]))
                  ++p.caret;
              });
  add_command("fuzzy_home", "Fuzzy: query caret to start", "fuzzy", [this] {
    if (fuzzy_)
      fuzzy_->caret = 0;
  });
  add_command("fuzzy_end", "Fuzzy: query caret to end", "fuzzy", [this] {
    if (fuzzy_)
      fuzzy_->caret = fuzzy_->query.size();
  });
  add_command("fuzzy_kill_to_end", "Fuzzy: erase from the caret to the end",
              "fuzzy", [this] {
                if (!fuzzy_)
                  return;
                fuzzy_->query.erase(fuzzy_->caret);
                fuzzy_refilter();
              });

  // The state reuses the redirect machinery: text_input is the single text
  // source, and the popup's storage is App-owned. open_fuzzy() resets and
  // refilters before switching, so on_enter has nothing to do; on_exit drops
  // the storage for Esc/C-g/a focus click.
  keymap::state::State fuzzy;
  fuzzy.name = "fuzzy";
  fuzzy.display_name = "FUZZY";
  fuzzy.text_input_policy = keymap::state::Text_input_policy::redirect;
  fuzzy.on_exit = keymap::state::as_hook([this] { fuzzy_.reset(); });
  fuzzy.on_text_input =
      keymap::state::as_text_hook([this](std::string_view text) {
        if (!fuzzy_)
          return;
        fuzzy_->query.insert(fuzzy_->caret, text);
        fuzzy_->caret += text.size();
        fuzzy_refilter(); // synchronous: snapshot copy + scoring
      });
  if (auto added = states_.register_state(std::move(fuzzy)); !added)
    log_.error("fuzzy state registration failed: " +
               keymap::state::message(added.error()));

  // -- references band (grr) --------------------------------------------------

  // A redirect state like fuzzy: unbound keys die here and text is inert
  // (the list has no query line). open_references_band switches storage in
  // before the switch; on_exit drops it for Esc/supersede.
  keymap::state::State references;
  references.name = "references";
  references.display_name = "REFERENCES";
  references.text_input_policy = keymap::state::Text_input_policy::redirect;
  references.on_exit = keymap::state::as_hook([this] {
    references_band_.reset();
    references_peek_.reset();
  });
  references.on_text_input =
      keymap::state::as_text_hook([](std::string_view) {});
  if (auto added = states_.register_state(std::move(references)); !added)
    log_.error("references state registration failed: " +
               keymap::state::message(added.error()));

  // -- gR confirm: the same band, in rename mode ------------------------------
  // The list/peek/pointer all come from the references surface; only the
  // accept action differs (Enter applies the recorded edits).
  // -- file manager commands and state ---------------------------------------
  // Same redirect contract as the fuzzy finder: the popup owns the keyboard,
  // and every command guards on browser_ because an overridden binding may
  // fire after the popup closed.
  add_command("browser_next", "File manager: select the next entry", "browser",
              [this] {
                if (browser_ && !browser_->visible.empty())
                  browser_->selected =
                      (browser_->selected + 1) % browser_->visible.size();
              });
  add_command("browser_prev", "File manager: select the previous entry",
              "browser", [this] {
                if (!browser_ || browser_->visible.empty())
                  return;
                if (browser_->selected > 0)
                  --browser_->selected;
                else
                  browser_->selected = browser_->visible.size() - 1;
              });
  add_command("browser_delete",
              "File manager: erase the character at the caret", "browser",
              [this, mx_cont] {
                if (!browser_ || browser_->caret >= browser_->filter.size())
                  return;
                erase_at_caret(browser_->filter, browser_->caret, mx_cont);
                browser_refilter();
              });
  add_command("browser_left", "File manager: move the filter caret left",
              "browser", [this, mx_cont] {
                if (!browser_ || browser_->caret == 0)
                  return;
                std::size_t &caret = browser_->caret;
                --caret;
                while (caret > 0 && mx_cont(browser_->filter[caret]))
                  --caret;
              });
  add_command("browser_right", "File manager: move the filter caret right",
              "browser", [this, mx_cont] {
                if (!browser_ || browser_->caret >= browser_->filter.size())
                  return;
                std::size_t &caret = browser_->caret;
                ++caret;
                while (caret < browser_->filter.size() &&
                       mx_cont(browser_->filter[caret]))
                  ++caret;
              });
  add_command("browser_home", "File manager: filter caret to start", "browser",
              [this] {
                if (browser_)
                  browser_->caret = 0;
              });
  add_command("browser_end", "File manager: filter caret to end", "browser",
              [this] {
                if (browser_)
                  browser_->caret = browser_->filter.size();
              });
  add_command("browser_kill_to_end",
              "File manager: erase from the caret to the end", "browser",
              [this] {
                if (!browser_)
                  return;
                browser_->filter.erase(browser_->caret);
                browser_refilter();
              });

  keymap::state::State browser;
  browser.name = "browser";
  browser.display_name = "FILES";
  browser.text_input_policy = keymap::state::Text_input_policy::redirect;
  browser.on_exit = keymap::state::as_hook([this] { browser_.reset(); });
  browser.on_text_input =
      keymap::state::as_text_hook([this](std::string_view text) {
        if (!browser_)
          return;
        browser_->filter.insert(browser_->caret, text);
        browser_->caret += text.size();
        browser_refilter(); // synchronous: local directory listing
      });
  if (auto added = states_.register_state(std::move(browser)); !added)
    log_.error("browser state registration failed: " +
               keymap::state::message(added.error()));

  // -- default bindings: data, loaded with validation -------------------------
  // Base rows always apply (the essentials). Non-base rows are the
  // OTTER_NO_PLUGIN/barebones fallback: normal runs take those layers from
  // builtin/default_keys.lua, the user-overridable source of truth.
  const bool barebones_keys = platform::env_var("OTTER_NO_PLUGIN").has_value();
  for (const keymap::Default_binding &b : keymap::k_default_bindings) {
    if (b.layer != "base" && !barebones_keys)
      continue;
    keymap::Keymap *km = nullptr;
    if (b.layer == "base") {
      km = &base_keymap_;
    } else if (auto *st = states_.find(std::string(b.layer))) {
      km = &st->keymap;
    }
    const command::Command *cmd = commands_.find_by_name(b.command);
    if (!km || !cmd) {
      log_.error("default binding skipped: layer=" + std::string(b.layer) +
                 " seq=" + std::string(b.seq) +
                 " command=" + std::string(b.command));
      continue;
    }
    auto seq = key::parse_seq(b.seq);
    if (!seq) {
      log_.error("default binding failed: " + std::string(b.seq) + ": " +
                 key::message(seq.error()));
      continue;
    }
    if (auto bound = km->bind(*seq, cmd->id); !bound)
      log_.error("default binding failed: " + std::string(b.seq) + ": " +
                 keymap::message(bound.error()));
  }

  // The panel key layers and the non-base state rows load their defaults
  // ONLY in barebones mode (OTTER_NO_PLUGIN): normal runs take the same rows
  // from builtin/default_keys.lua, which is the user-overridable source of
  // truth (bind after it to override; otter.panel.unbind/state.unbind to
  // remove a row).
  if (barebones_keys) {
    if (file_tree_view_ != nullptr)
      file_tree_view_->bind_default_keys(commands_);
    if (output_view_ != nullptr)
      output_view_->bind_default_keys(commands_);
    if (terminal_view_ != nullptr)
      terminal_view_->bind_default_keys(commands_);
  }

  // the wheel pagers by id: no per-tick name lookups
  if (const auto *prev = commands_.find_by_name("mx_prev"))
    mx_pager_[0] = prev->id;
  if (const auto *next = commands_.find_by_name("mx_next"))
    mx_pager_[1] = next->id;
}

void App::mx_refilter() {
  std::vector<const command::Command *> hits =
      mx_filter_ ? mx_filter_(mx_.query, commands_.list_for_mx())
                 : commands_.search(mx_.query);
  mx_.filtered.clear();
  mx_.filtered.reserve(hits.size());
  for (const command::Command *cmd : hits)
    mx_.filtered.push_back({cmd->id, backend_->measure_text(cmd->name)});
  mx_.selected = 0;
}

const keymap::Keymap *App::resolved_pending_owner() const {
  if (pending_owner_ == nullptr)
    return nullptr;
  // A mode owner re-resolves by NAME: a re-registered mode replaces the
  // Keymap object (ModeDef's unique_ptr), so a pointer alone can dangle —
  // the layer the name now resolves to is the sequence's owner.
  if (!pending_owner_mode_.empty()) {
    script::ModeManager *modes =
        script_ != nullptr ? script_->mode_manager() : nullptr;
    if (modes == nullptr ||
        modes->keymap_for_mode(pending_owner_mode_) != pending_owner_)
      return nullptr;
  }
  // A state owner re-resolves by name the same way: otter.state.remove,
  // an overriding re-registration and the reload sweep each destroy the
  // State (its Keymap is a by-value member) — the pointer alone dangles
  // exactly like a mode layer's would.
  if (!pending_owner_state_.empty()) {
    const keymap::state::State *st = states_.find(pending_owner_state_);
    if (st == nullptr || &st->keymap != pending_owner_)
      return nullptr;
  }
  // A panel owner re-resolves by id and re-checks the layer pointer: a
  // recreated panel (or a layer swapped under it) invalidates the memory.
  if (!pending_owner_panel_.empty()) {
    ui::Panel *panel = focus_manager_.find(pending_owner_panel_);
    if (panel == nullptr || panel->key_layer() != pending_owner_)
      return nullptr;
  }
  // The sequence ended (matched/not_found reset the layer's pending; esc
  // or a state switch reset it too): the memory is stale.
  return pending_owner_->has_pending() ? pending_owner_ : nullptr;
}

keymap::Keymap *App::pending_keymap() {
  if (pending_owner_ == nullptr)
    return nullptr;
  if (resolved_pending_owner() == nullptr) {
    // Stale name or ended sequence: drop the whole memory.
    pending_owner_ = nullptr;
    pending_owner_mode_.clear();
    pending_owner_state_.clear();
    pending_owner_panel_.clear();
    return nullptr;
  }
  return pending_owner_;
}

// The test-visible owner accessor: same resolution the which-key panel
// uses (the panel draws the pending's candidates from this keymap).
const keymap::Keymap *App::pending_owner() const {
  return resolved_pending_owner();
}

void App::cancel_pending() {
  // The panel layer is reset while its name still resolves: the panel may
  // no longer be focused (a focus move calls this), but it still owns the
  // residue in its keymap.
  if (!pending_owner_panel_.empty()) {
    if (ui::Panel *owner = focus_manager_.find(pending_owner_panel_)) {
      if (keymap::Keymap *layer = owner->key_layer())
        layer->reset_pending();
    }
  }
  // The memory goes first: layers below reset defensively (a sequence
  // may only ever live in the owner, but a mode re-registration or a
  // rollback could have left residue in a replaced layer object).
  pending_owner_ = nullptr;
  pending_owner_mode_.clear();
  pending_owner_state_.clear();
  pending_owner_panel_.clear();
  base_keymap_.reset_pending();
  if (auto *st = states_.active())
    st->keymap.reset_pending();
  // The mode layers can hold the sequence too (the owner memory made
  // them first-class dispatch layers): they reset along.
  if (script_ != nullptr) {
    if (auto *modes = script_->mode_manager(); modes != nullptr)
      for (const auto &layer : modes->mutable_mode_keymaps(tab().doc))
        layer.second->reset_pending();
  }
}

bool is_paste_live_command(std::string_view name) {
  constexpr std::string_view kLive[] = {"move_", "extend_", "scroll_",
                                        "view_", "focus_",  "nav_"};
  for (const std::string_view prefix : kLive)
    if (name.starts_with(prefix))
      return true;
  return name == "cancel" || name == "clear_selection" ||
         name == "clear_extra_cursors";
}

void App::execute(command::CommandId id) {
  if (debug_input_) {
    const command::Command *dbg = commands_.get(id);
    fprintf(stderr, "[cmd] %s\n", dbg != nullptr ? dbg->name.c_str() : "?");
  }
  // A progressive paste locks EDITING but leaves motions/view/focus live:
  // the slice inserts land at the recorded paste point and never touch
  // the caret, so moving around is safe while it runs.
  const command::Command *gate_cmd = commands_.get(id);
  const bool paste_class =
      gate_cmd != nullptr &&
      (gate_cmd->name == "paste" || gate_cmd->name == "paste_after");
  // A paste during a streaming cut would read the register's unresolved
  // sentinels (nothing pasted): queue it until the job drains.
  if (tab().editor.has_pending_edit_job() && paste_class) {
    for (const key::Key &k : pending_seq_)
      paste_queue_.push_back(k);
    pending_seq_.clear();
    paste_queue_.push_back(last_key_);
    return;
  }
  if ((tab().editor.paste_active() || tab().editor.history_replay_active() ||
       replace_all_active()) &&
      gate_cmd != nullptr && !is_paste_live_command(gate_cmd->name)) {
    for (const key::Key &k : pending_seq_)
      paste_queue_.push_back(k);
    pending_seq_.clear();
    paste_queue_.push_back(last_key_);
    return;
  }
  if (auto ran = commands_.execute(id); !ran)
    log_.warning("command failed: " + command::message(ran.error()));
  // Motions and edits both end here; keeping the caret in view covers
  // both (a no-op when it never left). View commands own the scroll
  // position themselves — pulling the caret back would undo the scroll
  // (wheel browsing away from the caret is legitimate until it moves).
  // Panel commands are focus moves, not body motions, so they must not
  // pull the caret either. Echo-line commands never drag the body viewport.
  const command::Command *cmd = commands_.get(id);
  const bool no_caret_pull =
      cmd != nullptr && (cmd->category == "view" || cmd->category == "panel" ||
                         cmd->category == "list");
  if (!no_caret_pull && !echo_active())
    active_editor_view().ensure_caret_visible();
  // Highlights are viewport-scoped: a command that moved the caret (and
  // pulled the view) invalidates them with the window they were painted
  // for. The scan is the visible slice only.
  if (search_query_ && !no_caret_pull)
    refresh_search_highlights();
  service_search_debounce();
}

bool App::echo_active() const {
  const auto *st = states_.active();
  return st != nullptr &&
         st->text_input_policy == keymap::state::Text_input_policy::redirect;
}

bool App::text_would_insert() const {
  // A focused non-editor panel owns the keyboard: a printable destroys
  // itself at the panel's layers rather than typing into the document.
  // A redirect state is exempt (keyboard_panel() already returns null for
  // it), so a prompt stays typable while the file list holds focus.
  if (panel_owns_keyboard())
    return false;
  const auto *st = states_.active();
  if (st == nullptr)
    return true;
  // A redirect state with a text hook composes into its own line (M-x, the
  // prompt): its text is consumed there, never in the document. A redirect
  // without one (a yes/no popup) has no text field at all.
  return st->text_input_policy == keymap::state::Text_input_policy::insert ||
         (st->text_input_policy == keymap::state::Text_input_policy::redirect &&
          st->on_text_input);
}

ui::Panel *App::keyboard_panel() const {
  ui::Panel *focused = focus_manager_.focus();
  // The echo line (redirect state) always keeps the keyboard, even when a
  // panel is focused: M-x must remain typable and exitable.
  if (focused == nullptr || focused->kind() == ui::Widget_kind::editor ||
      echo_active())
    return nullptr;
  return focused;
}

bool App::panel_owns_keyboard() const { return keyboard_panel() != nullptr; }

ui::File_tree_view *App::focused_file_tree() const {
  ui::Panel *panel = focus_manager_.focus();
  if (panel == nullptr || panel->kind() != ui::Widget_kind::filetree)
    return nullptr;
  return file_tree_view_;
}

bool App::feed_layer(const key::Key &k, keymap::Keymap &layer,
                     std::string_view owner_mode, std::string_view owner_state,
                     std::string_view owner_panel) {
  const auto r = layer.feed(k);
  if (r.prefix_fired)
    execute(r.prefix_fired);
  if (r.status == keymap::Keymap::Status::matched) {
    // A layer outside the command-unregister sweep (the message-card layer)
    // can hold a dangling id: fall through instead of swallowing the key.
    if (commands_.get(r.command) == nullptr)
      return false;
    // The layer consumed the key: its text dies UNCONDITIONALLY — evaluating
    // the policy here would read the OUTGOING state, while the command may
    // switch to insert and let the text through (the A/i/o bug).
    arm_swallow(k);
    execute(r.command);
    return true;
  }
  if (r.status == keymap::Keymap::Status::pending) {
    pending_owner_ = &layer;
    pending_owner_mode_ = owner_mode;
    pending_owner_state_ = owner_state;
    pending_owner_panel_ = owner_panel;
    pending_since_ = sdl::ticks_ms(); // timeout restarts per key
    return true;
  }
  return false; // not_found: the next layer sees the key
}

void App::handle_text_input(const std::string &text) {
  if (debug_input_) {
    const auto *dbg_state = states_.active();
    fprintf(stderr, "[text] '%s' policy=%d\n", text.c_str(),
            dbg_state != nullptr
                ? static_cast<int>(dbg_state->text_input_policy)
                : -1);
  }
  // An IME commit while the code-action picker is up means the user is
  // typing, not choosing: close the picker before the text lands (an
  // invisible list over a moving buffer is worse than no list).
  if (code_action_panel_)
    code_action_panel_.reset();
  // A streaming bulk edit (a progressive paste, a history replay) owns the
  // document: typed text queues and replays exactly once after it drains,
  // alongside the key-backed commands execute() already queues. A streaming
  // replace-all rewrites byte ranges window by window: it queues the same
  // way.
  if (replace_all_active() || tab().editor.paste_active() ||
      tab().editor.history_replay_active()) {
    paste_queue_.push_back(text);
    return;
  }
  const auto *st = states_.active();
  const auto policy =
      st ? st->text_input_policy : keymap::state::Text_input_policy::insert;
  switch (policy) {
  case keymap::state::Text_input_policy::insert:
    // Text belongs to the focused pane's view slot (focus changes already
    // sync it; this covers a tab rebind between the focus and the event).
    sync_editor_focus();
    tab().editor.on_text_input(text);
    active_editor_view().ensure_caret_visible();
    // Signature help re-requests on the server's trigger characters
    // ("(" and "," for clangd) after the text has landed.
    if (lsp::LspClient *client = lsp_.client_for(tab().doc);
        client != nullptr && client->capabilities().signature_help) {
      for (const std::string &trigger :
           client->capabilities().signature_triggers) {
        if (!trigger.empty() && text.find(trigger) != std::string::npos) {
          lsp_request_signature_help();
          break;
        }
      }
    }
    return;
  case keymap::state::Text_input_policy::swallow:
    return;
  case keymap::state::Text_input_policy::redirect:
    if (st->on_text_input) {
      if (auto fed = st->on_text_input(text); !fed)
        log_.warning("text input hook failed: " +
                     command::message(fed.error()));
    }
    return;
  }
}

void App::dispatch_key(const key::Key &k, bool evaluate_triggers) {
  // A queued popup promoted by the previous key's exit takes the keyboard
  // BEFORE this key is routed: doing it inside on_exit would switch states
  // mid-transition, and waiting for the service tick would let the next
  // key (Esc) fall through to the editor.
  if (popup_promote_pending_) {
    popup_promote_pending_ = false;
    promote_queued_popup();
  }
  // A queued replace-all, a running replace or a running nav search is
  // cancelled by Esc before any layer sees it: the waiting window has no
  // prompt of its own.
  if (k.code == key::kEsc && cancel_streaming_jobs())
    return;
  if (debug_input_) {
    const auto *dbg_state = states_.active();
    fprintf(stderr, "[key] code=%d mods=%d pending=%d policy=%d swallow=%d\n",
            static_cast<int>(k.code), static_cast<int>(k.mods),
            static_cast<int>(pending_keymap() != nullptr),
            dbg_state != nullptr
                ? static_cast<int>(dbg_state->text_input_policy)
                : -1,
            static_cast<int>(swallow_next_text_));
  }
  last_key_ = k;
  // Holding a modifier to start a chord delivers key_downs for the
  // modifier ITSELF (scancodes) — those are never chords and must not
  // kill a pending sequence or reach any keymap. The chord is judged
  // when its real key arrives.
  if (key::is_modifier_key(k.code))
    return;
  // A swallow flag only ever guards the text of THIS key: that text, if
  // any, arrives before the next real key_down. Clearing here bounds a
  // platform that produced no text for the matched key (Linux alt chords
  // emit none) — the flag must never eat a later keystroke's character.
  swallow_next_text_ = false;
  swallow_composed_ = false;
  // LSP panels own their keys while open (navigation, confirm, dismiss).
  if (handle_lsp_popup_key(k))
    return;
  // Esc cancels a half-typed sequence before anything else — the esc
  // bindings must not fire mid-sequence. The B2 owner memory answers:
  // a pending exists iff pending_keymap() is non-null.
  if (k.code == key::kEsc && k.mods == key::mod_none &&
      pending_keymap() != nullptr) {
    // This return skips the keymap dispatch that would run "cancel", so the
    // block-drag rung there never fires: a drag armed before the chord (the
    // chord started mid-drag) would survive Esc and keep re-materializing on
    // the next motion tick. Disarm first, exactly like that rung.
    end_block_drag(false);
    cancel_pending();
    return;
  }

  // The echo line must ALWAYS be exitable: Esc (tolerating stray mods,
  // some IMEs deliver them) and the Emacs C-g leave a redirect state
  // before any keymap is consulted.
  if (const auto *st = states_.active();
      st != nullptr &&
      st->text_input_policy == keymap::state::Text_input_policy::redirect &&
      (k.code == key::kEsc || (k.code == 'g' && k.mods == key::mod_ctrl))) {
    switch_state_back(); // the mx_cancel dance lives in the registry
    return;
  }

  // (B2) The on_key_press hook: any callback returning boolean false
  // swallows the key — it reaches no layer, no policy and no hook.
  if (emit_script_hook(*this, "on_key_press"))
    return;

  // The live modal action card's declared keys run their row. This sits
  // ahead of the pending-sequence layer: a card owns the keyboard, so a
  // printable never starts a chord behind it.
  if (handle_action_card_key(k))
    return;

  // A non-modal card is a focus level with its own minimal key layer: its
  // keys win while it is the front; everything else falls through to the
  // editor/mode below, so typing and j/k keep working. A half-typed chord
  // keeps the pending layer: C-g must not abandon it behind the card.
  if (!popups_.empty() && !popups_.front().modal &&
      pending_keymap() == nullptr && feed_layer(k, message_card_keymap_))
    return;

  // 1. a pending sequence only continues in the keymap it started in
  // (the B2 owner memory): the first key picked the owner, so later keys
  // feed ONLY that layer — lower layers never see the continuation.
  if (keymap::Keymap *km = pending_keymap()) {
    const auto r = km->feed(k);
    const command::Command *pc = commands_.get(r.command);
    if (r.prefix_fired)
      execute(r.prefix_fired);
    if (r.status == keymap::Keymap::Status::matched) {
      // the key died with the sequence; its text dies too (set BEFORE
      // execute: the command may switch states and change the policy)
      arm_swallow(k);
      pending_seq_.clear();
      execute(r.command);
      return;
    }
    if (r.status == keymap::Keymap::Status::pending) {
      pending_since_ = sdl::ticks_ms(); // timeout restarts per key
      pending_seq_.push_back(k);
      return;
    }
    // not_found: the stray key dies with the sequence — and so does the
    // text it would have produced (covers the prefix_fired retry too:
    // its status is the retried key's outcome)
    arm_swallow(k);
    return;
  }

  // 1a. A redirect state (the M-x echo line, a prompt, a popup) owns the
  // keyboard AHEAD of the panel layer. A focused file list must never eat a
  // dialog key first, and an unmatched dialog key dies here rather than
  // falling through to a panel/base binding: text_input is the only text
  // source for a redirect state. (keyboard_panel() also hides the panel while
  // a redirect state is active, but the ordering is stated here so a future
  // panel layer cannot silently regress the dialog.)
  if (auto *st = states_.active();
      st != nullptr &&
      st->text_input_policy == keymap::state::Text_input_policy::redirect) {
    if (feed_layer(k, st->keymap, {}, st->name))
      return;
    return;
  }

  // 1b. a focused non-editor panel owns the keyboard: its own key layer,
  // then base. The active state and every mode layer are skipped — a file
  // list or placeholder must not fall through to Vim bindings, and an
  // unmatched key dies (no text insertion).
  if (ui::Panel *owner = keyboard_panel()) {
    if (keymap::Keymap *layer = owner->key_layer()) {
      if (feed_layer(k, *layer, {}, {}, owner->id()))
        return;
    }
    // The widget's raw-input hook (the terminal's key encoder) runs after
    // its layer and before every fallback: only explicitly bound rows are
    // host commands; everything else belongs to the program.
    if (owner->wants_text_input() && !preedit_.empty())
      return; // an input method owns the keyboard: no raw key escapes
    switch (owner->on_key(k)) {
    case ui::Key_result::consumed:
      // The key's paired text event (if any) dies with it.
      arm_swallow(k);
      return;
    case ui::Key_result::consumed_with_text:
      // The widget waits for the character the platform produced.
      swallow_next_text_ = false;
      return;
    case ui::Key_result::not_consumed:
      break;
    }
    // Base binds the wheel to the body's scroll commands; a focused panel
    // must never scroll the editor behind it, so an unbound wheel notch dies
    // here instead of falling through to base.
    if (k.code == key::kMouseWheelUp || k.code == key::kMouseWheelDown) {
      swallow_next_text_ = false;
      return;
    }
    // The same guard for base EDIT chords: with the file tree focused, a
    // ctrl-d/ctrl-k/ctrl-w fallback would delete text in an editor the user
    // is not looking at. Non-edit base rows (focus cycling, save/quit
    // chords, toggles) still land.
    const std::span<const key::Key> single{&k, 1};
    if (const auto matched = base_keymap_.lookup(single); matched.has_value()) {
      const command::Command *cmd = commands_.get(*matched);
      if (cmd != nullptr && cmd->category == "edit") {
        swallow_next_text_ = false;
        return;
      }
    }
    if (feed_layer(k, base_keymap_))
      return;
    // Nothing handled the key: it dies with the panel focus. No trigger
    // load and no on_key_unhandled hook — the base chain never ran.
    arm_swallow(k);
    return;
  }

  // 2. the active state sees the key first
  if (auto *st = states_.active()) {
    if (feed_layer(k, st->keymap, {}, st->name))
      return;
    // not found in the state: a redirect state OWNS the keyboard — its
    // key path only ever SWALLOWS (text_input is the single text source)
    if (st->text_input_policy == keymap::state::Text_input_policy::redirect)
      return;
    // swallow/insert states fall through to the mode layers and base on
    // purpose: the Emacs chords stay available inside normal/insert
  }

  // 3. the focused document's mode layers (minors first, ruling 5): the
  // first layer that recognizes the key owns any pending it starts —
  // recorded by name so a re-registration invalidates the pointer.
  if (script_ != nullptr) {
    if (auto *modes = script_->mode_manager(); modes != nullptr) {
      for (const auto &[mode, layer] : modes->mutable_mode_keymaps(tab().doc)) {
        if (feed_layer(k, *layer, mode))
          return;
        // not_found: the next layer (or base) sees the key
      }
    }
  }

  // 4. base — a pending it starts makes base the owner (the pointer
  // alone suffices: the base keymap outlives every dispatch).
  if (feed_layer(k, base_keymap_))
    return;

  // 5. every layer missed: the `keys` trigger evaluation point (ruling
  // 16) — first-key only (a pending continuation returned above) and the
  // replay cannot re-enter (evaluate_triggers=false there). A hit loads
  // the plugin now and the same key re-dispatches once, so its fresh
  // binding answers immediately.
  if (evaluate_triggers && script_ != nullptr && script_->loader() != nullptr) {
    if (script_->loader()->note_keys_trigger(k)) {
      script_->loader()->drain();
      // The load can leave a stale owner; the replay starts clean — and
      // the replayed dispatch cannot re-enter the trigger branch.
      pending_owner_ = nullptr;
      pending_owner_mode_.clear();
      pending_owner_state_.clear();
      pending_owner_panel_.clear();
      dispatch_key(k, /*evaluate_triggers=*/false);
      return;
    }
  }

  // 6. nothing handled the key: character production arrives as a
  // text_input event (which applies the policy), so a text-producing key
  // under an insert policy IS handled. Everything else — an unbound <f5>,
  // a printable under a swallow state — is unhandled; the hook fires (it
  // never stops the chain; nothing follows it anyway).
  if (!text_producing(k) || !text_would_insert())
    static_cast<void>(emit_script_hook(*this, "on_key_unhandled"));
}

} // namespace otter::app
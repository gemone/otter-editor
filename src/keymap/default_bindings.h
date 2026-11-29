// The built-in default bindings: plain data the App loads at startup.
// Base is Emacs-first (the user's ruling): C-x is a PREFIX (C-x C-s save,
// C-x C-f open, C-x C-w write, C-x C-c quit), clipboard is the Emacs
// triple M-w / C-w / C-y, undo is C-/. Vim lives in the normal state
// (plus its visual companion); mx is the echo line. Unbound printable
// characters type into the document. Every entry is overridable at
// runtime — the defaults are not special.

#pragma once

#include <string_view>

namespace otter::keymap {

struct Default_binding {
  std::string_view layer;   // "base" or a state name
  std::string_view seq;     // "ctrl-f", "ctrl-x ctrl-s", "g g", ...
  std::string_view command; // command name, or "switch_to:<state>"
};

inline constexpr Default_binding k_default_bindings[] = {
    // ---- base: plain keys ------------------------------------------------
    {"base", "<bspc>", "delete_char_back"},
    {"base", "<del>", "delete_char_fwd"},
    {"base", "<ret>", "insert_newline"},
    {"base", "<tab>", "insert_tab"},
    {"base", "<left>", "move_char_left"},
    {"base", "<right>", "move_char_right"},
    {"base", "<up>", "move_line_up"},
    {"base", "<down>", "move_line_down"},
    {"base", "<home>", "move_line_start"},
    {"base", "<end>", "move_line_end"},
    {"base", "shift-<left>", "extend_char_left"},
    {"base", "shift-<right>", "extend_char_right"},
    {"base", "shift-<up>", "extend_line_up"},
    {"base", "shift-<down>", "extend_line_down"},
    {"base", "shift-<home>", "extend_line_start"},
    {"base", "shift-<end>", "extend_line_end"},

    // ---- base: multiple selections ---------------------------------------
    // Ctrl+D is Emacs' delete-char here (and Vim's half-page scroll in the
    // plugin), so the VS Code chord moves to Ctrl+Shift+D.
    {"base", "ctrl-shift-d", "select_word_next"},
    // Down grows the set, Up retracts the last addition (stack-like). The
    // mirror command remains available as add_cursor_above.
    {"base", "ctrl-alt-<up>", "remove_last_cursor"},
    {"base", "ctrl-alt-<down>", "add_cursor_below"},

    // ---- base: language server -------------------------------------------
    // Completion is bound per modal state instead (insert: ctrl-y in the
    // modal_vim plugin); ctrl-<space> is the IME toggle on many desktops.
    {"base", "<f12>", "lsp_goto_definition"},
    {"base", "ctrl-shift-h", "lsp_hover"},
    {"base", "alt-<left>", "lsp_nav_back"},

    // ---- base: pointer gestures (ordinary keymap entries, rebindable) ----
    {"base", "<mouse-left>", "mouse_click"},
    {"base", "shift-<mouse-left>", "mouse_extend_selection"},
    {"base", "ctrl-<mouse-left>", "mouse_add_cursor"},
    {"base", "alt-<mouse-left>", "mouse_add_cursor"},
    // Alt+Shift begins a block (rect) selection drag: the press only arms
    // it, every motion tick re-materializes the rect as per-line selections.
    {"base", "alt-shift-<mouse-left>", "mouse_block_select"},
    {"base", "<mouse-double>", "mouse_select_word"},
    {"base", "<mouse-triple>", "mouse_select_line"},
    {"base", "<mouse-drag>", "mouse_extend_selection"},
    // Overlay scrollbar gestures: the App dispatches these instead of the
    // pointer keys when a press/drag lands on a bar (rebindable like any
    // gesture; the horizontal keyboard scrolling is intentionally unbound).
    {"base", "<mouse-release>", "scrollbar_release"},
    {"base", "<scrollbar-vertical>", "scrollbar_press_vertical"},
    {"base", "<scrollbar-horizontal>", "scrollbar_press_horizontal"},
    {"base", "<scrollbar-drag>", "scrollbar_drag"},
    {"base", "<wheel-up>", "scroll_line_up"},
    {"base", "<wheel-down>", "scroll_line_down"},

    // ---- base: Emacs chords -----------------------------------------------
    {"base", "ctrl-f", "move_char_right"},
    // Ctrl-b stays the Emacs backward-char chord: taking it away would
    // silently change existing behaviour. The sidebar toggle lives on
    // Ctrl-Shift-B (the design's own example binding).
    {"base", "ctrl-b", "move_char_left"},
    {"base", "ctrl-shift-b", "toggle_files_panel"},
    // Ctrl-O stays Emacs' open-line slot; the output toggle takes the shift
    // chord (files keeps Ctrl-Shift-B).
    {"base", "ctrl-shift-o", "toggle_output_panel"},
    {"base", "ctrl-n", "move_line_down"},
    {"base", "ctrl-p", "move_line_up"},
    // Ctrl-P stays Emacs move_line_up (same reasoning as Ctrl-B below): the
    // fuzzy file finder takes Ctrl-Shift-P instead of rewriting a chord the
    // Emacs-first base already owns.
    {"base", "ctrl-shift-p", "fuzzy_find"},
    {"base", "ctrl-a", "move_line_start"},
    {"base", "ctrl-e", "move_line_end"},
    {"base", "alt-f", "move_word_forward"},
    {"base", "alt-b", "move_word_backward"},
    {"base", "ctrl-d", "delete_char_fwd"},
    {"base", "ctrl-k", "delete_to_line_end"},
    {"base", "alt-w", "copy_selection"},
    {"base", "ctrl-w", "cut_selection"},
    {"base", "ctrl-y", "paste"},
    {"base", "ctrl-/", "undo"},
    {"base", "ctrl-shift-/", "redo"},
    {"base", "ctrl-g", "cancel"},

    // ---- base: the C-x prefix (which-key hints after 300ms) -------------
    {"base", "ctrl-x ctrl-s", "save_file"},
    {"base", "ctrl-x ctrl-f", "open_file"},
    {"base", "ctrl-x ctrl-d", "open_directory"},
    {"base", "ctrl-x ctrl-p", "workspace_switch"},
    {"base", "ctrl-x ctrl-w", "save_file_as"},
    {"base", "ctrl-x ctrl-c", "quit"},

    {"base", "<esc>", "cancel"},
    {"base", "alt-x", "open_mx"},

    // ---- base: tabs (stage 14 F2) ------------------------------------------
    // ctrl-w is TAKEN (cut_selection, both here and in the plugin layers),
    // so the close takes Emacs' C-x k (kill-buffer), joining the existing
    // C-x family. ctrl-1..8 pick the exact slot, ctrl-9 the last tab.
    {"base", "ctrl-<tab>", "tab_next"},
    {"base", "ctrl-shift-<tab>", "tab_prev"},
    {"base", "ctrl-1", "tab_switch:0"},
    {"base", "ctrl-2", "tab_switch:1"},
    {"base", "ctrl-3", "tab_switch:2"},
    {"base", "ctrl-4", "tab_switch:3"},
    {"base", "ctrl-5", "tab_switch:4"},
    {"base", "ctrl-6", "tab_switch:5"},
    {"base", "ctrl-7", "tab_switch:6"},
    {"base", "ctrl-8", "tab_switch:7"},
    {"base", "ctrl-9", "tab_last"},
    {"base", "ctrl-t", "tab_new"},
    {"base", "ctrl-shift-t", "tab_reopen"},
    {"base", "ctrl-x k", "tab_close"},

    // ---- base: panel focus -------------------------------------------------
    // F6 cycles focus through the visible panels; Shift+F6 walks back. With
    // only the editor visible both are no-ops (hidden panels are skipped).
    {"base", "<f6>", "focus_next_panel"},
    {"base", "shift-<f6>", "focus_prev_panel"},

    // ---- mx: the echo line speaks the SAME vocabulary as base ------------
    // C-n/C-p pick candidates, C-f/b/a/e ride the query caret, C-d and
    // C-k edit it — the Emacs chords an echo line must answer to, with
    // the arrows as their plain-key aliases.
    {"mx", "<up>", "mx_prev"},
    {"mx", "<down>", "mx_next"},
    {"mx", "<wheel-up>", "mx_prev"},
    {"mx", "<wheel-down>", "mx_next"},
    {"mx", "ctrl-n", "mx_next"},
    {"mx", "ctrl-p", "mx_prev"},
    {"mx", "<ret>", "mx_confirm"},
    {"mx", "<esc>", "mx_cancel"},
    {"mx", "ctrl-g", "mx_cancel"},
    {"mx", "<bspc>", "mx_backspace"},
    {"mx", "<del>", "mx_delete"},
    {"mx", "ctrl-d", "mx_delete"},
    {"mx", "ctrl-k", "mx_kill_to_end"},
    {"mx", "<left>", "mx_left"},
    {"mx", "<right>", "mx_right"},
    {"mx", "ctrl-f", "mx_right"},
    {"mx", "ctrl-b", "mx_left"},
    {"mx", "<home>", "mx_home"},
    {"mx", "<end>", "mx_end"},
    {"mx", "ctrl-a", "mx_home"},
    {"mx", "ctrl-e", "mx_end"},

    // ---- prompt: the same echo-line editing vocabulary --------------------
    // A prompt is a one-line UTF-8 editor; text_input is the single text
    // source, so these keys only move/erase. Esc and C-g cancel through the
    // dispatcher's redirect early-exit (they never reach this layer).
    {"prompt", "<ret>", "prompt_submit"},
    {"prompt", "<esc>", "prompt_cancel"},
    {"prompt", "ctrl-g", "prompt_cancel"},
    {"prompt", "<bspc>", "prompt_backspace"},
    {"prompt", "<del>", "prompt_delete"},
    {"prompt", "ctrl-d", "prompt_delete"},
    {"prompt", "ctrl-k", "prompt_kill_to_end"},
    {"prompt", "<left>", "prompt_left"},
    {"prompt", "<right>", "prompt_right"},
    {"prompt", "ctrl-f", "prompt_right"},
    {"prompt", "ctrl-b", "prompt_left"},
    {"prompt", "<home>", "prompt_home"},
    {"prompt", "<end>", "prompt_end"},
    {"prompt", "ctrl-a", "prompt_home"},
    {"prompt", "ctrl-e", "prompt_end"},
    {"prompt", "<up>", "prompt_history_prev"},
    {"prompt", "<down>", "prompt_history_next"},
    {"prompt", "ctrl-p", "prompt_history_prev"},
    {"prompt", "ctrl-n", "prompt_history_next"},

    // ---- popup: y/Y accept, n/N decline, Enter takes the default -----------
    // [y/N] (the delete confirmation) needs an explicit y; Enter declines.
    // Esc/C-g also exit through the dispatcher's redirect early-exit; these
    // rows only exist for a rebindable record. An action card adds fixed
    // slots: 1..9 run its actions (out-of-range digits are no-ops); up/down
    // (and C-n/C-p) move the highlighted row, wrapping.
    {"popup", "y", "popup_yes"},
    {"popup", "Y", "popup_yes"},
    {"popup", "n", "popup_no"},
    {"popup", "N", "popup_no"},
    {"popup", "<ret>", "popup_accept"},
    {"popup", "<esc>", "popup_no"},
    {"popup", "ctrl-g", "popup_no"},
    {"popup", "<up>", "popup_action_prev"},
    {"popup", "<down>", "popup_action_next"},
    {"popup", "ctrl-p", "popup_action_prev"},
    {"popup", "ctrl-n", "popup_action_next"},
    {"popup", "1", "popup_action_1"},
    {"popup", "2", "popup_action_2"},
    {"popup", "3", "popup_action_3"},
    {"popup", "4", "popup_action_4"},
    {"popup", "5", "popup_action_5"},
    {"popup", "6", "popup_action_6"},
    {"popup", "7", "popup_action_7"},
    {"popup", "8", "popup_action_8"},
    {"popup", "9", "popup_action_9"},

    // ---- fuzzy: the echo-line vocabulary plus the result navigation --------
    // Esc/C-g also exit through the dispatcher's redirect early-exit; these
    // rows only exist for a rebindable record. Up/Down (and C-n/C-p) move
    // the selected result; Enter opens it.
    {"fuzzy", "<up>", "fuzzy_prev"},
    {"fuzzy", "<down>", "fuzzy_next"},
    {"fuzzy", "<wheel-up>", "fuzzy_prev"},
    {"fuzzy", "<wheel-down>", "fuzzy_next"},
    {"fuzzy", "ctrl-n", "fuzzy_next"},
    {"fuzzy", "ctrl-p", "fuzzy_prev"},
    {"fuzzy", "<ret>", "fuzzy_accept"},
    {"fuzzy", "<esc>", "fuzzy_cancel"},
    {"fuzzy", "ctrl-g", "fuzzy_cancel"},
    {"fuzzy", "<bspc>", "fuzzy_backspace"},
    {"fuzzy", "<del>", "fuzzy_delete"},
    {"fuzzy", "ctrl-d", "fuzzy_delete"},
    {"fuzzy", "ctrl-k", "fuzzy_kill_to_end"},
    {"fuzzy", "<left>", "fuzzy_left"},
    {"fuzzy", "<right>", "fuzzy_right"},
    {"fuzzy", "ctrl-f", "fuzzy_right"},
    {"fuzzy", "ctrl-b", "fuzzy_left"},
    {"fuzzy", "<home>", "fuzzy_home"},
    {"fuzzy", "<end>", "fuzzy_end"},
    {"fuzzy", "ctrl-a", "fuzzy_home"},
    {"fuzzy", "ctrl-e", "fuzzy_end"},

    // ---- references: the grr list (Up/Down move, Enter jumps, Esc out) ----
    {"references", "<up>", "references_prev"},
    {"references", "<down>", "references_next"},
    {"references", "<wheel-up>", "references_prev"},
    {"references", "<wheel-down>", "references_next"},
    {"references", "ctrl-n", "references_next"},
    {"references", "ctrl-p", "references_prev"},
    {"references", "<ret>", "references_accept"},
    {"references", "<esc>", "references_cancel"},
    {"references", "ctrl-g", "references_cancel"},
    {"references", "<mouse-left>", "references_click"},
    {"references", "<mouse-double>", "references_accept"},

    // ---- rename: the confirm file list (Enter applies, Esc cancels) -------
    {"rename", "<up>", "rename_prev"},
    {"rename", "<down>", "rename_next"},
    {"rename", "<wheel-up>", "rename_prev"},
    {"rename", "<wheel-down>", "rename_next"},
    {"rename", "ctrl-n", "rename_next"},
    {"rename", "ctrl-p", "rename_prev"},
    {"rename", "<ret>", "rename_apply"},
    {"rename", "y", "rename_apply"},
    {"rename", "<esc>", "rename_cancel"},
    {"rename", "ctrl-g", "rename_cancel"},
    {"rename", "n", "rename_cancel"},
    {"rename", "<mouse-left>", "rename_click"},
    {"rename", "<mouse-double>", "rename_apply"},

    // ---- browser: the file manager (C-x C-f / C-x C-d) --------------------
    // The same echo-line vocabulary; Up/Down move the listing selection,
    // Enter descends/opens, Backspace erases the filter then climbs out.
    {"browser", "<up>", "browser_prev"},
    {"browser", "<down>", "browser_next"},
    {"browser", "<wheel-up>", "browser_prev"},
    {"browser", "<wheel-down>", "browser_next"},
    {"browser", "ctrl-n", "browser_next"},
    {"browser", "ctrl-p", "browser_prev"},
    {"browser", "<ret>", "browser_accept"},
    {"browser", "ctrl-<ret>", "browser_choose"},
    {"browser", "<esc>", "browser_cancel"},
    {"browser", "ctrl-g", "browser_cancel"},
    {"browser", "<bspc>", "browser_backspace"},
    {"browser", "<del>", "browser_delete"},
    {"browser", "ctrl-d", "browser_delete"},
    {"browser", "ctrl-k", "browser_kill_to_end"},
    {"browser", "<left>", "browser_left"},
    {"browser", "<right>", "browser_right"},
    {"browser", "ctrl-f", "browser_right"},
    {"browser", "ctrl-b", "browser_left"},
    {"browser", "<home>", "browser_home"},
    {"browser", "<end>", "browser_end"},
    {"browser", "ctrl-a", "browser_home"},
    {"browser", "ctrl-e", "browser_end"},
    // C-u (or Alt-Up) is the explicit parent-directory hop, mirroring how
    // Backspace behaves on an empty filter.
    {"browser", "alt-<up>", "browser_up"},
};

} // namespace otter::keymap

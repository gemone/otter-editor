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
    {"base", "<mouse-double>", "mouse_select_word"},
    {"base", "<mouse-triple>", "mouse_select_line"},
    {"base", "<mouse-drag>", "mouse_extend_selection"},
    {"base", "<wheel-up>", "scroll_line_up"},
    {"base", "<wheel-down>", "scroll_line_down"},

    // ---- base: Emacs chords -----------------------------------------------
    {"base", "ctrl-f", "move_char_right"},
    {"base", "ctrl-b", "move_char_left"},
    {"base", "ctrl-n", "move_line_down"},
    {"base", "ctrl-p", "move_line_up"},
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
    {"base", "ctrl-x ctrl-w", "save_file_as"},
    {"base", "ctrl-x ctrl-c", "quit"},

    {"base", "<esc>", "cancel"},
    {"base", "alt-x", "open_mx"},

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
};

} // namespace otter::keymap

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

    // ---- normal: the Vim state (inactive until switched to) -------------
    {"normal", "h", "move_char_left"},
    {"normal", "j", "move_line_down"},
    {"normal", "k", "move_line_up"},
    {"normal", "l", "move_char_right"},
    {"normal", "w", "move_word_forward"},
    {"normal", "b", "move_word_backward"},
    {"normal", "0", "move_line_start"},
    {"normal", "$", "move_line_end"},
    {"normal", "g g", "move_doc_start"},
    {"normal", "G", "move_doc_end"},
    {"normal", "i", "exit_state"},
    {"normal", "a", "append_and_exit"},
    {"normal", "A", "append_line_end_and_exit"},
    {"normal", "I", "insert_line_start_and_exit"},
    {"normal", "o", "open_line_below"},
    {"normal", "O", "open_line_above"},
    {"normal", "v", "switch_to:visual"},
    {"normal", "x", "delete_char_fwd"},
    {"normal", "d d", "delete_line"},
    {"normal", "d w", "delete_word_forward"},
    {"normal", "D", "delete_to_line_end"},
    {"normal", "c c", "change_line"},
    {"normal", "c w", "change_word"},
    {"normal", "C", "change_to_line_end"},
    {"normal", "y y", "yank_line"},
    {"normal", "Y", "yank_line"},
    {"normal", "p", "paste_after"},
    {"normal", "u", "undo"},
    {"normal", "ctrl-r", "redo"},
    {"normal", ":", "open_mx"},
    // never falls through to base's esc (a modal mode must not quit the
    // editor by accident); it just drops any leftover selection
    {"normal", "<esc>", "clear_selection"},

    // ---- visual: motions extend the selection ---------------------------
    {"visual", "<esc>", "exit_state"},
    {"visual", "h", "extend_char_left"},
    {"visual", "j", "extend_line_down"},
    {"visual", "k", "extend_line_up"},
    {"visual", "l", "extend_char_right"},
    {"visual", "w", "extend_word_forward"},
    {"visual", "b", "extend_word_backward"},
    {"visual", "y", "yank_selection"},
    {"visual", "x", "delete_selection"},
    {"visual", "d", "delete_selection"},
    {"visual", "c", "change_selection"},

    // ---- mx: the echo line speaks the SAME vocabulary as base ------------
    // C-n/C-p pick candidates, C-f/b/a/e ride the query caret, C-d and
    // C-k edit it — the Emacs chords an echo line must answer to, with
    // the arrows as their plain-key aliases.
    {"mx", "<up>", "mx_prev"},
    {"mx", "<down>", "mx_next"},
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

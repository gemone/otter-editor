// The built-in default bindings: plain data the App loads at startup.
// Base is always active and covers everything the editor could do before
// the keymap existed (clipboard, file flows, Esc-quit) plus the Emacs
// motions from the design; normal/visual/mx are optional overlays nobody
// activates by default. Every entry is overridable at runtime — the
// defaults are not special.

#pragma once

#include <string_view>

namespace otter::keymap {

struct Default_binding {
  std::string_view layer;   // "base" or a state name
  std::string_view seq;     // "ctrl-s", "ctrl-x ctrl-s", "g g", ...
  std::string_view command; // command name, or "switch_to:<state>"
};

inline constexpr Default_binding k_default_bindings[] = {
    // ---- base: editing ------------------------------------------------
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

    // ---- base: Emacs-style chords --------------------------------------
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

    // ---- base: clipboard, files, history --------------------------------
    {"base", "ctrl-c", "copy_selection"},
    {"base", "ctrl-x", "cut_selection"},
    {"base", "ctrl-v", "paste"},
    {"base", "ctrl-s", "save_file"},
    {"base", "ctrl-shift-s", "save_file_as"},
    {"base", "ctrl-o", "open_file"},
    {"base", "ctrl-z", "undo"},
    {"base", "ctrl-shift-z", "redo"},
    {"base", "ctrl-y", "redo"},
    {"base", "<esc>", "cancel"},
    {"base", "ctrl-q", "quit"},
    {"base", "ctrl-shift-q", "quit_forget"},
    {"base", "alt-x", "open_mx"},

    // ---- normal: modal motions (inactive until switched to) -------------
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
    {"normal", "v", "switch_to:visual"},
    {"normal", "x", "delete_char_fwd"},
    {"normal", "d d", "delete_line"},
    {"normal", "d w", "delete_word_forward"},
    {"normal", "y y", "yank_line"},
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
    {"visual", "d", "delete_selection"},
    {"visual", "c", "change_selection"},

    // ---- mx: the echo-line keymap ----------------------------------------
    {"mx", "<up>", "mx_prev"},
    {"mx", "<down>", "mx_next"},
    {"mx", "<ret>", "mx_confirm"},
    {"mx", "<esc>", "mx_cancel"},
    {"mx", "<bspc>", "mx_backspace"},
    {"mx", "<del>", "mx_delete"},
    {"mx", "<left>", "mx_left"},
    {"mx", "<right>", "mx_right"},
    {"mx", "<home>", "mx_home"},
    {"mx", "<end>", "mx_end"},
};

} // namespace otter::keymap

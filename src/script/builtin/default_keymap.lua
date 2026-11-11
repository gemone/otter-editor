-- The built-in fallback keymap (ruling 1: a broken init.lua rolls back
-- and lands on the built-in defaults): the Lua twin of the C++ base
-- layer in src/keymap/default_bindings.h -- every entry, same sequence,
-- same command name. The loader loads this file right after a failed
-- init.lua (under the OTTER_NO_PLUGIN escape, like every built-in asset),
-- so the shipped base layer answers even if the rollback ever misses a
-- registry.

-- Plain keys.
otter.keymap.bind("<bspc>", "delete_char_back")
otter.keymap.bind("<del>", "delete_char_fwd")
otter.keymap.bind("<ret>", "insert_newline")
otter.keymap.bind("<tab>", "insert_tab")
otter.keymap.bind("<left>", "move_char_left")
otter.keymap.bind("<right>", "move_char_right")
otter.keymap.bind("<up>", "move_line_up")
otter.keymap.bind("<down>", "move_line_down")
otter.keymap.bind("<home>", "move_line_start")
otter.keymap.bind("<end>", "move_line_end")
otter.keymap.bind("shift-<left>", "extend_char_left")
otter.keymap.bind("shift-<right>", "extend_char_right")
otter.keymap.bind("shift-<up>", "extend_line_up")
otter.keymap.bind("shift-<down>", "extend_line_down")
otter.keymap.bind("shift-<home>", "extend_line_start")
otter.keymap.bind("shift-<end>", "extend_line_end")

-- Multiple selections: Ctrl+D stays Emacs' delete-char here (and Vim's
-- half-page scroll in the plugin), so the VS Code chord moved to
-- Ctrl+Shift+D.
otter.keymap.bind("ctrl-shift-d", "select_word_next")
otter.keymap.bind("ctrl-alt-<up>", "remove_last_cursor")
otter.keymap.bind("ctrl-alt-<down>", "add_cursor_below")

-- Language server.
otter.keymap.bind("<f12>", "lsp_goto_definition")
otter.keymap.bind("ctrl-shift-h", "lsp_hover")
otter.keymap.bind("alt-<left>", "lsp_nav_back")

-- Pointer gestures.
otter.keymap.bind("<mouse-left>", "mouse_click")
otter.keymap.bind("shift-<mouse-left>", "mouse_extend_selection")
otter.keymap.bind("ctrl-<mouse-left>", "mouse_add_cursor")
otter.keymap.bind("alt-<mouse-left>", "mouse_add_cursor")
otter.keymap.bind("<mouse-double>", "mouse_select_word")
otter.keymap.bind("<mouse-triple>", "mouse_select_line")
otter.keymap.bind("<mouse-drag>", "mouse_extend_selection")
otter.keymap.bind("<wheel-up>", "scroll_line_up")
otter.keymap.bind("<wheel-down>", "scroll_line_down")

-- Emacs chords.
otter.keymap.bind("ctrl-f", "move_char_right")
-- Ctrl-b keeps its Emacs backward-char meaning; the sidebar toggle takes
-- Ctrl-Shift-B (the design's example binding).
otter.keymap.bind("ctrl-b", "move_char_left")
otter.keymap.bind("ctrl-shift-b", "toggle_files_panel")
-- Ctrl-O stays Emacs' open-line slot; the output toggle takes the shift
-- chord (files keeps Ctrl-Shift-B).
otter.keymap.bind("ctrl-shift-o", "toggle_output_panel")
otter.keymap.bind("ctrl-n", "move_line_down")
otter.keymap.bind("ctrl-p", "move_line_up")
-- Ctrl-P stays Emacs move_line_up (like Ctrl-B); the fuzzy file finder
-- takes Ctrl-Shift-P.
otter.keymap.bind("ctrl-shift-p", "fuzzy_find")
otter.keymap.bind("ctrl-a", "move_line_start")
otter.keymap.bind("ctrl-e", "move_line_end")
otter.keymap.bind("alt-f", "move_word_forward")
otter.keymap.bind("alt-b", "move_word_backward")
otter.keymap.bind("ctrl-d", "delete_char_fwd")
otter.keymap.bind("ctrl-k", "delete_to_line_end")
otter.keymap.bind("alt-w", "copy_selection")
otter.keymap.bind("ctrl-w", "cut_selection")
otter.keymap.bind("ctrl-y", "paste")
otter.keymap.bind("ctrl-/", "undo")
otter.keymap.bind("ctrl-shift-/", "redo")
otter.keymap.bind("ctrl-g", "cancel")

-- The C-x prefix.
otter.keymap.bind("ctrl-x ctrl-s", "save_file")
otter.keymap.bind("ctrl-x ctrl-f", "open_file")
otter.keymap.bind("ctrl-x ctrl-d", "open_directory")
otter.keymap.bind("ctrl-x ctrl-p", "workspace_switch")
otter.keymap.bind("ctrl-x ctrl-w", "save_file_as")
otter.keymap.bind("ctrl-x ctrl-c", "quit")

otter.keymap.bind("<esc>", "cancel")
otter.keymap.bind("alt-x", "open_mx")

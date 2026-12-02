-- The built-in fallback keymap (ruling 1: a broken init.lua rolls back
-- and lands on the built-in defaults): the Lua twin of the C++ base
-- layer in src/keymap/default_bindings.h -- every base row, same sequence,
-- same command name. The non-base layers (mx/prompt/popup/fuzzy/browser
-- and the panel vocabularies) live in default_keys.lua instead. The loader
-- loads this file right after a failed init.lua (under the OTTER_NO_PLUGIN
-- escape, like every built-in asset), so the shipped base layer answers
-- even if the rollback ever misses a registry.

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
otter.keymap.bind("ctrl-shift-i", "lsp_format")
otter.keymap.bind("ctrl-.", "lsp_code_action")

-- Pointer gestures.
otter.keymap.bind("<mouse-left>", "mouse_click")
otter.keymap.bind("shift-<mouse-left>", "mouse_extend_selection")
otter.keymap.bind("ctrl-<mouse-left>", "mouse_add_cursor")
otter.keymap.bind("alt-<mouse-left>", "mouse_add_cursor")
-- Alt+Shift begins a block (rect) selection drag; the press only arms it,
-- motion re-materializes the rect as per-line selections.
otter.keymap.bind("alt-shift-<mouse-left>", "mouse_block_select")
otter.keymap.bind("<mouse-double>", "mouse_select_word")
otter.keymap.bind("<mouse-triple>", "mouse_select_line")
otter.keymap.bind("<mouse-drag>", "mouse_extend_selection")
-- Overlay scrollbar gestures: the App dispatches these instead of the
-- pointer keys when a press/drag lands on a bar (rebindable like any
-- gesture; the horizontal keyboard scrolling is intentionally unbound).
otter.keymap.bind("<mouse-release>", "scrollbar_release")
otter.keymap.bind("<scrollbar-vertical>", "scrollbar_press_vertical")
otter.keymap.bind("<scrollbar-horizontal>", "scrollbar_press_horizontal")
otter.keymap.bind("<scrollbar-drag>", "scrollbar_drag")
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
-- Ctrl-` is the terminal toggle (the VS Code chord; it collides with no
-- Emacs binding the base owns). Ctrl-\ is the alternate spelling for
-- layouts that do not deliver the grave keycode.
otter.keymap.bind("ctrl-`", "toggle_terminal_panel")
otter.keymap.bind("ctrl-\\", "toggle_terminal_panel")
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

-- Tabs: ctrl-w is TAKEN (cut_selection, both here and in the plugin
-- layers), so the close takes Emacs' C-x k (kill-buffer), joining the
-- existing C-x family. ctrl-1..8 pick the exact slot, ctrl-9 the last tab.
otter.keymap.bind("ctrl-<tab>", "tab_next")
otter.keymap.bind("ctrl-shift-<tab>", "tab_prev")
otter.keymap.bind("ctrl-1", "tab_switch:0")
otter.keymap.bind("ctrl-2", "tab_switch:1")
otter.keymap.bind("ctrl-3", "tab_switch:2")
otter.keymap.bind("ctrl-4", "tab_switch:3")
otter.keymap.bind("ctrl-5", "tab_switch:4")
otter.keymap.bind("ctrl-6", "tab_switch:5")
otter.keymap.bind("ctrl-7", "tab_switch:6")
otter.keymap.bind("ctrl-8", "tab_switch:7")
otter.keymap.bind("ctrl-9", "tab_last")
otter.keymap.bind("ctrl-t", "tab_new")
otter.keymap.bind("ctrl-shift-t", "tab_reopen")
otter.keymap.bind("ctrl-x k", "tab_close")

-- F6 cycles focus through the visible panels; Shift+F6 walks back. With
-- only the editor visible both are no-ops (hidden panels are skipped).
otter.keymap.bind("<f6>", "focus_next_panel")
otter.keymap.bind("shift-<f6>", "focus_prev_panel")

-- The built-in NON-BASE key layers: panel vocabularies (file tree, output)
-- and the redirect/surface states (M-x, prompt, popup, fuzzy, browser).
-- The C++ side registers the surfaces; this file is the single source of
-- their default keys, so every row is user-configurable: bind after this
-- file to override, otter.panel.unbind / otter.state.unbind to remove.
-- OTTER_NO_PLUGIN skips this file entirely; the barebones fallback then
-- re-arms the same rows from src/keymap/default_bindings.h (tests).

-- -- file tree (the list vocabulary) ---------------------------------------
-- Map form (state tables spell it the same way); an array-shaped table
-- would hit the binding-table walker's integer keys and be refused.
otter.panel.bind("files", {
  j = "list_next",
  ["<down>"] = "list_next",
  k = "list_prev",
  ["<up>"] = "list_prev",
  h = "list_collapse",
  ["<left>"] = "list_collapse",
  l = "list_expand",
  ["<right>"] = "list_expand",
  ["<ret>"] = "list_activate",
  ["<esc>"] = "focus_editor",
  ["<wheel-up>"] = "list_scroll_up",
  ["<wheel-down>"] = "list_scroll_down",
  -- file operations on the selected row
  a = "file_new",
  A = "file_new_dir",
  d = "file_delete",
  ["<f2>"] = "file_rename",
  c = "file_copy",
  m = "file_move",
  -- the context menu: right-press runs the row-scoped action card
  ["<mouse-right>"] = "filetree_menu",
})

-- -- dashboard (the startup screen) ----------------------------------------
otter.panel.bind("dashboard", {
  j = "dashboard_next",
  ["<down>"] = "dashboard_next",
  k = "dashboard_prev",
  ["<up>"] = "dashboard_prev",
  ["<ret>"] = "dashboard_activate",
  ["<wheel-up>"] = "dashboard_prev",
  ["<wheel-down>"] = "dashboard_next",
})

-- -- output (the log view) -------------------------------------------------
otter.panel.bind("output", {
  j = "output_scroll_down",
  ["<down>"] = "output_scroll_down",
  ["<wheel-down>"] = "output_scroll_down",
  k = "output_scroll_up",
  ["<up>"] = "output_scroll_up",
  ["<wheel-up>"] = "output_scroll_up",
  g = { g = "output_scroll_top" },
  G = "output_scroll_bottom",
  ["<esc>"] = "focus_editor",
})

-- -- terminal (stage 15) ----------------------------------------------------
-- ONLY host chords are bound here: every other key reaches the shell
-- through the widget's key encoder (Ctrl-W stays the shell's word-delete;
-- the design sketch's tab_close row would have been a trap). The wheel and
-- Shift-Page keys drive the scrollback view.
otter.panel.bind("terminal", {
  ["<esc>"] = "focus_editor",
  ["ctrl-shift-c"] = "terminal_copy",
  ["ctrl-shift-v"] = "terminal_paste",
  -- The explicit "kill the shell" chord: the toggle and Esc keep the
  -- process alive, this one terminates it.
  ["ctrl-shift-w"] = "terminal_close",
  ["shift-<pgup>"] = "terminal_scroll_page_up",
  ["shift-<pgdn>"] = "terminal_scroll_page_down",
  ["<wheel-up>"] = "terminal_scroll_up",
  ["<wheel-down>"] = "terminal_scroll_down",
  ["ctrl-<tab>"] = "tab_next",
  ["ctrl-shift-<tab>"] = "tab_prev",
  ["<f6>"] = "focus_next_panel",
  ["shift-<f6>"] = "focus_prev_panel",
  ["ctrl-`"] = "toggle_terminal_panel",
  ["ctrl-\\"] = "toggle_terminal_panel",
})
otter.state.keys("mx", {
  ["<up>"] = "panel_prev",
  ["<down>"] = "panel_next",
  ["<wheel-up>"] = "panel_prev",
  ["<wheel-down>"] = "panel_next",
  ["ctrl-n"] = "panel_next",
  ["ctrl-p"] = "panel_prev",
  ["<ret>"] = "panel_accept",
  ["<esc>"] = "panel_cancel",
  ["ctrl-g"] = "panel_cancel",
  ["<bspc>"] = "panel_backspace",
  ["<del>"] = "panel_delete",
  ["ctrl-d"] = "panel_delete",
  ["ctrl-k"] = "panel_kill_to_end",
  ["<left>"] = "panel_left",
  ["<right>"] = "panel_right",
  ["ctrl-f"] = "panel_right",
  ["ctrl-b"] = "panel_left",
  ["<home>"] = "panel_home",
  ["<end>"] = "panel_end",
  ["ctrl-a"] = "panel_home",
  ["ctrl-e"] = "panel_end",
})

-- -- prompt: the same echo-line editing vocabulary -------------------------
otter.state.keys("prompt", {
  ["<ret>"] = "prompt_submit",
  ["<esc>"] = "prompt_cancel",
  ["ctrl-g"] = "prompt_cancel",
  ["<bspc>"] = "prompt_backspace",
  ["<del>"] = "prompt_delete",
  ["ctrl-d"] = "prompt_delete",
  ["ctrl-k"] = "prompt_kill_to_end",
  ["<left>"] = "prompt_left",
  ["<right>"] = "prompt_right",
  ["ctrl-f"] = "prompt_right",
  ["ctrl-b"] = "prompt_left",
  ["<home>"] = "prompt_home",
  ["<end>"] = "prompt_end",
  ["ctrl-a"] = "prompt_home",
  ["ctrl-e"] = "prompt_end",
  ["<up>"] = "prompt_history_prev",
  ["<down>"] = "prompt_history_next",
  ["ctrl-p"] = "prompt_history_prev",
  ["ctrl-n"] = "prompt_history_next",
})

-- -- popup: y/Y accept, n/N decline, Enter takes the default ---------------
-- Renamed from the old "confirm" state in the modal-popup migration; user
-- configs that bound "confirm" must switch to "popup" (see
-- docs/notifications.md). An action card adds fixed slots: 1..9 run its
-- actions (out-of-range digits are no-ops and leave the card live); up/down
-- (and C-n/C-p) move the highlighted row, wrapping.
local popup_keys = {
  ["y"] = "popup_yes",
  ["Y"] = "popup_yes",
  ["n"] = "popup_no",
  ["N"] = "popup_no",
  ["<ret>"] = "popup_accept",
  ["<esc>"] = "popup_no",
  ["ctrl-g"] = "popup_no",
  ["<up>"] = "popup_action_prev",
  ["<down>"] = "popup_action_next",
  ["ctrl-p"] = "popup_action_prev",
  ["ctrl-n"] = "popup_action_next",
}
-- Keep in sync with kPopupActionSlots (src/app/app.h).
for slot = 1, 9 do
  popup_keys[tostring(slot)] = "popup_action_" .. slot
end
otter.state.keys("popup", popup_keys)

-- -- fuzzy: echo-line vocabulary plus result navigation --------------------
otter.state.keys("fuzzy", {
  ["<up>"] = "panel_prev",
  ["<down>"] = "panel_next",
  ["<wheel-up>"] = "panel_prev",
  ["<wheel-down>"] = "panel_next",
  ["ctrl-n"] = "panel_next",
  ["ctrl-p"] = "panel_prev",
  ["<ret>"] = "panel_accept",
  ["<esc>"] = "panel_cancel",
  ["ctrl-g"] = "panel_cancel",
  ["<bspc>"] = "panel_backspace",
  ["<del>"] = "panel_delete",
  ["ctrl-d"] = "panel_delete",
  ["ctrl-k"] = "panel_kill_to_end",
  ["<left>"] = "panel_left",
  ["<right>"] = "panel_right",
  ["ctrl-f"] = "panel_right",
  ["ctrl-b"] = "panel_left",
  ["<home>"] = "panel_home",
  ["<end>"] = "panel_end",
  ["ctrl-a"] = "panel_home",
  ["ctrl-e"] = "panel_end",
})

-- -- references: the grr list, also the gR rename confirm (Up/Down move;
-- -- Enter jumps in grr / applies the rename in gR; Esc dismisses) ----------
otter.state.keys("references", {
  ["<up>"] = "references_prev",
  ["<down>"] = "references_next",
  ["<wheel-up>"] = "references_prev",
  ["<wheel-down>"] = "references_next",
  ["ctrl-n"] = "references_next",
  ["ctrl-p"] = "references_prev",
  ["<ret>"] = "references_accept",
  ["<esc>"] = "references_cancel",
  ["ctrl-g"] = "references_cancel",
  -- A press selects the row under the pointer; a double press is Enter.
  ["<mouse-left>"] = "references_click",
  ["<mouse-double>"] = "references_accept",
})

-- -- browser: the file manager (C-x C-f / C-x C-d) --------------------------
otter.state.keys("browser", {
  ["<up>"] = "panel_prev",
  ["<down>"] = "panel_next",
  ["<wheel-up>"] = "panel_prev",
  ["<wheel-down>"] = "panel_next",
  ["ctrl-n"] = "panel_next",
  ["ctrl-p"] = "panel_prev",
  ["<ret>"] = "browser_accept",
  ["ctrl-<ret>"] = "browser_choose",
  ["<esc>"] = "panel_cancel",
  ["ctrl-g"] = "panel_cancel",
  ["<bspc>"] = "browser_backspace",
  ["<del>"] = "panel_delete",
  ["ctrl-d"] = "panel_delete",
  ["ctrl-k"] = "panel_kill_to_end",
  ["<left>"] = "panel_left",
  ["<right>"] = "panel_right",
  ["ctrl-f"] = "panel_right",
  ["ctrl-b"] = "panel_left",
  ["<home>"] = "panel_home",
  ["<end>"] = "panel_end",
  ["ctrl-a"] = "panel_home",
  ["ctrl-e"] = "panel_end",
  -- C-u (or Alt-Up) is the explicit parent-directory hop.
  ["ctrl-u"] = "browser_up",
  ["alt-<up>"] = "browser_up",
})

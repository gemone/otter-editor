-- The M-x font panel: the default method over otter.font.open_picker.
-- The command opens the generic picker panel with the system font
-- families as its content (searchable: typing filters, Enter applies the
-- highlighted family, Esc cancels). A config may re-register
-- "font_panel" to override it.
otter.command.register("font_panel", {
    description = "Pick the UI font from the system font list",
    category = "app",
    handler = function()
      return otter.font.open_picker()
    end,
})

-- The panel container's rows are shared by every panel content (M-x's
-- palette will migrate onto the same container); this state binds the
-- generic rows plus the font panel's own accept.
otter.state.keys("panel", {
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
  ["ctrl-a"] = "panel_home",
  ["ctrl-e"] = "panel_end",
})

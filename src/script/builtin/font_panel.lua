-- The M-x font panel: the default method over otter.font.open_picker.
-- The command scans the system font directories and offers the families
-- in a selectable panel; Enter applies the highlighted family, Esc
-- cancels. A config may re-register "font_panel" to override it.
otter.command.register("font_panel", {
    description = "Pick the UI font from the system font list",
    category = "app",
    handler = function()
      return otter.font.open_picker()
    end,
})

otter.state.keys("fontsel", {
  ["<up>"] = "fontsel_prev",
  ["<down>"] = "fontsel_next",
  ["<wheel-up>"] = "fontsel_prev",
  ["<wheel-down>"] = "fontsel_next",
  ["ctrl-n"] = "fontsel_next",
  ["ctrl-p"] = "fontsel_prev",
  ["<ret>"] = "fontsel_accept",
  ["<esc>"] = "fontsel_cancel",
  ["ctrl-g"] = "fontsel_cancel",
})

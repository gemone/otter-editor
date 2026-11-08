-- Otter example lazy plugin: a tiny TODO tracking mode.
-- Loaded on demand: the plugin header declares `for = { ".todo" }`, so
-- opening a .todo file is what triggers loading; nothing runs before.

otter.plugin.define{
  ["for"] = { ".todo" }, -- "for" is a Lua keyword: bracket spelling required
  priority = 10,
}

-- -- mode -----------------------------------------------------------------
otter.mode.define_major("todo", {
  extensions = { ".todo" },
  keys = {
    ["<leader>tt"] = "todo-toggle", -- mark a task done / reopen it
  },
  setup = function()
    -- Highlight the "[ ]"/"[x]" checkboxes; DONE gets its own face.
    otter.rules.register("todo-marks", {
      scope = "line",
      language = "todo", -- filters by major mode name
      order = 10,
      match = function(text)
        return text:gmatch("()%-%s+%[[x ]%]")
      end,
      apply = function(col, line_start)
        local face = "todo.open"
        local mark = otter.buffer.text_in_range(line_start + col + 4,
                                                 line_start + col + 5)
        if mark == "x" then
          face = "todo.done"
        end
        otter.properties.add(line_start + col, line_start + col + 6, face)
      end,
    })

    -- -- commands -----------------------------------------------------------
    otter.command.register("todo-toggle", {
      description = "Toggle [ ] <-> [x] on the current line",
      category = "todo",
      handler = function()
        local doc = otter.editor.focused_doc()
        local line = doc:line_of_offset(otter.editor.caret())
        local text = doc:line(line)
        local start = text:find("%-%s+%[")
        if not start then
          return
        end
        local abs = doc:line_start_byte(line) + start - 1 + 4 -- the [x] slot
        local cur = doc:text_in_range(abs, abs + 1)
        doc:erase(abs, 1)
        doc:insert(abs, cur == "x" and " " or "x")
      end,
    })
  end,
})

-- Otter example lazy plugin: a tiny TODO tracking mode.
-- Loaded on demand: the plugin header declares `for = { ".todo" }`, so
-- opening a .todo file is what triggers loading; nothing runs before.
-- @permissions: document_write, ui_control

otter.plugin.define{
  ["for"] = { ".todo" }, -- "for" is a Lua keyword: bracket spelling required
  priority = 10,
}

-- -- commands ---------------------------------------------------------------
-- Registered at plugin load, BEFORE the mode definition: a mode's keys
-- resolve their command names immediately, so the command must exist by
-- then (a setup function runs later, when a matching file opens).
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
    local abs = doc:line_start_byte(line) + start - 1 + 3 -- the [x] slot
    local cur = doc:text_in_range(abs, abs + 1)
    doc:erase(abs, 1)
    doc:insert(abs, cur == "x" and " " or "x")
  end,
})

-- -- mode -----------------------------------------------------------------
otter.mode.define("todo", {
  type = "major",
  extensions = { ".todo" },
  keys = {
    ["<leader> t t"] = "todo-toggle", -- mark a task done / reopen it
  },
  setup = function()
    -- Highlight the "[ ]"/"[x]" checkboxes; DONE gets its own face.
    -- Faces resolve against the theme's style names: these two are
    -- built in (see themes/dark.json). A custom name needs a matching
    -- theme entry, otherwise it falls back to the default text colour.
    otter.rules.register("todo-marks", {
      scope = "line",
      language = "todo", -- filters by major mode name
      order = 10,
      match = function(text)
        -- The empty capture is the 1-based column of the "-".
        return text:gmatch("()%-%s+%[[x ]%]")
      end,
      apply = function(col, line_start, _, text)
        -- Convert to the 0-based half-open span "- [ ]" (5 bytes) and
        -- read the slot between the brackets (offset 3 in the match).
        -- `text` is the line the driver already fetched.
        local start = line_start + col - 1
        local mark = text:sub(col + 3, col + 3)
        local face = "constant"
        if mark == "x" then
          face = "comment"
        end
        otter.properties.add(start, start + 5, face)
      end,
    })
  end,
})

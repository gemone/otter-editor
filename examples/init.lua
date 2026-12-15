-- Otter example user configuration.
-- Copy the examples/ directory to your config dir to try it:
--   mkdir -p ~/.config/otter && cp -r examples/* ~/.config/otter/
-- Every section is independent; comment out anything you dislike.
-- @permissions: document_write, ui_control

-- -- keys ------------------------------------------------------------------
-- Bind into the base layer (state and mode layers outrank it).
otter.keymap.bind("<leader> w", "save_file")
otter.keymap.bind("ctrl-alt-n", "insert_newline")

-- A command written in Lua, searchable in M-x.
otter.command.register("insert-timestamp", {
  description = "Insert the current timestamp at the caret",
  category = "examples",
  handler = function()
    local doc = otter.editor.focused_doc()
    local off = otter.editor.caret()
    doc:insert(off, os.date("%Y-%m-%d %H:%M") .. " ")
  end,
})
otter.keymap.bind("<leader> t", "insert-timestamp")

-- -- hooks -----------------------------------------------------------------
-- One-shot per-frame merged events take no arguments.
otter.hook.add("on_save", function(path)
  otter.log.info("saved: " .. path)
end)

-- -- slots -----------------------------------------------------------------
-- Custom status line: the engine keeps drawing "Saving... N%" and the
-- notice banner on top no matter what you return here.
otter.slot.register("statusline.render", function(ed)
  local ok, dir = pcall(function() return ed.path:match("([^/]+)/$") end)
  local name = ed.path:match("([^/]+)$") or "[untitled]"
  local dirty = ed.dirty and " [+]" or ""
  return string.format(" %s %s%s  %d:%d  %dL ",
    ed.mode_badge, name, dirty, ed.line, ed.col, ed.line_count)
end)

-- Indent: entries under a line ending with ":" indent two more columns.
otter.slot.register("indent.compute", function(line, prev_line, doc)
  local prev = doc:line(prev_line)
  local indent = prev:match("^(%s*)")
  if prev:match(":%s*$") then
    return #indent + 2
  end
  if doc:line(line):match("^%s*%S") and #indent >= 2 then
    return #indent - 2
  end
  return nil -- fall back to copying the previous line's indent
end)

-- Hover text for .todo buffers (rules below do the highlighting).
otter.slot.register("hover.content", function(doc, byte)
  if doc:path():match("%.todo$") then
    return "TODO buffer — lines like '- [ ] task' are tracked highlights"
  end
  return nil -- falls through to the LSP hover pipeline
end)

-- -- config ---------------------------------------------------------------
otter.config.set("examples.name", "demo")

-- -- display ---------------------------------------------------------------
-- Tab stops (vim 'tabstop' / emacs 'tab-width', 1..32; default 4).
-- otter.editor.set_tab_width(8)

-- Whitespace markers (vim 'list'/'listchars', emacs 'whitespace-mode').
-- Off by default: tabs draw as blanks up to their stop. `true` shows the
-- vim-list-like defaults (tab →, trailing ·, end of line $); a table sets
-- one-column markers individually (false/nil hides one).
-- otter.editor.set_whitespace(true)
-- otter.editor.set_whitespace({ tab = "»", trail = "·", eol = "$" })

-- -- lsp -------------------------------------------------------------------
-- Exact basenames outrank extensions: xmake.lua can run its own Lua server
-- config without taking ".lua" away from the built-in otter.* types.
-- otter.lsp.register_server("xmake-lua", {
--   language_id = "lua",
--   filenames = { "xmake.lua" },
--   patterns = { "xmake/**" },       -- xmake/targets/*.lua and friends
--   command = "lua-language-server",
--   args = { "--configpath=" .. (os.getenv("HOME") or "") .. "/.config/otter/xmake-luals.lua" },
-- })



-- -- modes and rules -------------------------------------------------------
-- The todo mode lives in examples/plugins/todo/init.lua and loads
-- lazily: its plugin header declares `for = { ".todo" }`, so opening a
-- .todo file is what triggers the load (see that file).

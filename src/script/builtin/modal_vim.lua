-- Otter modal editing: the built-in Vim-style plugin. Pure composition
-- over the engine's mode-agnostic commands — no editor API, no special
-- C++ support. States defined here are ordinary states: a user config
-- can override, extend or delete any of them.

local function enter_insert()
  otter.state.switch("insert")
end

-- motion + enter insert (the vim "operator takes you to typing" family)
local function change(cmd)
  return function()
    otter.command.execute(cmd)
    enter_insert()
  end
end

-- Mouse gestures land in visual (vim: drag = visual selection). A bare
-- click collapses back to normal via visual's <mouse-release>; ctrl/alt
-- clicks stay here because multi-cursor is normal-mode work.
local function to_visual_and(cmd)
  return function()
    otter.state.switch("visual")
    otter.command.execute(cmd)
  end
end

-- mark + cut: every vim delete carries its text into the unnamed
-- register (the clipboard), exactly like dd/x in real vim
local function cut_with(mark)
  return function()
    otter.command.execute(mark)
    otter.command.execute("cut_selection")
  end
end

-- vim's <C-d>/<C-u>: scroll the window half a page, then move the caret
-- the same number of lines. Scrolling FIRST is what makes the arithmetic
-- trivial: the caret's screen row is unchanged by construction, the
-- full half page always scrolls, and the edges fall out of the commands
-- themselves — the window clamps at the last page, the motion clamps at
-- the first/last line, and a caret that started outside the window is
-- pulled back into view by the single ensure-visible pull that runs after
-- the whole key handler. Under soft wrap the row drifts by the wrap
-- difference (motions are buffer lines, the scroll is visual rows); the
-- pull keeps the caret visible regardless.
local function half_page(down, extend)
  local rows = otter.editor.view_rows()
  local step = math.max(1, math.floor((rows or 0) / 2))
  local dir = down and "down" or "up"
  local move = (extend and "extend_line_" or "move_line_") .. dir
  local scroll = down and "scroll_line_down" or "scroll_line_up"
  for _ = 1, step do
    otter.command.execute(scroll)
  end
  for _ = 1, step do
    otter.command.execute(move)
  end
end

otter.state.define("normal", {
  display_name = "NORMAL",
  text_input = "swallow",
  -- vim shows a block while a command state owns the keyboard; the view
  -- setting is script-driven so any config can choose its own shapes.
  on_enter = function() otter.editor.set_caret("block") end,

  h = "move_char_left",
  j = "move_line_down",
  k = "move_line_up",
  l = "move_char_right",
  w = "move_word_forward",
  b = "move_word_backward",
  e = "move_word_end",
  E = "move_word_end", -- v1: same run classification (no punct-split)
  ["^"] = "move_line_smart_start",
  ["0"] = "move_line_start",
  ["$"] = "move_line_end",
  -- g chords for the match vocabulary: select/replace act on the active
  -- search (set with /), c stops it. Rebindable like every other row.
  g = {
    g = "move_doc_start",
    s = "search_select_all",
    d = "lsp_goto_definition",
    -- grr is the references prefix (gr is a pure prefix now); replace is
    -- the CONTEXTUAL gR: a rename on LSP buffers, the search replace flow
    -- elsewhere. replace_all keeps its command for M-x.
    r = { r = "lsp_find_references" },
    R = "replace_smart",
    c = "search_clear",
  },
  G = "move_doc_end",

  -- The base layer owns <ret>/<bspc>/<del>/<tab> as EDITING commands; a
  -- modal normal state must not inherit them unbound (Enter would insert a
  -- newline). Each is remapped to its vim meaning here.
  ["<ret>"] = function() -- cr: down one line, first non-blank
    otter.command.execute("move_line_down")
    otter.command.execute("move_line_smart_start")
  end,
  ["<bspc>"] = "move_char_left", -- BS walks back (v1: within the line)
  ["<del>"] = cut_with("select_char_forward"), -- Del = x
  ["<tab>"] = function() end, -- vim jumps to the next tab stop; v1: inert
  -- The base layer's DESTRUCTIVE chords must not leak into normal: C-k would
  -- cut to line end, C-w cut the selection, M-w copy it. C-y/C-e keep their
  -- vim scroll meaning instead of paste/move-to-line-end.
  ["ctrl-k"] = function() end,
  -- C-w is vim's window prefix in normal mode: s splits stacked (:split),
  -- v splits side by side (:vsplit), h/j/k/l move focus, w cycles panes,
  -- q/c close the focused one. The base layer's C-w cut stays available in
  -- insert/visual; normal mode cuts with x/d as usual.
  ["ctrl-w"] = {
    s = "window_split_down",
    v = "window_split_right",
    h = "window_focus_left",
    j = "window_focus_down",
    k = "window_focus_up",
    l = "window_focus_right",
    w = "window_next",
    q = "window_close",
    c = "window_close",
  },
  ["alt-w"] = function() end,
  ["ctrl-y"] = "scroll_line_up",
  ["ctrl-e"] = "scroll_line_down",

  -- Mouse gestures: press/drag/word-click enter visual (see the helper).
  ["<mouse-left>"] = to_visual_and("mouse_click"),
  ["<mouse-drag>"] = to_visual_and("mouse_extend_selection"),
  ["<mouse-double>"] = to_visual_and("mouse_select_word"),
  ["<mouse-triple>"] = to_visual_and("mouse_select_line"),

  i = enter_insert,
  I = change("move_line_start"),   -- insert at first non-blank (v1: col 0)
  a = change("move_char_right"),   -- append after the cursor
  A = change("move_line_end"),     -- append at end of line
  o = function()                   -- open a line below
    otter.command.execute("move_line_end")
    otter.command.execute("insert_newline")
    enter_insert()
  end,
  O = function()                   -- open a line above
    otter.command.execute("move_line_start")
    otter.command.execute("insert_newline")
    otter.command.execute("move_line_up")
    enter_insert()
  end,
  s = function()                   -- substitute: cut the char, then type
    otter.command.execute("select_char_forward")
    otter.command.execute("cut_selection")
    enter_insert()
  end,
  S = function()                   -- substitute the line
    otter.command.execute("select_line")
    otter.command.execute("cut_selection")
    enter_insert()
  end,
  c = {
    c = function()
      otter.command.execute("select_line")
      otter.command.execute("cut_selection")
      enter_insert()
    end,
    w = function()                 -- ce/cw: cut THROUGH the word end
      otter.command.execute("extend_word_end_inclusive")
      otter.command.execute("cut_selection")
      enter_insert()
    end,
  },
  C = function()                   -- change to end of line
    otter.command.execute("extend_line_end")
    otter.command.execute("cut_selection")
    enter_insert()
  end,

  ["/"] = "search",
  n = "search_next",
  N = "search_prev",
  x = cut_with("select_char_forward"),
  X = cut_with("select_char_backward"),
  d = {
    d = cut_with("select_line"),
    w = cut_with("extend_word_forward"),
  },
  D = cut_with("extend_line_end"),
  y = { y = "yank_line" },

  -- Macros: v1 records raw key/text input into the "default" register and
  -- replays it. q toggles recording (a second q ends it); @ plays the most
  -- recently recorded/played macro, @@ (macro_repeat_last) replays it.
  q = "macro_toggle_recording",
  ["@"] = "macro_play_last",
  Y = "yank_line",
  p = "paste_after",
  P = "paste_before",
  J = "join_lines",
  -- Vim's keywordprg: the diagnostic on this line, else hover/docs
  K = "lsp_hover_or_diagnostic",
  ["ctrl-d"] = function() half_page(true, false) end,
  ["ctrl-u"] = function() half_page(false, false) end,
  z = { z = "view_center" },
  u = "undo",
  ["ctrl-r"] = "redo",
  -- Vim's jump list: ctrl-o back, ctrl-i forward
  ["ctrl-o"] = "nav_back",
  ["ctrl-i"] = "nav_forward",

  -- v/V mark AND enter visual (char-wise / line-wise)
  v = function()
    otter.command.execute("select_charwise")
    otter.state.switch("visual")
  end,
  V = function()
    otter.command.execute("select_line")
    otter.state.switch("visual")
  end,
  [":"] = "open_mx",
  -- Esc peels outward: extra cursors first, then the selection
  ["<esc>"] = function()
    otter.command.execute("clear_extra_cursors")
    otter.command.execute("clear_selection")
  end,
})

otter.state.define("insert", {
  display_name = "INSERT",
  text_input = "insert",
  on_enter = function() otter.editor.set_caret("bar") end,
  -- vim: every exit lands in normal, unconditionally. switch_back would
  -- only pop one level, so a visual change (v c) could never escape the
  -- visual<->insert ping-pong by esc
  ["<esc>"] = function() otter.state.switch("normal") end,
  ["ctrl-c"] = function() otter.state.switch("normal") end,
  ["ctrl-["] = function() otter.state.switch("normal") end,
  -- readline-style in-insert editing; these state bindings win over the
  -- base fall-through (ctrl-w would otherwise hit cut_selection)
  ["ctrl-h"] = "delete_char_back",
  ["ctrl-w"] = function() -- delete the word before the caret
    otter.command.execute("extend_word_backward")
    otter.command.execute("cut_selection")
  end,
  ["ctrl-y"] = "lsp_completion", -- insert-mode completion; ctrl-space is IME
})

-- operate and land back in normal (visual d/y/x semantics)
local function operate(cmd)
  return function()
    otter.command.execute(cmd)
    otter.state.switch("normal")
  end
end

otter.state.define("visual", {
  display_name = "VISUAL",
  text_input = "swallow",
  on_enter = function() otter.editor.set_caret("block") end,

  h = "extend_char_left",
  j = "extend_line_down",
  k = "extend_line_up",
  l = "extend_char_right",
  w = "extend_word_forward",
  b = "extend_word_backward",
  e = "extend_word_end",
  ["^"] = "extend_line_smart_start",
  ["0"] = "move_line_start",
  ["$"] = "move_line_end",
  g = { g = "extend_doc_start" },
  G = "extend_doc_end",

  -- operate-and-return: a finished visual action lands in normal.
  -- d/x/c carry into the register like every vim delete: the unnamed
  -- register always holds the latest deleted-or-yanked text
  y = operate("copy_selection"),
  x = operate("cut_selection"),
  d = operate("cut_selection"),
  ["ctrl-w"] = operate("cut_selection"), -- the base cut chord lands like x
  c = change("cut_selection"), -- the exception: c lands in insert

  -- the same base-key leak applies here: BS cuts the selection, Enter
  -- extends down a line, and Tab/Del must not reach the document. The
  -- other destructive chords (C-k/C-y/M-w) die here too; C-d/C-u keep
  -- vim's scroll-and-extend (the cursor moves with the page, stretching
  -- the live selection end as it goes).
  ["<bspc>"] = operate("cut_selection"),
  ["<ret>"] = "extend_line_down",
  ["<del>"] = function() end,
  ["<tab>"] = function() end,
  ["ctrl-d"] = function() half_page(true, true) end,
  ["ctrl-u"] = function() half_page(false, true) end,
  ["ctrl-k"] = function() end,
  ["ctrl-y"] = function() end,
  ["alt-w"] = function() end,

  -- A bare click (no drag) leaves an empty selection: collapse to normal.
  ["<mouse-release>"] = function()
    if otter.editor.selection() == nil then
      otter.state.switch("normal")
    end
  end,

  v = "select_charwise", -- back to character-wise marking
  V = "select_line",     -- line-wise marking
  ["<esc>"] = "switch_back",
})

-- modal editing is the default shape; a user init.lua can switch away
otter.state.switch("normal")

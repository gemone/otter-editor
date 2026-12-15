---@meta
-- otter.lua: the LuaLS type definitions for the Otter editor scripting
-- API (batch C3). Ships next to the executable under types/ and reaches
-- lua-language-server through a generated config.lua whose
-- workspace.library points at that directory; the one file is the whole
-- type surface.
--
-- The declaration lines are GENERATED from the runtime api manifest
-- (261 rows at this revision: 246 dotted declarations + 15 doc: rows) by
-- tools/gen_lua_types.cpp, which canonicalizes through
-- src/script/lua_types_gen; `xmake gen-lua-types` rewrites this file in
-- place. Everything else — this header, the namespace tables, the
-- otter.doc class, aliases and prose — is hand-written and preserved
-- byte-for-byte. The test_script parity check compares the shipped
-- signatures against the same manifest and pins the generator's
-- idempotence, so a hand edit to a declaration is caught in CI; run the
-- task instead of editing those lines.
--
-- Notes for maintainers:
--   * every API function keeps the two-line shape: ---@param comment
--     block, then a one-line declaration (dotted name + parameter list
--     + empty body). The generator rewrites exactly that shape.
--   * doc objects are userdata: their methods live on the class below
--     and stay OFF the dotted surface (the manifest records them as
--     doc:method rows, which the generator and the parity check skip).

-- The runtime globals. Declaring the table (and every namespace the
-- bindings fill) is what tells LuaLS that `otter` exists at all; without
-- these lines every `otter.*` use in a user config is flagged as an
-- undefined global even though the library is loaded.
otter = {}
otter._internal = {}
otter.buffer = {}
otter.clipboard = {}
otter.command = {}
otter.config = {}
otter.editor = {}
otter.event = {}
otter.file = {}
otter.filetree = {}
otter.fuzzy = {}
otter.git = {}
otter.history = {}
otter.hook = {}
otter.key = {}
otter.keymap = {}
otter.language = {}
otter.layout = {}
otter.log = {}
otter.lsp = {}
otter.macro = {}
otter.mode = {}
otter.mx = {}
otter.output = {}
otter.panel = {}
otter.plugin = {}
otter.plugins = {}
otter.properties = {}
otter.rules = {}
otter.search = {}
otter.session = {}
otter.slot = {}
otter.state = {}
otter.tab = {}
otter.time = {}
otter.ts = {}
otter.workspace = {}

---@class otter.doc
-- One open document. A doc value is a userdata handle: methods run with
-- the colon syntax (d:line(0)); any method on a closed document throws
-- "doc object has no document". Lines and byte offsets are 0-based
-- everywhere; byte offsets are UTF-8 byte positions.
---@field line fun(self: otter.doc, line: integer):string
---@field line_count fun(self: otter.doc):integer
---@field path fun(self: otter.doc):string
---@field byte_length fun(self: otter.doc):integer
---@field line_start_byte fun(self: otter.doc, line: integer):integer
---@field line_end_byte fun(self: otter.doc, line: integer):integer
---@field text_in_range fun(self: otter.doc, start: integer, finish: integer):string
---@field insert fun(self: otter.doc, offset: integer, text: string)
---@field erase fun(self: otter.doc, offset: integer, length: integer)
---@field line_of_offset fun(self: otter.doc, offset: integer):integer
---@field offset_of_line fun(self: otter.doc, line: integer):integer
---@field is_dirty fun(self: otter.doc):boolean
---@field revision fun(self: otter.doc):integer
---@field grammar fun(self: otter.doc):string
---@field language fun(self: otter.doc):string

-- The document handle type for annotations.
---@alias otter.doc.handle otter.doc

-- otter.buffer: sugar over the FOCUSED document (null-safe only in the
-- sense that a call without a focused document throws). All the reads
-- take/return the doc object's units: 0-based lines, UTF-8 byte offsets.

---The line's text without its newline.
---@param line integer
---@return string
function otter.buffer.line(line) end

---Number of lines in the focused document.
---@return integer
function otter.buffer.line_count() end

---The focused document's path ("" when untitled).
---@return string
function otter.buffer.path() end

---Total size in bytes.
---@return integer
function otter.buffer.byte_length() end

---First byte offset of a line.
---@param line integer
---@return integer
function otter.buffer.line_start_byte(line) end

---One past the last byte of a line (the newline included).
---@param line integer
---@return integer
function otter.buffer.line_end_byte(line) end

---The bytes in [start, finish).
---@param start integer
---@param finish integer
---@return string
function otter.buffer.text_in_range(start, finish) end

---Insert text at the offset (one undo step, caret rules as typing).
---@param offset integer
---@param text string
function otter.buffer.insert(offset, text) end

---Erase length bytes at the offset.
---@param offset integer
---@param length integer
function otter.buffer.erase(offset, length) end

---The line holding a byte offset.
---@param offset integer
---@return integer
function otter.buffer.line_of_offset(offset) end

---The first byte of a line.
---@param line integer
---@return integer
function otter.buffer.offset_of_line(line) end

---True when the document has unsaved changes.
---@return boolean
function otter.buffer.is_dirty() end

---Revision counter; bumps on every edit.
---@return integer
function otter.buffer.revision() end

---The syntax grammar id ("lua", ...; "" = plain text).
---@return string
function otter.buffer.grammar() end

---The syntax language id (the tree-sitter language name).
---@return string
function otter.buffer.language() end

-- otter.editor: the editor session.

---The focused document as a doc object; nil when nothing is focused.
---@return otter.doc?
function otter.editor.focused_doc() end

---The focused document's path ("" when none or untitled).
---@return string
function otter.editor.path() end

---The focused document's line count (1 when none).
---@return integer
function otter.editor.line_count() end

---The caret as a byte offset in the focused document.
---@return integer
function otter.editor.caret() end

---The first live selection as {start=..., finish=...}; nil when nothing
---is selected.
---@return {start: integer, finish: integer}?
function otter.editor.selection() end

---Every live selection with text, primary first: ascending by start byte
---when the set was built by select_ranges, creation order for other
---creation paths (multi-cursor clicks, clones). One row of {start, finish}
---byte offsets plus the start's 0-based line and byte column; zero-width
---carets are skipped. Empty when nothing is selected.
---@return {{start: integer, finish: integer, line: integer, col: integer}}
function otter.editor.selections() end

---The caret census: every selection counts, selected or not.
---@return integer
function otter.editor.cursor_count() end

---Replace the live selection set with 0-based byte ranges. The Editor's
---rules apply: out-of-range rows are skipped, ends snap to UTF-8
---boundaries, overlapping rows are refused (the leftmost wins), and the
---result is false when no row survived.
---@param ranges table
---@return boolean
function otter.editor.select_ranges(ranges) end

---The active editing state name (normal/insert/...); nil when none.
---@return string?
function otter.editor.mode() end

---Visible visual rows of the editor body (the page height page motions
---compute from); 0 before the first layout.
---@return integer
function otter.editor.view_rows() end

---Blank space around the editor text, in pixels (0..400). Every field is
---optional and omitted fields keep their current value; `right` only
---narrows the wrap column. Defaults: top 40, bottom 10, left 40, right 0.
---options: {padding:{top?:number, bottom?:number, left?:number,
---right?:number}} — an invalid field returns false and changes nothing.
---@param options table?
---@return boolean
function otter.editor.configure(options) end

---Clipboard mirroring for explicit copies/cuts. Off by default: the
---editor's registers are the paste source and the system clipboard is
---only written when this is on. Called with a value it sets the option;
---without one it reads the current setting.
---@param enable boolean?
---@return boolean
function otter.option.clipboard_sync(enable) end

---The byte cap on clipboard mirroring (default 8 MiB). Over the cap the
---sync skips with a status-line notice.
---@param bytes integer?
---@return integer
function otter.option.clipboard_max_bytes(bytes) end

---The undo journal's payload-cache budget in bytes (default 32 MiB):
---how much spilled change text the read LRU may keep hot. Applies to
---journals opened after the change.
---@param bytes integer?
---@return integer
function otter.option.history_cache_bytes(bytes) end

---Turns soft wrap on/off (false exposes the horizontal scrollbar).
---@param enabled boolean
---@return boolean
function otter.editor.set_wrap(enabled) end

---Whether soft wrap is on.
---@return boolean
function otter.editor.wrap() end

---Tab stop width in columns (1..32).
---@param columns integer
---@return boolean
function otter.editor.set_tab_width(columns) end

---@return integer
function otter.editor.tab_width() end

---Whitespace markers: false (off), true (vim 'list' glyphs) or a table
---{tab, trail, eol, space} of one-cell strings.
---@param spec boolean|{tab:string?,trail:string?,eol:string?,space:string?}
---@return boolean
function otter.editor.set_whitespace(spec) end

---Current marker table, or false when whitespace display is off.
---@return false|{tab:string?,trail:string?,eol:string?,space:string?}
function otter.editor.whitespace() end

---Set the caret shape drawn by the editor view: "bar" (default), "block"
---or "underline". Modal configs usually flip it from a state's on_enter.
---@param style string
---@return boolean
function otter.editor.set_caret(style) end

---The font files found in the system font directories, as file stems
---("JetBrainsMono-Regular"), sorted; the array is 1-based.
---@return table
function otter.font.list() end

---Switch the UI font at runtime: the family resolves to a font file by
---stem (case-insensitive exact, then prefix, preferring "Regular"). A
---failed switch keeps the current font.
---@param family string
---@return boolean
function otter.font.set(family) end

---Open the font picker: the system font families in a selectable panel
---(Enter applies the highlighted family, Esc cancels).
---@return boolean
function otter.font.open_picker() end

---The current caret shape name.
---@return string
function otter.editor.caret_style() end

-- otter.panel: the panel registry (focus, visibility and per-panel keys).

---Focus a visible panel; false for an unknown or hidden id.
---@param id string
---@return boolean
function otter.panel.focus(id) end

---The focused panel's id ("" when nothing is focused).
---@return string
function otter.panel.focused() end

---Panel ids in focus-cycle (registration) order.
---@return string[]
function otter.panel.list() end

---The panel's kind ("editor"|"filetree"|"output"|"placeholder"; "" when
---the id is unknown).
---@param id string
---@return string
function otter.panel.kind(id) end

---Show a panel without stealing focus; false for an unknown id.
---@param id string
---@return boolean
function otter.panel.show(id) end

---Hide a panel (focus moves off it when it was focused).
---@param id string
---@return boolean
function otter.panel.hide(id) end

---Whether the panel is visible (false for an unknown id).
---@param id string
---@return boolean
function otter.panel.visible(id) end

---Install a binding table into the panel's own key layer (the same
---expansion rules as otter.keymap.bind); a bad row returns false and
---changes nothing.
---@param id string
---@param bindings table
---@return boolean
function otter.panel.bind(id, bindings) end

-- otter.layout: the panel tree and its rectangles.

---Replace the layout tree. spec = {split = "row"|"column", children = {...}};
---a leaf is {panel = "id", kind = "...", weight = number?} and a child may
---be a nested split. Every id and kind is validated first: on any error the
---call returns false and leaves the current tree untouched.
---@param spec table
---@return boolean
function otter.layout.set(spec) end

---Toggle a panel's visibility.
---@param id string
---@return boolean
function otter.layout.toggle(id) end

---Show a panel; false for an unknown id.
---@param id string
---@return boolean
function otter.layout.show(id) end

---Hide a panel; false for an unknown id.
---@param id string
---@return boolean
function otter.layout.hide(id) end

---Set one panel's share of its parent split (0.05 <= ratio <= 0.95).
---@param id string
---@param ratio number
---@return boolean
function otter.layout.resize(id, ratio) end

---The current panel rectangles in focus-cycle order: {id, x, y, w, h}
---rows (a hidden panel carries a zero rect).
---@return {id: string, x: number, y: number, w: number, h: number}[]
function otter.layout.panels() end

-- otter.workspace: the workspace ("current directory") every file operation
-- starts from. Distinct from the file tree root: otter.filetree.set_root
-- re-points the tree locally, set_root here also moves the workspace.

---The workspace root ("" when none is set or unrepresentable).
---@return string
function otter.workspace.root() end

---Switch the workspace to `dir` (re-rooting the file tree); `dir` is
---resolved against the process working directory when relative. False when
---it is not a readable directory (the previous workspace is kept).
---@param dir string
---@return boolean
function otter.workspace.set_root(dir) end

---Open the workspace chooser (Enter browses, Ctrl-Enter commits).
---@return boolean
function otter.workspace.switch() end

-- otter.terminal: the built-in terminal panel. The shell starts lazily on
-- the first open; hiding the panel keeps the process running.
---Show and focus the terminal, starting the shell when it is not running.
---@return boolean
function otter.terminal.open() end

---Terminate the shell and hide the panel.
---@return boolean
function otter.terminal.close() end

---Whether the shell process is running.
---@return boolean
function otter.terminal.running() end

---Write `text` to the shell verbatim (no newline is added).
---@param text string
---@return boolean
function otter.terminal.send(text) end

---Restart the terminal with `shell` (empty = platform default) in `dir`
---(empty = the workspace root).
---@param shell string
---@param dir string?
---@return boolean
function otter.terminal.spawn(shell, dir) end

-- otter.tab: the open-buffer tab list. Indices are 0-based everywhere
-- (they are the App indices switch_to takes), while the caret fields in
-- the info rows are 1-based like the status bar. Misuse keeps the
-- workspace value contract: false / "" / an empty table plus one warning,
-- never a Lua error.
---@class otter.tab.info
---@field index integer 0-based tab position
---@field path string "" for an untitled tab
---@field name string built-in title (the session's display name)
---@field modified boolean unsaved bytes on the buffer
---@field language string syntax id for the path ("" untitled/unknown)
---@field cursor_line integer 1-based line
---@field cursor_col integer 1-based character column
---@field is_active boolean
---@field is_untitled boolean

---The number of open tabs (0 without an editor session).
---@return integer
function otter.tab.count() end

---The active tab's 0-based index (0 without an editor session).
---@return integer
function otter.tab.active_index() end

---The active tab's info row (an empty table without an editor session).
---@return otter.tab.info
function otter.tab.active() end

---Every open tab's info row, in bar order (an empty table without an
---editor session).
---@return otter.tab.info[]
function otter.tab.list() end

---Switch to tab `index` (0-based); false for an out-of-range,
---already-active index or a streaming edit on the active tab.
---@param index integer
---@return boolean
function otter.tab.switch_to(index) end

---Cycle forward (wrapping); false on a single tab.
---@return boolean
function otter.tab.switch_next() end

---Cycle backward (wrapping); false on a single tab.
---@return boolean
function otter.tab.switch_prev() end

---Open-or-switch `path` (relative to the file-tree root, like
---otter.filetree.open); false when the file cannot be opened.
---@param path string
---@return boolean
function otter.tab.open(path) end

---A fresh untitled tab (refused mid-streaming-edit with a notice).
---@return boolean
function otter.tab.new_untitled() end

---Close tab `index` (nil = the active tab); a dirty tab opens the
---Save/Don't save/Cancel card and the binding reports false.
---@param index integer?
---@return boolean
function otter.tab.close(index) end

---Close every tab (bounded by the list at entry); false at the first
---refusal — a dirty tab opens one card and ends the loop. The list never
---empties: the last close swaps in a fresh untitled tab.
---@return boolean
function otter.tab.close_all() end

---Reopen the most recently closed tab; false when nothing to reopen or
---the open refused.
---@return boolean
function otter.tab.reopen() end

-- The tab/session hooks (otter.event.on / otter.hook.add). on_tab_switched
-- carries the 0-based (old_index, new_index) — a plugin re-switches with
-- otter.tab.switch_to(new_index); indices, not paths. on_before_tab_close
-- may veto by returning boolean false; the closed hook fires per the
-- contract "after the confirmation, before the actual close" — the tab is
-- still listed, its doc still answers, and closing it again inside the
-- hook is refused.
--   on_tab_opened(path)        path is "" for a fresh untitled tab
--   on_tab_switched(old_index, new_index)
--   on_before_tab_close(path)  return false to veto
--   on_tab_closed(path)        "" for an untitled tab
--   on_session_saved(path)     the session file's path
--   on_session_restored(count) the tab list a handler will see
--   on_before_quit()           return false to veto quitting; quit_forget
--                              deliberately bypasses the veto, and a save
--                              completion's retry re-fires it

-- otter.session: the per-workspace session file. save/restore drive the
-- same bodies as the C++ seams; restore suppresses the per-tab opened
-- hooks exactly like the startup restore.
---Save the session file now; false on I/O failure or the OTTER_NO_SESSION
---gate.
---@return boolean
function otter.session.save() end

---Restore from the session file (the startup restore's body); false when
---nothing was restored (the gate, a missing or corrupt file, or no row
---produced a tab).
---@return boolean
function otter.session.restore() end

---Remove this workspace's session file; true when it is gone.
---@return boolean
function otter.session.clear() end

---The session file's path ("" when no usable config dir).
---@return string
function otter.session.path() end

-- otter.filetree: the sidebar's root, selection, navigation and icons.
-- Every path argument is relative to the tree root (set_root's own path is
-- relative to the process working directory).

---Re-root the file tree (and refresh it); false when the path is not a
---readable directory (the previous root is left intact).
---@param path string
---@return boolean
function otter.filetree.set_root(path) end

---Rebuild the tree from disk, preserving the expanded set and selection.
---@return boolean
function otter.filetree.refresh() end

---The selected path ("" when nothing is selected).
---@return string
function otter.filetree.selected() end

---Expand the ancestors, select `path` and scroll it into view; false when
---the path cannot be reached.
---@param path string
---@return boolean
function otter.filetree.reveal(path) end

---A directory expands/collapses; a file opens through the session's guard
---(and the editor takes focus on success).
---@param path string
---@return boolean
function otter.filetree.open(path) end

---Expand a directory (loading its ancestors first).
---@param path string
---@return boolean
function otter.filetree.expand(path) end

---Collapse a directory (a file or an unreachable path returns false).
---@param path string
---@return boolean
function otter.filetree.collapse(path) end

---Merge icon overrides into the sidebar map. Keys are exact file names or
---extension tokens; values are a glyph string or {glyph = string,
---style = string?}. Malformed rows reject the whole table (false) and leave
---the previous map untouched.
---@param icons table<string, string|{glyph: string, style: string?}>
---@return boolean
function otter.filetree.set_icons(icons) end

---Register one context-menu action for the file-tree right-click menu. `fn`
---receives the pressed row's info table {path: string, name: string,
---is_dir: boolean, is_symlink: boolean, expanded: boolean, depth: integer}.
---opts.for narrows the rows served: "any" (default), "file", "dir", or an
---extension token (".lua"/"lua"; kind words are case-sensitive). A rejected
---call leaves the registry untouched; a duplicate name replaces its row in place.
---@param name string
---@param fn function
---@param opts {for: string?}?
---@return boolean
function otter.filetree.action(name, fn, opts) end

-- otter.file: direct file operations (no prompt or confirmation — the Lua
-- caller owns its UX). Paths are relative to the tree root; on failure the
-- operation's message lands in the status notice.

---Create an empty FILE; false when it exists or the path is invalid.
---@param path string
---@return boolean
function otter.file.new(path) end

---Rename or move a file/directory; updates the open session and watcher when
---the open document was renamed.
---@param old string
---@param new string
---@return boolean
function otter.file.rename(old, new) end

---Remove a file or an EMPTY directory; clears the session when the open
---document was deleted.
---@param path string
---@return boolean
function otter.file.delete(path) end

---Copy one file (directories are refused); the original stays the open
---document.
---@param src string
---@param dst string
---@return boolean
function otter.file.copy(src, dst) end

---Move a file/directory; the open session and watcher follow the new path.
---@param src string
---@param dst string
---@return boolean
function otter.file.move(src, dst) end

---The open document's path ("" when no document has a path).
---@return string
function otter.file.current_path() end

---Whether an entry (file or directory) exists at path; a relative path
---resolves against the tree root. Read-only; misuse answers false.
---@param path string
---@return boolean
function otter.file.exists(path) end

-- otter.clipboard: write access to the system clipboard (reading stays C++
-- side; the paste path reads the unnamed register, not the clipboard).

---Put `text` on the system clipboard; false on failure (e.g. no editor
---session or a full clipboard service).
---@param text string
---@return boolean
function otter.clipboard.set(text) end

-- otter.output: the scrolling output log.

---Append one line; the first line ever appended reveals the panel without
---stealing focus.
---@param line string
---@return boolean
function otter.output.append(line) end

---Remove every line and re-attach to the tail.
---@return boolean
function otter.output.clear() end

---Scroll to the first line.
---@return boolean
function otter.output.scroll_to_top() end

---Scroll to the last line and follow the tail.
---@return boolean
function otter.output.scroll_to_bottom() end

-- otter.search: document-search settings (regex mode and PCRE2 timeout).

---Enable/disable PCRE2 regular-expression search for the document.
---@param enabled boolean
---@return boolean
function otter.search.set_regex(enabled) end

---@return boolean
function otter.search.regex() end

---Post a one-off message through the notification centre. Severity is
---"info" | "success" | "warn" | "error" (info/success 3 s, warn 6 s, error
---sticky). options: {detail:string, source:string, duration_ms:integer,
---actions:{{label:string, run:function, key?:string}, ...}|nil}
---A message with actions opens a MODAL action card instead of a toast and
---is recorded in otter.message.history only. At most 9 actions. An optional
---key is one lowercase letter or shift-folded printable punctuation; digits
---1..9, y/n, uppercase letters and duplicate keys are rejected.
---@param severity string
---@param text string
---@param options table?
---@return integer id (0 when a toast is burst-limited; an action message
---always returns its history id)
function otter.message.post(severity, text, options) end

---Dismiss one message by id.
---@param id integer
---@return boolean
function otter.message.dismiss(id) end

---The visible message, or nil.
---@return table|nil
function otter.message.current() end

---Recent messages, newest first: {id, severity, text, detail, source, count}.
---@param limit integer?
---@return table[]
function otter.message.history(limit) end

---Configure the message surface. popup_position anchors MESSAGE cards (modal
---action cards, non-modal details and M-x messages); destructive confirm
---cards always stay centred. Default: "top-right".
---"top-left" | "top-center" | "top-right" | "center-left" |
---"center" | "center-right" | "bottom-left" | "bottom-center" |
---"bottom-right". An unknown name keeps the previous anchor and returns false.
---@param options table?
---@return boolean
function otter.message.configure(options) end

---Wall-clock timeout for one regex search (1..10000 ms, default 100).
---@param milliseconds integer
---@return boolean
function otter.search.set_timeout(milliseconds) end

---Live-search debounce in milliseconds (0 scans on the same event). Typing
---arms the deadline; Enter flushes it. Default 150.
---@param milliseconds integer
---@return boolean
function otter.search.set_debounce(milliseconds) end

---@return integer
function otter.search.debounce() end

---@return integer
function otter.search.timeout() end

-- otter.history: navigation timeline, recent files, command/search/replace
-- recency logs. Undo history is not exposed here. Files live under the
-- platform data directory; a corrupt/missing file loads as empty.

---Navigation entries in order, oldest first, plus the current cursor.
---@return {cursor: integer, items: {path: string, line: integer, character: integer}[]}
function otter.history.nav.list() end

---Recent search queries, newest first.
---@param limit integer?
---@return string[]
function otter.history.search.recent(limit) end

---Recent search/replace pairs, newest first.
---@param limit integer?
---@return {find: string, replace: string}[]
function otter.history.replace.recent(limit) end

---Recently executed M-x command names, newest first.
---@param limit integer?
---@return string[]
function otter.history.command.recent(limit) end

---Recent files, newest first.
---@param limit integer?
---@return {path: string, last_opened_unix: integer}[]
function otter.history.recent.files(limit) end

---Create a panel with a built-in kind ("filetree", "output", "placeholder").
---The panel starts unplaced (invisible): reference its id in
---otter.layout.set to place it. "editor" is a singleton and always fails.
---@param id string
---@param kind string
---@return boolean
function otter.panel.create(id, kind) end

---Remove one binding from a panel's key layer (default_keys.lua rows are
---user-removable this way).
---@param id string
---@param seq string
---@return boolean
function otter.panel.unbind(id, seq) end

---Destroy a panel created with otter.panel.create (built-ins are protected).
---@param id string
---@return boolean
function otter.panel.destroy(id) end

---Open recent entry `index` (0 = newest) through the unsaved guard.
---@param index integer
---@return boolean
function otter.history.recent.open(index) end

function otter.history.clear_nav() end
function otter.history.clear_command() end
function otter.history.clear_search() end
function otter.history.clear_replace() end
function otter.history.clear_recent() end

---@param size integer
function otter.history.set_nav_max_size(size) end
---@param size integer
function otter.history.set_command_max_size(size) end
---@param size integer
function otter.history.set_search_max_size(size) end
---@param size integer
function otter.history.set_replace_max_size(size) end
---@param size integer
function otter.history.set_recent_max_size(size) end

-- otter.fuzzy: the background file index.

---Rank a query against the published index. Returns {path = string,
---score = integer} rows with paths RELATIVE to the tree root and joined by
---'/'. An empty or unready index (or one built for a different root) yields
---an empty table and never blocks. max_results defaults to 50, values above
---1000 clamp, and a negative/non-number value yields an empty table.
---@param query string
---@param max_results integer?
---@return {path: string, score: integer}[]
function otter.fuzzy.search(query, max_results) end

---Whether a completed index exists for the current tree root.
---@return boolean
function otter.fuzzy.ready() end

---Request a fresh background scan of the tree root.
---@return boolean
function otter.fuzzy.rebuild() end

-- otter.git: the Lua seam over the git kernel. The status snapshot is a
-- deep copy (safe to hold); the async runners execute on the main-thread
-- frame pump, so the callback never runs inside the call that registered
-- it. Without a session, a kernel (OTTER_NO_GIT) or a bound repository the
-- readers answer nil / 0 / false.

---The installed status snapshot, or nil while cold, outside a repository or
---without the git kernel. {branch = {head, detached, oid, upstream, ahead,
---behind, merging, rebasing, cherry_picking, reverting}, files = {{path,
---index, worktree, unmerged, orig_path?}}}. Index/worktree are one-letter
---porcelain columns (" " for the unchanged side); a rename/copy row carries
---orig_path. Queues a refresh but never blocks.
---@return table|nil
function otter.git.status() end

---Run `git <args>` (argv, never split) on the local lane; cb receives
---{code, out, err, timed_out, cancelled} on the next main-thread pump.
---Returns the job id, or 0 when no job was submitted (no session, no bound
---repository, bad argv).
---@param args table
---@param cb function
---@return integer
function otter.git.run_async(args, cb) end

---Run `line` through the platform shell with {{file}} {{line}} {{branch}}
---{{commit}} {{repo_root}} {{worktree_path}} substituted first; values are
---not quoted for the shell. {{commit}}/{{branch}} follow the git panel's
---History/Branches selection while that tab is active; elsewhere they mean
---HEAD. cb receives the same result table as run_async.
---Returns the job id, or 0 when no job was submitted.
---@param line string
---@param cb function
---@return integer
function otter.git.run_shell_async(line, cb) end

---Run `git commit` through the interactive GIT_EDITOR bridge: Otter opens
---the message as an editable `Git commit message` tab. Saving and closing
---that tab accepts git's message; closing without saving (or a timeout,
---workspace move or shutdown) rejects it. cb receives the usual result table
---on the next main-thread pump; a rejected or cancelled message carries
---`cancelled: true`. Returns the job id, or 0 when no job was submitted (no
---session, no bound repository, or the kernel is shutting down).
---@param cb function
---@return integer
function otter.git.commit_editor(cb) end

---Cancel a pending job: its callback is dropped and never runs. The shell
---process itself is not killed; true iff a pending job was found.
---@param id integer
---@return boolean
function otter.git.cancel(id) end

---Open (or re-focus) a two-pane read-only diff split for `path`. range is
---"worktree" (worktree vs index), "index" (index vs HEAD), "head" (worktree
---vs HEAD) or "range" (requires a and b). False with one warning when the
---request is refused: an unknown range, no session/repository, or a diff that
---cannot start.
---This API always compares the disk. The Status panel's own open action
---additionally compares the index against an open buffer with unsaved edits
---(buffer vs index) for the "worktree" range.
---@param range string
---@param path string
---@param a string?
---@param b string?
---@return boolean
function otter.git.diff(range, path, a, b) end

---The selected row of the panel's active tab, or nil when the panel does not
---exist or the selection is a group header. tab is "status" | "branches" |
---"tags" | "remotes" | "history" | "stash" | "worktrees". The Status table
---carries {tab, path, index, worktree, unmerged, group}; group is "staged" |
---"unstaged" | "conflicts" (an index letter other than space is staged unless
---the row is unmerged). The Branches table carries {tab, name, oid}: name is
---the branch without the current marker or upstream suffix and oid is the
---branch tip's full object name; Tags carries {tab, name, oid} (oid is the
---short object name the tag points at) and Remotes
---{tab, name}. The History table carries {tab, oid, subject}; Stash {tab, ref,
---message}; Worktrees {tab, path, branch, current, dirty, locked} (path is the
---worktree root, branch is "(detached)" when HEAD is detached).
---@return table|nil
function otter.git.panel_selection() end

---Ask the cache for a refetch without clearing the visible snapshot: the
---panel keeps its rows until the new install lands. True when a repository
---is bound and a job was submitted. Live diff pairs survive (the workspace
---generation is not bumped).
---@return boolean
function otter.git.refresh_status() end

---The bound repository's root as UTF-8 — the base every status row's path is
---relative to. "" without a session, the git kernel (OTTER_NO_GIT) or a bound
---repository; a getter, so no session is never a misuse.
---@return string
function otter.git.repo_root() end

---True when another instance owns the workspace writer lock (D13): every
---write action must refuse.
---@return boolean
function otter.git.read_only() end

---Show or hide the Status panel (the plugin's panel entry; the same body as
---the git_panel_toggle command).
---@return boolean
function otter.git.panel_toggle() end

---Pop stash entry `index` (0 is the newest): restores it to the worktree
---and drops the entry. cb receives the same result table as run_async.
---Returns the job id, or 0 when no job was submitted (bad index, no
---session/repository).
---@param index integer
---@param cb function
---@return integer
function otter.git.stash_pop(index, cb) end

---Apply stash entry `index` to the worktree but keep the entry. cb receives
---the same result table as run_async; returns the job id or 0.
---@param index integer
---@param cb function
---@return integer
function otter.git.stash_apply(index, cb) end

---Drop stash entry `index` without restoring it. cb receives the same
---result table as run_async; returns the job id or 0.
---@param index integer
---@param cb function
---@return integer
function otter.git.stash_drop(index, cb) end

---Remove the linked worktree at `path` (never the main or current one). A
---dirty or unpushed worktree is refused with "force required" unless `force`
---is true (`nil` means false); locked and prunable ones are always refused. cb
---receives the same result table as run_async; returns the job id or 0 (a
---relative or empty path, a non-boolean/non-nil force, no
---session/repository).
---@overload fun(path:string, cb:function):integer
---@param path string
---@param force boolean?
---@param cb function
---@return integer
function otter.git.worktree_remove(path, force, cb) end

---Lock the worktree at `path` (reversible). cb receives the same result
---table as run_async; returns the job id or 0.
---@param path string
---@param cb function
---@return integer
function otter.git.worktree_lock(path, cb) end

---Unlock the worktree at `path`. cb receives the same result table as
---run_async; returns the job id or 0.
---@param path string
---@param cb function
---@return integer
function otter.git.worktree_unlock(path, cb) end

---Move the linked worktree at `from` to `to` (`git worktree move`). Both
---paths follow worktree_add's contract: a relative path resolves against the
---parent directory of the repository root, a leading '~' is refused (never
---expanded), and a destination that is already a worktree is refused by the
---kernel's pre-flight. git refuses the main and locked worktrees and allows a
---dirty move (reversible); when `from` is the current workspace, Otter
---refuses it here (returns 0 without a callback). No confirmation card is
---shown. cb receives the same result table as run_async; returns the job id
---or 0 (an empty/non-string or '~' path, no session/repository).
---@param from string
---@param to string
---@param cb function
---@return integer
function otter.git.worktree_move(from, to, cb) end

---Repair worktree administrative data after a manual move (`git worktree
---repair -- path`). A bare repair does not reconnect a moved worktree, so the
---new path is required. cb receives the same result table as run_async;
---returns the job id or 0 (an empty/non-string or '~' path, no
---session/repository).
---@param path string
---@param cb function
---@return integer
function otter.git.worktree_repair(path, cb) end

---Create a linked worktree at `path`. A relative path resolves against the
---parent directory of the repository root; a path inside the repository is
---refused by the kernel's pre-flight, and a leading '~' is refused (never
---expanded). `mode` is "new" (create `branch` at HEAD), "existing" (check
---`branch` out) or "detached" (ignore `branch`); when omitted, an empty/nil
---`branch` detaches and a non-empty one creates. cb receives the same result
---table as run_async; returns the job id or 0 (an empty/non-string path, a
---'~' path, a non-string branch, an unknown mode, no session/repository).
---@overload fun(path:string, cb:function):integer
---@overload fun(path:string, branch:string?, cb:function):integer
---@param path string
---@param branch string?
---@param mode string?
---@param cb function
---@return integer
function otter.git.worktree_add(path, branch, mode, cb) end

---Prune stale worktree administrative records: directories that are gone
---lose their records, checked-out directories are not touched. cb receives
---the same result table as run_async; returns the job id or 0 (no
---session/repository).
---@param cb function
---@return integer
function otter.git.worktree_prune(cb) end

---Create the tag `name` at HEAD (`git tag -- name`). cb receives the same
---result table as run_async; returns the job id or 0 (a non-string name, no
---session/repository). An empty name, a leading '-' or a control byte is
---refused by the kernel: the callback still runs, with a failed result and no
---process started.
---@param name string
---@param cb function
---@return integer
function otter.git.tag_create(name, cb) end

---Delete the tag `name` (`git tag -d -- name`). cb receives the same result
---table as run_async; returns the job id or 0. A tag that does not exist
---settles non-zero with git's message; an invalid name is refused by the
---kernel without spawning git.
---@param name string
---@param cb function
---@return integer
function otter.git.tag_delete(name, cb) end

---Add the remote `name` with fetch URL `url` (`git remote add -- name url`).
---cb receives the same result table as run_async; returns the job id or 0.
---The kernel refuses an empty name or URL, a leading '-' and any control byte
---(a newline in a URL would split every later `remote -v` record).
---@param name string
---@param url string
---@param cb function
---@return integer
function otter.git.remote_add(name, url, cb) end

---Remove the remote `name` (`git remote remove -- name`). cb receives the
---same result table as run_async; returns the job id or 0.
---@param name string
---@param cb function
---@return integer
function otter.git.remote_remove(name, cb) end

---Fetch from `remote` (`git fetch`), or from git's default remote when
---`remote` is empty or nil. cb receives the same result table as run_async;
---returns the job id or 0. The job runs on the network lane with the 120 s
---network deadline. A non-nil, non-string remote is misuse (one warning, no
---job); the kernel refuses a leading '-' or a control byte without spawning
---git.
---@param remote string?
---@param cb function
---@return integer
function otter.git.fetch(remote, cb) end

---Pull the upstream branch (`git pull --no-edit`; the no-edit guard keeps a
---merge from opening an editor). cb receives the same result table as
---run_async; returns the job id or 0. The job runs on the network lane with
---the 120 s network deadline. A conflicting pull leaves the conflicts in the
---index and worktree for the caller to resolve (merge or rebase, following
---the user's pull.* configuration).
---@param cb function
---@return integer
function otter.git.pull(cb) end

---Push the current branch to `remote` (`git push`), or to git's default
---remote when `remote` is empty or nil. cb receives the same result table as
---run_async; returns the job id or 0. The job runs on the network lane with
---the 120 s network deadline. The same remote validation as fetch applies.
---@param remote string?
---@param cb function
---@return integer
function otter.git.push(remote, cb) end

---Create the branch `name` and check it out (`git checkout -b name`). cb
---receives the same result table as run_async; returns the job id or 0 (a
---non-string name, no session/repository). An empty name, a leading '-' or a
---control byte is refused by the kernel: the callback still runs, with a
---failed result and no process started.
---@param name string
---@param cb function
---@return integer
function otter.git.branch_create(name, cb) end

---Delete the local branch `name` (`git branch -d -- name`, or `-D` when
---`force`). cb receives the same result table as run_async; returns the job id
---or 0. A branch with commits not merged into HEAD is refused without `force`
---(the built-in plugin then offers a second confirmation card); a
---checked-out branch or one used by another worktree is refused by git.
---`force` is an explicit boolean, `nil` meaning false.
---@overload fun(name:string, cb:function):integer
---@param name string
---@param force boolean?
---@param cb function
---@return integer
function otter.git.branch_delete(name, force, cb) end

---Rename the local branch `from` to `to` (`git branch -m -- from to`); works
---on the current branch too. cb receives the same result table as run_async;
---returns the job id or 0. The kernel validates both names, and git refuses an
---existing target name or a branch used by another worktree. The
---`on_git_operation` target is the NEW name.
---@param from string
---@param to string
---@param cb function
---@return integer
function otter.git.branch_rename(from, to, cb) end

---Non-mutating smart-checkout/merge probe (G-L3). `op` is "checkout" or
---"merge". The callback's result code is 0 (clean), 1 (would_overwrite;
---`out` is a NUL-separated list of overlapping paths) or 2
---(worktree_elsewhere; `out` is the worktree path). Any other code is a
---failure carrying git's stderr. Returns the job id or 0.
---@param target string
---@param op string
---@param cb function
---@return integer
function otter.git.would_overwrite(target, op, cb) end

---Stash the worktree changes (`git stash push -u -m message`). cb receives
---the same result table as run_async; returns the job id or 0.
---@param message string
---@param cb function
---@return integer
function otter.git.stash_push(message, cb) end

---Save every dirty file-backed buffer, one write at a time (an untitled
---buffer is skipped). cb receives code 0 when the batch drained, or code 1
---with the failing path in `err`; returns the job id or 0.
---@param cb function
---@return integer
function otter.git.save_all_dirty(cb) end

---Latch every open buffer read-only (on) or restore the prior state (off)
---for the smart checkout/merge window; false on a wrong argument type.
---@param on boolean
---@return boolean
function otter.git.edit_lock(on) end

---Reset HEAD to `oid` (`git reset --soft|--hard <oid>`, the undo/redo
---transport): soft moves HEAD only; hard also discards worktree changes.
---The oid must be 4..64 hex characters; anything else submits no job.
---@param oid string
---@param mode string
---@param cb function
---@return integer
function otter.git.reset(oid, mode, cb) end

---Retarget the status cache TTL (G-L6). `ms` must be an integer number in
---100..60000; ensure_fresh() then refetches only after that window. A wrong
---type or an out-of-range value is false with one warning; false also when
---no git kernel/cache exists (no session, OTTER_NO_GIT).
---@param ms number
---@return boolean
function otter.git.set_status_ttl(ms) end

---Choose how status enumerates untracked paths (G18-EXT5). "normal" reports
---an untracked directory as one "dir/" row; "all" lists every file under it.
---A valid mode also marks the status cache dirty, so the next refresh reads
---the new shape. Any other value or a non-string is false with one warning;
---false also when no git kernel/cache exists (no session, OTTER_NO_GIT).
---@param mode string
---@return boolean
function otter.git.set_untracked_mode(mode) end

---Choose whether History lists HEAD's ancestors only (false, the default) or
---the current HEAD plus every local/remote branch and tag (true: `git log
---HEAD --branches --remotes --tags`; never the reflog, stash, notes, replace
---or bisect WIP). A change invalidates the cached pages and refreshes a
---visible History tab; repeating the current value is a no-op. A non-boolean
---is false with one warning; false also when no git kernel exists (no session,
---OTTER_NO_GIT).
---@param all boolean
---@return boolean
function otter.git.set_history_all(all) end

-- otter.git.menu: the panel's context menu, declarative data (G-V2c-1). The
-- bindings create an empty table on every state build; providers assign
-- per-tab arrays. A right-press over a non-header row builds the active tab's
-- card from this table; the built-in plugin fills only tabs that are still
-- absent, so a user table assigned first replaces a tab wholesale.
--
-- Key = lowercase tab contract name ("status" | "branches" | "tags" |
-- "remotes" | "history" | "stash" | "worktrees"). Every tab that has an
-- assigned array builds a card; a tab with no array builds none.
-- Value = a 1-based array (ipairs order) of tables with a non-empty string
-- `label` and a non-empty string `command`. The command must name a
-- registered otter.command at open time; unknown names are skipped (one log
-- line and one status notice per open) and never shown. At most nine rows
-- render; extras truncate with one warning per second.
-- otter.git.menu = {
--   status = {
--     { label = "Stage",     command = "git_stage" },
--     { label = "Unstage",   command = "git_unstage" },
--     { label = "Discard",   command = "git_discard" },
--     { label = "Open diff", command = "git_panel_open" },
--   },
--   branches = {
--     { label = "Checkout",        command = "git_checkout_branch" },
--     { label = "Merge",           command = "git_merge_branch" },
--     { label = "Rebase onto…",    command = "git_rebase_branch" },
--     { label = "Abort merge",     command = "git_merge_abort" },
--     { label = "Abort rebase",    command = "git_rebase_abort" },
--     { label = "Create branch…",  command = "git_branch_create" },
--     { label = "Rename branch…",  command = "git_branch_rename" },
--     { label = "Delete branch",   command = "git_branch_delete" },
--   },
--   remotes = {
--     { label = "Add remote…",   command = "git_remote_add" },
--     { label = "Remove remote", command = "git_remote_remove" },
--     { label = "Fetch",         command = "git_fetch" },
--     { label = "Pull",          command = "git_pull" },
--     { label = "Push",          command = "git_push" },
--   },
--   history = {
--     { label = "Open commit",        command = "git_panel_open" },
--     { label = "Checkout",           command = "git_history_checkout" },
--     { label = "Copy hash",          command = "git_copy_hash" },
--     { label = "Revert commit",      command = "git_revert_commit" },
--     { label = "Abort revert",       command = "git_revert_abort" },
--     { label = "Cherry-pick commit", command = "git_cherry_pick_commit" },
--     { label = "Abort cherry-pick",  command = "git_cherry_pick_abort" },
--   },
-- }
otter.git.menu = {}

-- otter.git.custom_commands: the declarative custom-command table (G-L4).
-- The bindings create an empty table on every state build; a config assigns
-- it and the git plugin reads it LIVE when the `<leader>g X` picker opens.
--
-- A 1-based array of {name, command, confirm?} tables. `name` and `command`
-- must be non-empty strings; entries are read by their positive integer keys
-- in ascending order (a holey table is not truncated). `confirm` truthy
-- opens a `Run <name>?` card
-- before the shell runs. Any other fields (including a documentation-only
-- `context` list) are ignored: the tokens below substitute inline.
--
-- `command` runs through the platform shell (cmd.exe on Windows, /bin/sh
-- elsewhere) from the repository root, with {{file}} {{line}} {{branch}}
-- {{commit}} {{repo_root}} {{worktree_path}} substituted verbatim (no shell
-- quoting is attempted — quote the tokens yourself). {{commit}}/
-- {{branch}} follow the git panel's History/Branches selection while that
-- tab is active; elsewhere they mean HEAD.
--
-- Malformed entries are skipped with one warning that names them; more than
-- nine valid entries render the first nine, with one warning naming the
-- hidden ones. An empty/missing/non-table value is `No git custom commands`.
-- Success posts the first non-empty output line; a failed exit posts the
-- command's stderr (else stdout), and a timeout posts `<name>: timed out`.
-- otter.git.custom_commands = {
--   { name = "Push with lease", command = "git push --force-with-lease",
--     confirm = true },
--   { name = "Open in GitHub", command = "gh browse {{file}}" },
-- }
otter.git.custom_commands = {}

-- otter.git.undo_mode: how the built-in `git_undo` / `git_redo` commands
-- move HEAD (G-L5). Read LIVE on every undo/redo, so a config reload changes
-- the behaviour. "soft" (the default and every other value) runs
-- `git reset --soft` and keeps the index and worktree bytes; "hard" runs
-- `git reset --hard` only after a two-action `Reset --hard to <short>?
-- Uncommitted changes will be lost.` card (Reset / Cancel) plus a second
-- read-only check. The card also gates redo.
--
-- The stacks are session state in the git plugin (depth 100, oldest
-- dropped): they record Otter's own write flows — HEAD moves from commit,
-- the smart checkout/merge success paths and stash pop/apply/drop (a stash
-- write usually leaves HEAD unchanged, so it records nothing) — plus the
-- worktree add/remove pair, which moves no HEAD: undo removes an added
-- worktree or re-adds a removed one at the same path and branch; undoing an
-- add whose worktree is dirty or unpushed first asks through a `Remove
-- worktree <path> anyway?` card (the undo latch is released while the card
-- sits, so a dismissal never wedges it; Force re-takes it). Command-line git
-- usage is invisible.
-- `<leader>g u` / `<leader>g U` run `git_undo` / `git_redo`; an empty stack
-- warns `Nothing to undo` / `Nothing to redo`. A workspace switch keeps the
-- Lua state, so a record whose stored repository root no longer matches
-- clears both stacks with `History cleared: workspace changed`. Undo also
-- refuses on a read-only instance (`Read-only instance`) like every other
-- write command.
--
-- The stacks die with the Lua state on a script reload: that is the session
-- scope. otter.git.undo_mode = "soft"
otter.git.undo_mode = "soft"

-- otter.git.config: the live declarative configuration table (G-L6). The
-- bindings create an empty table on every state build; the built-in plugin
-- reads these fields at use time, so a plain assignment takes effect on the
-- next action (no reload). A missing section or a wrong-typed field falls
-- back to its default.
--
-- smart.stash_prefix (string, default "otter-smart-checkout"): the message
-- of the entry the smart checkout/merge flow pushes.
-- commit.template (string, default ""): the initial text of the `git_commit`
-- prompt.
-- status.ttl_ms (number 100..60000): applied through set_status_ttl when an
-- on_git_repo/on_git_status emission runs and the value changed; it is the
-- cadence of a status refetch.
-- status.untracked ("normal"|"all", default "normal"): applied through
-- set_untracked_mode when an on_git_repo/on_git_status emission runs and the
-- value changed. "normal" aggregates an untracked directory into one
-- "dir/" row; "all" lists every file under it.
-- history.all (boolean, default false): applied through set_history_all when
-- an on_git_repo/on_git_status emission runs and the value changed; true
-- lists the current HEAD plus every local/remote branch and tag
-- (`git log HEAD --branches --remotes --tags`; no reflog, stash or notes),
-- false only HEAD's ancestors.
-- undo.mode ("soft"|"hard", default "soft"): "hard" opts into the reset
-- confirmation card; nil falls back to otter.git.undo_mode.
-- conflict.auto_open (boolean, default true): a merge or stash-pop conflict
-- opens its first openable conflicted file; false leaves the focus alone.
-- otter.git.config = {
--   smart = { stash_prefix = "otter-smart-checkout" },
--   commit = { template = "" },
--   status = { ttl_ms = 5000, untracked = "normal" },
--   history = { all = false },
--   undo = { mode = "soft" },
--   conflict = { auto_open = true },
-- }
otter.git.config = {}

-- otter.git.panel: how the git panel (Status / Branches / Tags / Remotes /
-- History / Stash / Worktrees) docks and orders its strip (G18-EXT4). The
-- bindings create an empty table on every state build and the App reads it
-- when the panel shows: a change made while the panel is visible takes
-- effect on the next show/toggle (hide and show again). A wrong-typed or
-- unknown field falls back to its default.
--
-- position ("left"|"right"|"bottom", default "left"): the docking side.
-- "left" sits after the file sidebar (or at the left edge) at full height;
-- "right" ends the top-level row at full height; "bottom" spans the full
-- width below the editor tree.
-- tab_order (array of contract names, default the shipped order): permutes
-- the strip. Valid names are "status", "branches", "tags", "remotes",
-- "history", "stash", "worktrees"; duplicates and unknown names are
-- dropped, and names the list omits follow in the shipped order. The active
-- tab is tracked by identity, so a reorder never retargets it.
-- default_tab (contract name, default "status"): the tab a fresh panel
-- starts on. Only an exact contract name is accepted; a wrong type or typo
-- keeps "status". It applies on the first show only, so a tab the user
-- switches to later is not reset; if the configured tab is not enabled, the
-- panel starts on Status when enabled, else the first enabled tab. A panel
-- destroyed and recreated (Lua reload, otter.panel rebuild) is fresh, so
-- default_tab applies again.
-- tabs_enabled (array of contract names, default all seven): limits the
-- strip to these tabs. Unknown names and duplicates are dropped, and the
-- enabled tabs keep their tab_order sequence; an absent, empty or fully
-- invalid array enables every tab (the strip is never empty). A config
-- change that disables the active tab moves the panel to default_tab when
-- it is enabled, else the first enabled tab.
-- collapse_on_conflict (boolean, default true): while the panel is visible
-- and the status snapshot carries an unmerged row, the panel shrinks to the
-- minimum share once (a live seam drag defers it, and a manual resize while
-- conflicts remain is left alone); the first snapshot without unmerged rows
-- restores the share the panel held before the collapse.
-- otter.git.panel = {
--   position = "left",
--   tab_order = { "status", "branches", "tags", "remotes",
--                 "history", "stash", "worktrees" },
--   default_tab = "status",
--   tabs_enabled = { "status", "branches", "tags", "remotes",
--                    "history", "stash", "worktrees" },
--   collapse_on_conflict = true,
-- }
otter.git.panel = {}

-- Git hooks (emitted by the built-in plugin on the main thread): on_git_repo
-- and on_git_status carry the repository-root/snapshot lifecycle.
-- on_git_operation fires after an Otter-initiated write succeeds with
-- {op = "stage"|"unstage"|"commit"|"checkout"|"merge"|"rebase"|"revert"|"cherry_pick"|
-- "stash_pop"|"stash_apply"|"stash_drop"|"worktree_add"|"worktree_prune"|
-- "worktree_remove"|"worktree_lock"|"worktree_unlock"|"worktree_move"|
-- "worktree_repair"|"tag_create"|"tag_delete"|"remote_add"|"remote_remove"|
-- "branch_create"|"branch_delete"|"branch_rename"|"fetch"|"pull"|"push"|
-- "undo"|"redo", target = string} ("" when the operation has no single
-- target; op="checkout" targets the branch name for a smart checkout and the
-- 7-char oid for a History checkout; fetch/push target the remote ("" for the
-- default) and pull targets ""). on_git_conflict fires when a smart
-- merge, a rebase, a
-- single-commit revert, a cherry-pick, a stash pop or a stash apply leaves
-- conflicts with
-- {op = "merge"|"rebase"|"revert"|"cherry_pick"|"stash_pop"|"stash_apply"|
-- "pull", target = string, out = string} (the command output that named the
-- conflict).

-- otter.prompt: the generic redirect text prompt (G-L2). The callbacks stay
-- protected Lua functions held by the dialog; on_submit receives the final
-- line (possibly empty).

---Open a text prompt titled `title`. Enter calls on_submit with the typed
---line; Esc/cancel calls opts.on_cancel when set. opts = {initial = string,
---on_cancel = function}. False with one warning without an editor session.
---@param title string
---@param on_submit function
---@param opts table? -- { initial = string?, on_cancel = function? }
---@return boolean
function otter.prompt.ask(title, on_submit, opts) end

-- otter.command: the command registry (names resolve to opaque ids).

---@param name string
---@param spec table -- {handler = function|string, description = string?, visible_in_which_key = boolean?}
function otter.command.register(name, spec) end

---Runs a command by name or id; false when it does not resolve.
---@param name_or_id string|integer
---@return boolean
function otter.command.execute(name_or_id) end

---Removes a command (its keymap rows go with it).
---@param name_or_id string|integer
function otter.command.unregister(name_or_id) end

---The opaque id of a registered command, nil when unknown.
---@param name string
---@return integer?
function otter.command.find_by_name(name) end

---The visible commands as a name-keyed table.
---@return table
function otter.command.list() end

-- otter.config: the engine's key-value store (per session).

---@param key string
---@param value any
function otter.config.set(key, value) end

---The value, or default when unset.
---@param key string
---@param default any?
---@return any
function otter.config.get(key, default) end

---@param key string
---@return boolean
function otter.config.has(key) end

function otter.config.clear() end

-- otter._internal: test/CI surface (not part of the user API).

---The API manifest: {name, params, returns} rows in registration order.
---@return table
function otter._internal.api_manifest() end

---The focused document as a doc object, nil when none.
---@return otter.doc?
function otter._internal.focused_doc() end

---The active plugin owner ("" for host code).
---@return string
function otter._internal.owner() end

---The active plugin owner, named for management diagnostics (same value).
---@return string
function otter._internal.current_plugin() end

---Reports a rule's failure from the rule driver (the render chain).
---@param name string
---@param phase string
---@param detail string
function otter._internal.rule_error(name, phase, detail) end

---The rule registry as a name-keyed table.
---@return table
function otter._internal.rules() end

---Runs the visible-range rules once (the rule driver's entry).
---@param first_byte integer
---@param last_byte integer
function otter._internal.run_all_rules(first_byte, last_byte) end

-- otter.event: hook registration (ruling 4; boolean false stops
-- propagation, mergeable hooks fire once per frame).

---@param name string
---@param fn function
function otter.event.on(name, fn) end

---Removes every handler of the event.
---@param name string
function otter.event.off(name) end

-- otter.hook: the same hook surface as otter.event, plus mode-scoped
-- registration and a Lua-side emitter (ruling 4: returning boolean false
-- stops propagation; mergeable hooks fire once per frame without args).

---Registers a hook callback at the global point or one mode layer.
---@param name string
---@param fn function
---@param opts table? -- {mode = string?}
function otter.hook.add(name, fn, opts) end

---Removes the first matching registration; false when nothing matched.
---@param name string
---@param fn function
---@param opts table? -- { mode: string? }
---@return boolean
function otter.hook.remove(name, fn, opts) end

---Removes every registration of one event name, all modes.
---@param name string
function otter.hook.clear(name) end

---Emits a hook through the same dispatcher the engine uses.
---@param name string
---@param payload any?
---@return boolean
function otter.hook.emit(name, payload) end

-- otter.key: key parsing, formatting, aliases, the leader key.

---@param name string
---@param expansion string
---@param opts table? -- {override = boolean?}
function otter.key.alias(name, expansion, opts) end

---@param name string
function otter.key.unalias(name) end

---The alias table as name -> expanded sequence string.
---@return table
function otter.key.aliases() end

---@param key string
function otter.key.set_leader(key) end

---The leader key, formatted ("<space>" by default).
---@return string
function otter.key.leader() end

---Parses "ctrl-x ctrl-s" into a sequence table.
---@param seq string
---@return table
function otter.key.parse(seq) end

---Formats one key name canonically.
---@param key string
---@return string
function otter.key.format(key) end

---Formats a sequence string canonically.
---@param seq string
---@return string
function otter.key.format_seq(seq) end

-- otter.keymap: the base keymap.

---@param seq string|table -- "ctrl-x ctrl-s" or a nested binding table
---@param command (string|function|{fn:function,description?:string,visible_in_mx?:boolean})?
function otter.keymap.bind(seq, command) end

---@param seq string
function otter.keymap.unbind(seq) end

function otter.keymap.clear() end

---The command id a sequence resolves to, nil when unbound.
---@param seq string
---@return integer?
function otter.keymap.lookup(seq) end

---The bindings as a canonical-sequence -> command name table.
---@return table
function otter.keymap.bindings() end

---@param enabled boolean
---@param delay integer?
function otter.keymap.set_which_key(enabled, delay) end

-- otter.language: runtime tree-sitter grammars (compiled in the
-- background from a user checkout; on_language_loaded fires on success).

---@param name string
---@param spec table -- { source: string, highlights: string?, extensions: string[] }
function otter.language.register(name, spec) end

-- otter.log: the editor's logger.
---@param message string
function otter.log.info(message) end
---@param message string
function otter.log.warning(message) end
---@param message string
function otter.log.error(message) end
---@param message string
function otter.log.debug(message) end

-- otter.lsp: language servers (built-ins: clangd, pyright,
-- rust-analyzer, lua-language-server) and diagnostics. `extensions` match
-- by suffix; `filenames` are exact basenames and `patterns` glob paths
-- ("xmake/**", "*.gen.lua"); both outrank extension matching, filenames
-- first.

---@param name string
---@param spec table -- {language_id?, command?, extensions = {".x"}?, filenames = {"xmake.lua"}?, patterns = {"xmake/**"}?, args = {"--x"}?}
function otter.lsp.register_server(name, spec) end

---The server handling a path, nil when none matches.
---@param path string
---@return string?
function otter.lsp.client_for(path) end

---The diagnostics of a path as a list of tables.
---@param path string
---@return table
function otter.lsp.diagnostics(path) end

---Error-severity diagnostic count for a path.
---@param path string
---@return integer
function otter.lsp.error_count(path) end

---Warning-severity diagnostic count for a path.
---@param path string
---@return integer
function otter.lsp.warning_count(path) end

---Rename the symbol at the cursor (opens the gR confirmation band).
---@param new_name string
function otter.lsp.rename(new_name) end

---Format the document, or the primary selection when one is active.
function otter.lsp.format() end

---Show the code actions available at the cursor/selection.
function otter.lsp.code_action() end

---Show signature help at the cursor.
function otter.lsp.signature_help() end

-- otter.macro: record raw key/text input and replay it by name. Recording
-- captures what the user typed, not the commands those keys ran, so replay
-- is state-sensitive exactly like a Vim register macro.

---Start recording into a named macro (empty = "default").
---@param name string
function otter.macro.start_recording(name) end

---Stop the current recording.
function otter.macro.stop_recording() end

---Play a macro by name (empty = the most recent one); true when it started.
---@param name string
---@param repeat integer
---@return boolean
function otter.macro.play(name, repeat) end

---The recorded macro names.
---@return table
function otter.macro.list() end

---Drop every macro.
function otter.macro.clear() end

---Whether a macro is currently being recorded.
---@return boolean
function otter.macro.is_recording() end

-- otter.mode: mode registration (ruling 5).

---@param name string
---@param spec table -- {type = "major"|"minor", extensions = {".x"}?, requires = {}?, keys = {}?, auto_enable/setup/teardown/enable_fn/disable_fn = function?}
function otter.mode.define(name, spec) end

-- otter.mx: the M-x echo line.
---@param filter function -- function(query, all) -> list
function otter.mx.set_filter(filter) end
---@param count integer
function otter.mx.set_max_visible(count) end

-- otter.plugin: lazy plugin machinery (ruling 16).

---Declares the file's plugin attributes (triggers present = lazy).
---@param spec table -- { priority: integer?, for: string[]?, on: string[]?, cmd: string[]?, keys: string[]?, requires: string[]? }
function otter.plugin.define(spec) end

---The user escape hatch: loads a pending plugin right now.
---@param name string
---@return boolean
function otter.plugin.load(name) end

---Every discovered plugin (the same rows as otter.plugins.all).
---@return table
function otter.plugin.list() end

---One plugin by owner id or by name; nil when no such row exists.
---@param id_or_name string
---@return table?
function otter.plugin.info(id_or_name) end

---Enable/disable a user/workspace plugin. Host, builtin units and init.lua
---only; a plugin cannot toggle itself. Persists plugins.json.
---@param id string
---@param enabled boolean
---@return boolean
function otter.plugin.set_enabled(id, enabled) end

---Request a wholesale Lua reload at the next tick. Host, builtin units and
---init.lua only (a reload from inside a plugin's own load would loop).
---@return boolean
function otter.plugin.reload() end

---Whether the workspace root is trusted for plugin discovery.
---@param root string?
---@return boolean
function otter.plugin.workspace_trusted(root) end

---Trust a workspace root and reload when it is the active workspace.
---@param root string?
---@return boolean
function otter.plugin.trust_workspace(root) end

---Install a plugin from a local path into the user plugin directory.
---Accepts a plugin directory or a single .lua file. Host, builtin units
---and init.lua only; reloads on success.
---@param source string
---@param overwrite boolean?
---@return boolean
function otter.plugin.install(source, overwrite) end

---Remove a user-installed plugin by its `user-plugin:<name>` id.
---Host, builtin units and init.lua only; reloads on success.
---@param id string
---@return boolean
function otter.plugin.remove(id) end

-- otter.plugins: the read-only plugin catalog (phase 20).

---Every discovered Lua unit with its root, state and declared permissions.
---@return table
function otter.plugins.all() end

---The number of pending (not yet loaded) plugins.
---@return integer
function otter.plugins.pending_count() end

---Enable a user/workspace plugin (builtin units are not toggleable).
---@param id string
---@return boolean
function otter.plugins.enable(id) end

---Disable a user/workspace plugin (the next load_all skips it).
---@param id string
---@return boolean
function otter.plugins.disable(id) end

-- otter.properties: rule-span admission (ruling 3: render phase only).
---@param start integer
---@param finish integer
---@param face string
---@param rule_name string?
function otter.properties.add(start, finish, face, rule_name) end

-- otter.rules: read-only render rules (rulings 2/3).

---@param name string
---@param spec table -- {match = fun(text: string): iterator|true|nil, apply = fun(m: any, line_start: integer, rule_name: string, text: string), scope = "line"|"buffer", language = string|{}?, modes = string|{}?, order = integer?}
function otter.rules.register(name, spec) end

---@param name string
---@return boolean
function otter.rules.unregister(name) end
---@param name string
---@return boolean
function otter.rules.enable(name) end
---@param name string
---@return boolean
function otter.rules.disable(name) end

---The rules as a name-keyed table.
---@return table
function otter.rules.list() end

-- otter.slot: the editor ask-points (ruling 13): indent.compute,
-- format.before_save, statusline.render, hover.content, tabbar.render,
-- filetree.render.
-- tabbar.render(info: otter.tab.info, index: integer) -> string?: called
-- per visible tab per bar rebuild; a non-empty string answer replaces
-- ONLY the built-in label text (the bar re-measures the width from the
-- final text, so the x zone, the ellipsis and the click zones stay
-- aligned), ""/nil/an error keeps it. The info table is the same row
-- shape otter.tab.list() carries — one App producer (§5.2/§7).
-- filetree.render(row: otter.filetree.row, index: integer) -> string?:
-- called per drawn row during the file tree's render pass (≤ viewport
-- rows, never the whole tree); a non-empty string answer replaces ONLY
-- the row's name text (truncation is re-fit from the final text),
-- ""/nil/an error keeps it. The row is one flat table, field-identical
-- to what the click resolves — index is the row's position in the
-- visible list, the same index the click path uses.
---@class otter.filetree.row
---@field index integer 0-based position in the visible list (the same index the click resolves)
---@field path string absolute node path
---@field name string the built-in row label
---@field is_dir boolean
---@field is_symlink boolean
---@field expanded boolean
---@field selected boolean
---@field depth integer components below the tree root (0 = top level)

---@param name string
---@param fn function
---@param opts table? -- {mode = string?} targets one mode's layer
function otter.slot.register(name, fn, opts) end

---@param name string
---@param opts table? -- {mode = string?}
function otter.slot.unregister(name, opts) end

-- otter.state: editing states (the modal layers).

---@param name string
---@param spec table -- {display_name = string?, text_input = "normal"|"swallow"?, plus binding fields}
function otter.state.define(name, spec) end

---@param name string|nil -- nil returns to the base state
function otter.state.switch(name) end

---@param name string
function otter.state.remove(name) end

---The active state's name, nil when none is active.
---@return string?
function otter.state.current() end

---The states as a name-keyed table.
---@return table
function otter.state.list() end

---@param name string
---@param spec table
function otter.state.keys(name, spec) end

---@param name string
---@param seq string
function otter.state.unbind(name, seq) end

---Milliseconds since an arbitrary epoch (monotonic).
---@return integer
function otter.time.now_ms() end

---The visible syntax spans of the focused document as {start, finish,
---scope} rows.
---@param start integer
---@param finish integer
---@return table
function otter.ts.spans(start, finish) end

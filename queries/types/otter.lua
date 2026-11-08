---@meta
-- otter.lua: the LuaLS type definitions for the Otter editor scripting
-- API (batch C3). Ships next to the executable under queries/types/ and
-- reaches lua-language-server through its --doc argument; the one file
-- is the whole type surface, kept in lockstep with the C++ bindings by
-- the CI consistency test in test_script (declaration names extracted
-- from this text vs the runtime api manifest).
--
-- Notes for maintainers:
--   * every API function keeps the two-line shape: ---@param comment
--     block, then a one-line declaration (dotted name + parameter list
--     + empty body). The CI check extracts exactly that shape.
--   * doc objects are userdata: their methods live on the class below
--     and stay OFF the dotted surface (the manifest records them as
--     doc:method rows, which the CI check skips).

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

---The active editing state name (normal/insert/...); nil when none.
---@return string?
function otter.editor.mode() end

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
---@param opts table? -- {mode = string?}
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
---@param command (string|function)?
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
---@param spec table -- {source = dir-with-src/parser.c, highlights = query-file?, extensions = {".x"}}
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
-- rust-analyzer, lua-language-server) and diagnostics.

---@param name string
---@param spec table -- {language_id = string?, command = string?, extensions = {".x"}, args = {"--x"}?}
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
---@param spec table -- {priority = integer?, for = {}?, on = {}?, cmd = {}?, keys = {}?, requires = {}?}
function otter.plugin.define(spec) end

---The user escape hatch: loads a pending plugin right now.
---@param name string
---@return boolean
function otter.plugin.load(name) end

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
-- format.before_save, statusline.render, hover.content.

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

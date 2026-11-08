-- Otter's built-in Markdown mode: the major mode for *.md / *.markdown.
-- Ships as a built-in asset next to the executable (modes/markdown.lua);
-- the loader runs modes/*.lua right after the built-in modal plugin, so
-- a user config can override everything written here.
--
-- Highlighting is rule-based (no tree-sitter grammar ships with the
-- editor): each rule scans one line and paints spans through
-- otter.properties.add. Rules carry `language = "markdown"`, so the
-- engine only runs them while a Markdown document is focused. `match`
-- answers `true` (apply once for the line) and the driver hands `apply`
-- the line text, so a rule never re-reads or re-scans the buffer.
--
-- Registered at load time, not in `setup`: opening a second Markdown
-- document would re-register the same names (the registry warns about
-- redefinitions), and the language filter already scopes them to this
-- major mode.

local shared = otter._shared

otter.command.register("markdown-toggle-checkbox", {
    description = "Toggle the [ ] checkbox on the current line",
    category = "markdown",
    handler = shared.toggle_checkbox,
})

-- -- highlight rules ---------------------------------------------------------
-- Order matters for overlaps: rules run in (order, name) order and, at
-- equal priority, the later span wins. Code and links therefore come
-- after emphasis so their faces cover markers inside them.

-- ATX headings: "#" runs as a keyword, the title as a type.
otter.rules.register("markdown.heading", {
    language = "markdown",
    order = 10,
    match = function(text)
        if text:find("^%s*#+%s") or text:find("^%s*#+%s*$") then
            return true
        end
        return nil
    end,
    apply = function(_m, line_start, _name, text)
        local indent, hashes, rest = text:match("^(%s*)(#+)(.*)$")
        if not hashes then
            return
        end
        local base = line_start + #indent
        local stop = base + #hashes
        otter.properties.add(base, stop, "keyword")
        local lead = #(rest:match("^%s*") or "")
        local title = stop + lead
        local trimmed = (text:gsub("%s+$", ""))
        if line_start + #trimmed > title then
            otter.properties.add(title, line_start + #trimmed, "type")
        end
    end,
})

-- Block quotes: the ">" run plus its trailing space read as a comment.
otter.rules.register("markdown.quote", {
    language = "markdown",
    order = 12,
    match = function(text)
        if text:find("^%s*>") then
            return true
        end
        return nil
    end,
    apply = function(_m, line_start, _name, text)
        local indent, marks = text:match("^(%s*)(>+%s?)")
        if not marks then
            return
        end
        local base = line_start + #indent
        otter.properties.add(base, base + #marks, "comment")
    end,
})

shared.list_rule("markdown.list", "markdown", 14, true)

-- Fenced code markers: the fence ticks as a string, the info word as a
-- type. Fence *contents* stay uncoloured (a stateless line rule cannot
-- know whether a line sits inside a fence).
otter.rules.register("markdown.fence", {
    language = "markdown",
    order = 16,
    match = function(text)
        if text:find("^%s*```") then
            return true
        end
        return nil
    end,
    apply = function(_m, line_start, _name, text)
        local indent, ticks, info = text:match("^(%s*)(```+)(.-)$")
        if not ticks then
            return
        end
        local base = line_start + #indent
        otter.properties.add(base, base + #ticks, "string")
        local word = info:match("^%s*(%S+)")
        if word then
            local from = base + #ticks + #(info:match("^%s*") or "")
            otter.properties.add(from, from + #word, "type")
        end
    end,
})

-- Thematic breaks: three or more -, * or _ on their own line.
otter.rules.register("markdown.rule", {
    language = "markdown",
    order = 18,
    match = function(text)
        if text:find("^%s*%-%-%-+%s*$") or text:find("^%s*%*%*%*+%s*$")
            or text:find("^%s*___+%s*$") then
            return true
        end
        return nil
    end,
    apply = function(_m, line_start, _name, text)
        local from, to = text:find("%-%-%-+")
        if not from then
            from, to = text:find("%*%*%*+")
        end
        if not from then
            from, to = text:find("___+")
        end
        if not from then
            return
        end
        otter.properties.add(line_start + from - 1, line_start + to,
                             "comment")
    end,
})

-- Emphasis helpers are module-scope: the rule runs for every visible line
-- every frame, so it must not allocate closures or one-byte substrings.
local function add_span(line_start, from, finish, face)
    otter.properties.add(line_start + from - 1, line_start + finish, face)
end

-- True when `pos` (1-based) holds a word character.
local function word_at(text, pos)
    return pos >= 1 and pos <= #text and text:find("%w", pos) == pos
end

local function scan(text, line_start, pattern, face, guard)
    local init = 1
    while true do
        local from, finish = text:find(pattern, init)
        if not from then
            return
        end
        if not guard or guard(text, from, finish) then
            add_span(line_start, from, finish, face)
        end
        init = finish + 1
    end
end

local function not_star(text, from)
    return from == 1 or text:byte(from - 1) ~= 42 -- '*'
end

local function underscore_bounded(text, from, finish)
    return (from == 1 or text:byte(from - 1) ~= 95) -- '_'
        and not word_at(text, from - 1) and not word_at(text, finish + 1)
end

-- Emphasis: **bold** / __bold__ as type, *italic* / _italic_ as
-- operator, ~~strike~~ as comment. The guards keep the inner match of
-- **bold** from also painting as italic.
otter.rules.register("markdown.emphasis", {
    language = "markdown",
    order = 20,
    match = function(text)
        if text:find("[%*_~]") then
            return true
        end
        return nil
    end,
    apply = function(_m, line_start, _name, text)
        scan(text, line_start, "%*%*(.-)%*%*", "type")
        scan(text, line_start, "__(.-)__", "type")
        scan(text, line_start, "~~(.-)~~", "comment")
        -- Single delimiters, but not the halves of a doubled run. A
        -- leading "*" is no bullet here: a bullet must be followed by a
        -- space, and this pattern requires a non-space body.
        scan(text, line_start, "%*([^%s%*][^%*]-)%*", "operator", not_star)
        scan(text, line_start, "_([^%s_][^_]-)_", "operator",
             underscore_bounded)
    end,
})

-- Inline code spans: a run of backticks closes with the same run length.
otter.rules.register("markdown.code", {
    language = "markdown",
    order = 30,
    match = function(text)
        if text:find("`") then
            return true
        end
        return nil
    end,
    apply = function(_m, line_start, _name, text)
        local from = 1
        while true do
            local open, open_end = text:find("`+", from)
            if not open then
                break
            end
            local ticks = text:sub(open, open_end)
            local close, close_end = text:find(ticks, open_end + 1, true)
            if not close then
                break
            end
            otter.properties.add(line_start + open - 1,
                                 line_start + close_end, "string")
            from = close_end + 1
        end
    end,
})

-- Links and images: the label as a function, the target as a string.
otter.rules.register("markdown.link", {
    language = "markdown",
    order = 40,
    match = function(text)
        if text:find("%]%(") then
            return true
        end
        return nil
    end,
    apply = function(_m, line_start, _name, text)
        local from = 1
        while true do
            local _, _, open, label, url =
                text:find("()%[([^%]]*)%]%(([^%)]*)%)", from)
            if not open then
                break
            end
            local label_from = open + 1
            if #label > 0 then
                otter.properties.add(line_start + label_from - 1,
                                     line_start + label_from + #label - 1,
                                     "function")
            end
            local url_from = label_from + #label + 2
            if #url > 0 then
                otter.properties.add(line_start + url_from - 1,
                                     line_start + url_from + #url - 1,
                                     "string")
            end
            from = url_from + #url + 1
        end
    end,
})

-- Task-list checkboxes: "[ ]" as constant, "[x]" as comment. Only the
-- box that opens a list item counts, so "[x](url)" link labels stay
-- plain.
otter.rules.register("markdown.checkbox", {
    language = "markdown",
    order = 50,
    match = function(text)
        if text:find("^%s*[-%*+]%s+%[[ xX]%]") then
            return true
        end
        return nil
    end,
    apply = function(_m, line_start, _name, text)
        local indent, bullet, box =
            text:match("^(%s*)([-%*+]%s+)(%[[ xX]%])")
        if not box then
            return
        end
        local base = line_start + #indent + #bullet
        otter.properties.add(base, base + #box,
                             box:sub(2, 2) == " " and "constant" or "comment")
    end,
})

shared.table_rule("markdown.table", "markdown", 55)

-- -- mode --------------------------------------------------------------------

otter.mode.define("markdown", {
    type = "major",
    extensions = { ".md", ".markdown" },
    keys = {
        ["<leader> m c"] = "markdown-toggle-checkbox",
    },
})

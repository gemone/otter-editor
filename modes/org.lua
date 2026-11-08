-- Otter's built-in Org mode: the major mode for *.org documents. Ships as
-- a built-in asset next to the executable (modes/org.lua); the loader
-- runs modes/*.lua right after the built-in modal plugin, so a user
-- config can override everything written here.
--
-- Highlighting is rule-based (no tree-sitter grammar ships with the
-- editor): every rule scans one line, carries `language = "org"`, and
-- paints spans through otter.properties.add. `match` answers `true`
-- (apply once for the line) and the driver hands `apply` the line text,
-- so a rule never re-reads or re-scans the buffer.
--
-- Registered at load time, not in `setup`: opening a second Org
-- document must not re-register the same rule names.

local shared = otter._shared

-- The heading keywords the TODO cycle walks. `org.todo_keywords` may
-- override the list (the last entry is the "done" face). Read lazily on
-- the first apply — after the user init.lua has run — and kept for the
-- session.
local kDefaultTodoKeywords = { "TODO", "NEXT", "DONE" }
local todo_keywords_cache = nil

local function todo_keywords()
    if todo_keywords_cache == nil then
        local configured = otter.config.get("org.todo_keywords")
        if type(configured) == "table" and #configured > 0 then
            todo_keywords_cache = configured
        else
            todo_keywords_cache = kDefaultTodoKeywords
        end
    end
    return todo_keywords_cache
end

local function keyword_index(word, keywords)
    for i, keyword in ipairs(keywords) do
        if keyword == word then
            return i
        end
    end
    return nil
end

-- True when `pos` (1-based) holds a word character.
local function word_at(text, pos)
    return pos >= 1 and pos <= #text and text:find("%w", pos) == pos
end

-- -- commands ---------------------------------------------------------------

-- Cycles the headline keyword: none -> TODO -> NEXT -> DONE -> none.
local function todo_cycle()
    local doc = otter.editor.focused_doc()
    if not doc then
        return
    end
    local line = doc:line_of_offset(otter.editor.caret())
    local text = doc:line(line)
    local indent, stars, rest = text:match("^(%s*)(%*+)(.*)$")
    if not stars then
        return
    end
    local lead = #(rest:match("^%s*") or "")
    local at = doc:line_start_byte(line) + #indent + #stars + lead
    local body = rest:sub(lead + 1)
    local keywords = todo_keywords()
    local word = body:match("^(%S+)")
    local index = word and keyword_index(word, keywords) or nil

    if not index then
        -- No keyword yet: add one after the stars (keeping the org
        -- headline's mandatory space).
        local prefix = lead > 0 and "" or " "
        local suffix = body ~= "" and " " or ""
        doc:insert(at, prefix .. keywords[1] .. suffix)
        return
    end
    if index == #keywords then
        -- The last keyword cycles out: drop it and the space after it.
        local gap = body:match("^%S+(%s+)")
        doc:erase(at, #word + (gap and #gap or 0))
        return
    end
    doc:erase(at, #word)
    doc:insert(at, keywords[index + 1])
end

otter.command.register("org-todo-cycle", {
    description = "Cycle the TODO keyword of the current heading",
    category = "org",
    handler = todo_cycle,
})

otter.command.register("org-toggle-checkbox", {
    description = "Toggle the [ ] checkbox on the current line",
    category = "org",
    handler = shared.toggle_checkbox,
})

-- -- highlight rules ---------------------------------------------------------
-- Rules run in (order, name) order; at equal priority the later span
-- wins, so links and emphasis land on top of heading/list colours.

-- Headlines: the star run as a keyword, the title as a type, and the
-- leading TODO keyword in its state face.
otter.rules.register("org.heading", {
    language = "org",
    order = 10,
    match = function(text)
        if text:find("^%s*%*+%s") then
            return true
        end
        return nil
    end,
    apply = function(_m, line_start, _name, text)
        local indent, stars, rest = text:match("^(%s*)(%*+)(.*)$")
        if not stars then
            return
        end
        local base = line_start + #indent
        local stop = base + #stars
        otter.properties.add(base, stop, "keyword")

        local lead = #(rest:match("^%s*") or "")
        local body_at = stop + lead
        local trimmed = (text:gsub("%s+$", ""))
        if line_start + #trimmed > body_at then
            otter.properties.add(body_at, line_start + #trimmed, "type")
        end

        local body = rest:sub(lead + 1)
        local word = body:match("^(%S+)")
        local keywords = todo_keywords()
        if word and keyword_index(word, keywords) then
            otter.properties.add(body_at, body_at + #word,
                                 word == keywords[#keywords] and "comment"
                                     or "constant")
        end
    end,
})

-- "#+TITLE: ..." style keywords: the key as a keyword, the value as a
-- string.
otter.rules.register("org.keyword", {
    language = "org",
    order = 12,
    match = function(text)
        if text:find("^%s*#%+%w+[%w_]*:") then
            return true
        end
        return nil
    end,
    apply = function(_m, line_start, _name, text)
        local from, to = text:find("^%s*#%+%w+[%w_]*:")
        if not from then
            return
        end
        otter.properties.add(line_start + from - 1, line_start + to, "keyword")
        local value_from = text:find("%S", to + 1)
        if value_from then
            local value_text = text:sub(value_from):gsub("%s+$", "")
            otter.properties.add(line_start + value_from - 1,
                                 line_start + value_from - 1 + #value_text,
                                 "string")
        end
    end,
})

-- Drawers: :PROPERTIES:, :END:, :LOGBOOK: and friends.
otter.rules.register("org.drawer", {
    language = "org",
    order = 14,
    match = function(text)
        if text:find("^%s*:[-%w_]+:%s*$") then
            return true
        end
        return nil
    end,
    apply = function(_m, line_start, _name, text)
        local indent, drawer = text:match("^(%s*)(:[-%w_]+:)")
        if not drawer then
            return
        end
        local base = line_start + #indent
        otter.properties.add(base, base + #drawer, "comment")
    end,
})

shared.list_rule("org.list", "org", 16, false)

-- Checkboxes: "[ ]" as constant, "[x]" and "[-]" as comment. Only the
-- box that opens a list item counts.
otter.rules.register("org.checkbox", {
    language = "org",
    order = 18,
    match = function(text)
        if text:find("^%s*[-+]%s+%[[ xX%-]%]")
            or text:find("^%s*%d+[%)%.]%s+%[[ xX%-]%]") then
            return true
        end
        return nil
    end,
    apply = function(_m, line_start, _name, text)
        local indent, marks, box =
            text:match("^(%s*)([-+]%s+)(%[[ xX%-]%])")
        if not box then
            indent, marks, box =
                text:match("^(%s*)(%d+[%)%.]%s+)(%[[ xX%-]%])")
        end
        if not box then
            return
        end
        local base = line_start + #indent + #marks
        otter.properties.add(base, base + #box,
                             box:sub(2, 2) == " " and "constant" or "comment")
    end,
})

-- Emphasis: *bold* type, /italic/ operator, _underline_ function,
-- =verbatim= and ~code~ string, +strike+ comment. A marker only counts
-- at a word boundary, so snake_case and paths stay plain. The patterns
-- and faces are built once at load: the rule runs for every visible line
-- every frame.
local kEmphasis = {
    { pattern = "%*([^%s%*][^%*]-)%*", face = "type" },
    { pattern = "/([^%s/][^/]-)/", face = "operator" },
    { pattern = "_([^%s_][^_]-)_", face = "function" },
    { pattern = "=([^%s=][^=]-)=", face = "string" },
    { pattern = "~([^%s~][^~]-)~", face = "string" },
    { pattern = "%+([^%s%+][^%+]-)%+", face = "comment" },
}

otter.rules.register("org.emphasis", {
    language = "org",
    order = 20,
    match = function(text)
        if text:find("[%*/_=~%+]%S") then
            return true
        end
        return nil
    end,
    apply = function(_m, line_start, _name, text)
        for _, spec in ipairs(kEmphasis) do
            local init = 1
            while true do
                local from, finish = text:find(spec.pattern, init)
                if not from then
                    break
                end
                if not word_at(text, from - 1) and not word_at(text, finish + 1)
                then
                    otter.properties.add(line_start + from - 1,
                                         line_start + finish, spec.face)
                end
                init = finish + 1
            end
        end
    end,
})

-- Links: [[target]] and [[target][description]].
otter.rules.register("org.link", {
    language = "org",
    order = 40,
    match = function(text)
        if text:find("%[%[") then
            return true
        end
        return nil
    end,
    apply = function(_m, line_start, _name, text)
        local from = 1
        while true do
            local open = text:find("%[%[", from)
            if not open then
                break
            end
            local close = text:find("]]", open + 2, true)
            if not close then
                break
            end
            local inner = text:sub(open + 2, close - 1)
            local url, description = inner:match("^(.-)%]%[(.*)$")
            if url then
                local url_from = open + 2
                otter.properties.add(line_start + url_from - 1,
                                     line_start + url_from + #url - 1,
                                     "string")
                local desc_from = url_from + #url + 2
                otter.properties.add(line_start + desc_from - 1,
                                     line_start + desc_from + #description - 1,
                                     "function")
            elseif #inner > 0 then
                otter.properties.add(line_start + open + 1,
                                     line_start + open + #inner + 1, "string")
            end
            from = close + 2
        end
    end,
})

shared.table_rule("org.table", "org", 55)

-- -- mode --------------------------------------------------------------------

otter.mode.define("org", {
    type = "major",
    extensions = { ".org" },
    keys = {
        ["<leader> o t"] = "org-todo-cycle",
        ["<leader> o c"] = "org-toggle-checkbox",
    },
})

-- Shared helpers for the built-in line-oriented modes (Markdown, Org).
-- The loader runs modes/*.lua in name order and "_shared.lua" sorts
-- first, so every mode file can read `otter._shared` at load time. This
-- file registers no mode or command of its own: it only fills the table.

local shared = {}
otter._shared = shared

-- True when `pos` (1-based) holds a word character. Both modes' emphasis
-- rules call this per match, so they localize it at load time.
function shared.word_at(text, pos)
    return pos >= 1 and pos <= #text and text:find("%w", pos) == pos
end

-- Toggles the first task checkbox on the caret's line. The accepted
-- marks are the union of Markdown ("[ ]"/"[x]") and Org
-- ("[ ]"/"[x]"/"[-]").
function shared.toggle_checkbox()
    local doc = otter.editor.focused_doc()
    if not doc then
        return
    end
    local line = doc:line_of_offset(otter.editor.caret())
    local text = doc:line(line)
    local bracket, _, mark = text:find("%[([ xX%-])%]")
    if not bracket then
        return
    end
    local base = doc:line_start_byte(line)
    -- The mark sits one byte past the "[" (the 1-based `bracket` index).
    doc:erase(base + bracket, 1)
    doc:insert(base + bracket, mark == " " and "x" or " ")
end

-- Table cell separators: every "|" as an operator. Identical in both
-- modes apart from the language filter and rule name.
function shared.table_rule(name, language, order)
    otter.rules.register(name, {
        language = language,
        order = order,
        match = function(text)
            if text:find("%|.*%|") then
                return true
            end
            return nil
        end,
        apply = function(_, line_start, _, text)
            for from in text:gmatch("()%|") do
                otter.properties.add(line_start + from - 1,
                                     line_start + from, "operator")
            end
        end,
    })
end

-- List markers: "- ", "1. "/"1) " bullets for both modes; `allow_star`
-- adds the Markdown "* " bullet (Org reserves "* " for headlines).
function shared.list_rule(name, language, order, allow_star)
    local markers = allow_star and "[-%*+]" or "[-+]"
    local any = "^%s*" .. markers .. "%s"
    local bullet_pattern = "^(%s*)(" .. markers .. "%s+)"
    otter.rules.register(name, {
        language = language,
        order = order,
        match = function(text)
            if text:find(any) or text:find("^%s*%d+[%)%.]%s") then
                return true
            end
            return nil
        end,
        apply = function(_, line_start, _, text)
            local indent, bullet = text:match(bullet_pattern)
            if not bullet then
                indent, bullet = text:match("^(%s*)(%d+[%)%.]%s+)")
            end
            if not bullet then
                return
            end
            local base = line_start + #indent
            otter.properties.add(base, base + #bullet, "constant")
        end,
    })
end

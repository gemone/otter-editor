-- Otter's built-in Lua mode: the major mode for *.lua documents. Ships as
-- a built-in asset next to the executable (builtin/modes/lua.lua); the
-- loader runs builtin/modes/*.lua right after the built-in modal plugin
-- -- both under the OTTER_NO_PLUGIN escape -- so a user config can
-- override everything written here.

-- One line's block-token ledger: +1 per block opener (then/do/function),
-- -1 per closer (end/until). %f word frontiers keep "ending" out of the
-- count; tokens inside strings and comments still count (the v1 heuristic
-- the indent ruling accepted).
local function ledger(text)
    local function count(word)
        local _, n = text:gsub("%f[%w]" .. word .. "%f[%W]", "")
        return n
    end
    return count("then") + count("do") + count("function")
        - count("end") - count("until")
end

-- The first word of a line, or "" (only blanks / empty line).
local function first_word(text)
    return text:match("^%s*([%a_]+)") or ""
end

-- The indent.compute slot (ruling 7): the current line's indent is the
-- previous line's indent plus the previous line's ledger, minus one step
-- when the current line starts with a closing keyword (else/elseif/until/
-- end) so it realigns with its block opener. nil = the default chain
-- continues (the C++ copy-the-previous-line fallback).
local function indent(line, prev_line, doc)
    if line == 0 then
        return nil -- nothing above: the default chain
    end
    if prev_line == nil or prev_line >= doc:line_count() then
        return nil -- out of range: the default chain
    end
    local prev = doc:line(prev_line)
    if not prev then
        return nil
    end
    local base = #prev:match("^%s*") -- the copy-indent fallback
    local delta = ledger(prev)
    local cur = doc:line(line)
    local word = cur and first_word(cur) or ""
    if word == "end" or word == "else" or word == "elseif" or word == "until" then
        delta = delta - 1
    end
    return base + delta * 2
end

otter.mode.define("lua", {
    type = "major",
    extensions = { ".lua" },
    setup = function()
        otter.slot.register("indent.compute", indent, { mode = "lua" })
    end,
    teardown = function()
        otter.slot.unregister("indent.compute", { mode = "lua" })
    end,
})

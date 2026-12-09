-- The built-in git plugin (phase 18, G-L1): a lazy skeleton that keeps a
-- snapshot and exposes the read-only status surface. Every kernel call used
-- here is a committed K9 binding; the file writes nothing and shells out to
-- nothing.
--
-- The declaration must stay the first statement: the loader's probe executes
-- the file in a throwaway environment and aborts on this call, so the body
-- (and its registrations) runs only after a real trigger.
otter.plugin.define{
  on   = { "on_git_repo" },
  cmd  = { "git", "git_files" },
  keys = { "<leader>g" },
}

local last, last_root = nil, nil

local function remember(snapshot)
  last = snapshot
  last_root = snapshot ~= nil and otter.workspace.root() or nil
end

-- Prefer the hook-maintained snapshot for the current workspace root; ask the
-- kernel when cold or after a workspace/root change (nil clears the cache).
local function snapshot()
  local root = otter.workspace.root()
  if last ~= nil and last_root == root then
    return last
  end
  local s = otter.git.status()
  remember(s)
  return s
end

otter.hook.add("on_git_repo", function()
  -- A root switch invalidates the old snapshot even when status() is still nil
  -- (the cache was rebound): remember(nil) clears.
  remember(otter.git.status())
end)
otter.hook.add("on_git_status", function(s)
  remember(s)
end)

-- Unmerged rows count only as conflicts; untracked rows only as untracked.
local function counts(files)
  local staged, unstaged, untracked, conflicts = 0, 0, 0, 0
  for _, f in ipairs(files or {}) do
    if f.unmerged then
      conflicts = conflicts + 1
    elseif f.index == "?" or f.worktree == "?" then
      untracked = untracked + 1
    else
      if f.index ~= " " then staged = staged + 1 end
      if f.worktree ~= " " then unstaged = unstaged + 1 end
    end
  end
  return staged, unstaged, untracked, conflicts
end

otter.command.register("git", {
  description = "Git: show the status summary",
  category = "git",
  handler = function()
    local s = snapshot()
    if s == nil then
      otter.message.post("info", "git: no repository status available",
                         { source = "git" })
      return
    end
    local branch = s.branch
    local label
    if branch.head ~= "" then
      label = branch.head
    elseif branch.detached then
      label = "(detached)"
    else
      label = "(no branch)"
    end
    local upstream = branch.upstream
    if upstream == "" then
      upstream = "-"
    end
    local staged, unstaged, untracked, conflicts = counts(s.files)
    otter.message.post("info", string.format(
      "git: %s | upstream %s | ahead %d behind %d | staged %d unstaged %d untracked %d conflicts %d",
      label, upstream, branch.ahead or 0, branch.behind or 0,
      staged, unstaged, untracked, conflicts), { source = "git" })
  end,
})

otter.command.register("git_files", {
  description = "Git: list changed files in the output panel",
  category = "git",
  handler = function()
    local s = snapshot()
    if s == nil then
      otter.message.post("info", "git: no repository status available",
                         { source = "git" })
      return
    end
    local entries = {}
    for _, f in ipairs(s.files or {}) do
      local row = string.format("%s%s %s", f.index, f.worktree, f.path)
      if f.orig_path ~= nil and f.orig_path ~= "" then
        row = row .. " <- " .. f.orig_path
      end
      entries[#entries + 1] = { path = f.path, row = row }
    end
    table.sort(entries, function(a, b) return a.path < b.path end)
    otter.output.append(string.format("git files (%d):", #entries))
    for i = 1, math.min(#entries, 200) do
      otter.output.append(entries[i].row)
    end
    if #entries > 200 then
      otter.output.append(string.format("... %d more", #entries - 200))
    end
  end,
})

-- After the commands: the binding walker resolves command names at bind time
-- and throws on an unknown one.
otter.keymap.bind({
  ["<leader>g"] = {
    s = "git",
    f = "git_files",
  },
})

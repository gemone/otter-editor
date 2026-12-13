-- The built-in git plugin (phase 18, G-L1): a lazy status surface that
-- keeps a snapshot and exposes the summary/file-list commands. Every kernel
-- call used here is a committed K9 binding; this file touches no repository
-- bytes itself — the G-L2 write actions go through the async runner.
--
-- G-L2 adds the Status panel actions (stage/unstage/discard/all/commit).
-- They read the panel's selected row through otter.git.panel_selection and
-- write through the K9 async runner; success refreshes the cache. The
-- write commands first honour the workspace-lock read-only instance.
--
-- Keys: the panel is a lazily created singleton, so it has no startup layer
-- to bind. The actions join the global <leader>g group instead. The L1 rows
-- stay as they were (s = summary, f = file list); the actions take different
-- letters: a add (stage), r reset (unstage), x discard, X custom commands
-- (G-L4), A stage all, R unstage all, c commit, t toggle the panel, b create
-- a branch.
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

-- -- G-L6: configuration and hook emissions --------------------------------

-- otter.git.config is a live declarative table (the bindings create an empty
-- one on every state build): the readers below re-read it at use time, so a
-- plain assignment takes effect on the next action. A missing section or a
-- wrong-typed field falls back to its default.
local function git_config()
  local config = otter.git.config
  if type(config) ~= "table" then
    return {}
  end
  return config
end

local function config_section(name)
  local section = git_config()[name]
  if type(section) == "table" then
    return section
  end
  return {}
end

local DEFAULT_STASH_PREFIX = "otter-smart-checkout"

local function stash_prefix()
  local prefix = config_section("smart").stash_prefix
  if type(prefix) == "string" then
    return prefix
  end
  return DEFAULT_STASH_PREFIX
end

local function commit_template()
  local template = config_section("commit").template
  if type(template) == "string" then
    return template
  end
  return ""
end

-- The last TTL this plugin applied, so a user's own set_status_ttl call is
-- not fought on every install; only a changed config value re-applies.
local applied_ttl = nil

local function apply_status_ttl()
  local ttl = config_section("status").ttl_ms
  if type(ttl) ~= "number" or ttl ~= math.floor(ttl) or ttl < 100
     or ttl > 60000 or ttl == applied_ttl then
    return
  end
  if otter.git.set_status_ttl(ttl) then
    applied_ttl = ttl
  end
end

-- Same latch rule for the untracked enumeration: only a changed, valid value
-- re-applies, so a user's own set_untracked_mode call is not fought on every
-- install. A missing section or an invalid value never overrides it.
local applied_untracked = nil

local function apply_untracked_mode()
  local mode = config_section("status").untracked
  if (mode ~= "normal" and mode ~= "all") or mode == applied_untracked then
    return
  end
  if otter.git.set_untracked_mode(mode) then
    applied_untracked = mode
  end
end

-- Same latch rule for the History scope: only a changed, valid boolean
-- re-applies, so a user's own set_history_all call is not fought on every
-- install. A missing section or a non-boolean never overrides it.
local applied_history_all = nil

local function apply_history_all()
  local all = config_section("history").all
  if type(all) ~= "boolean" or all == applied_history_all then
    return
  end
  if otter.git.set_history_all(all) then
    applied_history_all = all
  end
end

-- Hook payloads stay tiny: a label and the target path/ref ("" when the op
-- has no single target). Both hooks run on the main thread, inside the
-- completed-job callback.
local function emit_operation(op, target)
  otter.hook.emit("on_git_operation", { op = op, target = target or "" })
end

-- -- G18-EXT2: opening the first conflicted file ----------------------------
--
-- A conflict event only ARMS the policy: the hook runs inside the
-- completed-job callback, before the refresh_status() it queued has
-- installed the unmerged rows, so nothing here reads the snapshot. The next
-- on_git_status install that carries unmerged rows opens the FIRST openable
-- conflicted file; every event opens at most one file and a refused open is
-- never retried (the latch is consumed BEFORE the open).
local conflict_pending, conflict_attempts, conflict_root = false, 0, nil

-- How many unmerged-free installs a latched event waits for before it is
-- dropped: an unrelated refetch can land between the conflict and the rows
-- that report it.
local CONFLICT_ATTEMPTS = 3

local function disarm_conflict()
  conflict_pending, conflict_attempts, conflict_root = false, 0, nil
end

local function arm_conflict()
  conflict_pending, conflict_attempts = true, 0
  conflict_root = otter.workspace.root()
end

-- otter.git.config.conflict.auto_open, read live like every other field:
-- a missing section or a wrong-typed value keeps the default (true).
local function conflict_auto_open()
  local value = config_section("conflict").auto_open
  if type(value) ~= "boolean" then
    return true
  end
  return value
end

-- The surfaces that own the keyboard: a redirect or a modal card must not
-- lose it to a background open.
local function keyboard_busy()
  local state = otter.state.current()
  if state == "mx" or state == "prompt" or state == "popup"
     or state == "fuzzy" or state == "browser" or state == "references"
     or state == "panel" then
    return true
  end
  -- A focused terminal consumes raw input without a redirect state of its
  -- own: it is an ordinary panel whose kind is "terminal".
  local focused = otter.panel.focused()
  return focused ~= "" and otter.panel.kind(focused) == "terminal"
end

-- Two product paths spelled the same. Fold separators, drop trailing
-- separators, and on Windows fold case; symlinks and 8.3 aliases are not
-- resolved (docs 16.2), so a miss only falls back to the switch the policy
-- normally avoids.
local function same_path(a, b)
  local function normalized(path)
    path = string.gsub(path, "\\", "/")
    while #path > 1 and path:sub(-1) == "/" do
      path = path:sub(1, -2)
    end
    if package.config:sub(1, 1) == "\\" then
      path = string.lower(path)
    end
    return path
  end
  return normalized(a) == normalized(b)
end

-- The first openable unmerged row's repo-relative path, plus whether the
-- snapshot carries any unmerged row at all. Only a both-deleted row (index
-- "D", worktree "D") has no file in the worktree: opening it would only add
-- App's "Open failed" notice, which the policy promises not to add, so those
-- rows are skipped. UD and DU keep one side's content in the worktree (ours
-- for UD, theirs for DU), so they open like any other unmerged row.
local function first_conflicted_path(snapshot)
  if snapshot == nil then
    return nil, false
  end
  local seen = false
  for _, file in ipairs(snapshot.files or {}) do
    if file.unmerged then
      seen = true
      local both_deleted = file.index == "D" and file.worktree == "D"
      if not both_deleted and type(file.path) == "string"
         and file.path ~= "" then
        return file.path, true
      end
    end
  end
  return nil, seen
end

local function auto_open_conflict(snapshot)
  if not conflict_pending then
    return
  end
  -- The workspace moved under the latch: the rows would name another
  -- repository's paths, so the event is dropped.
  if conflict_root ~= otter.workspace.root() then
    disarm_conflict()
    return
  end
  if not conflict_auto_open() then
    disarm_conflict()
    return
  end
  local relative, unmerged_seen = first_conflicted_path(snapshot)
  if relative == nil then
    if unmerged_seen then
      -- Every unmerged row is both-deleted (DD): the worktree holds none of
      -- them, nothing is openable, and the event is spent.
      disarm_conflict()
      return
    end
    conflict_attempts = conflict_attempts + 1
    if conflict_attempts >= CONFLICT_ATTEMPTS then
      disarm_conflict()
    end
    return
  end
  -- Consume BEFORE the open: one event, one file, no retry.
  disarm_conflict()
  local root = otter.git.repo_root()
  if root == "" then
    return
  end
  local path = root .. "/" .. relative
  -- Unsaved bytes stay where the user left them: an already-open modified
  -- target is never switched to.
  for _, tab in ipairs(otter.tab.list()) do
    if same_path(tab.path, path) and tab.modified then
      return
    end
  end
  if keyboard_busy() then
    return
  end
  otter.filetree.open(path)
end

local function emit_conflict(op, target, out)
  otter.hook.emit("on_git_conflict", {
    op = op,
    target = target or "",
    out = out or "",
  })
end

-- The latch is armed on the EVENT, not in emit_conflict: every emitter (this
-- plugin's write actions, tests, external plugins) reaches the policy through
-- the same hook, so a direct otter.hook.emit arms it too. The callback runs
-- synchronously inside emit, and repeated emissions re-arm idempotently.
otter.hook.add("on_git_conflict", function()
  arm_conflict()
end)
otter.hook.add("on_git_repo", function()
  apply_status_ttl()
  apply_untracked_mode()
  apply_history_all()
  -- A repository switch drops a latched event: its rows belong to the old
  -- root.
  disarm_conflict()
  -- A root switch invalidates the old snapshot even when status() is still nil
  -- (the cache was rebound): remember(nil) clears.
  remember(otter.git.status())
end)
otter.hook.add("on_git_status", function(s)
  apply_status_ttl()
  apply_untracked_mode()
  apply_history_all()
  remember(s)
  auto_open_conflict(s)
end)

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

-- -- G-L2 status actions --------------------------------------------------

local function post(severity, text)
  otter.message.post(severity, text, { source = "git" })
end

-- D13: another instance owns the workspace writer lock. Every write command
-- refuses before it touches the selection.
local function writable()
  if otter.git.read_only() then
    post("warn", "Read-only instance")
    return false
  end
  return true
end

-- Status actions need a STATUS row: a Branches selection has no path, and
-- running the write anyway would truncate the argv (an empty path after
-- `--` resets the WHOLE index).
local function status_selection()
  local row = otter.git.panel_selection()
  if row ~= nil and row.tab == "status" and row.path ~= nil
     and row.path ~= "" then
    -- A staged rename's panel row carries only the destination path; the
    -- unstage/discard argv must name the source too or the index keeps half
    -- the rename. Copies ("C") keep a live source and are not reverted, so
    -- only "R" rows take the extra path. A cold or stale snapshot leaves
    -- orig_path unset; the write handlers warn and stop rather than fall back
    -- to a half-rename.
    if row.index == "R" then
      local s = snapshot()
      for _, f in ipairs((s and s.files) or {}) do
        if f.path == row.path and f.index == "R"
           and f.orig_path ~= nil and f.orig_path ~= "" then
          row.orig_path = f.orig_path
          break
        end
      end
    end
    return row
  end
  post("warn", "Select a Status row")
  return nil
end

-- git writes some refusals to stdout (a commit with nothing staged prints
-- "no changes added to commit" there) and the client's stderr fallback is
-- generic: prefer real stderr, then stdout, then the caller's line.
local function failure_text(result, fallback)
  if result.err ~= nil and result.err ~= ""
     and result.err ~= "git command failed" then
    return result.err
  end
  if result.out ~= nil and result.out ~= "" then
    return result.out
  end
  return fallback
end

-- True when either stream carries `needle` verbatim. Failure results may put
-- the decisive text in stdout (the client's stderr fallback is generic) or in
-- stderr, so both are scanned.
local function text_contains(result, needle)
  local err = result.err or ""
  local out = result.out or ""
  return string.find(err, needle, 1, true) ~= nil
      or string.find(out, needle, 1, true) ~= nil
end

-- -- G-L4: custom commands ------------------------------------------------

-- otter.git.custom_commands is read LIVE when the picker opens (no
-- registration). At most nine rows render (the action-card slot count).
local CUSTOM_LIMIT = 9

-- Validate the declarative table into { {name, command, confirm} }, posting
-- one warning that names every malformed entry and one that names the
-- entries hidden past the cap. A missing/non-table value yields {}.
local function custom_entries()
  local raw = otter.git.custom_commands
  if type(raw) ~= "table" then
    return {}
  end
  -- Read every positive integer key in ascending order: a holey table must
  -- not be silently truncated at the first gap (ipairs stops there).
  local indices = {}
  for key in pairs(raw) do
    if type(key) == "number" and key >= 1 and key % 1 == 0 then
      indices[#indices + 1] = key
    end
  end
  table.sort(indices)
  local entries, skipped = {}, {}
  for _, index in ipairs(indices) do
    local item = raw[index]
    if type(item) ~= "table" then
      skipped[#skipped + 1] = "#" .. index .. " (not a table)"
    elseif type(item.name) ~= "string" or item.name == "" then
      skipped[#skipped + 1] = "#" .. index .. " (no name)"
    elseif type(item.command) ~= "string" or item.command == "" then
      skipped[#skipped + 1] = "#" .. index .. " (no command)"
    else
      entries[#entries + 1] = {
        name = item.name,
        command = item.command,
        confirm = item.confirm and true or false,
      }
    end
  end
  if #skipped > 0 then
    post("warn", "Skipped custom commands: " .. table.concat(skipped, ", "))
  end
  if #entries > CUSTOM_LIMIT then
    local hidden = {}
    for index = CUSTOM_LIMIT + 1, #entries do
      hidden[#hidden + 1] = entries[index].name
    end
    post("warn", "Only " .. CUSTOM_LIMIT .. " custom commands run; hidden: " ..
         table.concat(hidden, ", "))
    local kept = {}
    for index = 1, CUSTOM_LIMIT do
      kept[index] = entries[index]
    end
    entries = kept
  end
  return entries
end

-- The first non-empty output line, or nil for empty output.
local function first_line(text)
  if text == nil or text == "" then
    return nil
  end
  for line in string.gmatch(text, "[^\r\n]+") do
    if line ~= "" then
      return line
    end
  end
  return nil
end

-- One shell job through the token-substituting runner. A cancellation is
-- silent (the workspace moved); a timeout and a failed exit post the error
-- lane; success posts the first output line (or a done line when silent).
local function run_custom(entry)
  local id = otter.git.run_shell_async(entry.command, function(result)
    if result.cancelled then
      return
    end
    if result.timed_out then
      post("error", entry.name .. ": timed out")
      return
    end
    if result.code == 0 then
      local line = first_line(result.out)
      post("info", line or (entry.name .. ": done"))
      return
    end
    post("error", failure_text(result, entry.name .. " failed"))
  end)
  if id == 0 and not otter.git.read_only() then
    post("warn", entry.name .. ": no git repository")
  end
end

local function confirm_custom(entry)
  otter.message.post("warn", "Run " .. entry.name .. "?", {
    source = "git",
    actions = {
      { label = "Run", run = function() run_custom(entry) end },
      { label = "Cancel", run = function() end },
    },
  })
end

-- The picker: one action row per valid entry, built from live data. An
-- empty table (or a non-table value) is a warning, not a card. Picking a
-- row closes the card; a confirm entry opens the nested Run/Cancel card.
otter.command.register("git_custom_commands", {
  description = "Git: run a configured custom command",
  category = "git",
  handler = function()
    if not writable() then return end
    local entries = custom_entries()
    if #entries == 0 then
      post("warn", "No git custom commands")
      return
    end
    local actions = {}
    for index = 1, #entries do
      local entry = entries[index]
      actions[index] = {
        label = entry.name,
        run = function()
          if entry.confirm then
            confirm_custom(entry)
          else
            run_custom(entry)
          end
        end,
      }
    end
    otter.message.post("info", "Custom git commands", {
      source = "git",
      actions = actions,
    })
  end,
})

-- A Stash command needs a STASH row (the ref is positional: an empty one
-- would name nothing, and git would act on stash@{0} by accident).
local function stash_selection()
  local row = otter.git.panel_selection()
  if row ~= nil and row.tab == "stash" and row.ref ~= nil
     and row.ref ~= "" then
    return row
  end
  post("warn", "Select a stash row")
  return nil
end

-- The typed stash writes take a numeric index; the panel row carries the
-- ref, so parse it back (the kernel validates the ref shape again). Returns
-- nil plus the reason a malformed or out-of-range ref cannot be submitted.
local function stash_index(ref)
  local digits = string.match(ref, "^stash@{(%d+)}$")
  if digits == nil then
    return nil, "Stash reference is not a number"
  end
  local index = tonumber(digits)
  if index == nil or index > 1000000000 then
    return nil, "Stash reference is out of range"
  end
  return index
end

local function worktree_selection()
  local row = otter.git.panel_selection()
  if row ~= nil and row.tab == "worktrees" and row.path ~= nil
     and row.path ~= "" then
    return row
  end
  post("warn", "Select a worktree row")
  return nil
end

-- The default leaf inside the sibling container:
-- <repo parent>/<repo name>-worktrees/<repo name>. git creates the missing
-- parent directories, and the container stays a plain directory: prefilling
-- the container itself would make it a worktree, and every later leaf under
-- it would be refused as "inside an existing worktree".
local function default_worktree_dir()
  local root = otter.git.repo_root()
  local parent, name = root:match("^(.*)[/\\]([^/\\]+)$")
  if parent == nil or name == nil then
    return ""
  end
  return parent .. "/" .. name .. "-worktrees/" .. name
end

-- One typed write job: exit 0 refreshes the cache (the panel rebuilds from
-- the new install, including tabs the porcelain bytes never changed), emits
-- the operation hook and posts the success line; a cancellation is silent;
-- the failure posts git's stderr, else the command's fallback line.
local function run_typed(submit, fallback, success, op, target)
  local id = submit(function(result)
    if result.cancelled then
      return
    end
    if result.code == 0 then
      otter.git.refresh_status()
      emit_operation(op, target)
      post("info", success)
    else
      post("error", failure_text(result, fallback))
    end
  end)
  if id == 0 then
    post("warn", "Git is unavailable")
  end
  return id
end

-- One write job through the raw runner: exit 0 refreshes the cache (the
-- panel rebuilds from the new install), emits the operation hook; a
-- cancellation is silent (the workspace moved); the failure posts git's
-- stderr, else the fallback line.
local function run_write(args, fallback, op, target)
  otter.git.run_async(args, function(result)
    if result.cancelled then
      return
    end
    if result.code == 0 then
      otter.git.refresh_status()
      emit_operation(op, target)
    else
      post("error", failure_text(result, fallback))
    end
  end)
end

-- -- G-L5: session undo / redo ------------------------------------------

-- The last 100 Otter-initiated state moves. External git usage is invisible
-- by construction: commit records go through with_undo and the smart flows
-- through record_op; nothing else pushes.
local UNDO_DEPTH = 100
local undo_stack, redo_stack = {}, {}

local function clear_undo()
  undo_stack, redo_stack = {}, {}
end

-- `git rev-parse HEAD`; the callback receives "" on failure or an unborn
-- branch (never nil), so a caller can test the value directly.
local function head_now(cb)
  local id = otter.git.run_async({ "rev-parse", "HEAD" }, function(result)
    if result.cancelled then
      cb("")
      return
    end
    local oid = ""
    if result.code == 0 and result.out ~= nil then
      oid = string.match(result.out, "%x+") or ""
    end
    cb(oid)
  end)
  if id == 0 then
    cb("") -- no job, no callback: settle now so no flow waits forever
  end
end

-- `git symbolic-ref --short HEAD`; "" when detached or on failure.
local function branch_now(cb)
  local id = otter.git.run_async({ "symbolic-ref", "--quiet", "--short",
                                   "HEAD" }, function(result)
    if result.cancelled then
      cb("")
      return
    end
    local name = ""
    if result.code == 0 and result.out ~= nil then
      name = string.match(result.out, "^%s*(.-)%s*$") or ""
    end
    cb(name)
  end)
  if id == 0 then
    cb("")
  end
end

-- One comparable checkout state: the head, its branch ("" when detached)
-- and the workspace root the record belongs to. nil for an unborn head.
local function capture_state(cb)
  local root = otter.workspace.root()
  branch_now(function(branch)
    head_now(function(head)
      if head == "" then
        cb(nil)
        return
      end
      cb({ root = root, head = head, branch = branch or "" })
    end)
  end)
end

local function same_state(a, b)
  return a ~= nil and b ~= nil and a.head == b.head and a.branch == b.branch
end

-- `before` is the state undo restores; `after` the state redo restores. A
-- write that did not move HEAD (stash pop/apply/drop) or an unborn head is
-- never recorded; a checkout that lands on the same commit but another
-- branch IS a record (the branch is part of the state).
local function record_undo(kind, before, after, label)
  if before == nil or after == nil or same_state(before, after) then
    return
  end
  if before.root ~= after.root then
    return -- the workspace moved mid-flow: the record names two repositories
  end
  undo_stack[#undo_stack + 1] = {
    repo_root = before.root,
    kind = kind,
    before = before,
    after = after,
    label = label,
  }
  while #undo_stack > UNDO_DEPTH do
    table.remove(undo_stack, 1)
  end
  redo_stack = {}
end

-- Worktree add/remove move no HEAD, so they cannot go through capture_state:
-- the record names the operation, the worktree path and its branch ("" when
-- detached). Undo runs the inverse operation, redo the original direction.
-- Only the built-in commands push these; typed worktree writes do not.
local function record_worktree_undo(kind, path, branch, label)
  undo_stack[#undo_stack + 1] = {
    repo_root = otter.workspace.root(),
    kind = kind,
    path = path,
    branch = branch or "",
    label = label,
  }
  while #undo_stack > UNDO_DEPTH do
    table.remove(undo_stack, 1)
  end
  redo_stack = {}
end

-- Run one write flow and record the state move it made. `run` receives a
-- `done` callback and reports ONE terminal outcome: done(true) on success,
-- done(false) on a failure, refusal or cancellation. `after_record` (when
-- set) runs once the undo entry is in place, so a hook fired there can undo
-- the move it names.
local function with_undo(kind, label, run, after_record)
  capture_state(function(before)
    if before == nil then
      run(function(ok)
        if ok and after_record ~= nil then
          after_record()
        end
      end) -- an unborn head is never recorded
      return
    end
    run(function(ok)
      if not ok then
        return
      end
      capture_state(function(after)
        record_undo(kind, before, after, label)
        if after_record ~= nil then
          after_record()
        end
      end)
    end)
  end)
end

otter.command.register("git_stage", {
  description = "Git: stage the selected file",
  category = "git",
  handler = function()
    if not writable() then return end
    local row = status_selection()
    if row == nil then return end
    run_write({ "add", "--", row.path }, "git add failed", "stage", row.path)
  end,
})

otter.command.register("git_unstage", {
  description = "Git: unstage the selected file",
  category = "git",
  handler = function()
    if not writable() then return end
    local row = status_selection()
    if row == nil then return end
    -- A staged rename needs both paths in one reset: resetting only the
    -- destination leaves the source's deletion in the index (half a rename).
    -- Without a snapshot the source is unknown, so warn instead of guessing.
    if row.index == "R"
       and (row.orig_path == nil or row.orig_path == "") then
      post("warn", "Refresh the status first")
      return
    end
    local args = { "reset", "-q", "--", row.path }
    if row.orig_path ~= nil and row.orig_path ~= "" then
      args[#args + 1] = row.orig_path
    end
    run_write(args, "git reset failed", "unstage", row.path)
  end,
})

otter.command.register("git_stage_all", {
  description = "Git: stage every change",
  category = "git",
  handler = function()
    if not writable() then return end
    run_write({ "add", "-A" }, "git add failed", "stage", "")
  end,
})

otter.command.register("git_unstage_all", {
  description = "Git: unstage every change",
  category = "git",
  handler = function()
    if not writable() then return end
    run_write({ "reset", "-q" }, "git reset failed", "unstage", "")
  end,
})

otter.command.register("git_discard", {
  description = "Git: discard the selected file's changes",
  category = "git",
  handler = function()
    if not writable() then return end
    local row = status_selection()
    if row == nil then return end
    -- Removing an untracked file is the file tree's job; there is no
    -- destructive delete behind a Status row.
    if row.worktree == "?" then
      post("info", "Untracked file: remove it from the file tree")
      return
    end
    -- A file git never had in HEAD (a staged addition or copy) has no
    -- checkout target: resetting it to untracked is the whole discard, and the
    -- bytes stay on disk. A copy ("C") keeps its source tracked and unstaged
    -- by the reset; only the destination is touched.
    local added = row.index == "A" or row.index == "C"
    -- A staged rename resets both paths, then restores only the source: the
    -- destination is untracked once the reset lands, so checking it out would
    -- fail. It stays on disk (deleting it is the file tree's job).
    local renamed = row.orig_path ~= nil and row.orig_path ~= ""
    if row.index == "R" and not renamed then
      post("warn", "Refresh the status first")
      return
    end
    -- Restoring the source from HEAD would overwrite a file the user rebuilt
    -- after the mv: that reborn old path has its own changes, so stop before
    -- the card.
    if renamed then
      local s = snapshot()
      if s == nil then
        post("warn", "Refresh the status first")
        return
      end
      for _, f in ipairs(s.files or {}) do
        if f.path == row.orig_path then
          post("warn", "The old path has its own changes; discard them first")
          return
        end
      end
    end
    -- "left on disk" holds only when the row's worktree side was not deleted
    -- (RD/AD/CD): after the reset such a path is gone, not untracked.
    local on_disk = row.worktree ~= "D"
    otter.message.post("warn", "Discard changes to " .. row.path .. "?", {
      source = "git",
      actions = {
        {
          label = "Discard",
          run = function()
            -- The read-only latch is fixed when the instance starts (the
            -- workspace lock is taken once), but the card may sit while the
            -- mode never changes; keep the check for the guard's contract.
            if otter.git.read_only() then
              post("warn", "Read-only instance")
              return
            end
            -- The pre-card snapshot is the fast path, but it can be stale: a
            -- rebuilt old path does not touch .git, so the watcher never
            -- invalidates it and the maintained snapshot may not carry the
            -- path yet. Recheck the worktree directly, before the reset, so a
            -- stale snapshot can never let checkout overwrite the rebuilt file.
            if renamed then
              local root = otter.git.repo_root()
              if root ~= ""
                 and otter.file.exists(root .. "/" .. row.orig_path) then
                post("warn",
                     "The old path has its own changes; discard them first")
                return
              end
            end
            local args = { "reset", "-q", "--", row.path }
            if renamed then
              args[#args + 1] = row.orig_path
            end
            otter.git.run_async(args,
              function(first)
                if first.cancelled then return end
                -- The index changed either way: never leave the panel
                -- showing the pre-reset grouping.
                otter.git.refresh_status()
                if first.code ~= 0 then
                  post("error", failure_text(first, "git reset failed"))
                  return
                end
                if added then
                  if on_disk then
                    post("info", "Unstaged; the file is left on disk")
                  else
                    post("info", "Unstaged")
                  end
                  return
                end
                if renamed then
                  otter.git.run_async({ "checkout", "--", row.orig_path },
                    function(second)
                      if second.cancelled then return end
                      if second.code == 0 then
                        otter.git.refresh_status()
                        if on_disk then
                          post("info", "Restored " .. row.orig_path .. "; " ..
                                         row.path .. " is left on disk")
                        else
                          post("info", "Restored " .. row.orig_path)
                        end
                      else
                        post("error", failure_text(second,
                                                   "git checkout failed"))
                      end
                    end)
                  return
                end
                otter.git.run_async({ "checkout", "--", row.path },
                  function(second)
                    if second.cancelled then return end
                    if second.code == 0 then
                      otter.git.refresh_status()
                    else
                      post("error", failure_text(second,
                                                 "git checkout failed"))
                    end
                  end)
              end)
          end,
        },
        { label = "Cancel", run = function() end },
      },
    })
  end,
})

otter.command.register("git_commit", {
  description = "Git: commit with a typed message",
  category = "git",
  handler = function()
    if not writable() then return end
    otter.prompt.ask("Commit message", function(message)
      if message == "" then
        return
      end
      with_undo("commit", "commit", function(done)
        local id = otter.git.run_async({ "commit", "-m", message },
          function(result)
            if result.cancelled then
              done(false)
              return
            end
            if result.code == 0 then
              otter.git.refresh_status()
              emit_operation("commit", "")
              post("info", "Committed")
              done(true)
            else
              post("error", failure_text(result, "git commit failed"))
              done(false)
            end
          end)
        if id == 0 then
          post("warn", "Git is unavailable")
          done(false)
        end
      end)
    end, { initial = commit_template() })
  end,
})

otter.command.register("git_commit_editor", {
  description = "Git: commit using the interactive message editor",
  category = "git",
  handler = function()
    if not writable() then return end
    with_undo("commit", "commit", function(done)
      local id = otter.git.commit_editor(function(result)
        if result.cancelled then
          post("info", "Commit canceled")
          done(false)
          return
        end
        if result.code == 0 then
          otter.git.refresh_status()
          emit_operation("commit", "")
          post("info", "Committed")
          done(true)
        else
          post("error", failure_text(result, "git commit failed"))
          done(false)
        end
      end)
      if id == 0 then
        post("warn", "Git is unavailable")
        done(false)
      end
    end)
  end,
})

-- -- G-L3: smart checkout / smart merge ----------------------------------

-- One operation at a time. `stage` is "probe" (an async probe is in
-- flight), "card" (a confirmation is up), "save"/"lock"/"stash"/"op"/
-- "restore" (the stashed sequence is running) or nil when idle. A dismissed
-- card (Esc runs no action) is healed on the next attempt: a modal card
-- owns the keyboard, so a "card"-stage record can only be stale.
local smart = nil
-- One rebase async job is in flight. Rebase has no stash round trip, so it
-- carries its own latch instead of a smart job; the smart flows and the
-- undo/redo history moves refuse while it is set, and the rebase command
-- refuses while a smart flow or history move runs. The completion callback
-- clears it on every outcome (success, failure, timeout, cancel, and an id-0
-- submission).
local rebase_running = false
local run_stashed, run_stashed_op, confirm_stashed, worktree_elsewhere

local function post_op(severity, text)
  otter.message.post(severity, text, { source = "git" })
end

-- The terminal exit of every smart path: clear the operation, release the
-- edit lock exactly once, and post only a non-empty message (a cancelled
-- callback clears silently).
local function finish(severity, text)
  local job = smart
  smart = nil
  if job ~= nil and job.locked then
    otter.git.edit_lock(false)
  end
  if text ~= nil and text ~= "" then
    post_op(severity, text)
  end
end

local function begin_smart(kind, target)
  if rebase_running then
    post_op("warn", "Another git operation is in progress")
    return nil
  end
  if smart ~= nil then
    if smart.stage == "card" then
      smart = nil
    else
      post_op("warn", "A git operation is already running")
      return nil
    end
  end
  local job = {
    kind = kind,
    target = target,
    verb = kind == "merge" and "merge" or "check out",
    locked = false,
    stage = "probe",
  }
  smart = job
  return job
end

-- The probe's `out` is a NUL-separated path list.
local function split_nul(text)
  local out = {}
  if text == nil or text == "" then
    return out
  end
  local start = 1
  while true do
    local at = string.find(text, "\0", start, true)
    if at == nil then
      out[#out + 1] = string.sub(text, start)
      break
    end
    out[#out + 1] = string.sub(text, start, at - 1)
    start = at + 1
  end
  return out
end

-- A conflicting smart merge, rebase, revert, cherry-pick, stash pop or stash
-- apply names itself in either stream.
local function has_conflict(result)
  local err = result.err or ""
  local out = result.out or ""
  local needles = { "CONFLICT", "Automatic merge failed", "needs merge" }
  for _, needle in ipairs(needles) do
    if string.find(err, needle, 1, true) ~= nil
       or string.find(out, needle, 1, true) ~= nil then
      return true
    end
  end
  return false
end

-- A cherry-pick whose patch is already in HEAD stops after writing
-- CHERRY_PICK_HEAD with nothing staged. git exits non-zero and names the empty
-- patch on stderr ("The previous cherry-pick is now empty"); the wording is
-- the same for a duplicate pick and for a patch already applied, so one
-- needle covers both. The stream is not fixed across git builds, so scan both.
local function is_empty_pick(result)
  local out = result.out or ""
  local err = result.err or ""
  return string.find(out, "now empty", 1, true) ~= nil
      or string.find(err, "now empty", 1, true) ~= nil
end

-- The output that named the conflict: the marker usually lands on stdout,
-- but a git build may print it on stderr, so fall back to that stream.
-- The stream that named the conflict, else the non-empty one.
local function conflict_output(result)
  local out = result.out or ""
  local err = result.err or ""
  if has_conflict({ out = out }) then
    return out
  end
  if has_conflict({ out = err }) then
    return err
  end
  if out ~= "" then
    return out
  end
  return err
end

local function success_text(job)
  if job.kind == "merge" then
    return "Merged " .. job.target
  end
  return "Checked out " .. job.target
end

local function command_name(job)
  if job.kind == "merge" then
    return "merge"
  end
  return "checkout"
end

local function op_args(job)
  if job.kind == "merge" then
    return { "merge", "--no-edit", job.target }
  end
  return { "checkout", job.target }
end

-- The plain path (no local changes at risk): one operation, then a notice.
-- The operation settled with HEAD moved (a merge conflict moves nothing and
-- never reaches here): record the state move independently of the restore
-- notice, so a warned or failed stash pop still leaves an undoable record.
local function record_op(job)
  capture_state(function(after)
    record_undo(job.kind, job.before_state, after,
                (job.kind == "merge" and "merge " or "check out ")
                  .. job.target)
  end)
end

local function run_plain(job)
  job.stage = "op"
  local id = otter.git.run_async(op_args(job), function(result)
    if result.cancelled then
      finish(nil, nil)
      return
    end
    if result.code == 0 then
      otter.git.refresh_status()
      record_op(job)
      emit_operation(command_name(job), job.target)
      finish("info", success_text(job))
      return
    end
    if job.kind == "merge" and has_conflict(result) then
      otter.git.refresh_status()
      emit_conflict("merge", job.target, conflict_output(result))
      finish("warn", "Merge conflicts — resolve them, then Commit to finish; "
                       .. "or use Branches → Abort merge to discard the merge.")
      return
    end
    finish("error", failure_text(result,
                                 "git " .. command_name(job) .. " failed"))
  end)
  if id == 0 then
    finish("warn", "Git is unavailable")
  end
end

local function smart_checkout(target)
  if not writable() then return end
  local current = snapshot()
  if current ~= nil and current.branch ~= nil
     and current.branch.head == target then
    post_op("info", "Already on " .. target)
    return
  end
  local job = begin_smart("checkout", target)
  if job == nil then return end
  capture_state(function(before)
    -- an unborn head is never recorded, but the flow still runs
    job.before_state = before
    local id = otter.git.would_overwrite(target, "checkout", function(result)
      if result.cancelled then
        finish(nil, nil)
        return
      end
      if result.code == 0 then
        run_plain(job)
      elseif result.code == 1 then
        confirm_stashed(job, split_nul(result.out))
      elseif result.code == 2 then
        worktree_elsewhere(job, result.out)
      else
        finish("error", failure_text(result, "git checkout probe failed"))
      end
    end)
    if id == 0 then
      finish("warn", "Git is unavailable")
    end
  end)
end

local function smart_merge(source)
  if not writable() then return end
  local job = begin_smart("merge", source)
  if job == nil then return end
  capture_state(function(before)
    -- an unborn head is never recorded, but the flow still runs
    job.before_state = before
    local id = otter.git.would_overwrite(source, "merge", function(result)
      if result.cancelled then
        finish(nil, nil)
        return
      end
      if result.code == 0 then
        run_plain(job)
      elseif result.code == 1 then
        confirm_stashed(job, split_nul(result.out))
      elseif result.code == 2 then
        worktree_elsewhere(job, result.out)
      else
        finish("error", failure_text(result, "git merge probe failed"))
      end
    end)
    if id == 0 then
      finish("warn", "Git is unavailable")
    end
  end)
end

-- The confirmation: only offered when the probe named overlapping paths.
confirm_stashed = function(job, paths)
  job.stage = "card"
  local body = "These local changes would be overwritten:\n"
    .. table.concat(paths, "\n")
    .. "\n\nOtter will save every buffer, stash the changes, " .. job.verb
    .. " " .. job.target .. ", then restore them."
  if job.kind == "merge" then
    body = body .. "\nIf the merge conflicts, the stash stays stashed."
  end
  otter.message.post("warn",
    "Stash local changes and " .. job.verb .. " " .. job.target .. "?", {
      source = "git",
      actions = {
        {
          label = "Stash & " .. job.verb,
          run = function()
            -- The card can sit while the mode never changes; keep the
            -- read-only guard's contract.
            if otter.git.read_only() then
              post_op("warn", "Read-only instance")
              return
            end
            run_stashed(job)
          end,
        },
        { label = "Cancel", run = function() finish(nil, nil) end },
      },
    })
end

-- A branch checked out elsewhere is never force-checked out here: switching
-- the workspace is the safe path (the same body the Worktrees Enter uses).
worktree_elsewhere = function(job, path)
  job.stage = "card"
  otter.message.post("warn",
    job.target .. " is checked out in another worktree", {
      source = "git",
      actions = {
        {
          label = "Switch workspace",
          run = function()
            if path == nil or path == "" then
              finish("warn", "The worktree path is unavailable")
              return
            end
            if otter.workspace.set_root(path) then
              post_op("info", "Workspace: " .. path)
            else
              post_op("warn", "Cannot switch to " .. path)
            end
            finish(nil, nil)
          end,
        },
        { label = "Cancel", run = function() finish(nil, nil) end },
      },
    })
end

-- The operation after the stash. On success the stash is popped back; on a
-- merge conflict the stash STAYS (the conflict needs the clean tree the
-- user resolves from the Status tab); on any other failure the pop restores
-- the user's changes before the error is reported. When the tree was clean
-- after save-all (git created no entry), there is nothing to pop: a pop
-- would take an UNRELATED older stash.
run_stashed_op = function(job)
  job.stage = "op"
  local op_id = otter.git.run_async(op_args(job), function(result)
    if result.cancelled then
      finish(nil, nil)
      return
    end
    if result.code ~= 0 and job.kind == "merge" and has_conflict(result) then
      otter.git.refresh_status()
      emit_conflict("merge", job.target, conflict_output(result))
      finish("warn", "Merge conflicts — resolve them, then Commit to finish; "
                       .. "or use Branches → Abort merge to discard the merge; "
                       .. "your local changes stay stashed (pop them from the "
                       .. "Stash tab after abort).")
      return
    end

    local op_failed = result.code ~= 0
    local op_text = failure_text(result,
                                 "git " .. command_name(job) .. " failed")
    if not op_failed then
      record_op(job) -- HEAD moved, whatever the restore says
      emit_operation(command_name(job), job.target)
    end
    if not job.stashed then
      if op_failed then
        finish("error", op_text)
      else
        finish("info", success_text(job))
      end
      return
    end
    job.stage = "restore"
    local pop_id = otter.git.stash_pop(0, function(popped)
      if popped.cancelled then
        finish(nil, nil)
        return
      end
      otter.git.refresh_status()
      if op_failed then
        if popped.code == 0 then
          finish("error", op_text)
        else
          finish("error", op_text
                           .. " (restoring local changes also failed; the "
                           .. "stash is kept)")
        end
        return
      end
      if popped.code == 0 then
        finish("info", success_text(job) .. " (local changes restored)")
      elseif has_conflict(popped) then
        emit_conflict("stash_pop", "stash@{0}", conflict_output(popped))
        finish("warn", success_text(job) .. "; local changes left conflicts"
                         .. " — resolve them from the Status tab (the stash "
                         .. "entry is kept)")
      else
        finish("error", success_text(job)
                          .. " (restoring local changes failed; the stash is "
                          .. "kept)")
      end
    end)
    if pop_id == 0 then
      if op_failed then
        finish("error", op_text
                         .. " (restoring local changes also failed; the stash "
                         .. "is kept)")
      else
        finish("error", success_text(job)
                          .. " (restoring local changes failed; the stash is "
                          .. "kept)")
      end
    end
  end)
  if op_id == 0 then
    finish("warn", "Git is unavailable")
  end
end

-- The current stash tip oid ("" when there is none). Comparing it before and
-- after `stash push` tells whether the push actually created an entry: git
-- exits 0 with "No local changes to save" (and creates nothing) when the
-- tree is clean — popping then would take an unrelated older stash.
local function stash_tip(cb)
  local id = otter.git.run_async({ "stash", "list", "--format=%H", "-n", "1" },
    function(result)
      if result.cancelled then
        cb(nil, true)
        return
      end
      local oid = ""
      if result.code == 0 and result.out ~= nil then
        oid = string.match(result.out, "%x+") or ""
      end
      cb(oid, false)
    end)
  if id == 0 then
    cb(nil, true) -- no job, no callback: settle as cancelled so the lock releases
  end
end

run_stashed = function(job)
  smart = job
  job.stage = "save"
  local id = otter.git.save_all_dirty(function(result)
    if result.cancelled then
      finish(nil, nil)
      return
    end
    if result.code ~= 0 then
      local why = result.err
      if why == nil or why == "" then
        why = "a buffer"
      end
      finish("error", "Cannot " .. job.verb .. ": saving " .. why .. " failed")
      return
    end
    job.stage = "lock"
    if not otter.git.edit_lock(true) then
      finish("error", "Cannot " .. job.verb
                       .. ": the edit lock is unavailable")
      return
    end
    job.locked = true
    job.stage = "stash"
    stash_tip(function(before, cancelled)
      if cancelled then
        finish(nil, nil)
        return
      end
      local stash_id = otter.git.stash_push(stash_prefix(),
        function(pushed)
          if pushed.cancelled then
            finish(nil, nil)
            return
          end
          if pushed.code ~= 0 then
            finish("error", failure_text(pushed, "git stash failed"))
            return
          end
          stash_tip(function(after, cancelled2)
            if cancelled2 then
              finish(nil, nil)
              return
            end
            job.stashed = after ~= nil and after ~= "" and after ~= before
            run_stashed_op(job)
          end)
        end)
      if stash_id == 0 then
        finish("warn", "Git is unavailable")
      end
    end)
  end)
  if id == 0 then
    finish("warn", "Git is unavailable")
  end
end

-- A smart action needs a BRANCH row: the Status tab carries no branch name.
local function branch_selection()
  local row = otter.git.panel_selection()
  if row ~= nil and row.tab == "branches" and row.name ~= nil
     and row.name ~= "" then
    return row
  end
  post_op("warn", "No branch selected")
  return nil
end

-- Checks out the branch selected on the panel's Branches tab through the
-- smart flow (plain when the tree is clean, a stash round trip otherwise).
-- The panel's activate callback runs this command by name on Enter.
otter.command.register("git_checkout_branch", {
  description = "Git: check out the selected branch",
  category = "git",
  handler = function()
    if not writable() then return end
    local row = branch_selection()
    if row == nil then return end
    smart_checkout(row.name)
  end,
})

-- Merges the branch selected on the panel's Branches tab into HEAD through
-- the same smart flow. Enter stays checkout; the context menu offers Merge.
otter.command.register("git_merge_branch", {
  description = "Git: merge the selected branch into HEAD",
  category = "git",
  handler = function()
    if not writable() then return end
    local row = branch_selection()
    if row == nil then return end
    smart_merge(row.name)
  end,
})

-- Cancels an in-progress merge: `git merge --abort` (a reset --merge)
-- restores HEAD, the index and the worktree to the pre-merge state, so it
-- records no undo and emits no operation hook. A successful abort exits 0;
-- with no merge in progress git exits 128 and the notice carries the original
-- message. The smart stashed flow leaves its stash entry in place (the abort
-- does not pop it): those changes are restored from Stash → Pop.
otter.command.register("git_merge_abort", {
  description = "Git: abort an in-progress merge",
  category = "git",
  handler = function()
    if not writable() then return end
    otter.message.post("warn", "Abort merge?", {
      source = "git",
      detail = "Uncommitted conflict resolutions will be lost.",
      actions = {
        {
          label = "Abort",
          run = function()
            -- The card can sit while the mode never changes; keep the
            -- read-only guard's contract.
            if otter.git.read_only() then
              post("warn", "Read-only instance")
              return
            end
            local id = otter.git.run_async({ "merge", "--abort" },
              function(result)
                if result.cancelled then
                  return
                end
                if result.code == 0 then
                  otter.git.refresh_status()
                  post("info", "Merge aborted")
                  return
                end
                post("error",
                     failure_text(result, "git merge --abort failed"))
              end)
            if id == 0 then
              post("warn", "Git is unavailable")
            end
          end,
        },
        { label = "Cancel", run = function() end },
      },
    })
  end,
})

-- Rebases the CURRENT branch onto the branch selected on the panel's
-- Branches tab (v1). No autostash and no dirty-tree pre-flight: git's own
-- refusal ("cannot rebase…") reaches the user unchanged. A success rewrites
-- history as one state move (undo restores the pre-rebase head); a conflict
-- leaves the rebase in progress for the terminal (--continue / --skip) or
-- Branches → Abort rebase. There is deliberately no --continue here: the
-- interactive editor bridge that would finish a commit is K10, still open.
otter.command.register("git_rebase_branch", {
  description = "Git: rebase the current branch onto the selected branch",
  category = "git",
  handler = function()
    if not writable() then return end
    if smart ~= nil or rebase_running then
      post("warn", "Another git operation is in progress")
      return
    end
    local row = branch_selection()
    if row == nil then return end
    local target = row.name
    -- git refs cannot begin with '-', but a synthetic row must never turn
    -- into an option on the rebase argv.
    if string.sub(target, 1, 1) == "-" then
      post("warn", "No branch selected")
      return
    end
    -- A cold snapshot has nothing to compare: let git answer "up to date"
    -- for the same-branch case instead of guessing.
    local current = otter.git.status()
    if current ~= nil and current.branch ~= nil
       and current.branch.head == target then
      post("warn", "Cannot rebase " .. target .. " onto itself")
      return
    end
    otter.message.post("warn", "Rebase onto " .. target .. "?", {
      source = "git",
      detail = "Local history will be rewritten.",
      actions = {
        {
          label = "Rebase",
          run = function()
            -- The card can sit while the mode never changes; keep the
            -- read-only guard's contract.
            if otter.git.read_only() then
              post("warn", "Read-only instance")
              return
            end
            -- The entry gate ran before the card; another flow may have
            -- started while it sat.
            if smart ~= nil or rebase_running then
              post("warn", "Another git operation is in progress")
              return
            end
            rebase_running = true
            capture_state(function(before)
              local current_name = "HEAD"
              if before ~= nil and before.branch ~= "" then
                current_name = before.branch
              end
              -- --no-autostash keeps the dirty-tree contract independent of
              -- the user's global rebase.autoStash: git refuses and the
              -- refusal text passes through.
              local id = otter.git.run_async(
                { "rebase", "--no-autostash", target },
                function(result)
                  rebase_running = false
                  if result.cancelled then
                    return
                  end
                  if result.timed_out then
                    otter.git.refresh_status()
                    post("warn",
                         "Rebase timed out — the repository may be mid-rebase; "
                         .. "use Branches → Abort rebase if needed")
                    return
                  end
                  if result.code ~= 0 then
                    if has_conflict(result) then
                      otter.git.refresh_status()
                      emit_conflict("rebase", target, conflict_output(result))
                      post("warn",
                           "Rebase conflicts — resolve them, then run git "
                           .. "rebase --continue in a terminal; or use "
                           .. "Branches → Abort rebase")
                      return
                    end
                    -- A rebase that stopped mid-way without a content
                    -- conflict (a rebase-apply patch failure, a failing
                    -- hook) still needs the recovery exits, not just git's
                    -- raw text. The status flags probe the git dir live.
                    otter.git.refresh_status()
                    local status = otter.git.status()
                    if status ~= nil and status.branch ~= nil
                       and status.branch.rebasing then
                      post("warn", "Rebase stopped — "
                           .. failure_text(result, "git rebase failed")
                           .. "; resolve it, then run git rebase --continue "
                           .. "in a terminal, or use Branches → Abort rebase")
                      return
                    end
                    post("error", failure_text(result, "git rebase failed"))
                    return
                  end
                  otter.git.refresh_status()
                  local out = result.out or ""
                  if string.find(out, "up to date", 1, true) ~= nil then
                    post("info", "Already up to date")
                    return
                  end
                  capture_state(function(after)
                    record_undo("rebase", before, after,
                                "rebase onto " .. target)
                  end)
                  emit_operation("rebase", target)
                  post("info", "Rebased " .. current_name .. " onto " .. target)
                end)
              if id == 0 then
                rebase_running = false -- no job, no callback: release now
                post("warn", "Git is unavailable")
              end
            end)
          end,
        },
        { label = "Cancel", run = function() end },
      },
    })
  end,
})

-- Cancels an in-progress rebase: `git rebase --abort` restores HEAD, the
-- index and the worktree to the pre-rebase state, so it records no undo and
-- emits no operation hook. A successful abort exits 0; with no rebase in
-- progress git exits 128 and the notice carries the original message.
otter.command.register("git_rebase_abort", {
  description = "Git: abort an in-progress rebase",
  category = "git",
  handler = function()
    if not writable() then return end
    otter.message.post("warn", "Abort rebase?", {
      source = "git",
      detail = "Uncommitted conflict resolutions will be lost.",
      actions = {
        {
          label = "Abort",
          run = function()
            -- The card can sit while the mode never changes; keep the
            -- read-only guard's contract.
            if otter.git.read_only() then
              post("warn", "Read-only instance")
              return
            end
            local id = otter.git.run_async({ "rebase", "--abort" },
              function(result)
                if result.cancelled then
                  return
                end
                if result.code == 0 then
                  otter.git.refresh_status()
                  post("info", "Rebase aborted")
                  return
                end
                post("error",
                     failure_text(result, "git rebase --abort failed"))
              end)
            if id == 0 then
              post("warn", "Git is unavailable")
            end
          end,
        },
        { label = "Cancel", run = function() end },
      },
    })
  end,
})

-- -- G-V2c-2: stash and worktree actions ---------------------------------

otter.command.register("git_stash_pop", {
  description = "Git: pop the selected stash",
  category = "git",
  handler = function()
    if not writable() then return end
    local row = stash_selection()
    if row == nil then return end
    local index, why = stash_index(row.ref)
    if index == nil then
      post("warn", why)
      return
    end
    local id = otter.git.stash_pop(index, function(result)
      if result.cancelled then
        return
      end
      if result.code == 0 then
        otter.git.refresh_status()
        emit_operation("stash_pop", row.ref)
        post("info", "Stash popped")
        return
      end
      -- git may print the marker to stdout and the "entry is kept" summary
      -- to stderr: has_conflict() scans both. The merge view is a
      -- marker-aware buffer, not an auto-opening pane, so the contract is a
      -- notice plus a status refresh (the unmerged rows become actionable on
      -- the Status tab).
      if has_conflict(result) then
        otter.git.refresh_status()
        emit_conflict("stash_pop", row.ref, conflict_output(result))
        post("warn",
             "Stash pop left conflicts; resolve them from the Status tab")
        return
      end
      -- Not every failure is a marker conflict: the tracked hunks can apply
      -- cleanly and the pop then abort on an untracked collision, so the tree
      -- may differ even here. Refresh before reporting.
      otter.git.refresh_status()
      post("error", failure_text(result, "git stash pop failed"))
    end)
    if id == 0 then
      post("warn", "Git is unavailable")
    end
  end,
})

otter.command.register("git_stash_apply", {
  description = "Git: apply the selected stash",
  category = "git",
  handler = function()
    if not writable() then return end
    local row = stash_selection()
    if row == nil then return end
    local index, why = stash_index(row.ref)
    if index == nil then
      post("warn", why)
      return
    end
    local id = otter.git.stash_apply(index, function(result)
      if result.cancelled then
        return
      end
      if result.code == 0 then
        otter.git.refresh_status()
        emit_operation("stash_apply", row.ref)
        post("info", "Stash applied")
        return
      end
      -- Like a pop, an apply can leave unmerged rows (and the entry stays).
      if has_conflict(result) then
        otter.git.refresh_status()
        emit_conflict("stash_apply", row.ref, conflict_output(result))
        post("warn",
             "Stash apply left conflicts; resolve them from the Status tab")
        return
      end
      -- A failed apply can still have touched the tree; the panel must not
      -- keep showing the pre-apply grouping.
      otter.git.refresh_status()
      post("error", failure_text(result, "git stash apply failed"))
    end)
    if id == 0 then
      post("warn", "Git is unavailable")
    end
  end,
})

otter.command.register("git_stash_drop", {
  description = "Git: drop the selected stash",
  category = "git",
  handler = function()
    if not writable() then return end
    local row = stash_selection()
    if row == nil then return end
    local ref = row.ref
    local index, why = stash_index(ref)
    if index == nil then
      post("warn", why)
      return
    end
    otter.message.post("warn", "Drop stash " .. ref .. "?", {
      source = "git",
      actions = {
        {
          label = "Drop",
          run = function()
            -- The read-only latch is taken once at startup, but the card may
            -- sit while the mode never changes; keep the guard's contract.
            if otter.git.read_only() then
              post("warn", "Read-only instance")
              return
            end
            run_typed(
              function(cb) return otter.git.stash_drop(index, cb) end,
              "git stash drop failed", "Stash dropped", "stash_drop", ref)
          end,
        },
        { label = "Cancel", run = function() end },
      },
    })
  end,
})

otter.command.register("git_worktree_remove", {
  description = "Git: remove the selected worktree",
  category = "git",
  handler = function()
    if not writable() then return end
    local row = worktree_selection()
    if row == nil then return end
    if row.current then
      post("warn", "Cannot remove the current worktree")
      return
    end
    local path = row.path
    -- The panel spells a detached worktree "(detached)"; records keep the
    -- kernel's empty-string convention so a re-add can pick the mode.
    local branch = row.branch == "(detached)" and "" or row.branch
    local remove, confirm_force
    remove = function(force)
      local id = otter.git.worktree_remove(path, force, function(result)
        if result.cancelled then
          return
        end
        if result.code == 0 then
          otter.git.refresh_status()
          -- Record first: a hook handler reacting to worktree_remove may
          -- undo it, and the record it undoes must already be on the stack.
          record_worktree_undo("worktree_remove", path, branch,
                               "remove worktree " .. path)
          emit_operation("worktree_remove", path)
          post("info", "Worktree removed")
          return
        end
        -- A dirty worktree or one with unpushed commits is the ONLY refusal
        -- that asks for a second card (the kernel appends "force required");
        -- locked/prunable/missing failures keep the single-card failure.
        if not force and text_contains(result, "force required") then
          confirm_force()
          return
        end
        post("error", failure_text(result, "git worktree remove failed"))
      end)
      if id == 0 then
        post("warn", "Git is unavailable")
      end
    end
    confirm_force = function()
      otter.message.post("warn", "Remove worktree " .. path .. " anyway?", {
        source = "git",
        detail = "Any local changes and unpushed commits in the worktree "
                 .. "will be lost.",
        actions = {
          {
            label = "Force",
            run = function()
              -- The read-only latch is fixed at startup, but the card may sit
              -- while the mode never changes; keep the guard's contract.
              if otter.git.read_only() then
                post("warn", "Read-only instance")
                return
              end
              remove(true)
            end,
          },
          { label = "Cancel", run = function() end },
        },
      })
    end
    otter.message.post("warn", "Remove worktree " .. path .. "?", {
      source = "git",
      actions = {
        {
          label = "Remove",
          run = function()
            if otter.git.read_only() then
              post("warn", "Read-only instance")
              return
            end
            remove(false)
          end,
        },
        { label = "Cancel", run = function() end },
      },
    })
  end,
})

otter.command.register("git_worktree_lock", {
  description = "Git: lock the selected worktree",
  category = "git",
  handler = function()
    if not writable() then return end
    local row = worktree_selection()
    if row == nil then return end
    run_typed(function(cb) return otter.git.worktree_lock(row.path, cb) end,
              "git worktree lock failed", "Worktree locked", "worktree_lock",
              row.path)
  end,
})

otter.command.register("git_worktree_unlock", {
  description = "Git: unlock the selected worktree",
  category = "git",
  handler = function()
    if not writable() then return end
    local row = worktree_selection()
    if row == nil then return end
    run_typed(function(cb) return otter.git.worktree_unlock(row.path, cb) end,
              "git worktree unlock failed", "Worktree unlocked",
              "worktree_unlock", row.path)
  end,
})

otter.command.register("git_worktree_move", {
  description = "Git: move the selected worktree",
  category = "git",
  handler = function()
    if not writable() then return end
    local row = worktree_selection()
    if row == nil then return end
    if row.current then
      post("warn", "Cannot move the current worktree")
      return
    end
    local from = row.path
    -- No confirmation card: a move is reversible. The binding/git refuse the
    -- current, main and locked cases; a dirty worktree moves.
    otter.prompt.ask("Worktree new path", function(path)
      if path == "" then
        post("warn", "A worktree path is required")
        return
      end
      if path:sub(1, 1) == "~" then
        post("warn", "Worktree path must be absolute ('~' is not expanded)")
        return
      end
      run_typed(function(cb) return otter.git.worktree_move(from, path, cb) end,
                "git worktree move failed", "Worktree moved", "worktree_move",
                path)
    end, { initial = from .. "-moved" })
  end,
})

otter.command.register("git_worktree_repair", {
  description = "Git: repair the selected worktree after a manual move",
  category = "git",
  handler = function()
    if not writable() then return end
    local row = worktree_selection()
    if row == nil then return end
    local old_path = row.path
    otter.prompt.ask("New path of the moved worktree (repair)", function(path)
      if path == "" then
        post("warn", "A worktree path is required")
        return
      end
      -- Bare repair reports the broken gitdir but does not reconnect it: the
      -- new path must be entered, not the unchanged default.
      if same_path(path, old_path) then
        post("warn", "Enter the new path after the manual move")
        return
      end
      if path:sub(1, 1) == "~" then
        post("warn", "Worktree path must be absolute ('~' is not expanded)")
        return
      end
      run_typed(function(cb) return otter.git.worktree_repair(path, cb) end,
                "git worktree repair failed", "Worktree repaired",
                "worktree_repair", path)
    end, { initial = old_path })
  end,
})

otter.command.register("git_worktree_add", {
  description = "Git: add a linked worktree",
  category = "git",
  handler = function()
    if not writable() then return end
    otter.prompt.ask("Worktree path", function(path)
      if path == "" then
        post("warn", "A worktree path is required")
        return
      end
      -- A leading '~' would resolve as a literal directory named "~" under
      -- the repository's parent; nothing expands it, so refuse outright.
      if path:sub(1, 1) == "~" then
        post("warn", "Worktree path must be absolute ('~' is not expanded)")
        return
      end
      -- Esc here cancels the whole command: no job runs, no directory is
      -- created. An empty branch creates a detached worktree at HEAD; a name
      -- that already exists as a branch is checked out, a new one is created.
      otter.prompt.ask(
        "Branch (empty = detached; existing = check out; new = create)",
        function(branch)
          -- One add attempt. `new` may still collide when the branch appears
          -- between the probe below and `git worktree add -b`; that exact
          -- failure is retried once as an existing-branch checkout (no loop).
          local add
          add = function(mode)
            local id = otter.git.worktree_add(path, branch, mode,
              function(result)
                if result.cancelled then
                  return
                end
                if result.code == 0 then
                  otter.git.refresh_status()
                  -- Record once, after the final success: the "new" -> "existing"
                  -- fallback above may retry, and only the last attempt ran. A
                  -- hook handler may undo at once, so the record goes in first.
                  record_worktree_undo("worktree_add", path, branch,
                                       "add worktree " .. path)
                  emit_operation("worktree_add", path)
                  post("info", "Worktree added")
                  return
                end
                if mode == "new" and
                   text_contains(result, "a branch named") then
                  add("existing")
                  return
                end
                post("error", failure_text(result, "git worktree add failed"))
              end)
            if id == 0 then
              post("warn", "Git is unavailable")
            end
          end
          if branch == "" then
            add("detached")
            return
          end
          -- The probe only decides which mode to ask the kernel for; its own
          -- failure is not fatal (an unreadable ref reads as "new", and the
          -- fallback above still rescues a false negative).
          local probe = otter.git.run_async(
            { "rev-parse", "--verify", "--quiet", "refs/heads/" .. branch },
            function(result)
              if result.cancelled then
                return
              end
              add(result.code == 0 and "existing" or "new")
            end)
          if probe == 0 then
            post("warn", "Git is unavailable")
          end
        end)
    end, { initial = default_worktree_dir() })
  end,
})

otter.command.register("git_worktree_prune", {
  description = "Git: prune stale worktree records",
  category = "git",
  handler = function()
    if not writable() then return end
    otter.message.post("warn", "Prune stale worktree records?", {
      source = "git",
      detail = "Removes admin records whose directories are gone; "
        .. "checked-out directories are not deleted.",
      actions = {
        {
          label = "Prune",
          run = function()
            -- The card can sit while the mode never changes; keep the
            -- read-only guard's contract.
            if otter.git.read_only() then
              post("warn", "Read-only instance")
              return
            end
            run_typed(
              function(cb) return otter.git.worktree_prune(cb) end,
              "git worktree prune failed", "Prune complete",
              "worktree_prune", "")
          end,
        },
        { label = "Cancel", run = function() end },
      },
    })
  end,
})

-- -- G18-EXT1: tag and remote actions --------------------------------------

-- A Tags command needs a TAG row: the name is positional, and an empty one
-- would name nothing while git still resolves some other ref.
local function tag_selection()
  local row = otter.git.panel_selection()
  if row ~= nil and row.tab == "tags" and row.name ~= nil
     and row.name ~= "" then
    return row
  end
  post("warn", "Select a tag row")
  return nil
end

local function remote_selection()
  local row = otter.git.panel_selection()
  if row ~= nil and row.tab == "remotes" and row.name ~= nil
     and row.name ~= "" then
    return row
  end
  post("warn", "Select a remote row")
  return nil
end

otter.command.register("git_tag_create", {
  description = "Git: create a tag at HEAD",
  category = "git",
  handler = function()
    if not writable() then return end
    otter.prompt.ask("Tag name", function(name)
      if name == "" then
        post("warn", "Tag name is required")
        return
      end
      run_typed(function(cb) return otter.git.tag_create(name, cb) end,
                "git tag failed", "Tag created", "tag_create", name)
    end)
  end,
})

otter.command.register("git_tag_delete", {
  description = "Git: delete the selected tag",
  category = "git",
  handler = function()
    if not writable() then return end
    local row = tag_selection()
    if row == nil then return end
    local name = row.name
    otter.message.post("warn", "Delete tag " .. name .. "?", {
      source = "git",
      actions = {
        {
          label = "Delete",
          run = function()
            -- The read-only latch is taken once at startup, but the card may
            -- sit while the mode never changes; keep the guard's contract.
            if otter.git.read_only() then
              post("warn", "Read-only instance")
              return
            end
            run_typed(function(cb) return otter.git.tag_delete(name, cb) end,
                      "git tag delete failed", "Tag deleted", "tag_delete",
                      name)
          end,
        },
        { label = "Cancel", run = function() end },
      },
    })
  end,
})

otter.command.register("git_remote_add", {
  description = "Git: add a remote",
  category = "git",
  handler = function()
    if not writable() then return end
    otter.prompt.ask("Remote name", function(name)
      if name == "" then
        post("warn", "Remote name is required")
        return
      end
      -- The URL prompt opens from the name prompt's submit callback, which
      -- runs after the prompt state has been left.
      otter.prompt.ask("Remote URL", function(url)
        if url == "" then
          post("warn", "Remote URL is required")
          return
        end
        run_typed(function(cb) return otter.git.remote_add(name, url, cb) end,
                  "git remote add failed", "Remote added", "remote_add", name)
      end)
    end)
  end,
})

otter.command.register("git_remote_remove", {
  description = "Git: remove the selected remote",
  category = "git",
  handler = function()
    if not writable() then return end
    local row = remote_selection()
    if row == nil then return end
    local name = row.name
    otter.message.post("warn", "Remove remote " .. name .. "?", {
      source = "git",
      actions = {
        {
          label = "Remove",
          run = function()
            if otter.git.read_only() then
              post("warn", "Read-only instance")
              return
            end
            run_typed(
              function(cb) return otter.git.remote_remove(name, cb) end,
              "git remote remove failed", "Remote removed", "remote_remove",
              name)
          end,
        },
        { label = "Cancel", run = function() end },
      },
    })
  end,
})

-- -- G18-EXT20: network actions --------------------------------------------

-- A Remotes card acts on the row it was opened from; a key or an empty page
-- uses git's default remote (""). The ROW only counts while the git panel
-- holds focus: a hidden panel keeps its old selection, and a key pressed from
-- the editor must not inherit it. Fetch and Push honor the row; Pull
-- integrates the upstream and takes no remote.
local function selected_remote()
  local focused = otter.panel.focused()
  if focused == "" or otter.panel.kind(focused) ~= "git" then
    return ""
  end
  local row = otter.git.panel_selection()
  if row ~= nil and row.tab == "remotes" and type(row.name) == "string"
     and row.name ~= "" then
    return row.name
  end
  return ""
end

-- Fetch and Push run on the network lane; the typed binding still takes an
-- optional remote. Pull integrates the upstream and is the only one that can
-- leave a merge (or rebase) conflict behind. None of the three records undo:
-- a network transport is not an Otter state move.
otter.command.register("git_fetch", {
  description = "Git: fetch a remote",
  category = "git",
  handler = function()
    if not writable() then return end
    local remote = selected_remote()
    run_typed(function(cb) return otter.git.fetch(remote, cb) end,
              "git fetch failed", "Fetched", "fetch", remote)
  end,
})

otter.command.register("git_pull", {
  description = "Git: pull the upstream branch",
  category = "git",
  handler = function()
    if not writable() then return end
    local id = otter.git.pull(function(result)
      if result.cancelled then
        return
      end
      if result.code == 0 then
        otter.git.refresh_status()
        emit_operation("pull", "")
        post("info", "Pulled")
        return
      end
      if has_conflict(result) then
        otter.git.refresh_status()
        -- The integration may be a merge or a rebase (pull.rebase), so the op
        -- names the pull rather than guessing; the conflict latch and
        -- auto-open ignore the op.
        emit_conflict("pull", "", conflict_output(result))
        post("warn", "Pull left conflicts — resolve them, then commit (merge) "
                       .. "or continue the rebase in a terminal; or abort the "
                       .. "operation from the Branches menu.")
        return
      end
      post("error", failure_text(result, "git pull failed"))
    end)
    if id == 0 then
      post("warn", "Git is unavailable")
    end
  end,
})

otter.command.register("git_push", {
  description = "Git: push the current branch",
  category = "git",
  handler = function()
    if not writable() then return end
    local remote = selected_remote()
    local title = remote ~= ""
        and ("Push to " .. remote .. "?") or "Push the current branch?"
    local detail = remote ~= ""
        and ("Commits will be pushed to " .. remote .. ".")
        or "Commits will be pushed to the upstream remote."
    otter.message.post("warn", title, {
      source = "git",
      detail = detail,
      actions = {
        {
          label = "Push",
          run = function()
            -- The card can sit while the mode never changes; keep the
            -- read-only guard's contract.
            if otter.git.read_only() then
              post("warn", "Read-only instance")
              return
            end
            run_typed(function(cb) return otter.git.push(remote, cb) end,
                      "git push failed", "Pushed", "push", remote)
          end,
        },
        { label = "Cancel", run = function() end },
      },
    })
  end,
})

-- -- G18-EXT15: local branch actions --------------------------------------

otter.command.register("git_branch_create", {
  description = "Git: create and check out a branch",
  category = "git",
  handler = function()
    if not writable() then return end
    otter.prompt.ask("New branch name", function(name)
      if name == "" then
        post("warn", "Branch name is required")
        return
      end
      run_typed(function(cb) return otter.git.branch_create(name, cb) end,
                "git branch create failed", "Branch created", "branch_create",
                name)
    end)
  end,
})

otter.command.register("git_branch_rename", {
  description = "Git: rename the selected branch",
  category = "git",
  handler = function()
    if not writable() then return end
    local row = branch_selection()
    if row == nil then return end
    local previous = row.name
    otter.prompt.ask("Rename branch " .. previous .. " to", function(name)
      if name == "" then
        post("warn", "A new branch name is required")
        return
      end
      if name == previous then
        post("warn", "The branch already has that name")
        return
      end
      run_typed(
        function(cb) return otter.git.branch_rename(previous, name, cb) end,
        "git branch rename failed", "Branch renamed", "branch_rename", name)
    end, { initial = previous })
  end,
})

otter.command.register("git_branch_delete", {
  description = "Git: delete the selected branch",
  category = "git",
  handler = function()
    if not writable() then return end
    local row = branch_selection()
    if row == nil then return end
    local name = row.name
    local remove, confirm_force
    remove = function(force)
      local id = otter.git.branch_delete(name, force, function(result)
        if result.cancelled then
          return
        end
        if result.code == 0 then
          otter.git.refresh_status()
          emit_operation("branch_delete", name)
          post("info", "Branch deleted")
          return
        end
        -- An unmerged branch is the ONLY refusal that asks for a second card;
        -- a checked-out branch, a name used by another worktree or a missing
        -- branch keeps the single-card failure.
        if not force and text_contains(result, "not fully merged") then
          confirm_force()
          return
        end
        post("error", failure_text(result, "git branch delete failed"))
      end)
      if id == 0 then
        post("warn", "Git is unavailable")
      end
    end
    confirm_force = function()
      otter.message.post("warn", "Delete branch " .. name .. " anyway?", {
        source = "git",
        detail = "The branch has commits not merged into HEAD; they will be "
                 .. "lost.",
        actions = {
          {
            label = "Delete anyway",
            run = function()
              -- The read-only latch is taken once at startup, but the card may
              -- sit while the mode never changes; keep the guard's contract.
              if otter.git.read_only() then
                post("warn", "Read-only instance")
                return
              end
              remove(true)
            end,
          },
          { label = "Cancel", run = function() end },
        },
      })
    end
    otter.message.post("warn", "Delete branch " .. name .. "?", {
      source = "git",
      actions = {
        {
          label = "Delete",
          run = function()
            if otter.git.read_only() then
              post("warn", "Read-only instance")
              return
            end
            remove(false)
          end,
        },
        { label = "Cancel", run = function() end },
      },
    })
  end,
})

-- -- G-L5: undo / redo commands ------------------------------------------

-- Read live on every undo/redo: config.undo.mode = "hard" (or, while the
-- config field is nil, the legacy otter.git.undo_mode = "hard") opts into
-- the confirmation card; everything else is "soft" (HEAD moves only).
local function hard_mode()
  local mode = config_section("undo").mode
  if mode == nil then
    return otter.git.undo_mode == "hard"
  end
  return mode == "hard"
end

local function short_oid(oid)
  return string.sub(oid, 1, 7)
end

-- One recorded reset through the typed binding. `hard` also discards
-- worktree changes, so a caller confirms it first. Exactly one of
-- on_success/on_failure runs.
local function reset_head(target, hard, on_success, on_failure)
  local id = otter.git.reset(target, hard and "hard" or "soft",
    function(result)
      if result.cancelled then
        on_failure()
        return
      end
      if result.code == 0 then
        otter.git.refresh_status()
        on_success()
      else
        post("error", failure_text(result, "git reset failed"))
        on_failure()
      end
    end)
  if id == 0 then
    post("warn", "Git is unavailable")
    on_failure()
  end
end

-- A checkout record is undone by checking its branch out again: a reset
-- would move the CURRENT branch's ref, which is the wrong branch.
local function checkout_state(state, on_success, on_failure)
  local args
  if state.branch ~= "" then
    args = { "checkout", state.branch }
  else
    args = { "checkout", "--detach", state.head }
  end
  local id = otter.git.run_async(args, function(result)
    if result.cancelled then
      on_failure()
      return
    end
    if result.code == 0 then
      otter.git.refresh_status()
      on_success()
    else
      post("error", failure_text(result, "git checkout failed"))
      on_failure()
    end
  end)
  if id == 0 then
    post("warn", "Git is unavailable")
    on_failure()
  end
end

-- A record's repo root pins it to one workspace: a workspace switch keeps
-- the Lua state, so an old record must never reset the new repository's
-- HEAD. nil = empty stack, false = cleared after a mismatch (already
-- reported), otherwise the top record.
local function history_top(stack)
  local record = stack[#stack]
  if record == nil then
    return nil
  end
  if record.repo_root ~= otter.workspace.root() then
    clear_undo()
    post("warn", "History cleared: workspace changed")
    return false
  end
  return record
end

-- Undo targets the recorded before-state; the state captured just before
-- the move becomes the redo anchor. Only one move runs at a time, and the
-- record is popped by identity after the success (a second Undo pressed
-- while this one is in flight is refused, so the stacks cannot desync).
local undo_busy = false

local function apply_record(record, target, hard, on_success, on_failure)
  if record.kind == "checkout" then
    checkout_state(target, on_success, on_failure)
    return
  end
  reset_head(target.head, hard, on_success, on_failure)
end

-- A worktree record names no HEAD state: undo/redo re-run the inverse or the
-- original worktree operation instead of resetting. The branch survives a
-- remove, so a re-add checks an existing branch out (or detaches when the
-- record carries none); a branch gone in the meantime leaves the record.
local function add_worktree_record(record, on_success, on_failure)
  local branch = record.branch or ""
  local mode = branch == "" and "detached" or "existing"
  local id = otter.git.worktree_add(record.path, branch, mode,
    function(result)
      if result.cancelled then
        on_failure()
        return
      end
      if result.code == 0 then
        otter.git.refresh_status()
        on_success()
        return
      end
      post("error", failure_text(result, "git worktree add failed"))
      on_failure()
    end)
  if id == 0 then
    post("warn", "Git is unavailable")
    on_failure()
  end
end

-- The typed remove binding requires an absolute path; worktree_add accepted a
-- relative one and resolved it beside the repository. Resolve the recorded
-- input the same way so an add/undo pair keeps one spelling.
local function worktree_remove_path(record)
  local path = record.path or ""
  if path == "" then
    return path
  end
  local first = path:sub(1, 1)
  if first == "/" or first == "\\" or path:match("^%a:[/\\]") then
    return path
  end
  local root = otter.git.repo_root()
  local parent = root:match("^(.*)[/\\][^/\\]+$")
  if parent == nil then
    return path
  end
  return parent .. "/" .. path
end

-- Remove first without force; a dirty/unpushed refusal re-asks through the
-- force card. The busy latch is released before the card opens (like the
-- hard-reset card), so a Cancel or a dismissed card cannot leave undo
-- latched; the Force action takes it again after checking the record is
-- still on top.
local function remove_worktree_record(record, on_success, on_failure, on_wait,
                                      on_resume)
  local path = worktree_remove_path(record)
  local remove, confirm
  remove = function(force)
    local id = otter.git.worktree_remove(path, force, function(result)
      if result.cancelled then
        on_failure()
        return
      end
      if result.code == 0 then
        otter.git.refresh_status()
        on_success()
        return
      end
      if not force and text_contains(result, "force required") then
        on_wait()
        confirm()
        return
      end
      post("error", failure_text(result, "git worktree remove failed"))
      on_failure()
    end)
    if id == 0 then
      post("warn", "Git is unavailable")
      on_failure()
    end
  end
  confirm = function()
    otter.message.post("warn", "Remove worktree " .. path .. " anyway?", {
      source = "git",
      detail = "Any local changes and unpushed commits in the worktree "
               .. "will be lost.",
      actions = {
        {
          label = "Force",
          run = function()
            -- The card may sit while nothing moves; keep the guard's contract.
            if otter.git.read_only() then
              post("warn", "Read-only instance")
              return
            end
            if not on_resume() then
              return -- the record moved off the top while the card sat
            end
            remove(true)
          end,
        },
        { label = "Cancel", run = function() end },
      },
    })
  end
  remove(false)
end

-- Worktree records skip the HEAD capture/expectation (they move no HEAD).
-- Undo runs the inverse: add -> remove, remove -> add. Redo replays the
-- original direction. The record pops only on success.
local function run_worktree_history(stack, other, direction, record)
  local function done()
    undo_busy = false
    if stack[#stack] ~= record then
      return -- a stale completion must not pop a newer record
    end
    table.remove(stack)
    other[#other + 1] = record
    emit_operation(direction, record.path)
    post("info", (direction == "undo" and "Undid " or "Redid ")
                   .. record.label)
  end
  local function failed()
    undo_busy = false
    -- The record stays: the move did not happen.
  end
  local function wait_for_force()
    undo_busy = false
    -- The record stays; the force card decides whether to resume.
  end
  local function resume_force()
    if stack[#stack] ~= record then
      post("warn", "History is stale: the record moved")
      return false
    end
    undo_busy = true
    return true
  end
  undo_busy = true
  local re_adds = (record.kind == "worktree_remove") == (direction == "undo")
  if re_adds then
    add_worktree_record(record, done, failed)
  else
    remove_worktree_record(record, done, failed, wait_for_force, resume_force)
  end
end

local function run_history(stack, other, direction, verb)
  if rebase_running then
    post("warn", "Another git operation is in progress")
    return
  end
  if undo_busy then
    post("warn", "An undo is already running")
    return
  end
  if smart ~= nil then
    post("warn", "A git operation is already running")
    return
  end
  local record = history_top(stack)
  if record == nil then
    post("warn", "Nothing to " .. verb)
    return
  end
  if record == false then
    return
  end
  -- Worktree records carry no before/after HEAD state: they take their own
  -- inverse/original path and never consult the hard-mode reset card.
  if record.kind == "worktree_add" or record.kind == "worktree_remove" then
    run_worktree_history(stack, other, direction, record)
    return
  end
  local target = direction == "undo" and record.before or record.after
  -- The record is an operation from `before` to `after`; undoing expects
  -- to find the after state and redos the before state. An external HEAD
  -- move invalidates the record: refuse instead of resetting over it.
  local expected = direction == "undo" and record.after or record.before
  local function done()
    undo_busy = false
    if stack[#stack] ~= record then
      return -- a stale completion must not pop a newer record
    end
    table.remove(stack)
    other[#other + 1] = record -- the same operation, the other direction
    emit_operation(direction,
                   target.branch ~= "" and target.branch or target.head)
    post("info", (direction == "undo" and "Undid " or "Redid ")
                   .. record.label)
  end
  local function failed()
    undo_busy = false
    -- The record stays: the move did not happen.
  end
  -- The move is submitted only after the state check; a hard reset waits
  -- for its card (the latch is taken when the card's Reset is chosen, so a
  -- Cancel or a dismissed card cannot leave it latched).
  local function begin(hard)
    undo_busy = true
    capture_state(function(anchor)
      if anchor == nil then
        undo_busy = false
        post("error", "Cannot read HEAD")
        return
      end
      if not same_state(anchor, expected) then
        undo_busy = false
        post("warn", "History is stale: HEAD moved outside Otter")
        return
      end
      apply_record(record, target, hard, done, failed)
    end)
  end
  if record.kind ~= "checkout" and hard_mode() then
    otter.message.post("warn",
      "Reset --hard to " .. short_oid(target.head)
        .. "? Uncommitted changes will be lost.", {
        source = "git",
        actions = {
          {
            label = "Reset",
            run = function()
              -- The card can sit while nothing changes; keep the guard.
              if otter.git.read_only() then
                post("warn", "Read-only instance")
                return
              end
              begin(true)
            end,
          },
          { label = "Cancel", run = function() end },
        },
      })
    return
  end
  begin(false)
end

local function run_undo()
  run_history(undo_stack, redo_stack, "undo", "undo")
end

local function run_redo()
  run_history(redo_stack, undo_stack, "redo", "redo")
end

otter.command.register("git_undo", {
  description = "Git: undo the last Otter write",
  category = "git",
  handler = function()
    if not writable() then return end
    run_undo()
  end,
})

otter.command.register("git_redo", {
  description = "Git: redo the last undone Otter write",
  category = "git",
  handler = function()
    if not writable() then return end
    run_redo()
  end,
})

-- -- V2c-1: the panel's context menu (declarative) -----------------------

-- Copies the selected History row's full oid to the system clipboard.
otter.command.register("git_copy_hash", {
  description = "Git: copy the selected commit hash",
  category = "git",
  handler = function()
    local row = otter.git.panel_selection()
    if row == nil or row.tab ~= "history" or row.oid == nil or row.oid == "" then
      post("warn", "No commit selected")
      return
    end
    if not otter.clipboard.set(row.oid) then
      post("warn", "Clipboard unavailable")
      return
    end
    post("info", "Copied " .. row.oid)
  end,
})

-- Checks the selected History commit out in detached HEAD through the undo
-- stack: the record's before-state is the current branch (or a detached
-- head), so Undo restores it. No confirmation card: a detached checkout
-- rewrites nothing and is reversible from the history stack.
otter.command.register("git_history_checkout", {
  description = "Git: check out the selected commit (detached)",
  category = "git",
  handler = function()
    if not writable() then return end
    local row = otter.git.panel_selection()
    if row == nil or row.tab ~= "history" or type(row.oid) ~= "string"
       or row.oid == "" then
      post("warn", "Select a History row")
      return
    end
    local oid = row.oid
    -- Lua patterns have no {4,64} quantifier: spell the length bound out.
    if #oid < 4 or #oid > 64 or string.match(oid, "^%x+$") == nil then
      post("warn", "Invalid commit id")
      return
    end
    local short = short_oid(oid)
    -- The hook and the notice wait for the undo entry: a handler reacting to
    -- op="checkout" can undo the move it just observed.
    with_undo("checkout", "check out " .. short, function(done)
      local id = otter.git.run_async({ "checkout", "--detach", oid },
        function(result)
          if result.cancelled then
            done(false)
            return
          end
          if result.code == 0 then
            otter.git.refresh_status()
            done(true)
          else
            post("error", failure_text(result, "git checkout failed"))
            done(false)
          end
        end)
      if id == 0 then
        post("warn", "Git is unavailable")
        done(false)
      end
    end, function()
      emit_operation("checkout", short)
      post("info", "Checked out " .. short .. " (detached)")
    end)
  end,
})

-- One commit reverted into a new commit on top of HEAD. The History row names
-- the commit; a revert ADDS history instead of rewriting it, so there is no
-- confirmation card. A conflicted revert leaves HEAD where it was (no undo
-- record) and resolution happens from the Status tab; `git revert --abort` is
-- the documented escape. A merge commit has no default parent, so v1 lets git
-- report its own refusal rather than picking a side.
otter.command.register("git_revert_commit", {
  description = "Git: revert the selected commit",
  category = "git",
  handler = function()
    if not writable() then return end
    local row = otter.git.panel_selection()
    -- Lua patterns have no {4,64} quantifier: spell the length bound out.
    if row == nil or row.tab ~= "history" or type(row.oid) ~= "string"
       or #row.oid < 4 or #row.oid > 64
       or string.match(row.oid, "^%x+$") == nil then
      post("warn", "Select a History row")
      return
    end
    local oid = row.oid
    local short = short_oid(oid)
    with_undo("revert", "revert " .. short, function(done)
      local id = otter.git.run_async({ "revert", "--no-edit", oid },
        function(result)
          if result.cancelled then
            done(false)
            return
          end
          if result.code == 0 then
            otter.git.refresh_status()
            emit_operation("revert", short)
            post("info", "Reverted " .. short)
            done(true)
          elseif result.code == 1 and has_conflict(result) then
            -- HEAD did not move: the record would name an unchanged state.
            -- Both revert hooks name the same 7-char target; `out` keeps the
            -- raw conflict output.
            otter.git.refresh_status()
            emit_conflict("revert", short, conflict_output(result))
            post("warn", "Revert conflicts — resolve from the Status tab, "
                         .. "then use History → Abort revert (or commit to finish)")
            done(false)
          else
            post("error", failure_text(result, "git revert failed"))
            done(false)
          end
        end)
      if id == 0 then
        post("warn", "Git is unavailable")
        done(false)
      end
    end)
  end,
})

-- Cancels an in-progress revert: `git revert --abort` restores HEAD, the
-- index and the worktree to the pre-revert state, so it records no undo and
-- emits no operation hook. A successful abort exits 0; with no revert in
-- progress git exits 128 and the notice carries the original message.
-- Resolving from the Status tab and committing is the other exit (a
-- `--continue` would open an editor and could drop the message).
otter.command.register("git_revert_abort", {
  description = "Git: abort an in-progress revert",
  category = "git",
  handler = function()
    if not writable() then return end
    otter.message.post("warn", "Abort revert?", {
      source = "git",
      detail = "Uncommitted conflict resolutions will be lost.",
      actions = {
        {
          label = "Abort",
          run = function()
            -- The card can sit while the mode never changes; keep the
            -- read-only guard's contract.
            if otter.git.read_only() then
              post("warn", "Read-only instance")
              return
            end
            local id = otter.git.run_async({ "revert", "--abort" },
              function(result)
                if result.cancelled then
                  return
                end
                if result.code == 0 then
                  otter.git.refresh_status()
                  post("info", "Revert aborted")
                  return
                end
                post("error",
                     failure_text(result, "git revert --abort failed"))
              end)
            if id == 0 then
              post("warn", "Git is unavailable")
            end
          end,
        },
        { label = "Cancel", run = function() end },
      },
    })
  end,
})

-- One commit cherry-picked into a new commit on top of HEAD. The History row
-- names the commit; like revert, a cherry-pick ADDS history instead of
-- rewriting it, so there is no confirmation card. A conflicted cherry-pick
-- leaves HEAD where it was (no undo record) and resolution happens from the
-- Status tab; `git cherry-pick --abort` is the documented escape. A merge
-- commit has no default parent, so v1 lets git report its own refusal rather
-- than picking a side.
otter.command.register("git_cherry_pick_commit", {
  description = "Git: cherry-pick the selected commit",
  category = "git",
  handler = function()
    if not writable() then return end
    local row = otter.git.panel_selection()
    -- Lua patterns have no {4,64} quantifier: spell the length bound out.
    if row == nil or row.tab ~= "history" or type(row.oid) ~= "string"
       or #row.oid < 4 or #row.oid > 64
       or string.match(row.oid, "^%x+$") == nil then
      post("warn", "Select a History row")
      return
    end
    local oid = row.oid
    local short = short_oid(oid)
    with_undo("cherry_pick", "cherry-pick " .. short, function(done)
      -- A cherry-pick reuses the original commit message: no editor bridge.
      local id = otter.git.run_async({ "cherry-pick", oid },
        function(result)
          if result.cancelled then
            done(false)
            return
          end
          if result.code == 0 then
            otter.git.refresh_status()
            emit_operation("cherry_pick", short)
            post("info", "Cherry-picked " .. short)
            done(true)
          elseif is_empty_pick(result) then
            -- The patch is already in HEAD: git wrote CHERRY_PICK_HEAD but
            -- committed nothing, so this is neither a success nor a conflict.
            -- Surface the pending state (the Abort command clears it) without
            -- an operation hook or an undo record.
            otter.git.refresh_status()
            post("warn", "Nothing to apply — this commit is already in HEAD "
                         .. "(use History → Abort cherry-pick to clear it)")
            done(false)
          elseif result.code == 1 and has_conflict(result) then
            -- HEAD did not move: the record would name an unchanged state.
            -- Both cherry-pick hooks name the same 7-char target; `out` keeps
            -- the raw conflict output.
            otter.git.refresh_status()
            emit_conflict("cherry_pick", short, conflict_output(result))
            post("warn", "Cherry-pick conflicts — resolve from the Status tab, "
                         .. "then use History → Abort cherry-pick (or commit to finish)")
            done(false)
          else
            post("error", failure_text(result, "git cherry-pick failed"))
            done(false)
          end
        end)
      if id == 0 then
        post("warn", "Git is unavailable")
        done(false)
      end
    end)
  end,
})

-- Cancels an in-progress cherry-pick: `git cherry-pick --abort` restores
-- HEAD, the index and the worktree to the pre-cherry-pick state, so it
-- records no undo and emits no operation hook. A successful abort exits 0;
-- with no cherry-pick in progress git exits 128 and the notice carries the
-- original message. Resolving from the Status tab and committing is the other
-- exit (a `--continue` would open an editor and could drop the message).
otter.command.register("git_cherry_pick_abort", {
  description = "Git: abort an in-progress cherry-pick",
  category = "git",
  handler = function()
    if not writable() then return end
    otter.message.post("warn", "Abort cherry-pick?", {
      source = "git",
      detail = "Uncommitted conflict resolutions will be lost.",
      actions = {
        {
          label = "Abort",
          run = function()
            -- The card can sit while the mode never changes; keep the
            -- read-only guard's contract.
            if otter.git.read_only() then
              post("warn", "Read-only instance")
              return
            end
            local id = otter.git.run_async({ "cherry-pick", "--abort" },
              function(result)
                if result.cancelled then
                  return
                end
                if result.code == 0 then
                  otter.git.refresh_status()
                  post("info", "Cherry-pick aborted")
                  return
                end
                post("error",
                     failure_text(result, "git cherry-pick --abort failed"))
              end)
            if id == 0 then
              post("warn", "Git is unavailable")
            end
          end,
        },
        { label = "Cancel", run = function() end },
      },
    })
  end,
})

-- otter.git.menu names an already-registered command per row; the App
-- resolves the names at open time and skips unknown ones. Only absent tabs
-- are filled, so a user table assigned before this plugin runs replaces a
-- tab wholesale.
local menu = otter.git.menu
if menu ~= nil then
  if menu.status == nil then
    menu.status = {
      { label = "Stage",     command = "git_stage" },
      { label = "Unstage",   command = "git_unstage" },
      { label = "Discard",   command = "git_discard" },
      { label = "Open diff", command = "git_panel_open" },
      -- Whole-tree actions: row_agnostic keeps them working when a status
      -- install regroups the rows while the card is open.
      { label = "Stage all",   command = "git_stage_all",
        row_agnostic = true },
      { label = "Unstage all", command = "git_unstage_all",
        row_agnostic = true },
      { label = "Commit…",     command = "git_commit",
        row_agnostic = true },
    }
  end
  if menu.branches == nil then
    menu.branches = {
      { label = "Checkout",     command = "git_checkout_branch" },
      { label = "Merge",        command = "git_merge_branch" },
      { label = "Rebase onto…", command = "git_rebase_branch" },
      { label = "Abort merge",  command = "git_merge_abort" },
      { label = "Abort rebase", command = "git_rebase_abort" },
      { label = "Create branch…", command = "git_branch_create" },
      { label = "Rename branch…", command = "git_branch_rename" },
      { label = "Delete branch",  command = "git_branch_delete" },
    }
  end
  if menu.tags == nil then
    menu.tags = {
      { label = "Create tag…", command = "git_tag_create" },
      { label = "Delete tag",  command = "git_tag_delete" },
    }
  end
  if menu.remotes == nil then
    menu.remotes = {
      { label = "Add remote…",   command = "git_remote_add" },
      { label = "Remove remote", command = "git_remote_remove" },
      { label = "Fetch",         command = "git_fetch" },
      { label = "Pull",          command = "git_pull" },
      { label = "Push",          command = "git_push" },
    }
  end
  if menu.history == nil then
    menu.history = {
      { label = "Open commit",        command = "git_panel_open" },
      { label = "Checkout",           command = "git_history_checkout" },
      { label = "Copy hash",          command = "git_copy_hash" },
      { label = "Revert commit",      command = "git_revert_commit" },
      { label = "Abort revert",       command = "git_revert_abort" },
      { label = "Cherry-pick commit", command = "git_cherry_pick_commit" },
      { label = "Abort cherry-pick",  command = "git_cherry_pick_abort" },
    }
  end
  if menu.stash == nil then
    menu.stash = {
      { label = "View diff", command = "git_panel_open" },
      { label = "Pop",       command = "git_stash_pop" },
      { label = "Apply",     command = "git_stash_apply" },
      { label = "Drop",      command = "git_stash_drop" },
    }
  end
  if menu.worktrees == nil then
    menu.worktrees = {
      { label = "Add worktree…", command = "git_worktree_add" },
      { label = "Remove",        command = "git_worktree_remove" },
      { label = "Lock",          command = "git_worktree_lock" },
      { label = "Unlock",        command = "git_worktree_unlock" },
      { label = "Move…",         command = "git_worktree_move" },
      { label = "Repair…",       command = "git_worktree_repair" },
      { label = "Prune stale",   command = "git_worktree_prune" },
    }
  end
end

-- After the commands: the binding walker resolves command names at bind time
-- and throws on an unknown one.
otter.keymap.bind({
  ["<leader>g"] = {
    s = "git",
    f = "git_files",
    a = "git_stage",
    r = "git_unstage",
    x = "git_discard",
    X = "git_custom_commands",
    A = "git_stage_all",
    R = "git_unstage_all",
    c = "git_commit",
    C = "git_commit_editor",
    t = "git_panel_toggle",
    -- The Tags/Remotes rows only build a card when a row is under the
    -- pointer, so an empty page needs its own entry into the write actions.
    T = "git_tag_create",
    N = "git_remote_add",
    -- The network actions reach the default remote on an empty page too.
    F = "git_fetch",
    L = "git_pull",
    S = "git_push",
    b = "git_branch_create",
    -- The Worktrees page's write actions, reachable on an empty page.
    W = "git_worktree_add",
    M = "git_worktree_move",
    E = "git_worktree_repair",
    P = "git_worktree_prune",
    u = "git_undo",
    U = "git_redo",
    v = "git_revert_commit",
    p = "git_cherry_pick_commit",
    o = "git_rebase_branch",
    O = "git_rebase_abort",
  },
})

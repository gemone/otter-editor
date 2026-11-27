-- Built-in file-tree context menu actions (ScriptLoader's builtin phase;
-- OTTER_NO_PLUGIN suppresses them like every built-in asset).
--
-- Rows register through otter.filetree.action(name, fn, opts): fn receives
-- the pressed row's info table {path, name, is_dir, is_symlink, expanded,
-- depth}. A config re-registering the same name overrides the row in place
-- (the duplicate-name replace contract), so these defaults stay overridable
-- without a reset API. The names double as the card's row labels.

-- Directories: open toggles the row inside the panel (the single-click
-- behavior), so the menu entry keeps the same contract.
otter.filetree.action("Open", function(info)
  return otter.filetree.open(info.path)
end, {["for"] = "dir"})

-- Files: reveal selects the row and scrolls it into view.
otter.filetree.action("Reveal", function(info)
  return otter.filetree.reveal(info.path)
end, {["for"] = "file"})

-- Any row: the path lands on the system clipboard (otter.clipboard.set).
otter.filetree.action("Copy path", function(info)
  return otter.clipboard.set(info.path)
end, {["for"] = "any"})

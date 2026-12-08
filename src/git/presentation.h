// Pure presentation helpers over the status snapshot: the status bar's
// branch label and the file tree's mark table. std only; no process, no I/O,
// no logging, so the formatting and the path mapping are unit-tested
// directly (the App only feeds them a snapshot and the trees' roots).
#pragma once

#include "git/status.h"

#include <filesystem>
#include <map>
#include <string>
#include <string_view>

namespace otter::git {

// The status bar's right-hand segment: "main ↑2 ↓1", "HEAD@0123456" when
// detached, plus " MERGING"/" REBASING" and " wt:<name>" for a linked
// worktree. `worktree_name` is empty for the main worktree. An empty head in
// a non-detached repository yields an empty label (the segment stays hidden).
std::string format_branch_label(const Branch_status &branch,
                                std::string_view worktree_name,
                                bool merging, bool rebasing);

// Tree path (the normalized spelling the file tree's nodes carry) -> one
// mark letter. Directories carry the strongest mark of their descendants so
// an ancestor row can tint too.
using Status_marks = std::map<std::filesystem::path, char>;

// Maps the snapshot's repository-relative paths onto the file tree root.
// Only paths under `workspace_root` are marked (the tree may root itself at
// the workspace). `tree_root` is joined component by component — never by
// appending the raw git string, whose separators are platform-dependent.
Status_marks build_status_marks(const Repo_status &status,
                                const std::filesystem::path &repo_root,
                                const std::filesystem::path &workspace_root,
                                const std::filesystem::path &tree_root);

} // namespace otter::git

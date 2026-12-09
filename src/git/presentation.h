// Pure presentation helpers over the status snapshot: the status bar's
// branch label and the file tree's mark table. std only; no process, no I/O,
// no logging, so the formatting and the path mapping are unit-tested
// directly (the App only feeds them a snapshot and the trees' roots).
#pragma once

#include "git/status.h"

#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <vector>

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

// One line of the git panel's Status tab: a group header or a file row.
struct Git_panel_row {
  enum class Kind : std::uint8_t { header, file };
  Kind kind = Kind::file;
  // The display line: "XY path" for a file (plus " <- orig" for a
  // rename/copy), the group title for a header ("Staged (2)").
  std::string text;
  std::string path; // the file row's repository-relative path; empty on headers
  char index = ' '; // porcelain column letters, for the row colour
  char worktree = ' ';
  bool unmerged = false;
};

// Builds the Status tab's rows from one snapshot: the Staged, Unstaged and
// Conflicts groups (in that order), each sorted by path, headed only when it
// has rows. Untracked files live in Unstaged with a '?'. A file with both
// index and worktree changes belongs to Staged alone (its index column names
// the staged state). A clean snapshot yields no rows.
std::vector<Git_panel_row> build_git_panel_rows(const Repo_status &status);

} // namespace otter::git

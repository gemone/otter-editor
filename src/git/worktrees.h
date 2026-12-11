// Linked worktrees: the porcelain list parsed as a pure function plus the
// path identity helpers the client uses to mark the current worktree.
// std::filesystem plus the Windows path helper (GetLongPathNameW in
// worktrees.cpp); no child process, no logging.
//
// VERIFIED BYTE LAYOUT (git 2.56.1):
//   git worktree list --porcelain -z
//     one NUL-terminated field token per line, an empty token between
//     records and one after the last (`... branch ...\0\0`). Without -z the
//     same fields arrive one per line and a blank line separates records.
//     A record carries `worktree <path>`, `HEAD <oid>`, then either
//     `branch refs/heads/<short>` or `detached`, then optional `locked
//     [reason]`, `prunable [reason]` and `bare`. A bare record has no HEAD.
//     The stored path is absolute and never quoted.
#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace otter::git {

struct Worktree_info {
  std::filesystem::path path;
  std::string branch;      // short name; empty when detached
  std::string commit_hash; // HEAD oid
  bool is_main = false;
  bool is_current = false;
  bool is_dirty = false;
  bool has_unpushed = false;
  bool is_locked = false;
  // A prunable record's git dir is gone; the client skips its enrichment.
  // The entry stays in the list until `git worktree prune` removes it.
  bool is_prunable = false;
  std::string lock_reason;
};

struct Worktrees_result {
  std::optional<std::vector<Worktree_info>> entries;
  std::string error;
  bool ok() const { return entries.has_value(); }
};

// Empty input is an ok empty list. Bare records are skipped. Any other
// record without a HEAD line is an error, never a partial model.
Worktrees_result parse_worktrees(std::string_view raw);

// The comparison form for worktree paths: weakly_canonical (a missing tail
// stays lexical) plus, on Windows, the long form of the existing prefix
// (GetLongPathNameW expands 8.3 aliases) and ASCII case folding. POSIX is
// only the canonical path, because there case is significant.
std::filesystem::path canonical_worktree_path(const std::filesystem::path &path);

// Component-wise prefix test on the paths as spelled: equality counts as
// "within", so a workspace root placed exactly at a worktree root matches
// that worktree. The caller passes canonical_worktree_path values when the
// two sides may have different spellings.
bool path_is_within(const std::filesystem::path &child,
                    const std::filesystem::path &parent);

} // namespace otter::git

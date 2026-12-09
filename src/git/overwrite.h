// The smart-checkout/merge overwrite verdict: a pure truth table over one
// status snapshot, the target's touched paths and its tracked paths. No
// process, no I/O, no logging — the client worker gathers the three inputs
// and turns the verdict into a Git_slot (exit 0/1/2).
#pragma once

#include "git/status.h"
#include "git/worktrees.h"

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace otter::git {

enum class Overwrite_op : std::uint8_t { checkout, merge };
enum class Overwrite_kind : std::uint8_t {
  clean,
  would_overwrite,
  worktree_elsewhere,
};

struct Overwrite_verdict {
  Overwrite_kind kind = Overwrite_kind::clean;
  // would_overwrite: the overlapping paths, sorted, unique, capped at 50.
  std::vector<std::string> paths;
  // worktree_elsewhere: the worktree that already has the branch checked out.
  std::filesystem::path worktree;

  // 0 clean, 1 would_overwrite, 2 worktree_elsewhere.
  int exit_code() const;
  // NUL-separated paths, or the worktree path as UTF-8 bytes.
  std::string payload() const;
};

// `target_touched` is the renamed/touched path set between HEAD and the
// checkout target (or between HEAD and the merge source): both sides of a
// rename/copy are passed. `target_tracked` is the target's tracked paths,
// used only for untracked collisions. `worktrees` is the checkout listing.
//
// The rule: a dirty path (staged, unstaged or unmerged) or an untracked path
// that the target also touches is an overwrite; an untracked path the target
// tracks is an overwrite even when the target does not change it. Ignored
// rows never count. A merge never reports worktree_elsewhere (merging a
// branch checked out elsewhere is legal).
Overwrite_verdict evaluate_overwrite(
    const Repo_status &status,
    std::span<const std::string> target_touched,
    std::span<const std::string> target_tracked,
    const std::vector<Worktree_info> &worktrees, std::string_view target,
    Overwrite_op op);

} // namespace otter::git

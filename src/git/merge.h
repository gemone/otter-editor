// The merge model (G-K6): the operation markers a git dir carries plus the
// unmerged rows that `git status --porcelain=v2` and `git ls-files -u -z`
// report. Pure parsing and state, std only; no process, no I/O, no logging.
// The merge worker fills Merge_state; the stage reader answers per-stage
// content. Callers parse only after Command_result::ok() and keep the last
// good state when a parse returns an error.
#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace otter::git {

// One conflicted path. `path` is relative to the repo_root the worker was
// given (pass the repository TOP LEVEL so it matches the status cache and
// the file tree); its bytes are untouched;
// `code` is the raw porcelain v2 XY pair ("UU", "UD", ...) and is empty for
// the rows parse_unmerged_stages builds from `git ls-files -u`. A stage is
// present when git recorded a blob for it (1 = base, 2 = ours, 3 = theirs).
struct Conflict_file {
  std::string path;
  std::string code;
  bool has_base = false;
  bool has_ours = false;
  bool has_theirs = false;
};

// One snapshot of the repository's operation state. The flags are
// independent: a rebase and a cherry-pick can each leave their own marker,
// and a merge is in progress exactly when the git dir has a MERGE_HEAD.
// `reverting` covers `git revert` (REVERT_HEAD). `rebase-apply` is also
// what `git am` creates; both fold into `rebasing`.
struct Merge_state {
  bool in_merge = false;
  bool rebasing = false;
  bool cherry_picking = false;
  bool reverting = false;
  std::string merge_head; // full oid; empty when not merging
  std::vector<Conflict_file> conflicts;
};

// The parser never throws. On malformed input it returns no entries and a
// message; the caller keeps the last good state.
struct Unmerged_stages_result {
  std::optional<std::vector<Conflict_file>> entries;
  std::string error;
  bool ok() const { return entries.has_value(); }
};

// Input is the raw stdout of
//   git ls-files -u -z
// Record layout: `<mode> SP <oid> SP <stage> TAB <path>` NUL, one record per
// present stage. The split is at the FIRST TAB because a path may contain
// tabs. Rows for one path are folded into a single Conflict_file in
// first-seen order. Empty input is an ok, empty list; a malformed record,
// a missing TAB, an empty path or a stage other than 1/2/3 is an error
// (never a silent partial).
Unmerged_stages_result parse_unmerged_stages(std::string_view ls_files_u);

// Copies the stage presence from `stages` (the parse of `git ls-files -u -z`)
// onto `conflicts` (the unmerged rows of a status parse), matching by path.
// A conflict with no stage row keeps its flags as they are.
void apply_stage_presence(std::vector<Conflict_file> &conflicts,
                          const std::vector<Conflict_file> &stages);

} // namespace otter::git

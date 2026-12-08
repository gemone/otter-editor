// The status model: one snapshot of `git status --porcelain=v2 -z --branch
// -unormal`, parsed as a pure function. std only; no process, no I/O, no
// logging. The caller parses only after Command_result::ok() and keeps its
// previous snapshot when this returns an error.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace otter::git {

// One side of the porcelain XY pair. `none` is the '.' v2 emits (a few
// producers spell it ' '); `unmerged` occurs only in `u` records.
enum class Change : std::uint8_t {
  none, modified, added, deleted, renamed, copied, type_changed,
  untracked, ignored, unmerged,
};

struct File_status {
  std::string path;      // relative to the repository root, bytes untouched
  std::string orig_path; // rename/copy source; empty otherwise
  Change index = Change::none;
  Change worktree = Change::none;
  bool unmerged = false;
  char raw_x = ' '; // XY exactly as emitted; '?'/'!' records fill Y
  char raw_y = ' ';
};

struct Branch_status {
  std::string head;   // branch name; empty when detached
  bool detached = false;
  std::string oid;    // full object id; empty for a repository with no commits
  std::string upstream;
  int ahead = 0;
  int behind = 0;
  // Not derivable from porcelain v2 headers: the state probe (G-K6) fills
  // these from the git dir (MERGE_HEAD, rebase-merge/, CHERRY_PICK_HEAD).
  bool merging = false;
  bool rebasing = false;
  bool cherry_picking = false;
};

struct Repo_status {
  Branch_status branch;
  std::vector<File_status> files;
};

// The parser never throws. On malformed input it returns no status and a
// message; the caller logs once and keeps the last good snapshot.
struct Status_result {
  std::optional<Repo_status> status;
  std::string error;
  bool ok() const { return status.has_value(); }
};

// Input is the raw stdout of
//   git status --porcelain=v2 -z --branch -unormal
// -z notes: every record (headers included) is NUL-terminated, not
// LF/CRLF-terminated; paths are never quoted; a type-2 record's original
// path is the next NUL-terminated chunk after the record, not a field of it.
Status_result parse_status(std::string_view porcelain);

} // namespace otter::git

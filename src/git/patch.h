// The diff model: one file's unified diff and the helper that rebuilds a
// minimal patch for staging a selection of change lines. std only; no
// process, no I/O, no logging. The caller parses only after
// Command_result::ok() and keeps its previous value when this returns an
// error.
//
// VERIFIED BYTE LAYOUT (git 2.56.1, recorded in the fixtures):
//   git diff --no-color -U3 -- <path>
//     diff --git a/<old> b/<new>
//     index <abbrev>..<abbrev> <mode>
//     --- a/<old>            (or /dev/null when the file is created)
//     +++ b/<new>            (or /dev/null when the file is deleted)
//     @@ -<start>[,<count>] +<start>[,<count>] @@[ <section>]
//     <prefix><text>         prefix ' ', '+' or '-'; '\r' stays line data
//     \ No newline at end of file   (only when a side lacks its final '\n')
//   A metadata-only rename has no ---/+++ and no hunks. A binary file is
//   "Binary files a/X and b/Y differ" (or "GIT binary patch" under --binary)
//   with no hunks at all. Splitting on '\n' keeps every '\r' byte.
#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace otter::git {

// Which pre-image the client asks git to compare against.
enum class Diff_range : std::uint8_t {
  worktree_vs_index, // git diff -- <path>
  index_vs_head,     // git diff --cached -- <path>
  worktree_vs_head,  // git diff HEAD -- <path>
  commit_range,      // git diff <a> <b> -- <path>
};

// One body line. kind is ' ', '+' or '-' for diff lines; '\\' is the
// "\ No newline at end of file" marker and text holds the rest of that line.
struct Diff_line {
  char kind = ' ';
  std::string text;
};

struct Hunk {
  std::int64_t old_start = 0;
  std::int64_t old_lines = 0;
  std::int64_t new_start = 0;
  std::int64_t new_lines = 0;
  std::vector<Diff_line> lines;
};

struct File_diff {
  std::string old_path; // empty when the diff is against /dev/null
  std::string new_path; // empty when the diff is to /dev/null
  bool binary = false;
  std::vector<Hunk> hunks;
};

struct Diff_result {
  std::optional<File_diff> diff;
  std::string error;
  bool ok() const { return diff.has_value(); }
};

// Parses one file's unified diff. Empty input is an error (there is no diff
// header); a metadata-only diff (rename, mode change) is a valid File_diff
// with no hunks. Malformed hunk headers, a body line outside a hunk, a
// truncated hunk and a second `diff --git` block are errors.
Diff_result parse_unified_diff(std::string_view raw);

// Builds a patch that contains `hunk_index` only, with the selected change
// lines ('+'/'-' entries of hunk.lines, addressed by their index) staged.
// An unselected '-' stays in the index, so it is emitted as context; an
// unselected '+' is dropped. `reverse` flips '+'/'-' and the counts (used to
// unstage). Counts are recomputed from the emitted lines and both starts use
// the hunk's old_start, so the patch stands alone against the index under
// `git apply --unidiff-zero`. An invalid hunk index or no selected change
// line yields an empty string.
std::string build_stage_patch(const File_diff &diff, std::size_t hunk_index,
                              std::span<const std::size_t> selected_change_lines,
                              bool reverse = false);

} // namespace otter::git

// The log model: commit summaries for paging and one commit's detail, parsed
// as pure functions. std only; no process, no I/O, no logging. The caller
// parses only after Command_result::ok() and keeps its previous value when
// this returns an error.
//
// VERIFIED BYTE LAYOUT (git 2.56.1, recorded in the fixtures):
//   git log "--format=%H%x00%h%x00%an%x00%ae%x00%at%x00%s" -z ...
//     each commit = six NUL-separated fields (H, h, an, ae, at, subject);
//     -z terminates the subject with NUL too, so records abut without an
//     extra separator.
//   git show --name-status -z --find-renames "--format=<same>"
//     six NUL-separated header fields, then ONE '\n' that starts the first
//     diff chunk (it is not its own NUL chunk: the first token reads
//     "\nM"), then NUL-separated status records:
//       A/M/D/T/U <path>
//       R<score>/C<score> <orig> <path>
//     An empty diff normally ends after the sixth field; a merge commit,
//     which shows no combined diff by default, appends one empty -z chunk
//     (also accepted as a detail with no files).
#pragma once

#include "git/status.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace otter::git {

struct Log_entry {
  std::string oid;
  std::string short_oid;
  std::string author;
  std::string email;
  std::int64_t author_time = 0; // %at: unix seconds, never a formatted date
  std::string subject;
};

struct Changed_file {
  Change change = Change::none;
  std::string path;      // the post-change path, bytes untouched
  std::string orig_path; // rename/copy source; empty otherwise
};

struct Commit_detail {
  Log_entry entry;
  std::vector<Changed_file> files;
  std::string patch; // `git show --format=` output, verbatim (may be empty)
};

// A page's worth of summaries. `has_more` is true when the fetch returned one
// row beyond the requested limit (the client asks for limit+1 to probe).
struct Log_result {
  std::optional<std::vector<Log_entry>> entries;
  std::string error;
  bool ok() const { return entries.has_value(); }
};

struct Show_result {
  std::optional<Commit_detail> detail;
  std::string error;
  bool ok() const { return detail.has_value(); }
};

// Empty input is an empty page (an offset past the end), never an error.
Log_result parse_log(std::string_view raw);

// `header_and_files` is the raw stdout of the --name-status command and
// `patch` the raw stdout of the patch command; the two are concatenated
// into Commit_detail. An empty diff is a valid detail with no files.
Show_result parse_show(std::string_view header_and_files,
                       std::string_view patch);

} // namespace otter::git

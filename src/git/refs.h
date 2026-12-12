// The reference lists: branches, remotes, stashes and tags, parsed as pure
// functions. std only; no process, no I/O, no logging. The caller parses only
// after Command_result::ok() and keeps its previous value when this returns an
// error.
//
// VERIFIED BYTE LAYOUT (git 2.56.1, recorded in the fixtures):
//   git branch --sort=refname -a
//       --format=%(refname)%00%(refname:short)%00%(HEAD)%00%(upstream:short)
//                %00%(objectname)
//     one record per line, five NUL-separated fields and a trailing '\n'.
//     %(HEAD) is '*' or ' ', the upstream field is empty when a branch has
//     none (so a record may carry an empty field right before the newline),
//     and %(objectname) is the branch tip's full oid.
//     `-a` also prints a detached pseudo row whose "refname" is
//     "(HEAD detached at <oid>)" and a `refs/remotes/*/HEAD` symref whose
//     short name is just the remote name; both are skipped.
//   git remote -v
//     two lines per remote, "<name>\t<url> (fetch|push)"; the URL is split at
//     the FIRST tab and only the role suffix is stripped.
//   git stash list -z --format=%gd%x00%gs%x00%ci
//     NUL-separated records of exactly three fields; %ci is copied verbatim
//     and never parsed.
//   git tag --list --sort=refname
//       --format=%(refname:short)%00%(objectname:short)
//     one record per line, two NUL-separated fields. An annotated tag reports
//     its tag object, not the peeled commit.
#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace otter::git {

struct Branch_entry {
  std::string name;       // %(refname): refs/heads/<x> or refs/remotes/<x>
  std::string short_name; // %(refname:short)
  bool is_head = false;   // %(HEAD) == '*'
  std::string upstream;   // %(upstream:short); empty when none
  std::string oid;        // %(objectname): the branch tip (full oid)
  bool is_remote = false; // refs/remotes/*
};

struct Remote_entry {
  std::string name;
  std::string fetch_url; // the fetch URL; a push URL is only a fallback
};

struct Stash_entry {
  std::string ref;     // stash@{N}
  std::string message; // %gs; may be empty
  std::string date;    // %ci verbatim; never parsed
};

struct Tag_entry {
  std::string name;      // %(refname:short)
  std::string short_oid; // %(objectname:short); the tag object when annotated
};

struct Branches_result {
  std::optional<std::vector<Branch_entry>> entries;
  std::string error;
  bool ok() const { return entries.has_value(); }
};

struct Remotes_result {
  std::optional<std::vector<Remote_entry>> entries;
  std::string error;
  bool ok() const { return entries.has_value(); }
};

struct Stashes_result {
  std::optional<std::vector<Stash_entry>> entries;
  std::string error;
  bool ok() const { return entries.has_value(); }
};

struct Tags_result {
  std::optional<std::vector<Tag_entry>> entries;
  std::string error;
  bool ok() const { return entries.has_value(); }
};

// Empty input is an ok empty list for every parser, never an error.
Branches_result parse_branches(std::string_view raw);
Remotes_result parse_remotes(std::string_view raw);
Stashes_result parse_stashes(std::string_view raw);
Tags_result parse_tags(std::string_view raw);

} // namespace otter::git

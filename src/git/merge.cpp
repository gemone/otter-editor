#include "git/merge.h"

#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace otter::git {

namespace {

using sv = std::string_view;

Unmerged_stages_result failure(std::size_t record, sv what) {
  return Unmerged_stages_result{std::nullopt, "merge: record " +
                                                  std::to_string(record) +
                                                  ": " + std::string(what)};
}

// Stage 1/2/3 map to base/ours/theirs; any other token is malformed.
bool stage_flag(sv stage, Conflict_file &flags) {
  if (stage == "1")
    flags.has_base = true;
  else if (stage == "2")
    flags.has_ours = true;
  else if (stage == "3")
    flags.has_theirs = true;
  else
    return false;
  return true;
}

} // namespace

Unmerged_stages_result parse_unmerged_stages(sv ls_files_u) {
  // -z terminates every record with NUL; a final record may lack one. Empty
  // chunks (the trailing terminator) carry no record and are skipped.
  std::vector<Conflict_file> entries;
  std::unordered_map<std::string, std::size_t> index;
  std::size_t pos = 0;
  std::size_t record = 0;
  while (pos < ls_files_u.size()) {
    const std::size_t nul = ls_files_u.find('\0', pos);
    const std::size_t end = nul == sv::npos ? ls_files_u.size() : nul;
    const sv chunk = ls_files_u.substr(pos, end - pos);
    pos = nul == sv::npos ? ls_files_u.size() : nul + 1;
    if (chunk.empty())
      continue;
    ++record;

    // <mode> SP <oid> SP <stage> TAB <path>: the first TAB is the boundary,
    // so tabs inside the path survive untouched.
    const std::size_t tab = chunk.find('\t');
    if (tab == sv::npos)
      return failure(record, "missing TAB");
    const sv head = chunk.substr(0, tab);
    const sv path = chunk.substr(tab + 1);
    if (path.empty())
      return failure(record, "empty path");

    const std::size_t first = head.find(' ');
    if (first == sv::npos || first == 0)
      return failure(record, "malformed stage header");
    const std::size_t second = head.find(' ', first + 1);
    if (second == sv::npos || second == first + 1)
      return failure(record, "malformed stage header");
    // The mode and oid are not interpreted; only the stage token is.
    const sv stage = head.substr(second + 1);

    Conflict_file flags;
    if (!stage_flag(stage, flags))
      return failure(record, "bad stage");

    // Rows for one path fold by an index map (a large conflict set must not
    // be quadratic); first-seen order is preserved by the vector.
    const std::string key(path.data(), path.size());
    const auto found = index.find(key);
    if (found != index.end()) {
      Conflict_file &entry = entries[found->second];
      entry.has_base = entry.has_base || flags.has_base;
      entry.has_ours = entry.has_ours || flags.has_ours;
      entry.has_theirs = entry.has_theirs || flags.has_theirs;
    } else {
      index.emplace(key, entries.size());
      flags.path = key;
      entries.push_back(std::move(flags));
    }
  }
  return Unmerged_stages_result{std::move(entries), {}};
}

void apply_stage_presence(std::vector<Conflict_file> &conflicts,
                          const std::vector<Conflict_file> &stages) {
  std::unordered_map<std::string, const Conflict_file *> by_path;
  by_path.reserve(stages.size());
  for (const Conflict_file &stage : stages)
    by_path.emplace(stage.path, &stage);
  for (Conflict_file &conflict : conflicts) {
    const auto found = by_path.find(conflict.path);
    if (found == by_path.end())
      continue;
    conflict.has_base = found->second->has_base;
    conflict.has_ours = found->second->has_ours;
    conflict.has_theirs = found->second->has_theirs;
  }
}

} // namespace otter::git

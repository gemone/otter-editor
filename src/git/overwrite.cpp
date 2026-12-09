#include "git/overwrite.h"

#include <algorithm>
#include <exception>
#include <set>

namespace otter::git {
namespace {

constexpr std::size_t kMax_paths = 50;

std::string path_bytes(const std::filesystem::path &path) {
  try {
    const std::u8string bytes = path.u8string();
    return std::string(reinterpret_cast<const char *>(bytes.data()),
                       bytes.size());
  } catch (const std::exception &) {
    return path.string();
  }
}

void insert_path(std::set<std::string> &out, const std::string &path) {
  if (!path.empty())
    out.insert(path);
}

} // namespace

int Overwrite_verdict::exit_code() const {
  switch (kind) {
  case Overwrite_kind::would_overwrite:
    return 1;
  case Overwrite_kind::worktree_elsewhere:
    return 2;
  case Overwrite_kind::clean:
    break;
  }
  return 0;
}

std::string Overwrite_verdict::payload() const {
  if (kind == Overwrite_kind::worktree_elsewhere)
    return path_bytes(worktree);
  std::string out;
  for (std::size_t i = 0; i < paths.size(); ++i) {
    if (i != 0)
      out.push_back('\0');
    out += paths[i];
  }
  return out;
}

Overwrite_verdict evaluate_overwrite(
    const Repo_status &status, std::span<const std::string> target_touched,
    std::span<const std::string> target_tracked,
    const std::vector<Worktree_info> &worktrees, std::string_view target,
    Overwrite_op op) {
  Overwrite_verdict verdict;

  if (op == Overwrite_op::checkout) {
    for (const Worktree_info &worktree : worktrees) {
      if (worktree.branch != target)
        continue;
      if (worktree.is_current)
        return verdict; // a no-op checkout onto the branch already checked out
      verdict.kind = Overwrite_kind::worktree_elsewhere;
      verdict.worktree = worktree.path;
      return verdict;
    }
  }

  std::set<std::string> dirty;
  std::set<std::string> untracked;
  for (const File_status &file : status.files) {
    if (file.index == Change::ignored || file.worktree == Change::ignored)
      continue;
    if (file.index == Change::untracked ||
        file.worktree == Change::untracked) {
      insert_path(untracked, file.path);
      continue;
    }
    if (file.unmerged || file.index != Change::none ||
        file.worktree != Change::none) {
      insert_path(dirty, file.path);
      // A rename/copy has both sides at risk: the old name goes away too.
      if (!file.orig_path.empty())
        insert_path(dirty, file.orig_path);
    }
  }

  std::set<std::string> overlap;
  for (const std::string &path : target_touched) {
    if (dirty.count(path) != 0 || untracked.count(path) != 0)
      overlap.insert(path);
  }
  for (const std::string &path : target_tracked) {
    if (untracked.count(path) != 0)
      overlap.insert(path);
  }

  if (overlap.empty())
    return verdict;
  verdict.kind = Overwrite_kind::would_overwrite;
  verdict.paths.assign(overlap.begin(), overlap.end());
  std::sort(verdict.paths.begin(), verdict.paths.end());
  verdict.paths.erase(std::unique(verdict.paths.begin(), verdict.paths.end()),
                      verdict.paths.end());
  if (verdict.paths.size() > kMax_paths)
    verdict.paths.resize(kMax_paths);
  return verdict;
}

} // namespace otter::git

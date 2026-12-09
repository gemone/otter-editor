#include "git/presentation.h"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <system_error>

namespace otter::git {

namespace {

// UTF-8 arrows: the label must not depend on the font's or the locale's
// idea of an arrow glyph.
constexpr std::string_view kAhead = " \xe2\x86\x91";
constexpr std::string_view kBehind = " \xe2\x86\x93";

std::string first7(const std::string &oid) {
  return oid.substr(0, std::min<std::size_t>(oid.size(), 7));
}

// The directory aggregation order: U > M > A/D (A wins the tie) > ?.
// R/C/T aggregate as M (a rename/copy/type change is a modification of the
// tree), while the file rows keep their own letter for colouring.
int mark_rank(char mark) {
  switch (mark) {
  case 'U':
    return 5;
  case 'M':
    return 4;
  case 'A':
  case 'D':
    return 3;
  case '?':
    return 1;
  default:
    return 0;
  }
}

void merge_mark(char &slot, char incoming) {
  const int rank = mark_rank(incoming);
  if (rank == 0)
    return;
  const int current = mark_rank(slot);
  if (rank > current || (rank == 3 && current == 3 && incoming == 'A'))
    slot = incoming;
}

// Direct key precedence: the model's file letter order, which keeps R/C/T as
// themselves (the directory aggregation above folds them into M). A path has
// one record in practice; the order only decides a degenerate duplicate.
int file_rank(char mark) {
  switch (mark) {
  case 'U':
    return 8;
  case '?':
    return 7;
  case 'D':
    return 6;
  case 'A':
    return 5;
  case 'R':
    return 4;
  case 'C':
    return 3;
  case 'T':
    return 2;
  case 'M':
    return 1;
  default:
    return 0;
  }
}

void assign_mark(char &slot, char incoming) {
  if (file_rank(incoming) > file_rank(slot))
    slot = incoming;
}

// One file's letter under the model's precedence:
// U > ? > D > A > R > C > T > M. Ignored/unchanged records get no mark.
char file_mark(const File_status &file) {
  if (file.unmerged || file.index == Change::unmerged ||
      file.worktree == Change::unmerged)
    return 'U';
  if (file.index == Change::untracked || file.worktree == Change::untracked)
    return '?';
  if (file.index == Change::deleted || file.worktree == Change::deleted)
    return 'D';
  if (file.index == Change::added || file.worktree == Change::added)
    return 'A';
  if (file.index == Change::renamed || file.worktree == Change::renamed)
    return 'R';
  if (file.index == Change::copied || file.worktree == Change::copied)
    return 'C';
  if (file.index == Change::type_changed ||
      file.worktree == Change::type_changed)
    return 'T';
  if (file.index == Change::modified || file.worktree == Change::modified)
    return 'M';
  return 0;
}

char aggregate_mark(char file) {
  // A rename/copy/type change is a modification from the directory's view.
  return file == 'R' || file == 'C' || file == 'T' ? 'M' : file;
}

// The caller's roots are canonical already (discovery); the workspace may
// still be a symlinked spelling, so resolve it the way the repository root
// is resolved. weakly_canonical never throws through the error_code form.
std::filesystem::path canonical_root(const std::filesystem::path &path) {
  std::error_code ec;
  const std::filesystem::path canonical =
      std::filesystem::weakly_canonical(path, ec);
  return ec ? path.lexically_normal() : canonical;
}

// True when a lexically_relative result leaves its base (".." first).
bool escapes(const std::filesystem::path &relative) {
  return !relative.empty() && *relative.begin() == "..";
}

// Git reports paths as UTF-8 bytes. On Windows the narrow path constructor
// would decode them through the ANSI code page, so build from bytes instead.
std::filesystem::path from_git_path(const std::string &raw) {
  std::u8string bytes;
  bytes.assign(reinterpret_cast<const char8_t *>(raw.data()), raw.size());
  return std::filesystem::path(bytes);
}

// Joins `relative` onto `root` one path component at a time. Constructing
// the git string directly would treat its '/' (or, on Windows, its mixed
// separators) as the native separator in whatever way path parsing chose;
// the component walk keeps every spelling identical to the tree's own nodes.
std::filesystem::path join_components(const std::filesystem::path &root,
                                      const std::filesystem::path &relative) {
  std::filesystem::path joined = root;
  for (const auto &part : relative)
    joined /= part;
  return joined.lexically_normal();
}

} // namespace

std::string format_branch_label(const Branch_status &branch,
                                std::string_view worktree_name, bool merging,
                                bool rebasing) {
  std::string label;
  if (branch.detached)
    label = branch.oid.empty() ? std::string("HEAD")
                               : "HEAD@" + first7(branch.oid);
  else if (!branch.head.empty())
    label = branch.head;
  else
    return {}; // no branch to name: the segment stays hidden

  if (branch.ahead > 0) {
    label.append(kAhead.data(), kAhead.size());
    label += std::to_string(branch.ahead);
  }
  if (branch.behind > 0) {
    label.append(kBehind.data(), kBehind.size());
    label += std::to_string(branch.behind);
  }
  if (merging)
    label += " MERGING";
  else if (rebasing)
    label += " REBASING";
  if (!worktree_name.empty()) {
    label += " wt:";
    label.append(worktree_name.data(), worktree_name.size());
  }
  return label;
}

Status_marks build_status_marks(const Repo_status &status,
                                const std::filesystem::path &repo_root,
                                const std::filesystem::path &workspace_root,
                                const std::filesystem::path &tree_root) {
  Status_marks marks;
  if (repo_root.empty() || workspace_root.empty() || tree_root.empty())
    return marks;

  const std::filesystem::path repo = canonical_root(repo_root);
  const std::filesystem::path workspace = canonical_root(workspace_root);
  const std::filesystem::path tree = canonical_root(tree_root);
  // "." means the workspace IS the repository; empty means the two are not
  // comparable (a different root or drive), and nothing can be marked.
  const std::filesystem::path ws_rel = workspace.lexically_relative(repo);
  if (ws_rel.empty())
    return marks;
  const bool same_root = ws_rel == std::filesystem::path(".");

  const std::filesystem::path tree_root_normal = tree_root.lexically_normal();
  for (const File_status &file : status.files) {
    const char mark = file_mark(file);
    if (mark == 0)
      continue;
    std::string raw = file.path;
    // -unormal reports an untracked directory as one "dir/" record: mark the
    // directory node itself, never a file key.
    const bool is_directory = !raw.empty() && raw.back() == '/';
    if (is_directory)
      raw.pop_back();
    if (raw.empty())
      continue;

    // Absolute location from the repository root, then re-based onto the
    // canonical tree root: the tree may root itself at any directory (a
    // subdir or a parent of the workspace), so `relative` must never be
    // joined onto the tree root as if it were workspace-relative.
    const std::filesystem::path absolute = join_components(repo, from_git_path(raw));
    if (!same_root) {
      const std::filesystem::path in_workspace =
          absolute.lexically_relative(workspace);
      if (in_workspace.empty() || in_workspace == std::filesystem::path(".") ||
          escapes(in_workspace))
        continue; // outside the workspace: the tree cannot show it
    }
    const std::filesystem::path in_tree = absolute.lexically_relative(tree);
    if (in_tree.empty() || in_tree == std::filesystem::path(".") ||
        escapes(in_tree))
      continue; // outside the tree root: no row can show it

    const std::filesystem::path key = join_components(tree_root, in_tree);
    assign_mark(marks[key], mark);

    // Aggregate onto every ancestor inside the tree, excluding the tree root
    // (the root is not a selectable row and must not tint the whole sidebar).
    // An untracked directory contributes here too: its own row is the key set
    // above, its ancestors still learn that the subtree is untracked.
    const char ancestor_mark = aggregate_mark(mark);
    for (std::filesystem::path dir = key.parent_path();
         !dir.empty() && dir != tree_root_normal && dir != dir.root_path();
         dir = dir.parent_path())
      merge_mark(marks[dir], ancestor_mark);
  }
  return marks;
}


namespace {

// The porcelain letter for one column value: none is the space the snapshot
// contract uses, every other change keeps its plumbing letter.
char change_letter(Change change) {
  switch (change) {
  case Change::none:
    return ' ';
  case Change::modified:
    return 'M';
  case Change::added:
    return 'A';
  case Change::deleted:
    return 'D';
  case Change::renamed:
    return 'R';
  case Change::copied:
    return 'C';
  case Change::type_changed:
    return 'T';
  case Change::untracked:
    return '?';
  case Change::ignored:
    return '!';
  case Change::unmerged:
    return 'U';
  }
  return ' ';
}

std::string file_row_text(const File_status &file, char index, char worktree) {
  std::string text;
  text.push_back(index);
  text.push_back(worktree);
  text.push_back(' ');
  text += file.path;
  if (!file.orig_path.empty()) {
    text += " <- ";
    text += file.orig_path;
  }
  return text;
}

} // namespace

std::vector<Git_panel_row> build_git_panel_rows(const Repo_status &status) {
  std::vector<const File_status *> staged;
  std::vector<const File_status *> unstaged;
  std::vector<const File_status *> conflicts;
  for (const File_status &file : status.files) {
    if (file.unmerged) {
      conflicts.push_back(&file);
      continue;
    }
    if (file.index != Change::none) {
      staged.push_back(&file); // an index change owns the row
      continue;
    }
    if (file.worktree != Change::none)
      unstaged.push_back(&file);
  }
  const auto by_path = [](const File_status *a, const File_status *b) {
    return a->path < b->path;
  };
  std::sort(staged.begin(), staged.end(), by_path);
  std::sort(unstaged.begin(), unstaged.end(), by_path);
  std::sort(conflicts.begin(), conflicts.end(), by_path);

  std::vector<Git_panel_row> rows;
  const auto append_group = [&rows](const char *title,
                                    const std::vector<const File_status *> &files) {
    if (files.empty())
      return;
    Git_panel_row header;
    header.kind = Git_panel_row::Kind::header;
    header.text = std::string(title) + " (" + std::to_string(files.size()) + ")";
    rows.push_back(std::move(header));
    for (const File_status *file : files) {
      Git_panel_row row;
      row.kind = Git_panel_row::Kind::file;
      row.index = change_letter(file->index);
      row.worktree = change_letter(file->worktree);
      row.path = file->path;
      row.unmerged = file->unmerged;
      row.text = file_row_text(*file, row.index, row.worktree);
      rows.push_back(std::move(row));
    }
  };
  append_group("Staged", staged);
  append_group("Unstaged", unstaged);
  append_group("Conflicts", conflicts);
  return rows;
}

} // namespace otter::git

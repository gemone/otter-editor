#include "file/tree.h"

#include "platform/file_stat_cache.h"

#include <algorithm>
#include <system_error>
#include <unordered_map>
#include <utility>

namespace otter::file {

namespace {

// ASCII case fold. Only ASCII is folded: file names are bytes, and
// locale-dependent case mapping would make ordering differ between machines.
// unsigned char keeps the byte order identical to std::string's comparison.
constexpr unsigned char fold_ascii(char c) {
  const unsigned char byte = static_cast<unsigned char>(c);
  return (byte >= 'A' && byte <= 'Z')
             ? static_cast<unsigned char>(byte + ('a' - 'A'))
             : byte;
}

// Case-insensitive ASCII ordering, then the raw name as a tie-break for names
// that only differ in case. Char-wise, so no per-comparison string is built:
// std::sort runs this O(n log n) times per directory.
bool name_less(std::string_view a, std::string_view b) {
  const std::size_t common = std::min(a.size(), b.size());
  for (std::size_t i = 0; i < common; ++i) {
    const unsigned char folded_a = fold_ascii(a[i]);
    const unsigned char folded_b = fold_ascii(b[i]);
    if (folded_a != folded_b)
      return folded_a < folded_b;
  }
  if (a.size() != b.size())
    return a.size() < b.size();
  return a < b;
}

// Classify an entry from its OWN status, never its target's: a symlink to a
// directory must show as a symlink and must never be traversed. An entry
// whose status cannot be read is treated as a plain file, matching the
// no-exception contract.
void classify(const std::filesystem::path &path, bool &is_symlink,
              bool &is_dir) {
  std::error_code ec;
  const std::filesystem::file_status status =
      std::filesystem::symlink_status(path, ec);
  is_symlink = !ec && std::filesystem::is_symlink(status);
  is_dir = !is_symlink && !ec && std::filesystem::is_directory(status);
}

// Every stored/queried path shares one base: anchoring to an absolute path
// first makes a relative root ("." or "sub/dir") resolve its entries the
// same way node pointers and absolute lookups do. absolute() only prepends
// the cwd — it does NOT canonicalize, so symlinks stay unresolved and a
// symlinked node is still selectable by its own path. lexically_normal keeps
// a trailing separator ("/tmp/x/" stays "/tmp/x/"), leaving an empty path
// component that the component-wise prefix walk would trip over, so drop it.
std::filesystem::path normalized_path(const std::filesystem::path &path) {
  std::error_code ec;
  std::filesystem::path out = std::filesystem::absolute(path, ec);
  if (ec)
    out = path; // no usable cwd (or a malformed path): fall back unchanged
  out = out.lexically_normal();
  while (out.has_relative_path() && !out.has_filename())
    out = out.parent_path();
  return out;
}

// path::string() can throw std::system_error (or its filesystem_error
// subclass) on Windows for names that are not representable in the active
// code page. The model promises no exceptions escaping, so such an entry is
// reported as unnamed and skipped rather than propagated.
std::optional<std::string> to_name(const std::filesystem::path &path) {
  try {
    return path.filename().string();
  } catch (const std::system_error &) {
    return std::nullopt;
  }
}

// Depth-first lookup over the nodes already materialized. Unexpanded
// directories have no children, so the walk naturally stops there.
TreeNode *find_in(TreeNode &node, const std::filesystem::path &path) {
  if (node.path == path)
    return &node;
  for (auto &child : node.children)
    if (TreeNode *found = find_in(*child, path))
      return found;
  return nullptr;
}

} // namespace

void Tree::set_root(const std::filesystem::path &path) {
  ++generation_;
  std::error_code ec;
  // is_directory follows symlinks: choosing a symlinked root explicitly is
  // allowed; only traversal of links found INSIDE the tree is refused.
  if (path.empty() || !std::filesystem::is_directory(path, ec)) {
    root_ = TreeNode{};
    has_root_ = false;
    selected_.clear();
    visible_dirty_ = true;
    return;
  }
  reset_root(path);
  has_root_ = true;
  selected_.clear();
  visible_dirty_ = true;
}

void Tree::reset_root(const std::filesystem::path &path) {
  root_ = TreeNode{};
  root_.path = normalized_path(path);
  root_.name = to_name(root_.path).value_or(std::string{});
  root_.is_dir = true;
  root_.expanded = true; // the top level is always shown
  load_children(root_);
}

void Tree::set_config(Tree_config config) {
  ++generation_;
  config_ = std::move(config);
  // Rebuild so a filter or ordering change is reflected at once.
  if (has_root_)
    refresh();
}

void Tree::select(const std::filesystem::path &path) {
  selected_ = normalized_path(path);
}

void Tree::load_children(TreeNode &node) {
  node.loaded = true;
  node.truncated = false;
  node.children.clear();

  std::error_code ec;
  std::filesystem::directory_iterator it(node.path, ec);
  // Missing or unreadable directory: an empty, loaded node. No throw, no
  // log — the view simply shows nothing there.
  if (ec)
    return;

  // Pass 1: the names that survive the filters, in OS listing order. The
  // metadata pass comes after, so it can be one batched query for the whole
  // directory instead of a status call per entry.
  struct Candidate {
    std::filesystem::path path;
    std::string name;
  };
  std::vector<Candidate> candidates;
  const std::filesystem::directory_iterator end;
  for (; it != end; it.increment(ec)) {
    if (ec)
      break; // a mid-iteration failure ends the listing quietly
    const std::filesystem::directory_entry &entry = *it;
    const std::optional<std::string> name = to_name(entry.path());
    if (!name)
      continue; // unrepresentable name in the active code page

    bool skip = false;
    for (const std::string &ignored : config_.ignore_names) {
      if (*name == ignored) {
        skip = true;
        break;
      }
    }
    if (skip)
      continue;
    if (!config_.show_hidden && name->starts_with('.'))
      continue;

    // Only count entries that would actually be shown; reaching the cap
    // with more to come is what "truncated" reports. No placeholder node.
    // Stopping here means the retained set is the first N in OS listing
    // order; the sort below orders it but cannot make membership
    // independent of that order. Reading the whole directory just to pick a
    // deterministic subset would defeat the cap.
    if (candidates.size() >= config_.max_entries_per_dir) {
      node.truncated = true;
      break;
    }
    candidates.push_back(Candidate{entry.path(), *name});
  }

  // Pass 2: classify through the cache's batched query when one is
  // attached (one directory pass on Windows); the per-entry classify is
  // the fallback for an uncached tree or a vanished entry.
  std::unordered_map<std::string, platform::File_stat> stats;
  if (stat_cache_ != nullptr && !candidates.empty()) {
    std::vector<std::filesystem::path> paths;
    paths.reserve(candidates.size());
    for (const Candidate &candidate : candidates)
      paths.push_back(candidate.path);
    stats = stat_cache_->get_batch(paths);
  }

  node.children.reserve(candidates.size());
  for (Candidate &candidate : candidates) {
    bool is_symlink = false;
    bool is_dir = false;
    const auto found = stats.find(candidate.path.string());
    if (found != stats.end()) {
      // The stat reports a symlink as itself, so a link to a directory is
      // never treated as a traversable directory — the same rule
      // symlink_status enforced here before.
      is_symlink = found->second.is_symlink;
      is_dir = found->second.is_dir && !found->second.is_symlink;
    } else {
      classify(candidate.path, is_symlink, is_dir);
    }

    auto child = std::make_unique<TreeNode>();
    child->path = candidate.path;
    child->name = std::move(candidate.name);
    child->is_dir = is_dir;
    child->is_symlink = is_symlink;
    node.children.push_back(std::move(child));
  }

  // Deterministic order regardless of the OS's directory iteration order:
  // directories first (when asked), then case-insensitive name with the raw
  // name as a tie-break for names that only differ in case.
  std::sort(node.children.begin(), node.children.end(),
            [this](const std::unique_ptr<TreeNode> &a,
                   const std::unique_ptr<TreeNode> &b) {
              if (config_.dirs_first && a->is_dir != b->is_dir)
                return a->is_dir;
              return name_less(a->name, b->name);
            });
}

TreeNode *Tree::find_node(const std::filesystem::path &path) {
  if (!has_root_)
    return nullptr;
  return find_in(root_, normalized_path(path));
}

TreeNode *Tree::child_named(TreeNode &parent, std::string_view name) {
  if (!parent.is_dir)
    return nullptr;
  // Read the directory only now: a collapsed ancestor is not materialized
  // in a freshly rebuilt tree, so callers cannot find past it otherwise.
  if (!parent.loaded)
    load_children(parent);
  for (auto &child : parent.children)
    if (child->name == name)
      return child.get();
  return nullptr;
}

TreeNode *Tree::resolve_loading(const std::filesystem::path &path,
                                std::vector<TreeNode *> *chain) {
  if (chain != nullptr)
    chain->clear();
  if (!has_root_)
    return nullptr;

  const std::filesystem::path wanted = normalized_path(path);
  auto root_part = root_.path.begin();
  auto path_part = wanted.begin();
  for (; root_part != root_.path.end(); ++root_part, ++path_part)
    if (path_part == wanted.end() || *path_part != *root_part)
      return nullptr;
  if (path_part == wanted.end() && chain == nullptr)
    return &root_; // the root itself is not shown but is addressable

  TreeNode *current = &root_;
  if (chain != nullptr)
    chain->push_back(current);
  for (; path_part != wanted.end(); ++path_part) {
    // Load each directory on the way; this must NOT set expanded — only the
    // caller decides that.
    const std::optional<std::string> name = to_name(*path_part);
    if (!name)
      return nullptr;
    current = child_named(*current, *name);
    if (current == nullptr)
      return nullptr;
    if (chain != nullptr)
      chain->push_back(current);
  }
  return current;
}

bool Tree::expand(const std::filesystem::path &path) {
  TreeNode *node = find_node(path);
  if (node == nullptr || !node->is_dir)
    return false;
  if (!node->loaded)
    load_children(*node);
  node->expanded = true;
  ++generation_;
  visible_dirty_ = true;
  return true;
}

bool Tree::collapse(const std::filesystem::path &path) {
  TreeNode *node = find_node(path);
  if (node == nullptr)
    return false;
  node->expanded = false;
  ++generation_;
  visible_dirty_ = true;
  return true;
}

bool Tree::toggle(const std::filesystem::path &path) {
  TreeNode *node = find_node(path);
  if (node == nullptr || !node->is_dir)
    return false;
  if (node->expanded)
    return collapse(path);
  return expand(path);
}

void Tree::collect_expanded(const TreeNode &node,
                            std::vector<std::filesystem::path> &out) const {
  if (node.expanded)
    out.push_back(node.path); // pre-order: parents precede children
  // Recurse even into collapsed nodes: a descendant may still carry an
  // expanded flag from before its ancestor was closed, and a rebuild must
  // not silently forget it. Unexpanded directories have no children, so
  // this stops on its own.
  for (const auto &child : node.children)
    collect_expanded(*child, out);
}

void Tree::apply_expansions(const std::vector<std::filesystem::path> &paths) {
  // Paths arrive parent before child. Remember every resolved node so a child
  // is found with one name lookup under its already-resolved parent instead
  // of walking from the root again for each expansion. An expanded node can
  // sit under a collapsed intermediate that was never expanded (so it is not
  // in `paths`): the first such hop falls back to resolving from the root.
  std::unordered_map<std::filesystem::path, TreeNode *> resolved{
      {root_.path, &root_}};
  for (const std::filesystem::path &path : paths) {
    if (resolved.contains(path))
      continue; // no duplicate paths, but never redo a resolved node
    TreeNode *node = nullptr;
    const auto parent = resolved.find(path.parent_path());
    if (parent != resolved.end()) {
      const std::optional<std::string> name = to_name(path);
      if (name)
        node = child_named(*parent->second, *name);
    } else {
      node = resolve_loading(path);
    }
    if (node == nullptr || !node->is_dir)
      continue; // the path may have vanished since the snapshot
    if (!node->loaded)
      load_children(*node);
    node->expanded = true;
    resolved.emplace(node->path, node);
  }
}

void Tree::refresh() {
  if (!has_root_)
    return;
  ++generation_;

  const std::filesystem::path root_path = root_.path;
  const std::filesystem::path old_selected = selected_;
  const std::optional<std::size_t> old_index = selected_index();

  std::vector<std::filesystem::path> expanded;
  for (const auto &child : root_.children)
    collect_expanded(*child, expanded);

  // reset_root rebuilds the node, so it must receive a copy: root_.path
  // would dangle as soon as the assignment inside reset_root runs.
  reset_root(root_path);

  apply_expansions(expanded);
  visible_dirty_ = true;

  if (old_selected.empty()) {
    selected_.clear();
    return;
  }
  // Decide presence on disk, not on visibility: select() can store a path
  // that is real but inside a collapsed directory, and that selection must
  // survive a refresh. symlink_status sees the entry itself, so a dangling
  // symlink (shown as a file node) also counts as present.
  std::error_code status_ec;
  const std::filesystem::file_status old_status =
      std::filesystem::symlink_status(old_selected, status_ec);
  const bool still_present =
      !status_ec && old_status.type() != std::filesystem::file_type::not_found;
  if (still_present) {
    selected_ = old_selected;
    return;
  }

  const std::vector<const TreeNode *> &vis = visible();
  if (vis.empty()) {
    selected_.clear();
    return;
  }
  // Nearest surviving index: where the old selection sat in the old list,
  // clamped into the new list.
  std::size_t index = old_index.value_or(0);
  if (index >= vis.size())
    index = vis.size() - 1;
  selected_ = vis[index]->path;
}

void Tree::refresh_node(const std::filesystem::path &path) {
  ++generation_;
  TreeNode *node = find_node(path);
  if (node == nullptr || !node->is_dir)
    return;
  // The entry may have changed type since it was materialized (replaced by
  // a file or turned into a symlink). Re-stat first so a directory that is
  // no longer traversable does not keep stale children.
  bool is_symlink = false;
  bool is_dir = false;
  classify(node->path, is_symlink, is_dir);
  node->is_symlink = is_symlink;
  node->is_dir = is_dir;
  if (!is_dir) {
    node->children.clear();
    node->expanded = false;
    node->loaded = true;
    visible_dirty_ = true;
    return;
  }

  std::vector<std::filesystem::path> expanded;
  for (const auto &child : node->children)
    collect_expanded(*child, expanded);
  load_children(*node);
  apply_expansions(expanded);
  visible_dirty_ = true;
}

void Tree::flatten(const TreeNode &node,
                   std::vector<const TreeNode *> &out) const {
  for (const auto &child : node.children) {
    out.push_back(child.get());
    if (child->expanded)
      flatten(*child, out);
  }
}

const std::vector<const TreeNode *> &Tree::visible() const {
  if (visible_dirty_) {
    visible_cache_.clear();
    if (has_root_)
      flatten(root_, visible_cache_);
    visible_dirty_ = false;
  }
  return visible_cache_;
}

bool Tree::select_path(const std::filesystem::path &path) {
  ++generation_;
  // resolve_loading compares lexically (never std::filesystem::relative,
  // which canonicalizes and would resolve a symlink child back to its
  // target). The chain is root first, the selected node last.
  std::vector<TreeNode *> chain;
  TreeNode *node = resolve_loading(path, &chain);
  if (node == nullptr || node == &root_)
    return false; // missing, outside the root, or the root itself

  // Every node above the leaf must be open for the selection to be visible.
  for (std::size_t i = 0; i + 1 < chain.size(); ++i)
    chain[i]->expanded = true;
  selected_ = node->path;
  visible_dirty_ = true;
  return true;
}

std::optional<std::size_t> Tree::navigation_index() const {
  if (const std::optional<std::size_t> index = selected_index())
    return index;
  if (selected_.empty())
    return std::nullopt;
  // Hidden selection: step from its deepest visible ancestor so navigation
  // continues from where the selection sits instead of jumping to an end.
  const std::vector<const TreeNode *> &vis = visible();
  std::filesystem::path ancestor = normalized_path(selected_);
  while (ancestor.has_relative_path()) {
    ancestor = ancestor.parent_path();
    for (std::size_t i = 0; i < vis.size(); ++i)
      if (vis[i]->path == ancestor)
        return i;
  }
  return std::nullopt;
}

bool Tree::select_next() {
  const std::vector<const TreeNode *> &vis = visible();
  if (vis.empty())
    return false;
  const std::optional<std::size_t> index = navigation_index();
  if (!index) { // no selection at all
    selected_ = vis.front()->path;
    return true;
  }
  // Clamp: at the end this reasserts the current (or ancestor) path, which
  // also makes a hidden selection visible at its clamped position.
  const std::size_t next = std::min(*index + 1, vis.size() - 1);
  selected_ = vis[next]->path;
  return true;
}

bool Tree::select_prev() {
  const std::vector<const TreeNode *> &vis = visible();
  if (vis.empty())
    return false;
  const std::optional<std::size_t> index = navigation_index();
  if (!index) { // no selection at all
    selected_ = vis.back()->path;
    return true;
  }
  const std::size_t prev = *index == 0 ? 0 : *index - 1;
  selected_ = vis[prev]->path;
  return true;
}

std::optional<std::size_t> Tree::selected_index() const {
  if (selected_.empty())
    return std::nullopt;
  const std::vector<const TreeNode *> &vis = visible();
  for (std::size_t i = 0; i < vis.size(); ++i)
    if (vis[i]->path == selected_)
      return i;
  return std::nullopt;
}

} // namespace otter::file

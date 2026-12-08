// File-tree data model: an on-demand view of one directory tree.
// Pure state over std::filesystem — no SDL, no logging, no rendering, no
// exceptions. Directories are read lazily (one directory_iterator pass on
// first expand), so a large tree costs only the directories the user opens.
//
// The root is a directory whose own entry is never shown: its children are
// the top level. Nodes are never handed out mutably; callers see const
// pointers whose addresses stay stable (unique_ptr children).

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace otter::platform {
class File_stat_cache;
}

namespace otter::file {

// What to include and how to order it. Ignore names match the whole entry
// name exactly (no globs, no gitignore), which keeps the model predictable
// and dependency-free.
struct Tree_config {
  std::vector<std::string> ignore_names = {".git", "node_modules", "target",
                                           "build"};
  bool show_hidden = false; // names beginning with '.' (dotfiles)
  bool dirs_first = true;   // directories ordered before files
  std::size_t max_entries_per_dir = 10000;
};

// One entry in the tree. `children` is owned by the tree; the public API
// only ever exposes nodes as const. unique_ptr keeps every node's address
// stable when a sibling vector reallocates.
struct TreeNode {
  std::filesystem::path path;
  std::string name;
  bool is_dir = false;
  bool is_symlink = false; // a symlink is never traversed as a directory
  bool expanded = false;
  bool loaded = false;    // one directory_iterator pass has run
  bool truncated = false; // stopped at max_entries_per_dir
  std::vector<std::unique_ptr<TreeNode>> children;
};

class Tree {
public:
  Tree() = default;

  // Adopt `path` as root. A non-directory or unreadable path yields an
  // empty tree (root_node() null, visible() empty) rather than throwing.
  // The root's entries are read immediately; deeper levels stay lazy.
  void set_root(const std::filesystem::path &path);
  const std::filesystem::path &root() const { return root_.path; }
  // The hidden root node (its children are the top level), or null when no
  // valid root is set.
  const TreeNode *root_node() const { return has_root_ ? &root_ : nullptr; }

  const Tree_config &config() const { return config_; }
  // Apply a new config and rebuild, so filter/order/size changes take
  // effect immediately. Expansion and selection are preserved when a root
  // is set.
  void set_config(Tree_config config);

  // Expand reads the directory's children on first use; collapse hides
  // them but keeps them loaded, so re-expanding costs nothing. Return false
  // when `path` is unknown or is not a traversable directory (a symlink to
  // a directory counts as not traversable).
  bool expand(const std::filesystem::path &path);
  bool collapse(const std::filesystem::path &path);
  bool toggle(const std::filesystem::path &path);

  // Rebuild from disk, preserving the expanded path set and the selection.
  // If the selected path vanished, snap to the nearest visible index it had
  // before (clamped to the new list).
  void refresh();
  // Re-read one node's children, keeping it expanded and re-opening the
  // descendants that were open under it.
  void refresh_node(const std::filesystem::path &path);

  // Flattened pre-order list of expanded nodes, root excluded. Cached until
  // the next mutation. Node pointers stay valid until the next REBUILD
  // (refresh, refresh_node, set_config, set_root), which can replace every
  // node; expand/collapse/select only mutate flags and keep them valid.
  const std::vector<const TreeNode *> &visible() const;

  // Monotonic mutation counter: every root/config change, rebuild
  // (refresh/refresh_node) and expansion-flag flip increments it. The
  // tree-watch reconcile diffs its registrations only when this moved, so
  // watching tracks the visible tree without a per-frame rescan.
  std::uint64_t generation() const { return generation_; }

  // Selection is stored by path (empty when nothing is selected).
  const std::filesystem::path &selected() const { return selected_; }
  // Set the selection without expanding anything.
  void select(const std::filesystem::path &path);
  // Expand ancestors so `path` becomes visible, then select it. False when
  // the path cannot be reached (missing, outside the root, or filtered out).
  bool select_path(const std::filesystem::path &path);
  // Move within the visible list, clamping at both ends (no wrap). With no
  // selection, next picks the first entry and prev the last. A selection
  // that is currently hidden (its ancestor is collapsed) continues from its
  // nearest visible ancestor rather than jumping to an end.
  bool select_next();
  bool select_prev();
  // Index into visible(), or nullopt when the selection is empty or not
  // currently visible.
  std::optional<std::size_t> selected_index() const;

  // Optional metadata cache (the App's). When set, a directory listing is
  // classified through ONE batched stat pass instead of a status call per
  // entry; the cache's watcher-driven invalidation keeps it fresh, so a
  // refresh after an event re-stats exactly the changed entries.
  void set_stat_cache(platform::File_stat_cache *cache) {
    stat_cache_ = cache;
  }

private:
  void load_children(TreeNode &node);
  void flatten(const TreeNode &node, std::vector<const TreeNode *> &out) const;
  TreeNode *find_node(const std::filesystem::path &path);
  // (Re)initialize the root node for an already-validated directory and read
  // its top level. The root is always expanded: its entries are the visible
  // top level.
  void reset_root(const std::filesystem::path &path);
  // One step down: find the entry named `name` under `parent`, loading the
  // directory first. Null when `parent` is not a directory or has no match.
  TreeNode *child_named(TreeNode &parent, std::string_view name);
  // Resolve a path by reading directories along the way, without touching
  // any expanded flag. Used by rebuilds, where an expanded node may sit
  // under an ancestor that was collapsed and is therefore not materialized.
  // When `chain` is non-null it receives every node from the root down to
  // and including the resolved one (root first; the root itself yields a
  // one-element chain).
  TreeNode *resolve_loading(const std::filesystem::path &path,
                            std::vector<TreeNode *> *chain = nullptr);
  void collect_expanded(const TreeNode &node,
                        std::vector<std::filesystem::path> &out) const;
  void apply_expansions(const std::vector<std::filesystem::path> &paths);
  // Visible index to step from: the selection itself when visible, else the
  // deepest visible ancestor of a hidden selection, else none.
  std::optional<std::size_t> navigation_index() const;

  Tree_config config_;
  platform::File_stat_cache *stat_cache_ = nullptr;
  TreeNode root_;
  bool has_root_ = false;
  std::filesystem::path selected_;
  std::uint64_t generation_ = 0;
  mutable std::vector<const TreeNode *> visible_cache_;
  mutable bool visible_dirty_ = true;
};

} // namespace otter::file

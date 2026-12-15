// Generation-tagged context-menu actions for otter.filetree.action — the
// right-click menu of the project file tree.
//
// The App never stores a sol handle: it builds its card rows by resolving
// rows here through ScriptEngine::build_menu, and each callback is wrapped
// with the row's info table through ActionRegistry (the same generation-
// tagged path message.post uses). A reload clears the engine's rows, so the
// next right-click builds from the new registration set; a per-file rollback
// restores the pre-file rows, so a failing file leaves the previous menu set
// intact.

#pragma once

#include <sol/sol.hpp>

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace otter::script {

// One registered context-menu action per otter.filetree.action row.
class MenuRegistry {
public:
  // One registered context-menu action. `for_kind` is "any"|"file"|"dir";
  // ("" = no extension filter) — the three named kinds leave `ext` empty.
  // An ext token matches files whose extension is equal (case-insensitive —
  // Windows paths are case-insensitive and a .LUA file must still hit a
  // for=".lua" row).
  struct Row {
    std::string name;
    std::string for_kind;
    std::string ext;
    sol::protected_function fn;
    // The registering plugin's id ("" = host). The card build carries it
    // to the ActionRegistry row so the callback runs under its owner.
    std::string owner;
  };

  // Store one callback under `name`; a duplicate name replaces the row in
  // place (its position in the registration order is kept). The caller has
  // validated every field (the binder owns the value contract).
  void add(std::string name, std::string for_kind, std::string ext,
           sol::protected_function fn, std::string owner = {});

  // The pure filter the card build applies when it selects rows.
  static bool matches(const Row &row, bool is_dir, std::string_view ext);

  // Registration order preserved (a duplicate replace keeps its position).
  const std::vector<Row> &rows() const { return rows_; }
  std::size_t size() const { return rows_.size(); }

  void clear() { rows_.clear(); }

  // Rollback rows: a vector copy; copied sol refs are valid while the state
  // lives — the snapshot dies synchronously right after restore.
  using Rows = std::vector<Row>;
  Rows snapshot() const { return rows_; }
  void restore(Rows rows) { rows_ = std::move(rows); }

private:
  Rows rows_;
};

} // namespace otter::script

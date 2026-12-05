#pragma once
// The tab list of one pane, plus which entry is active. A value type that
// owns the repair rules: erasing shifts or reseats the active index (the
// neighbour rule), inserting selects the inserted tab, reordering
// activates the moved tab — the rules the old hand-copied blocks kept
// re-implementing at every call site. Reads stay direct (entries[i] /
// size()); only the mutations go through the methods.
#include <cstdint>
#include <vector>

namespace otter::app {

class Tab;

struct Pane_tabs {
  std::vector<Tab *> entries;
  std::size_t active = 0;

  std::size_t size() const { return entries.size(); }
  bool empty() const { return entries.empty(); }
  Tab *at(std::size_t i) const { return entries[i]; }
  Tab *back() const { return entries.back(); }
  Tab *front() const { return entries.front(); }
  Tab *operator[](std::size_t i) const { return entries[i]; }
  auto begin() { return entries.begin(); }
  auto end() { return entries.end(); }
  auto begin() const { return entries.begin(); }
  auto end() const { return entries.end(); }

  void push_back(Tab *tab) { entries.push_back(tab); }
  void set_active(std::size_t i) { active = i; }

  // The erase neighbour rule, in one place: removing before active shifts
  // it back, removing the active reseats onto the neighbour.
  void erase_at(std::size_t index) {
    entries.erase(entries.begin() + static_cast<std::ptrdiff_t>(index));
    if (entries.empty())
      active = 0;
    else if (index < active)
      --active;
    else if (index == active)
      active = index < entries.size() ? index : entries.size() - 1;
  }
  void erase_id(std::uint64_t id) {
    const std::size_t at = index_of_id(id);
    if (at != npos)
      erase_at(at);
  }
  void erase_ptr(const Tab *tab) {
    const std::size_t at = index_of_ptr(tab);
    if (at != npos)
      erase_at(at);
  }
  // Insert with clamping; the inserted tab becomes active (every existing
  // insert path selected the inserted tab).
  void insert_at(Tab *tab, std::size_t at) {
    at = std::min(at, entries.size());
    entries.insert(entries.begin() + static_cast<std::ptrdiff_t>(at), tab);
    active = at;
  }
  // Same-pane move; the moved tab becomes active (the insertion index
  // wins, matching the activate_tab drop semantics).
  void reorder(std::size_t from, std::size_t at) {
    Tab *tab = entries[from];
    entries.erase(entries.begin() + static_cast<std::ptrdiff_t>(from));
    insert_at(tab, at);
  }
  void assign_single(Tab *tab) {
    entries.assign(1, tab);
    active = 0;
  }
  bool holds_id(std::uint64_t id) const { return index_of_id(id) != npos; }
  std::size_t index_of_id(std::uint64_t id) const {
    for (std::size_t i = 0; i < entries.size(); ++i)
      if (entries[i]->id == id)
        return i;
    return npos;
  }
  std::size_t index_of_ptr(const Tab *tab) const {
    for (std::size_t i = 0; i < entries.size(); ++i)
      if (entries[i] == tab)
        return i;
    return npos;
  }

  static constexpr std::size_t npos = static_cast<std::size_t>(-1);
};

} // namespace otter::app

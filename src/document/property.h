// Render-time properties keyed by byte range: the layer LSP diagnostics,
// manual/plugin annotations and syntax spans share. A property tree is a
// per-frame scratch structure (no edit tracking): rebuild it while drawing.

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

namespace otter::document {

using PropertyValue = std::variant<std::monostate, bool, std::int64_t,
                                   std::uint32_t, std::string>;

using PropertyMap = std::unordered_map<std::string, PropertyValue>;

struct PropertySpan {
  std::size_t start_byte = 0;
  std::size_t end_byte = 0;
  PropertyMap props;
  std::string source;
  std::uint8_t priority = 0;

  bool empty() const { return start_byte >= end_byte; }
};

// Flat array. Stage 10 fills it once per frame with a few hundred spans, so
// a linear scan is cheaper than maintaining an interval tree. The interface
// stays stable when the storage grows into a real interval index.
class PropertyIntervalTree {
public:
  // Empty spans are ignored. Re-inserting the same source over the same
  // byte range replaces the earlier span (same-source refresh). `insert`
  // pays a linear same-source/same-range scan for that contract; a caller
  // building a FRESH per-frame tree with provably unique spans should use
  // append() instead (see its comment).
  void insert(PropertySpan span);

  // Append a span with NO duplicate scan. The per-frame draw path builds a
  // fresh tree from disjoint syntax/Lua/LSP spans: the O(n) scan in insert()
  // made building it O(n^2) (measured as the dominant prep cost on a large
  // file). Callers promise the span does not repeat a source+range already
  // in the tree.
  void append(PropertySpan span);

  // Pre-size the flat storage for `spans` appends (avoids the vector's
  // doubling reallocations while a frame's spans are pushed one by one).
  void reserve(std::size_t spans);

  void clear_source(std::string_view source);
  void clear_all();

  // Spans overlapping [start, end), in insertion order.
  std::vector<PropertySpan> query(std::size_t start, std::size_t end) const;

  // Merged properties at one byte. Higher priority wins; among equal
  // priorities the later insertion wins. `monostate` removes a key.
  PropertyMap props_at(std::size_t byte_offset) const;

  std::size_t span_count() const { return spans_.size(); }

private:
  std::vector<PropertySpan> spans_;
};

} // namespace otter::document

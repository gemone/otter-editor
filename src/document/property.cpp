#include "document/property.h"

#include <algorithm>

namespace otter::document {

void PropertyIntervalTree::insert(PropertySpan span) {
  if (span.empty())
    return;
  for (PropertySpan &existing : spans_) {
    if (existing.source == span.source &&
        existing.start_byte == span.start_byte &&
        existing.end_byte == span.end_byte) {
      existing = std::move(span);
      return;
    }
  }
  spans_.push_back(std::move(span));
}

void PropertyIntervalTree::append(PropertySpan span) {
  if (span.empty())
    return;
  spans_.push_back(std::move(span));
}

void PropertyIntervalTree::reserve(std::size_t spans) { spans_.reserve(spans); }

void PropertyIntervalTree::clear_source(std::string_view source) {
  std::erase_if(spans_, [source](const PropertySpan &span) {
    return span.source == source;
  });
}

void PropertyIntervalTree::clear_all() { spans_.clear(); }

std::vector<PropertySpan> PropertyIntervalTree::query(std::size_t start,
                                                      std::size_t end) const {
  std::vector<PropertySpan> out;
  if (start >= end)
    return out;
  for (const PropertySpan &span : spans_) {
    if (span.start_byte < end && span.end_byte > start)
      out.push_back(span);
  }
  return out;
}

PropertyMap PropertyIntervalTree::props_at(std::size_t byte_offset) const {
  // Insertion order is the tie-breaker, then priority: stable_sort keeps
  // equal priorities in insertion order, and the later entry wins below.
  std::vector<const PropertySpan *> covering;
  covering.reserve(spans_.size());
  for (const PropertySpan &span : spans_)
    if (span.start_byte <= byte_offset && byte_offset < span.end_byte)
      covering.push_back(&span);
  std::stable_sort(covering.begin(), covering.end(),
                   [](const PropertySpan *a, const PropertySpan *b) {
                     return a->priority < b->priority;
                   });

  PropertyMap out;
  for (const PropertySpan *span : covering) {
    for (const auto &[key, value] : span->props) {
      if (std::holds_alternative<std::monostate>(value))
        out.erase(key);
      else
        out[key] = value;
    }
  }
  return out;
}

} // namespace otter::document

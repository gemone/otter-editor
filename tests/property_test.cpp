// Property layer: flat interval store used by rendering (syntax, LSP
// diagnostics, manual annotations).

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "document/property.h"

using namespace otter::document;

namespace {

PropertySpan span(std::size_t start, std::size_t end, std::string source,
                  std::uint8_t priority, std::uint32_t face) {
  PropertySpan out;
  out.start_byte = start;
  out.end_byte = end;
  out.source = std::move(source);
  out.priority = priority;
  out.props.emplace("face", face);
  return out;
}

std::uint32_t face_at(const PropertyIntervalTree &tree, std::size_t byte) {
  const PropertyMap props = tree.props_at(byte);
  const auto it = props.find("face");
  if (it == props.end())
    return 0;
  const auto *face = std::get_if<std::uint32_t>(&it->second);
  return face != nullptr ? *face : 0;
}

} // namespace

TEST_CASE("property tree: insert, overlap queries and clearing") {
  PropertyIntervalTree tree;
  tree.insert(span(10, 20, "syntax", 10, 3));
  CHECK(tree.span_count() == 1);

  CHECK(tree.query(0, 5).empty());
  CHECK(tree.query(20, 30).empty()); // end is exclusive
  CHECK(tree.query(10, 20).size() == 1);
  CHECK(tree.query(15, 30).size() == 1); // partial overlap
  CHECK(tree.query(0, 100).size() == 1); // fully contained

  // Empty spans are ignored.
  tree.insert(span(25, 25, "syntax", 10, 9));
  CHECK(tree.span_count() == 1);

  // Same source over the same range replaces the payload.
  tree.insert(span(10, 20, "syntax", 10, 7));
  CHECK(tree.span_count() == 1);
  CHECK(face_at(tree, 12) == 7);

  // Different sources coexist; clear_source removes one layer.
  tree.insert(span(10, 20, "lsp", 100, 8));
  CHECK(tree.span_count() == 2);
  tree.clear_source("syntax");
  CHECK(tree.span_count() == 1);
  CHECK(face_at(tree, 12) == 8);
  tree.clear_all();
  CHECK(tree.span_count() == 0);
}

TEST_CASE("property tree: props_at merges priority and monostate") {
  PropertyIntervalTree tree;
  PropertySpan base = span(0, 10, "syntax", 10, 1);
  base.props.emplace("bold", true);
  tree.insert(std::move(base));

  PropertySpan top = span(0, 10, "lsp", 100, 2);
  tree.insert(std::move(top));

  CHECK(face_at(tree, 5) == 2); // higher priority wins
  const PropertyMap merged = tree.props_at(5);
  CHECK(std::get<bool>(merged.at("bold")) == true); // untouched key survives

  PropertySpan remove = span(0, 10, "manual", 200, 0);
  remove.props.clear();
  remove.props.emplace("bold", std::monostate{});
  tree.insert(std::move(remove));
  const PropertyMap removed = tree.props_at(5);
  CHECK(removed.find("bold") == removed.end());

  // Equal priority: the later insertion wins.
  PropertyIntervalTree ties;
  ties.insert(span(0, 10, "a", 50, 11));
  ties.insert(span(0, 10, "b", 50, 12));
  CHECK(face_at(ties, 5) == 12);
}

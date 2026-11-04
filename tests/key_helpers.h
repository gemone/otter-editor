// Shared helpers for suites that need a parsed key but are not testing
// the parser: REQUIRE the expected value and return it.

#pragma once

#include <doctest/doctest.h>

#include <string_view>
#include <utility>

#include "key/alias.h"
#include "key/key.h"

namespace otter::test {

inline key::Key key_of(std::string_view spec) {
  auto parsed = key::parse_single_key(spec);
  REQUIRE(parsed);
  return *parsed;
}

inline key::KeySequence
seq_of(std::string_view spec,
       const key::alias::Name_registry *names = nullptr) {
  auto parsed = key::parse_seq(spec, names);
  REQUIRE(parsed);
  return std::move(*parsed);
}

} // namespace otter::test

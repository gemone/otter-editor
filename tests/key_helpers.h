// Shared helpers for suites that need a parsed key but are not testing
// the parser: REQUIRE the expected value and return it.

#pragma once

#include <doctest/doctest.h>

#include <string>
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

// Sets the process-global leader for one case and restores it. The plugin
// `keys` trigger is parsed at probe time, so the leader must be Space BEFORE
// the App is constructed; other suites change the leader globally.
class Leader_guard {
public:
  explicit Leader_guard(std::string_view spec) : previous_(key::leader_key()) {
    key::set_leader(key_of(spec));
  }
  ~Leader_guard() { key::set_leader(previous_); }
  Leader_guard(const Leader_guard &) = delete;
  Leader_guard &operator=(const Leader_guard &) = delete;

private:
  key::Key previous_;
};

} // namespace otter::test

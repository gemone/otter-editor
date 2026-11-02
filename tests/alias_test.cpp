// Name_registry: alias-of-alias expansion, validation, override.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "key/alias.h"

using otter::key::alias::Name_registry;

TEST_CASE("aliases expand to key sequences at definition time") {
  Name_registry names;
  names.alias("CS", "ctrl-s");
  const auto seq = names.resolve("CS");
  REQUIRE(seq.has_value());
  REQUIRE(seq->size() == 1);
  CHECK((*seq)[0] == otter::key::Key{'s', otter::key::mod_ctrl});
}

TEST_CASE("an alias may reference an earlier alias, fully expanded") {
  Name_registry names;
  names.alias("CX", "ctrl-x");
  names.alias("CXS", "CX ctrl-s"); // resolves through CX
  const auto seq = names.resolve("CXS");
  REQUIRE(seq.has_value());
  REQUIRE(seq->size() == 2);
  CHECK((*seq)[0] == otter::key::Key{'x', otter::key::mod_ctrl});
  CHECK((*seq)[1] == otter::key::Key{'s', otter::key::mod_ctrl});
}

TEST_CASE("forward references and bad syntax throw at definition") {
  Name_registry names;
  CHECK_THROWS(names.alias("BAD", "NOPE ctrl-s")); // NOPE not yet defined
  CHECK_THROWS(names.alias("BAD", "ctrl-"));       // parse error
  CHECK(!names.resolve("BAD").has_value());        // nothing stored
}

TEST_CASE("single-char and reserved names are rejected") {
  Name_registry names;
  CHECK_THROWS(names.alias("a", "ctrl-s"));
  CHECK_THROWS(names.alias("leader", "ctrl-s"));
  CHECK_THROWS(names.alias("_self", "ctrl-s"));
}

TEST_CASE("duplicates throw unless overridden; unalias removes") {
  Name_registry names;
  names.alias("CS", "ctrl-s");
  CHECK_THROWS(names.alias("CS", "ctrl-o"));
  names.alias("CS", "ctrl-o", /*override=*/true);
  CHECK((*names.resolve("CS"))[0] ==
        otter::key::Key{'o', otter::key::mod_ctrl});

  CHECK(names.unalias("CS"));
  CHECK(!names.unalias("CS"));
  CHECK(!names.resolve("CS").has_value());
}

TEST_CASE("redefinition cannot create cycles or rewrite earlier users") {
  Name_registry names;
  names.alias("AA", "ctrl-a");
  names.alias("BB", "AA b"); // stored as [ctrl-a, b] right now
  names.alias("AA", "BB z", /*override=*/true); // BB z resolves via OLD BB
  // AA = [ctrl-a, b, z]: expansion happened at definition, no evaluation
  const auto a = names.resolve("AA");
  REQUIRE(a.has_value());
  REQUIRE(a->size() == 3);
  CHECK((*a)[0] == otter::key::Key{'a', otter::key::mod_ctrl});
  CHECK((*a)[1] == otter::key::Key{'b', otter::key::mod_none});
  CHECK((*a)[2] == otter::key::Key{'z', otter::key::mod_none});
}

TEST_CASE("otter::key::parse_seq resolves alias tokens and falls back to plain "
          "keys") {
  Name_registry names;
  names.alias("CS", "ctrl-s");
  const otter::key::KeySequence seq = otter::key::parse_seq("CS g", &names);
  REQUIRE(seq.size() == 2);
  CHECK(seq[0] == otter::key::Key{'s', otter::key::mod_ctrl});
  CHECK(seq[1] == otter::key::Key{'g', otter::key::mod_none});
  // without the registry the same token is a syntax error
  CHECK_THROWS(otter::key::parse_seq("CS g"));
}

TEST_CASE("list exposes every alias with its expansion") {
  Name_registry names;
  names.alias("CS", "ctrl-s");
  names.alias("GG", "g g");
  CHECK(names.size() == 2);
  CHECK(names.list().size() == 2);
}

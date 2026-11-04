// Name_registry: alias-of-alias expansion, validation, override.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "key/alias.h"
#include "key_helpers.h"

using otter::key::alias::Name_registry;

TEST_CASE("aliases expand to key sequences at definition time") {
  Name_registry names;
  REQUIRE(names.alias("CS", "ctrl-s"));
  const auto seq = names.resolve("CS");
  REQUIRE(seq.has_value());
  REQUIRE(seq->size() == 1);
  CHECK((*seq)[0] == otter::key::Key{'s', otter::key::mod_ctrl});
}

TEST_CASE("an alias may reference an earlier alias, fully expanded") {
  Name_registry names;
  REQUIRE(names.alias("CX", "ctrl-x"));
  REQUIRE(names.alias("CXS", "CX ctrl-s")); // resolves through CX
  const auto seq = names.resolve("CXS");
  REQUIRE(seq.has_value());
  REQUIRE(seq->size() == 2);
  CHECK((*seq)[0] == otter::key::Key{'x', otter::key::mod_ctrl});
  CHECK((*seq)[1] == otter::key::Key{'s', otter::key::mod_ctrl});
}

TEST_CASE("forward references and bad syntax fail at definition") {
  using otter::key::alias::Error_code;
  Name_registry names;
  const auto forward = names.alias("BAD", "NOPE ctrl-s"); // NOPE not defined
  REQUIRE_FALSE(forward);
  CHECK(forward.error().code == Error_code::invalid_expansion);
  const auto syntax = names.alias("BAD", "ctrl-");
  REQUIRE_FALSE(syntax);
  CHECK(syntax.error().code == Error_code::invalid_expansion);
  CHECK(!names.resolve("BAD").has_value()); // nothing stored
}

TEST_CASE("single-char and reserved names are rejected") {
  using otter::key::alias::Error_code;
  Name_registry names;
  const auto short_name = names.alias("a", "ctrl-s");
  REQUIRE_FALSE(short_name);
  CHECK(short_name.error().code == Error_code::name_too_short);
  const auto leader = names.alias("leader", "ctrl-s");
  REQUIRE_FALSE(leader);
  CHECK(leader.error().code == Error_code::reserved_name);
  const auto self = names.alias("_self", "ctrl-s");
  REQUIRE_FALSE(self);
  CHECK(self.error().code == Error_code::reserved_name);
}

TEST_CASE("duplicates fail unless overridden; unalias removes") {
  using otter::key::alias::Error_code;
  Name_registry names;
  REQUIRE(names.alias("CS", "ctrl-s"));
  const auto duplicate = names.alias("CS", "ctrl-o");
  REQUIRE_FALSE(duplicate);
  CHECK(duplicate.error().code == Error_code::duplicate);
  REQUIRE(names.alias("CS", "ctrl-o", /*override=*/true));
  CHECK((*names.resolve("CS"))[0] ==
        otter::key::Key{'o', otter::key::mod_ctrl});

  CHECK(names.unalias("CS"));
  CHECK(!names.unalias("CS"));
  CHECK(!names.resolve("CS").has_value());
}

TEST_CASE("redefinition cannot create cycles or rewrite earlier users") {
  Name_registry names;
  REQUIRE(names.alias("AA", "ctrl-a"));
  REQUIRE(names.alias("BB", "AA b")); // stored as [ctrl-a, b] right now
  REQUIRE(names.alias("AA", "BB z", /*override=*/true)); // BB z uses OLD BB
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
  REQUIRE(names.alias("CS", "ctrl-s"));
  const otter::key::KeySequence seq = otter::test::seq_of("CS g", &names);
  REQUIRE(seq.size() == 2);
  CHECK(seq[0] == otter::key::Key{'s', otter::key::mod_ctrl});
  CHECK(seq[1] == otter::key::Key{'g', otter::key::mod_none});
  // without the registry the same token is a syntax error
  CHECK_FALSE(otter::key::parse_seq("CS g"));
}

TEST_CASE("list exposes every alias with its expansion") {
  Name_registry names;
  REQUIRE(names.alias("CS", "ctrl-s"));
  REQUIRE(names.alias("GG", "g g"));
  CHECK(names.size() == 2);
  CHECK(names.list().size() == 2);
}

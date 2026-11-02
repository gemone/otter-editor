// otter::key::Key parsing/formatting: the grammar from the keymap design —
// modifier order irrelevance, uppercase-implies-shift, special names, leader.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "key/key.h"

TEST_CASE("single chars parse to their code; uppercase adds shift") {
  CHECK(otter::key::parse_single_key("a") ==
        otter::key::Key{'a', otter::key::mod_none});
  CHECK(otter::key::parse_single_key("G") ==
        otter::key::Key{'g', otter::key::mod_shift});
  CHECK(otter::key::parse_single_key("0") ==
        otter::key::Key{'0', otter::key::mod_none});
  CHECK(otter::key::parse_single_key("$") ==
        otter::key::Key{'$', otter::key::mod_none});
  CHECK(otter::key::parse_single_key("-") ==
        otter::key::Key{'-', otter::key::mod_none});
}

TEST_CASE("modifiers combine in any order and repeat idempotently") {
  const otter::key::Key a = otter::key::parse_single_key("ctrl-shift-s");
  const otter::key::Key b = otter::key::parse_single_key("shift-ctrl-s");
  const otter::key::Key c =
      otter::key::parse_single_key("ctrl-ctrl-shift-shift-s");
  CHECK(a ==
        otter::key::Key{'s', otter::key::mod_ctrl | otter::key::mod_shift});
  CHECK(a == b);
  CHECK(a == c);
}

TEST_CASE("meta resolves to alt; other modifier spellings fold") {
  CHECK(otter::key::parse_single_key("meta-x") ==
        otter::key::parse_single_key("alt-x"));
  CHECK(otter::key::parse_single_key("control-x") ==
        otter::key::parse_single_key("ctrl-x"));
  CHECK(otter::key::parse_single_key("super-x").mods == otter::key::mod_super);
  CHECK(otter::key::parse_single_key("hyper-x").mods == otter::key::mod_hyper);
}

TEST_CASE("special key names parse to their SDL keycode values") {
  CHECK(otter::key::parse_single_key("<esc>").code == otter::key::kEsc);
  CHECK(otter::key::parse_single_key("<ret>").code == otter::key::kRet);
  CHECK(otter::key::parse_single_key("<tab>").code == otter::key::kTab);
  CHECK(otter::key::parse_single_key("<bspc>").code == otter::key::kBspc);
  CHECK(otter::key::parse_single_key("<del>").code == otter::key::kDel);
  CHECK(otter::key::parse_single_key("<space>").code == otter::key::kSpace);
  CHECK(otter::key::parse_single_key("<up>").code == otter::key::kUp);
  CHECK(otter::key::parse_single_key("<left>").code == otter::key::kLeft);
  CHECK(otter::key::parse_single_key("<home>").code == otter::key::kHome);
  CHECK(otter::key::parse_single_key("<end>").code == otter::key::kEnd);
  CHECK(otter::key::parse_single_key("<pgup>").code == otter::key::kPgUp);
  CHECK(otter::key::parse_single_key("<pgdn>").code == otter::key::kPgDn);
  CHECK(otter::key::parse_single_key("<ins>").code == otter::key::kIns);
  CHECK(otter::key::parse_single_key("<f1>").code == otter::key::f_key(1));
  CHECK(otter::key::parse_single_key("<f12>").code == otter::key::f_key(12));
  CHECK(otter::key::parse_single_key("<f13>").code == otter::key::f_key(13));
  CHECK(otter::key::parse_single_key("<f24>").code == otter::key::f_key(24));
  CHECK(otter::key::parse_single_key("ctrl-<left>") ==
        otter::key::Key{otter::key::kLeft, otter::key::mod_ctrl});
  CHECK(otter::key::parse_single_key("shift-<up>") ==
        otter::key::Key{otter::key::kUp, otter::key::mod_shift});
}

TEST_CASE("unknown pieces throw") {
  CHECK_THROWS(otter::key::parse_single_key(""));
  CHECK_THROWS(otter::key::parse_single_key("ctrl-"));
  CHECK_THROWS(otter::key::parse_single_key("zoom-s"));
  CHECK_THROWS(otter::key::parse_single_key("<nope>"));
  CHECK_THROWS(otter::key::parse_single_key("ab"));
  CHECK_THROWS(otter::key::parse_single_key("<f0>"));
  CHECK_THROWS(otter::key::parse_single_key("<f25>"));
}

TEST_CASE("sequences split on spaces") {
  const otter::key::KeySequence seq = otter::key::parse_seq("ctrl-x ctrl-s");
  REQUIRE(seq.size() == 2);
  CHECK(seq[0] == otter::key::Key{'x', otter::key::mod_ctrl});
  CHECK(seq[1] == otter::key::Key{'s', otter::key::mod_ctrl});

  const otter::key::KeySequence gg = otter::key::parse_seq("g g");
  REQUIRE(gg.size() == 2);
  CHECK(gg[0] == otter::key::Key{'g', otter::key::mod_none});
  CHECK(gg[1] == otter::key::Key{'g', otter::key::mod_none});
  CHECK_THROWS(otter::key::parse_seq("   "));
}

TEST_CASE("the leader expands in both bracketed and bare forms") {
  const otter::key::Key old = otter::key::leader_key();
  otter::key::set_leader(otter::key::Key{'g', otter::key::mod_ctrl});
  CHECK(otter::key::parse_single_key("<leader>") ==
        otter::key::Key{'g', otter::key::mod_ctrl});
  const otter::key::KeySequence seq = otter::key::parse_seq("leader f");
  REQUIRE(seq.size() == 2);
  CHECK(seq[0] == otter::key::Key{'g', otter::key::mod_ctrl});
  CHECK(seq[1] == otter::key::Key{'f', otter::key::mod_none});
  otter::key::set_leader(old); // restore for other suites
}

TEST_CASE("format prints modifiers in fixed canonical order") {
  CHECK(otter::key::format_key(otter::key::parse_single_key(
            "shift-ctrl-alt-s")) == "ctrl-shift-alt-s");
  CHECK(otter::key::format_key(otter::key::parse_single_key("G")) == "shift-g");
  CHECK(otter::key::format_key(otter::key::parse_single_key("<esc>")) ==
        "<esc>");
  CHECK(otter::key::format_key(otter::key::parse_single_key("ctrl-<left>")) ==
        "ctrl-<left>");
  CHECK(otter::key::format_key(otter::key::parse_single_key("<f13>")) ==
        "<f13>");
  CHECK(otter::key::format_key(otter::key::parse_single_key(" ")) == "<space>");
}

TEST_CASE("format(parse(x)) roundtrips through the canonical form") {
  for (const std::string_view spec :
       {"a", "G", "ctrl-s", "ctrl-shift-s", "<esc>", "ctrl-<pgdn>", "<f7>",
        "alt-shift-x", "$"}) {
    const otter::key::Key k = otter::key::parse_single_key(spec);
    CHECK(otter::key::format_key(k) ==
          otter::key::format_key(
              otter::key::parse_single_key(otter::key::format_key(k))));
  }
  CHECK(otter::key::format_seq(otter::key::parse_seq("ctrl-x ctrl-s")) ==
        "ctrl-x ctrl-s");
  CHECK(otter::key::format_seq(otter::key::parse_seq("g G")) == "g shift-g");
}

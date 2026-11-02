// Key parsing/formatting: the grammar from the keymap design — modifier
// order irrelevance, uppercase-implies-shift, special names, leader.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "key/key.h"

using namespace otter::key;

TEST_CASE("single chars parse to their code; uppercase adds shift") {
  CHECK(parse_single_key("a") == Key{'a', mod_none});
  CHECK(parse_single_key("G") == Key{'g', mod_shift});
  CHECK(parse_single_key("0") == Key{'0', mod_none});
  CHECK(parse_single_key("$") == Key{'$', mod_none});
  CHECK(parse_single_key("-") == Key{'-', mod_none});
}

TEST_CASE("modifiers combine in any order and repeat idempotently") {
  const Key a = parse_single_key("ctrl-shift-s");
  const Key b = parse_single_key("shift-ctrl-s");
  const Key c = parse_single_key("ctrl-ctrl-shift-shift-s");
  CHECK(a == Key{'s', mod_ctrl | mod_shift});
  CHECK(a == b);
  CHECK(a == c);
}

TEST_CASE("meta resolves to alt; other modifier spellings fold") {
  CHECK(parse_single_key("meta-x") == parse_single_key("alt-x"));
  CHECK(parse_single_key("control-x") == parse_single_key("ctrl-x"));
  CHECK(parse_single_key("super-x").mods == mod_super);
  CHECK(parse_single_key("hyper-x").mods == mod_hyper);
}

TEST_CASE("special key names parse to their SDL keycode values") {
  CHECK(parse_single_key("<esc>").code == kEsc);
  CHECK(parse_single_key("<ret>").code == kRet);
  CHECK(parse_single_key("<tab>").code == kTab);
  CHECK(parse_single_key("<bspc>").code == kBspc);
  CHECK(parse_single_key("<del>").code == kDel);
  CHECK(parse_single_key("<space>").code == kSpace);
  CHECK(parse_single_key("<up>").code == kUp);
  CHECK(parse_single_key("<left>").code == kLeft);
  CHECK(parse_single_key("<home>").code == kHome);
  CHECK(parse_single_key("<end>").code == kEnd);
  CHECK(parse_single_key("<pgup>").code == kPgUp);
  CHECK(parse_single_key("<pgdn>").code == kPgDn);
  CHECK(parse_single_key("<ins>").code == kIns);
  CHECK(parse_single_key("<f1>").code == f_key(1));
  CHECK(parse_single_key("<f12>").code == f_key(12));
  CHECK(parse_single_key("<f13>").code == f_key(13));
  CHECK(parse_single_key("<f24>").code == f_key(24));
  CHECK(parse_single_key("ctrl-<left>") == Key{kLeft, mod_ctrl});
  CHECK(parse_single_key("shift-<up>") == Key{kUp, mod_shift});
}

TEST_CASE("unknown pieces throw") {
  CHECK_THROWS(parse_single_key(""));
  CHECK_THROWS(parse_single_key("ctrl-"));
  CHECK_THROWS(parse_single_key("zoom-s"));
  CHECK_THROWS(parse_single_key("<nope>"));
  CHECK_THROWS(parse_single_key("ab"));
  CHECK_THROWS(parse_single_key("<f0>"));
  CHECK_THROWS(parse_single_key("<f25>"));
}

TEST_CASE("sequences split on spaces") {
  const KeySequence seq = parse_seq("ctrl-x ctrl-s");
  REQUIRE(seq.size() == 2);
  CHECK(seq[0] == Key{'x', mod_ctrl});
  CHECK(seq[1] == Key{'s', mod_ctrl});

  const KeySequence gg = parse_seq("g g");
  REQUIRE(gg.size() == 2);
  CHECK(gg[0] == Key{'g', mod_none});
  CHECK(gg[1] == Key{'g', mod_none});
  CHECK_THROWS(parse_seq("   "));
}

TEST_CASE("the leader expands in both bracketed and bare forms") {
  const Key old = leader_key();
  set_leader(Key{'g', mod_ctrl});
  CHECK(parse_single_key("<leader>") == Key{'g', mod_ctrl});
  const KeySequence seq = parse_seq("leader f");
  REQUIRE(seq.size() == 2);
  CHECK(seq[0] == Key{'g', mod_ctrl});
  CHECK(seq[1] == Key{'f', mod_none});
  set_leader(old); // restore for other suites
}

TEST_CASE("format prints modifiers in fixed canonical order") {
  CHECK(format_key(parse_single_key("shift-ctrl-alt-s")) == "ctrl-shift-alt-s");
  CHECK(format_key(parse_single_key("G")) == "shift-g");
  CHECK(format_key(parse_single_key("<esc>")) == "<esc>");
  CHECK(format_key(parse_single_key("ctrl-<left>")) == "ctrl-<left>");
  CHECK(format_key(parse_single_key("<f13>")) == "<f13>");
  CHECK(format_key(parse_single_key(" ")) == "<space>");
}

TEST_CASE("format(parse(x)) roundtrips through the canonical form") {
  for (const std::string_view spec :
       {"a", "G", "ctrl-s", "ctrl-shift-s", "<esc>", "ctrl-<pgdn>", "<f7>",
        "alt-shift-x", "$"}) {
    const Key k = parse_single_key(spec);
    CHECK(format_key(k) == format_key(parse_single_key(format_key(k))));
  }
  CHECK(format_seq(parse_seq("ctrl-x ctrl-s")) == "ctrl-x ctrl-s");
  CHECK(format_seq(parse_seq("g G")) == "g shift-g");
}

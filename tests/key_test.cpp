// otter::key::Key parsing/formatting: the grammar from the keymap design —
// modifier order irrelevance, uppercase-implies-shift, special names, leader.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "key/key.h"
#include "key_helpers.h"

using otter::test::key_of;
using otter::test::seq_of;

TEST_CASE("single chars parse to their code; uppercase adds shift") {
  CHECK(key_of("a") == otter::key::Key{'a', otter::key::mod_none});
  CHECK(key_of("G") == otter::key::Key{'g', otter::key::mod_shift});
  CHECK(key_of("0") == otter::key::Key{'0', otter::key::mod_none});
  CHECK(key_of("$") == otter::key::Key{'$', otter::key::mod_none});
  CHECK(key_of("-") == otter::key::Key{'-', otter::key::mod_none});
}

TEST_CASE("modifiers combine in any order and repeat idempotently") {
  const otter::key::Key a = key_of("ctrl-shift-s");
  const otter::key::Key b = key_of("shift-ctrl-s");
  const otter::key::Key c = key_of("ctrl-ctrl-shift-shift-s");
  CHECK(a ==
        otter::key::Key{'s', otter::key::mod_ctrl | otter::key::mod_shift});
  CHECK(a == b);
  CHECK(a == c);
}

TEST_CASE("meta resolves to alt; other modifier spellings fold") {
  CHECK(key_of("meta-x") == key_of("alt-x"));
  CHECK(key_of("control-x") == key_of("ctrl-x"));
  CHECK(key_of("super-x").mods == otter::key::mod_super);
  CHECK(key_of("hyper-x").mods == otter::key::mod_hyper);
}

TEST_CASE("special key names parse to their SDL keycode values") {
  CHECK(key_of("<esc>").code == otter::key::kEsc);
  CHECK(key_of("<ret>").code == otter::key::kRet);
  CHECK(key_of("<tab>").code == otter::key::kTab);
  CHECK(key_of("<bspc>").code == otter::key::kBspc);
  CHECK(key_of("<del>").code == otter::key::kDel);
  CHECK(key_of("<space>").code == otter::key::kSpace);
  CHECK(key_of("<up>").code == otter::key::kUp);
  CHECK(key_of("<left>").code == otter::key::kLeft);
  CHECK(key_of("<home>").code == otter::key::kHome);
  CHECK(key_of("<end>").code == otter::key::kEnd);
  CHECK(key_of("<pgup>").code == otter::key::kPgUp);
  CHECK(key_of("<pgdn>").code == otter::key::kPgDn);
  CHECK(key_of("<ins>").code == otter::key::kIns);
  CHECK(key_of("<f1>").code == otter::key::f_key(1));
  CHECK(key_of("<f12>").code == otter::key::f_key(12));
  CHECK(key_of("<f13>").code == otter::key::f_key(13));
  CHECK(key_of("<f24>").code == otter::key::f_key(24));
  CHECK(key_of("ctrl-<left>") ==
        otter::key::Key{otter::key::kLeft, otter::key::mod_ctrl});
  CHECK(key_of("shift-<up>") ==
        otter::key::Key{otter::key::kUp, otter::key::mod_shift});
}

TEST_CASE("parse failures are values with a code and position") {
  using otter::key::Parse_error_code;
  const auto empty = otter::key::parse_single_key("");
  REQUIRE_FALSE(empty);
  CHECK(empty.error().code == Parse_error_code::empty);

  const auto dangling = otter::key::parse_single_key("ctrl-");
  REQUIRE_FALSE(dangling);
  CHECK(dangling.error().code == Parse_error_code::dangling_modifier);

  // "zoom" is not a modifier, so the whole token is an invalid key
  const auto unknown_mod = otter::key::parse_single_key("zoom-s");
  REQUIRE_FALSE(unknown_mod);
  CHECK(unknown_mod.error().code == Parse_error_code::not_a_key);

  const auto unknown_key = otter::key::parse_single_key("<nope>");
  REQUIRE_FALSE(unknown_key);
  CHECK(unknown_key.error().code == Parse_error_code::unknown_key);

  const auto control = otter::key::parse_single_key("\x1b");
  REQUIRE_FALSE(control);
  CHECK(control.error().code == Parse_error_code::control_character);

  CHECK_FALSE(otter::key::parse_single_key("ab"));
  CHECK_FALSE(otter::key::parse_single_key("<f0>"));
  CHECK_FALSE(otter::key::parse_single_key("<f25>"));

  // a failure inside a sequence carries the byte position of its token
  const auto bad_seq = otter::key::parse_seq("g <nope>");
  REQUIRE_FALSE(bad_seq);
  CHECK(bad_seq.error().code == Parse_error_code::unknown_key);
  CHECK(bad_seq.error().position == 2);
}

TEST_CASE("sequences split on spaces") {
  const otter::key::KeySequence seq = seq_of("ctrl-x ctrl-s");
  REQUIRE(seq.size() == 2);
  CHECK(seq[0] == otter::key::Key{'x', otter::key::mod_ctrl});
  CHECK(seq[1] == otter::key::Key{'s', otter::key::mod_ctrl});

  const otter::key::KeySequence gg = seq_of("g g");
  REQUIRE(gg.size() == 2);
  CHECK(gg[0] == otter::key::Key{'g', otter::key::mod_none});
  CHECK(gg[1] == otter::key::Key{'g', otter::key::mod_none});
  const auto blank = otter::key::parse_seq("   ");
  REQUIRE_FALSE(blank);
  CHECK(blank.error().code == otter::key::Parse_error_code::empty_sequence);
}

TEST_CASE("the leader expands in both bracketed and bare forms") {
  const otter::key::Key old = otter::key::leader_key();
  otter::key::set_leader(otter::key::Key{'g', otter::key::mod_ctrl});
  CHECK(key_of("<leader>") == otter::key::Key{'g', otter::key::mod_ctrl});
  const otter::key::KeySequence seq = seq_of("leader f");
  REQUIRE(seq.size() == 2);
  CHECK(seq[0] == otter::key::Key{'g', otter::key::mod_ctrl});
  CHECK(seq[1] == otter::key::Key{'f', otter::key::mod_none});
  otter::key::set_leader(old); // restore for other suites
}

TEST_CASE("format prints modifiers in fixed canonical order") {
  CHECK(otter::key::format_key(key_of("shift-ctrl-alt-s")) ==
        "ctrl-shift-alt-s");
  CHECK(otter::key::format_key(key_of("G")) == "shift-g");
  CHECK(otter::key::format_key(key_of("<esc>")) == "<esc>");
  CHECK(otter::key::format_key(key_of("ctrl-<left>")) == "ctrl-<left>");
  CHECK(otter::key::format_key(key_of("<f13>")) == "<f13>");
  CHECK(otter::key::format_key(key_of(" ")) == "<space>");
}

TEST_CASE("format(parse(x)) roundtrips through the canonical form") {
  for (const std::string_view spec :
       {"a", "G", "ctrl-s", "ctrl-shift-s", "<esc>", "ctrl-<pgdn>", "<f7>",
        "alt-shift-x", "$"}) {
    const otter::key::Key k = key_of(spec);
    CHECK(otter::key::format_key(k) ==
          otter::key::format_key(key_of(otter::key::format_key(k))));
  }
  CHECK(otter::key::format_seq(seq_of("ctrl-x ctrl-s")) == "ctrl-x ctrl-s");
  CHECK(otter::key::format_seq(seq_of("g G")) == "g shift-g");
}

TEST_CASE("mouse gestures are ordinary keymap keys") {
  CHECK(key_of("<mouse-left>").code == otter::key::kMouseLeft);
  CHECK(key_of("<mouse-click>") == key_of("<mouse-left>"));
  CHECK(key_of("<mouse-right>").code == otter::key::kMouseRight);
  CHECK(key_of("<mouse-right>").mods == otter::key::mod_none);
  CHECK(otter::key::format_key(key_of("<mouse-right>")) == "<mouse-right>");
  CHECK(otter::key::format_key(key_of("ctrl-<mouse-right>")) ==
        "ctrl-<mouse-right>");
  CHECK(key_of("ctrl-<mouse-right>").mods == otter::key::mod_ctrl);
  CHECK(key_of("<mouse-double>").code == otter::key::kMouseDouble);
  CHECK(key_of("<mouse-triple>").code == otter::key::kMouseTriple);
  CHECK(key_of("<mouse-drag>").code == otter::key::kMouseDrag);
  CHECK(key_of("ctrl-<mouse-left>").mods == otter::key::mod_ctrl);
  CHECK(key_of("alt-<mouse-left>").mods == otter::key::mod_alt);
  CHECK(otter::key::format_key(key_of("ctrl-shift-<mouse-left>")) ==
        "ctrl-shift-<mouse-left>");
}

TEST_CASE("wheel notches are keymap keys") {
  CHECK(key_of("<wheel-up>").code == otter::key::kMouseWheelUp);
  CHECK(key_of("<mouse-wheel-up>") == key_of("<wheel-up>"));
  CHECK(key_of("<wheel-down>").code == otter::key::kMouseWheelDown);
  CHECK(key_of("ctrl-<wheel-down>").mods == otter::key::mod_ctrl);
  CHECK(otter::key::format_key(key_of("shift-<wheel-up>")) ==
        "shift-<wheel-up>");
}

TEST_CASE("scrollbar and release pseudo keys parse and format") {
  struct Case {
    const char *name;
    std::uint32_t code;
  };
  const Case cases[] = {
      {"<mouse-release>", otter::key::kMouseRelease},
      {"<scrollbar-vertical>", otter::key::kScrollbarVertical},
      {"<scrollbar-horizontal>", otter::key::kScrollbarHorizontal},
      {"<scrollbar-drag>", otter::key::kScrollbarDrag},
  };
  for (const Case &c : cases) {
    const otter::key::Key k = key_of(c.name);
    CHECK(k.code == c.code);
    CHECK(k.mods == otter::key::mod_none);
    CHECK(otter::key::format_key(k) == c.name);
    // round trip: format -> parse -> identical key
    CHECK(key_of(otter::key::format_key(k)) == k);
  }
  // Modifiers stack on the pseudo keys like any other special key.
  CHECK(key_of("ctrl-<scrollbar-vertical>").mods == otter::key::mod_ctrl);
}

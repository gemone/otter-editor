// The prefix tree and the state registry: single/multi-key dispatch,
// prefix ambiguity (_self), candidates (which-key data), command removal,
// and modal switching with pending cleanup.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "keymap/keymap.h"
#include "keymap/state.h"

using otter::keymap::state::State;
using otter::keymap::state::StateRegistry;

namespace {

otter::key::KeySequence seq(std::string_view spec) {
  return otter::key::parse_seq(spec);
}

} // namespace

TEST_CASE("single-key dispatch: bind, feed, rebind, unbind") {
  otter::keymap::Keymap km;
  CHECK(km.binding_count() == 0);
  CHECK_FALSE(km.bind(seq("ctrl-s"), 7).has_value());

  const otter::key::Key s{'s', otter::key::mod_ctrl};
  CHECK(km.feed(s) == otter::keymap::Keymap::Result{
                          otter::keymap::Keymap::Status::matched, 7, 0});
  CHECK(km.binding_count() == 1);

  // rebinding replaces and reports the previous id
  CHECK(km.bind(seq("ctrl-s"), 9).value() == 7);
  CHECK(km.binding_count() == 1); // still one binding
  CHECK(km.feed(s).command == 9);

  CHECK(km.unbind(seq("ctrl-s")));
  CHECK_FALSE(km.unbind(seq("ctrl-s")));
  CHECK(km.binding_count() == 0);
  CHECK(km.feed(s).status == otter::keymap::Keymap::Status::not_found);
}

TEST_CASE("multi-key sequences go pending then match") {
  otter::keymap::Keymap km;
  km.bind(seq("ctrl-x ctrl-s"), 42);

  CHECK(km.feed(otter::key::Key{'x', otter::key::mod_ctrl}).status ==
        otter::keymap::Keymap::Status::pending);
  CHECK(km.has_pending());
  const otter::keymap::Keymap::Result r =
      km.feed(otter::key::Key{'s', otter::key::mod_ctrl});
  CHECK(r.status == otter::keymap::Keymap::Status::matched);
  CHECK(r.command == 42);
  CHECK_FALSE(km.has_pending());

  // a broken continuation clears the pending state
  km.feed(otter::key::Key{'x', otter::key::mod_ctrl});
  CHECK(km.feed(otter::key::Key{'q', otter::key::mod_ctrl}).status ==
        otter::keymap::Keymap::Status::not_found);
  CHECK_FALSE(km.has_pending());
}

TEST_CASE("distinct modifier sets are distinct bindings") {
  otter::keymap::Keymap km;
  km.bind(seq("ctrl-s"), 1);
  km.bind(seq("ctrl-shift-s"), 2);
  km.bind(seq("alt-s"), 3);
  km.bind(seq("s"), 4);

  CHECK(km.feed(otter::key::Key{'s', otter::key::mod_ctrl}).command == 1);
  CHECK(km.feed(otter::key::Key{'s',
                                otter::key::mod_ctrl | otter::key::mod_shift})
            .command == 2);
  CHECK(km.feed(otter::key::Key{'s', otter::key::mod_alt}).command == 3);
  CHECK(km.feed(otter::key::Key{'s', otter::key::mod_none}).command == 4);
  CHECK(km.feed(otter::key::Key{'s', otter::key::mod_super}).status ==
        otter::keymap::Keymap::Status::not_found);
}

TEST_CASE("prefix ambiguity: _self bindings and prefix-fire retry") {
  otter::keymap::Keymap km;
  km.bind(seq("g"), 1);   // goto-line on the bare prefix
  km.bind(seq("g g"), 2); // doc start
  km.bind(seq("g d"), 3); // definition
  km.bind(seq("x"), 4);   // an unrelated single key

  // "g" stalls (children exist) -> pending
  CHECK(km.feed(otter::key::Key{'g'}).status ==
        otter::keymap::Keymap::Status::pending);
  km.reset_pending();

  // g g completes the deeper binding
  km.feed(otter::key::Key{'g'});
  const otter::keymap::Keymap::Result gg = km.feed(otter::key::Key{'g'});
  CHECK(gg.status == otter::keymap::Keymap::Status::matched);
  CHECK(gg.command == 2);

  // g then x: the prefix command fires AND x dispatches from the root
  km.feed(otter::key::Key{'g'});
  const otter::keymap::Keymap::Result gx = km.feed(otter::key::Key{'x'});
  CHECK(gx.prefix_fired == 1);
  CHECK(gx.status == otter::keymap::Keymap::Status::matched);
  CHECK(gx.command == 4);
  CHECK_FALSE(km.has_pending());
}

TEST_CASE("candidates list the keys continuing a prefix") {
  otter::keymap::Keymap km;
  km.bind(seq("g g"), 2);
  km.bind(seq("g d"), 3);
  km.bind(seq("g x y"), 4); // x leads deeper

  const auto cands = km.candidates(seq("g"));
  REQUIRE(cands.size() == 3);
  CHECK(cands[0].next_key.code == 'd');
  CHECK(cands[0].command.value() == 3);
  CHECK(cands[0].deeper_count == 0);
  CHECK(cands[1].next_key.code == 'g');
  CHECK(cands[1].command.value() == 2);
  CHECK(cands[2].next_key.code == 'x');
  CHECK_FALSE(cands[2].command.has_value());
  CHECK(cands[2].deeper_count == 1); // g x y hangs below

  // the live pending path and an explicit prefix agree
  km.feed(otter::key::Key{'g'});
  CHECK(km.candidates(km.pending()).size() == 3);
  CHECK(km.candidates(seq("q")).empty()); // dead prefix
}

TEST_CASE("remove_command strips every node carrying the id") {
  otter::keymap::Keymap km;
  km.bind(seq("a"), 1);
  km.bind(seq("b"), 1); // same command, two homes
  km.bind(seq("b c"), 2);
  CHECK(km.binding_count() == 3);

  CHECK(km.remove_command(1) == 2);
  CHECK(km.binding_count() == 1);
  CHECK(km.feed(otter::key::Key{'a'}).status ==
        otter::keymap::Keymap::Status::not_found);
  CHECK(km.feed(otter::key::Key{'b'}).status ==
        otter::keymap::Keymap::Status::pending);
  CHECK(km.feed(otter::key::Key{'c'}).command == 2);
  CHECK(km.remove_command(99) == 0);
}

TEST_CASE("rebinding during a pending sequence restarts it") {
  otter::keymap::Keymap km;
  km.bind(seq("a b"), 1);
  km.bind(seq("a c"), 2);
  km.feed(otter::key::Key{'a'}); // pending [a]
  km.bind(seq("a c"), 5);        // tree mutates under the sequence
  CHECK_FALSE(km.has_pending());
}

TEST_CASE("lookup and list_bindings inspect the tree") {
  otter::keymap::Keymap km;
  km.bind(seq("ctrl-s"), 7);
  km.bind(seq("g g"), 8);
  CHECK(km.lookup(seq("ctrl-s")).value() == 7);
  CHECK(km.lookup(seq("g")).has_value() == false); // prefix, not a binding
  CHECK_FALSE(km.lookup(seq("z")).has_value());

  const auto all = km.list_bindings();
  REQUIRE(all.size() == 2);
  // deterministic order: by key hash ("g g" < "ctrl-s", 'g' < 's')
  CHECK(format_seq(all[0].first) == "g g");
  CHECK(format_seq(all[1].first) == "ctrl-s");

  km.clear();
  CHECK(km.binding_count() == 0);
  CHECK(km.list_bindings().empty());
}

// -- states -------------------------------------------------------------------

TEST_CASE(
    "switching states runs exit/enter hooks in order and tracks previous") {
  StateRegistry reg;
  State normal;
  normal.name = "normal";
  State visual;
  visual.name = "visual";

  std::vector<std::string> events;
  normal.on_enter = [&] { events.push_back("normal+"); };
  normal.on_exit = [&] { events.push_back("normal-"); };
  visual.on_enter = [&] { events.push_back("visual+"); };
  visual.on_exit = [&] { events.push_back("visual-"); };
  reg.register_state(std::move(normal));
  reg.register_state(std::move(visual));

  CHECK(reg.active() == nullptr);
  reg.switch_to("normal");
  CHECK(reg.active()->name == "normal");
  reg.switch_to("visual");
  CHECK(reg.active()->name == "visual");
  CHECK(reg.previous_mode() == "normal");
  reg.switch_to_none();
  CHECK(reg.active() == nullptr);
  CHECK(reg.previous_mode() == "visual");

  REQUIRE(events.size() == 4);
  CHECK(events[0] == "normal+");
  CHECK(events[1] == "normal-");
  CHECK(events[2] == "visual+");
  CHECK(events[3] == "visual-");
}

TEST_CASE("switching states drops their half-typed sequences") {
  StateRegistry reg;
  State normal;
  normal.name = "normal";
  normal.keymap.bind(seq("d d"), 1);
  reg.register_state(std::move(normal));

  reg.switch_to("normal");
  reg.active()->keymap.feed(otter::key::Key{'d'});
  REQUIRE(reg.active()->keymap.has_pending());
  reg.switch_to_none();
  CHECK_FALSE(reg.active() != nullptr);
  reg.switch_to("normal");
  CHECK_FALSE(reg.active()->keymap.has_pending()); // died with the mode
}

TEST_CASE("duplicate states throw unless overridden; unknown switches throw") {
  StateRegistry reg;
  State a;
  a.name = "a";
  reg.register_state(std::move(a));
  CHECK_THROWS(reg.switch_to("nope"));

  State replacement;
  replacement.name = "a";
  replacement.display_name = "A2";
  CHECK_THROWS(reg.register_state(std::move(replacement)));
  State ok;
  ok.name = "a";
  ok.display_name = "A3";
  reg.register_state(std::move(ok), /*override=*/true);
  CHECK(reg.find("a")->display_name == "A3");
}

TEST_CASE("unregistering the active state exits it first") {
  StateRegistry reg;
  State a;
  a.name = "a";
  bool exited = false;
  a.on_exit = [&] { exited = true; };
  reg.register_state(std::move(a));
  reg.switch_to("a");
  CHECK(reg.unregister_state("a"));
  CHECK(exited);
  CHECK(reg.active() == nullptr);
  CHECK_FALSE(reg.unregister_state("a"));
}

TEST_CASE("state hooks may mutate the registry while switching") {
  StateRegistry reg;
  State normal;
  normal.name = "normal";
  normal.on_exit = [&] {
    State extra;
    extra.name = "extra";
    reg.register_state(std::move(extra)); // forces a rehash under the switch
  };
  State self;
  self.name = "self";
  bool self_exit = false;
  self.on_exit = [&] {
    self_exit = true;
    reg.unregister_state("self"); // removes itself while exiting
  };
  State target;
  target.name = "target";
  reg.register_state(std::move(normal));
  reg.register_state(std::move(self));
  reg.register_state(std::move(target));

  reg.switch_to("normal");
  reg.switch_to("target"); // normal's exit adds a state (rehash)
  REQUIRE(reg.active() != nullptr);
  CHECK(reg.active()->name == "target");
  CHECK(reg.find("extra") != nullptr);

  reg.switch_to("self");
  reg.switch_to("target"); // self's exit removes its own State
  CHECK(self_exit);
  CHECK(reg.find("self") == nullptr);
  REQUIRE(reg.active() != nullptr);
  CHECK(reg.active()->name == "target");
  CHECK(reg.previous_mode() == "self");

  // switch_to_none runs the same hook dance
  State boom;
  boom.name = "boom";
  bool boom_exit = false;
  boom.on_exit = [&] {
    boom_exit = true;
    State late;
    late.name = "late";
    reg.register_state(std::move(late));
  };
  reg.register_state(std::move(boom));
  reg.switch_to("boom");
  reg.switch_to_none();
  CHECK(boom_exit);
  CHECK(reg.active() == nullptr);
  CHECK(reg.find("late") != nullptr);
}

TEST_CASE("transfer_binding moves a binding with a modified first key") {
  StateRegistry reg;
  State normal;
  normal.name = "normal";
  normal.keymap.bind(seq("j"), 1);
  normal.keymap.bind(seq("j j"), 2);
  reg.register_state(std::move(normal));

  reg.transfer_binding("normal", "normal", seq("j"),
                       otter::key::mod_ctrl | otter::key::mod_shift);
  const otter::key::Key jj{'j', otter::key::mod_ctrl | otter::key::mod_shift};
  CHECK(reg.find("normal")->keymap.feed(jj).command == 1);
  CHECK(reg.find("normal")->keymap.lookup(seq("j j")).value() == 2);
  // plain j is gone: free for a new binding
  CHECK_FALSE(reg.find("normal")->keymap.lookup(seq("j")).has_value());
  CHECK_THROWS(
      reg.transfer_binding("normal", "nope", seq("j j"), otter::key::mod_ctrl));
}

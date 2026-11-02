// The prefix tree and the state registry: single/multi-key dispatch,
// prefix ambiguity (_self), timeout resolution, candidates (which-key
// data), command removal, and modal switching with pending cleanup.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "keymap/keymap.h"
#include "keymap/state.h"

using namespace otter::keymap;
using namespace otter::key;
using otter::keymap::state::State;
using otter::keymap::state::StateRegistry;

namespace {

KeySequence seq(std::string_view spec) { return parse_seq(spec); }

} // namespace

TEST_CASE("single-key dispatch: bind, feed, rebind, unbind") {
  Keymap km;
  CHECK(km.binding_count() == 0);
  CHECK_FALSE(km.bind(seq("ctrl-s"), 7).has_value());

  const Key s{'s', mod_ctrl};
  CHECK(km.feed(s) == Keymap::Result{Keymap::Status::matched, 7, 0});
  CHECK(km.binding_count() == 1);

  // rebinding replaces and reports the previous id
  CHECK(km.bind(seq("ctrl-s"), 9).value() == 7);
  CHECK(km.binding_count() == 1); // still one binding
  CHECK(km.feed(s).command == 9);

  CHECK(km.unbind(seq("ctrl-s")));
  CHECK_FALSE(km.unbind(seq("ctrl-s")));
  CHECK(km.binding_count() == 0);
  CHECK(km.feed(s).status == Keymap::Status::not_found);
}

TEST_CASE("multi-key sequences go pending then match") {
  Keymap km;
  km.bind(seq("ctrl-x ctrl-s"), 42);

  CHECK(km.feed(Key{'x', mod_ctrl}).status == Keymap::Status::pending);
  CHECK(km.has_pending());
  const Keymap::Result r = km.feed(Key{'s', mod_ctrl});
  CHECK(r.status == Keymap::Status::matched);
  CHECK(r.command == 42);
  CHECK_FALSE(km.has_pending());

  // a broken continuation clears the pending state
  km.feed(Key{'x', mod_ctrl});
  CHECK(km.feed(Key{'q', mod_ctrl}).status == Keymap::Status::not_found);
  CHECK_FALSE(km.has_pending());
}

TEST_CASE("distinct modifier sets are distinct bindings") {
  Keymap km;
  km.bind(seq("ctrl-s"), 1);
  km.bind(seq("ctrl-shift-s"), 2);
  km.bind(seq("alt-s"), 3);
  km.bind(seq("s"), 4);

  CHECK(km.feed(Key{'s', mod_ctrl}).command == 1);
  CHECK(km.feed(Key{'s', mod_ctrl | mod_shift}).command == 2);
  CHECK(km.feed(Key{'s', mod_alt}).command == 3);
  CHECK(km.feed(Key{'s', mod_none}).command == 4);
  CHECK(km.feed(Key{'s', mod_super}).status == Keymap::Status::not_found);
}

TEST_CASE("prefix ambiguity: _self bindings, timeout, prefix-fire retry") {
  Keymap km;
  km.bind(seq("g"), 1);   // goto-line on the bare prefix
  km.bind(seq("g g"), 2); // doc start
  km.bind(seq("g d"), 3); // definition
  km.bind(seq("x"), 4);   // an unrelated single key

  // "g" stalls (children exist) -> pending; timeout resolves to the
  // node's own command
  CHECK(km.feed(Key{'g'}).status == Keymap::Status::pending);
  CHECK(km.resolve_on_timeout().value() == 1);
  km.reset_pending();

  // g g completes the deeper binding
  km.feed(Key{'g'});
  const Keymap::Result gg = km.feed(Key{'g'});
  CHECK(gg.status == Keymap::Status::matched);
  CHECK(gg.command == 2);

  // g then x: the prefix command fires AND x dispatches from the root
  km.feed(Key{'g'});
  const Keymap::Result gx = km.feed(Key{'x'});
  CHECK(gx.prefix_fired == 1);
  CHECK(gx.status == Keymap::Status::matched);
  CHECK(gx.command == 4);
  CHECK_FALSE(km.has_pending());
}

TEST_CASE("resolve_on_timeout picks the deepest command on the path") {
  Keymap km;
  km.bind(seq("d"), 10);
  km.bind(seq("d d"), 11);
  km.bind(seq("d d d"), 12);
  km.feed(Key{'d'});
  km.feed(Key{'d'});
  CHECK(km.resolve_on_timeout().value() == 11); // d d, not d
  km.reset_pending();
  CHECK_FALSE(km.resolve_on_timeout().has_value());
}

TEST_CASE("candidates list the keys continuing a prefix") {
  Keymap km;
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
  km.feed(Key{'g'});
  CHECK(km.candidates(km.pending()).size() == 3);
  CHECK(km.candidates(seq("q")).empty()); // dead prefix
}

TEST_CASE("remove_command strips every node carrying the id") {
  Keymap km;
  km.bind(seq("a"), 1);
  km.bind(seq("b"), 1); // same command, two homes
  km.bind(seq("b c"), 2);
  CHECK(km.binding_count() == 3);

  CHECK(km.remove_command(1) == 2);
  CHECK(km.binding_count() == 1);
  CHECK(km.feed(Key{'a'}).status == Keymap::Status::not_found);
  CHECK(km.feed(Key{'b'}).status == Keymap::Status::pending);
  CHECK(km.feed(Key{'c'}).command == 2);
  CHECK(km.remove_command(99) == 0);
}

TEST_CASE("rebinding during a pending sequence restarts it") {
  Keymap km;
  km.bind(seq("a b"), 1);
  km.bind(seq("a c"), 2);
  km.feed(Key{'a'});      // pending [a]
  km.bind(seq("a c"), 5); // tree mutates under the sequence
  CHECK_FALSE(km.has_pending());
}

TEST_CASE("lookup and list_bindings inspect the tree") {
  Keymap km;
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
  reg.active()->keymap.feed(Key{'d'});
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

TEST_CASE("transfer_binding moves a binding with a modified first key") {
  StateRegistry reg;
  State normal;
  normal.name = "normal";
  normal.keymap.bind(seq("j"), 1);
  normal.keymap.bind(seq("j j"), 2);
  reg.register_state(std::move(normal));

  reg.transfer_binding("normal", "normal", seq("j"), mod_ctrl | mod_shift);
  const Key jj{'j', mod_ctrl | mod_shift};
  CHECK(reg.find("normal")->keymap.feed(jj).command == 1);
  CHECK(reg.find("normal")->keymap.lookup(seq("j j")).value() == 2);
  // plain j is gone: free for a new binding
  CHECK_FALSE(reg.find("normal")->keymap.lookup(seq("j")).has_value());
  CHECK_THROWS(reg.transfer_binding("normal", "nope", seq("j j"), mod_ctrl));
}

// CommandRegistry: ids, override, unregister, execute, M-x listing/search.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "command/command.h"

#include <string>
#include <vector>

using namespace otter::command;

namespace {

Command make_cmd(std::string name, int *counter = nullptr) {
  Command cmd;
  cmd.name = std::move(name);
  cmd.description = "test command";
  cmd.category = "test";
  if (counter)
    cmd.handler = [counter] { ++*counter; };
  return cmd;
}

} // namespace

TEST_CASE("register assigns monotonically increasing, unreused ids") {
  CommandRegistry reg;
  const CommandId a = reg.register_command(make_cmd("a"));
  const CommandId b = reg.register_command(make_cmd("b"));
  CHECK(a != b);
  CHECK(b == a + 1);

  reg.unregister_command(b);
  const CommandId c = reg.register_command(make_cmd("c"));
  CHECK(c == b + 1); // b's id never comes back
  CHECK(reg.size() == 2);
}

TEST_CASE("duplicate names throw unless override keeps the id") {
  CommandRegistry reg;
  int hits1 = 0, hits2 = 0;
  const CommandId id = reg.register_command(make_cmd("go"));

  CHECK_THROWS(reg.register_command(make_cmd("go")));

  Command replacement = make_cmd("go");
  replacement.handler = [&hits2] { ++hits2; };
  const CommandId same = reg.register_command(replacement, /*override=*/true);
  CHECK(same == id); // bindings referencing id follow the new handler

  reg.get(id)->handler();
  CHECK(hits2 == 1);
  CHECK(hits1 == 0);
}

TEST_CASE("unregister removes by id and reports misses") {
  CommandRegistry reg;
  const CommandId id = reg.register_command(make_cmd("gone"));
  CHECK(reg.unregister_command(id));
  CHECK(!reg.unregister_command(id));
  CHECK(reg.get(id) == nullptr);
  CHECK(reg.find_by_name("gone") == nullptr);
}

TEST_CASE("execute runs the handler and reports failures") {
  CommandRegistry reg;
  int hits = 0;
  Command cmd = make_cmd("bump", &hits);
  const CommandId id = reg.register_command(cmd);

  CHECK(reg.execute(id));
  CHECK(hits == 1);
  CHECK(!reg.execute(id + 404)); // unknown

  Command boom = make_cmd("boom");
  boom.handler = [] { throw std::runtime_error("nope"); };
  const CommandId bid = reg.register_command(boom);
  CHECK(!reg.execute(bid)); // exceptions swallowed, editor stays up

  Command mute = make_cmd("mute"); // no handler
  CHECK(!reg.execute(reg.register_command(mute)));
}

TEST_CASE("M-x listing sorts by name and honors visibility") {
  CommandRegistry reg;
  Command hidden = make_cmd("aaa");
  hidden.visible_in_mx = false;
  reg.register_command(hidden);
  reg.register_command(make_cmd("ccc"));
  reg.register_command(make_cmd("bbb"));

  const auto list = reg.list_for_mx();
  REQUIRE(list.size() == 2);
  CHECK(list[0]->name == "bbb");
  CHECK(list[1]->name == "ccc");
}

TEST_CASE("search is a case-insensitive substring over name and description") {
  CommandRegistry reg;
  Command save = make_cmd("save_file");
  save.description = "Write the buffer to disk";
  reg.register_command(save);
  reg.register_command(make_cmd("quit"));

  REQUIRE(reg.search("SAVE").size() == 1);
  CHECK(reg.search("save")[0]->name == "save_file");
  CHECK(reg.search("disk").size() == 1); // description hit
  CHECK(reg.search("zzz").empty());
  CHECK(reg.search("").size() == 2); // empty query = everything
}

TEST_CASE("description_of is empty for unknown ids") {
  CommandRegistry reg;
  Command cmd = make_cmd("x");
  cmd.description = "the one";
  const CommandId id = reg.register_command(cmd);
  CHECK(reg.description_of(id) == "the one");
  CHECK(reg.description_of(9999).empty());
}

TEST_CASE("registered pointers stay stable across rehashes") {
  CommandRegistry reg;
  Command *first = nullptr;
  for (int i = 0; i < 200; ++i)
    reg.register_command(make_cmd("cmd" + std::to_string(i)));
  first = reg.find_by_name("cmd0");
  REQUIRE(first != nullptr);
  reg.register_command(make_cmd("zzz"));    // one more rehash
  CHECK(reg.find_by_name("cmd0") == first); // same Command object
}

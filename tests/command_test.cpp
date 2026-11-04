// CommandRegistry: ids, override, unregister, execute, M-x listing/search.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "command/command.h"

#include <string>
#include <vector>

namespace {

otter::command::CommandId must_register(otter::command::CommandRegistry &reg,
                                        otter::command::Command cmd,
                                        bool override = false) {
  auto added = reg.register_command(std::move(cmd), override);
  REQUIRE(added);
  return *added;
}

otter::command::Command make_cmd(std::string name, int *counter = nullptr) {
  otter::command::Command cmd;
  cmd.name = std::move(name);
  cmd.description = "test command";
  cmd.category = "test";
  if (counter)
    cmd.handler = [counter]() -> otter::command::Result<void> {
      ++*counter;
      return {};
    };
  return cmd;
}

} // namespace

TEST_CASE("register assigns monotonically increasing, unreused ids") {
  otter::command::CommandRegistry reg;
  const otter::command::CommandId a = must_register(reg, make_cmd("a"));
  const otter::command::CommandId b = must_register(reg, make_cmd("b"));
  CHECK(a != b);
  CHECK(b == a + 1);

  reg.unregister_command(b);
  const otter::command::CommandId c = must_register(reg, make_cmd("c"));
  CHECK(c == b + 1); // b's id never comes back
  CHECK(reg.size() == 2);
}

TEST_CASE("duplicate names fail unless override keeps the id") {
  otter::command::CommandRegistry reg;
  int hits1 = 0, hits2 = 0;
  const otter::command::CommandId id = must_register(reg, make_cmd("go"));

  const auto duplicate = reg.register_command(make_cmd("go"));
  REQUIRE_FALSE(duplicate);
  CHECK(duplicate.error().code == otter::command::Error_code::duplicate_name);

  otter::command::Command replacement = make_cmd("go");
  replacement.handler = [&hits2]() -> otter::command::Result<void> {
    ++hits2;
    return {};
  };
  const otter::command::CommandId same =
      must_register(reg, replacement, /*override=*/true);
  CHECK(same == id); // bindings referencing id follow the new handler

  reg.get(id)->handler();
  CHECK(hits2 == 1);
  CHECK(hits1 == 0);
}

TEST_CASE("unregister removes by id and reports misses") {
  otter::command::CommandRegistry reg;
  const otter::command::CommandId id = must_register(reg, make_cmd("gone"));
  CHECK(reg.unregister_command(id));
  CHECK(!reg.unregister_command(id));
  CHECK(reg.get(id) == nullptr);
  CHECK(reg.find_by_name("gone") == nullptr);
}

TEST_CASE("execute runs the handler and reports failures") {
  otter::command::CommandRegistry reg;
  int hits = 0;
  otter::command::Command cmd = make_cmd("bump", &hits);
  const otter::command::CommandId id = must_register(reg, cmd);

  CHECK(reg.execute(id));
  CHECK(hits == 1);
  const auto unknown = reg.execute(id + 404);
  REQUIRE_FALSE(unknown);
  CHECK(unknown.error().code == otter::command::Error_code::unknown_command);

  otter::command::Command boom = make_cmd("boom");
  boom.handler = []() -> otter::command::Result<void> {
    return std::unexpected(otter::command::Error{
        otter::command::Error_code::handler_failed, "boom", "nope"});
  };
  const otter::command::CommandId bid = must_register(reg, boom);
  const auto failed = reg.execute(bid);
  REQUIRE_FALSE(failed);
  CHECK(failed.error().code == otter::command::Error_code::handler_failed);

  otter::command::Command mute = make_cmd("mute"); // no handler
  const otter::command::CommandId mute_id = must_register(reg, mute);
  const auto none = reg.execute(mute_id);
  REQUIRE_FALSE(none);
  CHECK(none.error().code == otter::command::Error_code::no_handler);
}

TEST_CASE("M-x listing sorts by name and honors visibility") {
  otter::command::CommandRegistry reg;
  otter::command::Command hidden = make_cmd("aaa");
  hidden.visible_in_mx = false;
  REQUIRE(reg.register_command(hidden));
  REQUIRE(reg.register_command(make_cmd("ccc")));
  REQUIRE(reg.register_command(make_cmd("bbb")));

  const auto list = reg.list_for_mx();
  REQUIRE(list.size() == 2);
  CHECK(list[0]->name == "bbb");
  CHECK(list[1]->name == "ccc");
}

TEST_CASE("search is a case-insensitive substring over name and description") {
  otter::command::CommandRegistry reg;
  otter::command::Command save = make_cmd("save_file");
  save.description = "Write the buffer to disk";
  REQUIRE(reg.register_command(save));
  REQUIRE(reg.register_command(make_cmd("quit")));

  REQUIRE(reg.search("SAVE").size() == 1);
  CHECK(reg.search("save")[0]->name == "save_file");
  CHECK(reg.search("disk").size() == 1); // description hit
  CHECK(reg.search("zzz").empty());
  CHECK(reg.search("").size() == 2); // empty query = everything
}

TEST_CASE("description_of is empty for unknown ids") {
  otter::command::CommandRegistry reg;
  otter::command::Command cmd = make_cmd("x");
  cmd.description = "the one";
  const otter::command::CommandId id = must_register(reg, cmd);
  CHECK(reg.description_of(id) == "the one");
  CHECK(reg.description_of(9999).empty());
}

TEST_CASE("registered pointers stay stable across rehashes") {
  otter::command::CommandRegistry reg;
  otter::command::Command *first = nullptr;
  for (int i = 0; i < 200; ++i)
    REQUIRE(reg.register_command(make_cmd("cmd" + std::to_string(i))));
  first = reg.find_by_name("cmd0");
  REQUIRE(first != nullptr);
  REQUIRE(reg.register_command(make_cmd("zzz"))); // one more rehash
  CHECK(reg.find_by_name("cmd0") == first);       // same Command object
}

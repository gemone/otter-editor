// Per-module log levels: rules match the compiler-injected tag
// (namespace::Class::method); the longest matching prefix wins.
// Cases share the process, so every one restores the global config first.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "env_helper.h"
#include "log/log.h"

#include <source_location>

using otter::log::Level;

namespace otter::log_test {

inline bool on(Level level) {
  return log::enabled(level, std::source_location::current());
}

namespace detail {

inline bool on(Level level) {
  return log::enabled(level, std::source_location::current());
}

} // namespace detail
} // namespace otter::log_test

namespace otter::log_other {

inline bool on(Level level) {
  return log::enabled(level, std::source_location::current());
}

} // namespace otter::log_other

namespace otter::log_testing {

inline bool on(Level level) {
  return log::enabled(level, std::source_location::current());
}

} // namespace otter::log_testing

namespace {

struct Restore {
  Restore() { reset(); }
  ~Restore() { reset(); }
  Restore(const Restore &) = delete;
  Restore &operator=(const Restore &) = delete;

private:
  static void reset() {
    otter::test::unset_env_var("OTTER_LOG_LEVEL");
    otter::test::unset_env_var("OTTER_LOG_LEVELS");
    // reload_env() with both variables unset restores the root default and
    // clears every rule, so nothing else is needed here.
    otter::log::reload_env();
  }
};

} // namespace

TEST_CASE("root level filters calls") {
  Restore restore;
  otter::log::set_level(otter::log::Level::warning);
  CHECK_FALSE(otter::log_test::on(Level::debug));
  CHECK_FALSE(otter::log_test::on(Level::info));
  CHECK(otter::log_test::on(Level::warning));
  CHECK(otter::log_test::on(Level::error));
}

TEST_CASE("a prefix rule enables one module") {
  Restore restore;
  otter::log::set_level(otter::log::Level::warning);
  otter::log::set_level("otter::log_test", otter::log::Level::debug);
  CHECK(otter::log_test::on(Level::debug));
  CHECK_FALSE(otter::log_other::on(Level::debug));
}

TEST_CASE("the longest matching prefix wins") {
  Restore restore;
  otter::log::set_level(otter::log::Level::warning);
  otter::log::set_level("otter::log_test", otter::log::Level::debug);
  otter::log::set_level("otter::log_test::detail", otter::log::Level::error);
  CHECK(otter::log_test::on(Level::debug));
  CHECK_FALSE(otter::log_test::detail::on(Level::debug));
  CHECK(otter::log_test::detail::on(Level::error));
}

TEST_CASE("prefixes match whole namespace components") {
  Restore restore;
  otter::log::set_level(otter::log::Level::warning);
  otter::log::set_level("otter::log_test", otter::log::Level::debug);
  CHECK_FALSE(otter::log_testing::on(Level::debug));
}

TEST_CASE("setting the same prefix replaces its level") {
  Restore restore;
  otter::log::set_level(otter::log::Level::warning);
  otter::log::set_level("otter::log_test", otter::log::Level::debug);
  CHECK(otter::log_test::on(Level::debug));
  otter::log::set_level("otter::log_test", otter::log::Level::error);
  CHECK_FALSE(otter::log_test::on(Level::debug));
}

TEST_CASE("clear_levels restores the root level") {
  Restore restore;
  otter::log::set_level(otter::log::Level::warning);
  otter::log::set_level("otter::log_test", otter::log::Level::debug);
  CHECK(otter::log_test::on(Level::debug));
  otter::log::clear_levels();
  CHECK_FALSE(otter::log_test::on(Level::debug));
}

TEST_CASE("environment variables configure root and modules on reload") {
  Restore restore;
  otter::test::set_env_var("OTTER_LOG_LEVEL", "error");
  otter::test::set_env_var("OTTER_LOG_LEVELS",
                           "otter::log_test=debug, otter::log_other=error");
  otter::log::reload_env();
  CHECK(otter::log_test::on(Level::debug));
  CHECK_FALSE(otter::log_test::on(Level::trace)); // the rule level is debug
  CHECK_FALSE(otter::log_other::on(Level::debug));
}

TEST_CASE("invalid and padded environment entries are handled") {
  Restore restore;
  otter::test::set_env_var("OTTER_LOG_LEVEL", "warning");
  otter::test::set_env_var(
      "OTTER_LOG_LEVELS",
      "  otter::log_test = debug , broken-entry, =info, otter::log_other=nope");
  otter::log::reload_env();
  CHECK(otter::log_test::on(Level::debug));
  CHECK_FALSE(otter::log_other::on(Level::debug));
  CHECK(
      otter::log_test::on(Level::info)); // the module rule (debug) covers info
}

TEST_CASE("reload_env replaces runtime overrides") {
  Restore restore;
  otter::log::set_level(otter::log::Level::warning);
  otter::log::set_level("otter::log_test", otter::log::Level::debug);
  CHECK(otter::log_test::on(Level::debug));
  otter::test::set_env_var("OTTER_LOG_LEVEL", "error");
  otter::test::unset_env_var("OTTER_LOG_LEVELS");
  otter::log::reload_env();
  CHECK_FALSE(otter::log_test::on(Level::debug));
}

TEST_CASE("runtime set_level still applies after a reload") {
  Restore restore;
  otter::test::set_env_var("OTTER_LOG_LEVEL", "error");
  otter::test::unset_env_var("OTTER_LOG_LEVELS");
  otter::log::reload_env();
  CHECK_FALSE(otter::log_test::on(Level::debug));
  otter::log::set_level("otter::log_test", otter::log::Level::debug);
  CHECK(otter::log_test::on(Level::debug));
}

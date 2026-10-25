#pragma once

// Minimal test harness: no external dependencies. Tests register themselves
// with TEST() and run via test::run_all() from main(). CHECK/CHECK_THROW
// record failures and continue; the process exits non-zero on any failure.

#include <functional>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

namespace test {

inline std::vector<std::pair<std::string, std::function<void()>>> &registry() {
  static std::vector<std::pair<std::string, std::function<void()>>> r;
  return r;
}

inline int &failures() {
  static int f = 0;
  return f;
}

struct Register {
  Register(std::string name, std::function<void()> fn) {
    registry().emplace_back(std::move(name), std::move(fn));
  }
};

inline int run_all() {
  for (auto &[name, fn] : registry()) {
    int before = failures();
    try {
      fn();
    } catch (const std::exception &e) {
      std::cout << "[FAIL] " << name << " (exception: " << e.what() << ")\n";
      ++failures();
      continue;
    }
    if (failures() == before)
      std::cout << "[ OK ] " << name << "\n";
  }
  std::cout << (failures() ? "FAILED" : "PASSED") << ": " << failures()
            << " failure(s)\n";
  return failures() ? 1 : 0;
}

} // namespace test

#define TEST(name)                                                             \
  static void test_##name();                                                   \
  static ::test::Register reg_##name(#name, test_##name);                      \
  static void test_##name()

#define CHECK(cond)                                                            \
  do {                                                                         \
    if (!(cond)) {                                                             \
      ++::test::failures();                                                    \
      std::cout << "  CHECK failed: " #cond " (" << __FILE__ << ":"            \
                << __LINE__ << ")\n";                                          \
    }                                                                          \
  } while (0)

#define CHECK_THROW(expr, ex)                                                  \
  do {                                                                         \
    bool threw = false;                                                        \
    try {                                                                      \
      (void)(expr);                                                            \
    } catch (const ex &) {                                                     \
      threw = true;                                                            \
    }                                                                          \
    if (!threw) {                                                              \
      ++::test::failures();                                                    \
      std::cout << "  CHECK_THROW failed: " #expr " (" #ex ") at line "        \
                << __LINE__ << "\n";                                           \
    }                                                                          \
  } while (0)

// Shared error-policy helpers for the hand-written otter.* binders.
//
// Every binder funnels its "bad input / unexpected exception / non-string
// argument" cases through these helpers so the Lua value contract cannot
// drift as new binders are added: expected misuse returns false / "" / an
// empty table and logs one warning, and no std::exception crosses into the
// VM. Kept out of api_bindings.h so the many headers that include it for
// record_api_entry do not also pull in sol2.

#pragma once

#include "log/log.h"

#include <sol/sol.hpp>

#include <exception>
#include <optional>
#include <string>
#include <string_view>

namespace otter::script {

// Stateless handle; the Logger derives its prefix from the call site, so one
// instance serves every binder.
inline const otter::log::Logger log_ = {};

// One warning, then false: expected misuse must stay a value on the Lua
// boundary (a typo in init.lua must not raise a script error).
inline bool warn_false(std::string_view where, std::string_view message) {
  log_.warning("{}: {}", where, message);
  return false;
}

// Any unexpected std::exception (sol internals, a container allocation, a
// filesystem conversion) becomes the documented value contract instead of
// crossing into the Lua VM.
template <class T, class F>
T guarded(std::string_view where, T fallback, F &&fn) {
  try {
    return fn();
  } catch (const std::exception &e) {
    log_.warning("{}: {}", where, e.what());
    return fallback;
  }
}

// sol2 converts a `const std::string&` parameter BEFORE the lambda body runs,
// so a non-string argument would raise a sol::error despite the value
// contract. Every string argument arrives as sol::object and is validated
// here (one warning, then the caller returns its fallback).
inline std::optional<std::string> read_string(std::string_view where,
                                              sol::object value) {
  if (value.get_type() != sol::type::string) {
    log_.warning("{}: argument must be a string", where);
    return std::nullopt;
  }
  return value.as<std::string>();
}

} // namespace otter::script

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
#include "script/permission_denied.h"

#include <sol/sol.hpp>

#include <exception>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace otter::app {
class App;
}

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
// crossing into the Lua VM. Permission_denied is the one exception: it is
// the phase-20 structured refusal and must reach the caller (sol turns it
// into a script error), not collapse into false/"".
template <class T, class F>
T guarded(std::string_view where, T fallback, F &&fn) {
  try {
    return fn();
  } catch (const Permission_denied &) {
    throw;
  } catch (const std::exception &e) {
    log_.warning("{}: {}", where, e.what());
    return fallback;
  }
}

// The mutating-call preamble (null App warns + false, otherwise run under
// guarded) in one helper: eleven three-line preambles in tab_bindings.cpp
// were byte-identical. Getters keep the silent `guarded` — their
// no-session fallback is a value, not a misuse.
template <class T, class F>
T session_guarded(std::string_view where, const app::App *app, T fallback,
                  F &&fn) {
  if (app == nullptr)
    return warn_false(where, "no editor session");
  return guarded(where, std::move(fallback), std::forward<F>(fn));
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

// Lua strings are UTF-8. path(std::string) would use the ANSI code page on
// Windows (and path.string() has the reverse problem), so every hop between
// a Lua string and a filesystem::path goes through u8string. Lived as
// verbatim clones in workspace_bindings.cpp and tab_bindings.cpp.
inline std::optional<std::filesystem::path>
path_from_utf8(std::string_view text) {
  try {
    const auto *bytes = reinterpret_cast<const char8_t *>(text.data());
    return std::filesystem::path(std::u8string(bytes, bytes + text.size()));
  } catch (const std::exception &) {
    return std::nullopt;
  }
}

inline std::optional<std::string>
path_to_utf8(const std::filesystem::path &path) {
  try {
    const std::u8string text = path.u8string();
    return std::string(reinterpret_cast<const char *>(text.data()),
                       text.size());
  } catch (const std::exception &) {
    return std::nullopt;
  }
}

// One path argument resolved: "" and non-strings are misuse (one warning),
// a relative path joins the file-tree root — the base a script's file
// references should be independent of — and the result is lexically_normal.
// `from_cwd` is the two set_root entry points' exception: they REPORT a
// path in the process's own coordinates. The App parameter is a template
// only so this header can keep its forward-declared App (the one
// app->file_tree() touch instantiates in the binders' translation units,
// where App is complete).
template <class AppPtr>
std::optional<std::filesystem::path>
resolve_path(AppPtr &&app, std::string_view where, sol::object value,
             bool from_cwd = false) {
  if (app == nullptr)
    return (log_.warning("{}: no editor session", where), std::nullopt);
  const auto text = read_string(where, value);
  if (!text)
    return std::nullopt;
  if (text->empty()) {
    log_.warning("{}: path must not be empty", where);
    return std::nullopt;
  }
  auto path = path_from_utf8(*text);
  if (!path) {
    log_.warning("{}: path is not representable", where);
    return std::nullopt;
  }
  if (path->is_relative()) {
    std::filesystem::path base;
    if (from_cwd) {
      std::error_code ec;
      base = std::filesystem::current_path(ec);
      if (ec) {
        log_.warning("{}: cannot resolve a relative path", where);
        return std::nullopt;
      }
    } else {
      base = app->file_tree().root();
      if (base.empty()) {
        log_.warning("{}: no file tree root", where);
        return std::nullopt;
      }
    }
    *path = base / *path;
  }
  return path->lexically_normal();
}

} // namespace otter::script

// The one log sink: every module reports through a Logger instead of writing
// to stderr itself. Level filtering is opt-in via OTTER_LOG_LEVEL
// (trace/debug/info/warning/error/none); the default shows everything.
//
// Class identity and code location are injected by the compiler:
// std::source_location::function_name()/file_name()/line() at the call site.
// log.cpp only formats and writes; this header depends on the standard
// library alone. The prefix shape lives in config.h (compile-time).

#pragma once

#include <format>
#include <source_location>
#include <string_view>
#include <utility>

namespace otter::log {

enum class Level { trace = 0, debug, info, warning, error, none };

// Root level from OTTER_LOG_LEVEL; per-module overrides from
// OTTER_LOG_LEVELS ("otter::lsp=debug,otter::lsp::LspClient=trace,...") or
// set_level(prefix, ...). The prefix matches the compiler-injected
// namespace::Class::method tag; the longest matching prefix wins.
[[nodiscard]] bool enabled(Level level, std::source_location loc);
void set_level(Level level);
void set_level(std::string_view prefix, Level level);
void clear_levels();
// Re-read OTTER_LOG_LEVEL and OTTER_LOG_LEVELS at run time. The environment
// becomes the source of truth: previous set_level(prefix, ...) overrides are
// replaced.
void reload_env();

// Captures the call-site location during the implicit conversion. A parameter
// pack cannot be followed by a defaulted parameter, so the location rides on
// this wrapper for formatting calls.
struct Text {
  std::string_view text;
  std::source_location loc;
  Text(const char *text,
       std::source_location loc = std::source_location::current())
      : text(text), loc(loc) {}
  Text(std::string_view text,
       std::source_location loc = std::source_location::current())
      : text(text), loc(loc) {}
};

// Result of the level check. Carries the compiler-injected tag so the prefix
// builder does not parse function_name() a second time.
struct Checked {
  bool enabled = false;
  std::string_view tag;
};

[[nodiscard]] Checked check(Level level, std::source_location loc);
[[nodiscard]] bool enabled(Level level, std::source_location loc);

// Writes one line. The caller must have checked `check()` first.
void write(Level level, std::source_location loc, std::string_view tag,
           std::string_view text);

// Stateless handle; each class that logs owns one. The class shown in the
// prefix comes from the call site, not from the handle.
class Logger {
public:
  void trace(std::string_view text,
             std::source_location loc = std::source_location::current()) const {
    emit(Level::trace, loc, text);
  }
  void debug(std::string_view text,
             std::source_location loc = std::source_location::current()) const {
    emit(Level::debug, loc, text);
  }
  void info(std::string_view text,
            std::source_location loc = std::source_location::current()) const {
    emit(Level::info, loc, text);
  }
  void
  warning(std::string_view text,
          std::source_location loc = std::source_location::current()) const {
    emit(Level::warning, loc, text);
  }
  void error(std::string_view text,
             std::source_location loc = std::source_location::current()) const {
    emit(Level::error, loc, text);
  }

  template <class... Args>
    requires(sizeof...(Args) > 0)
  void trace(Text text, Args &&...args) const {
    format(Level::trace, text, std::forward<Args>(args)...);
  }
  template <class... Args>
    requires(sizeof...(Args) > 0)
  void debug(Text text, Args &&...args) const {
    format(Level::debug, text, std::forward<Args>(args)...);
  }
  template <class... Args>
    requires(sizeof...(Args) > 0)
  void info(Text text, Args &&...args) const {
    format(Level::info, text, std::forward<Args>(args)...);
  }
  template <class... Args>
    requires(sizeof...(Args) > 0)
  void warning(Text text, Args &&...args) const {
    format(Level::warning, text, std::forward<Args>(args)...);
  }
  template <class... Args>
    requires(sizeof...(Args) > 0)
  void error(Text text, Args &&...args) const {
    format(Level::error, text, std::forward<Args>(args)...);
  }

private:
  static void emit(Level level, std::source_location loc,
                   std::string_view text) {
    const Checked resolved = check(level, loc);
    if (resolved.enabled)
      write(level, loc, resolved.tag, text);
  }

  template <class... Args>
  static void format(Level level, Text text, Args &&...args) {
    const Checked resolved = check(level, text.loc);
    if (!resolved.enabled)
      return;
    try {
      write(level, text.loc, resolved.tag,
            std::vformat(text.text, std::make_format_args(args...)));
    } catch (const std::format_error &) {
      write(level, text.loc, resolved.tag, text.text);
    }
  }
};

} // namespace otter::log

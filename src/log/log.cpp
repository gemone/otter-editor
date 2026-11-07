#include "log/log.h"

#include "log/config.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace otter::log {

namespace {

std::optional<Level> parse_level_strict(std::string_view raw) {
  if (raw == "trace")
    return Level::trace;
  if (raw == "debug")
    return Level::debug;
  if (raw == "info")
    return Level::info;
  if (raw == "warning" || raw == "warn")
    return Level::warning;
  if (raw == "error")
    return Level::error;
  if (raw == "none" || raw == "off")
    return Level::none;
  return std::nullopt;
}

Level parse_root_level(const char *raw) {
  if (raw == nullptr)
    return Level::debug; // no filter: keep the historical output
  return parse_level_strict(raw).value_or(Level::debug);
}

std::atomic<Level> &level_state() {
  static std::atomic<Level> value{
      parse_root_level(std::getenv("OTTER_LOG_LEVEL"))};
  return value;
}

std::mutex &sink_mutex() {
  static std::mutex mutex;
  return mutex;
}

std::string_view basename(std::string_view file) {
  const std::size_t slash = file.find_last_of("/\\");
  return slash == std::string_view::npos ? file : file.substr(slash + 1);
}

// "void otter::lsp::LspClient::on_frame(const json&)" -> the full signature;
// config.h decides how much of it to print. This is the compiler-injected
// class identity for the call site.
std::string_view function_tag(std::string_view signature) {
  const std::size_t paren = signature.find('(');
  if (paren != std::string_view::npos)
    signature = signature.substr(0, paren);
  while (!signature.empty() && signature.back() == ' ')
    signature.remove_suffix(1);
  const std::size_t space = signature.find_last_of(' ');
  return space == std::string_view::npos ? signature
                                         : signature.substr(space + 1);
}

const char *level_name(Level level) {
  switch (level) {
  case Level::trace:
    return "TRACE";
  case Level::debug:
    return "DEBUG";
  case Level::info:
    return "INFO";
  case Level::warning:
    return "WARNING";
  case Level::error:
    return "ERROR";
  case Level::none:
    return "NONE";
  }
  return "NONE";
}

// Per-module overrides, matched against the compiler-injected tag. The
// published table is sorted by prefix length, longest first.
struct Rule {
  std::string prefix;
  Level level;
};

std::mutex &rules_mutex() {
  static std::mutex mutex;
  return mutex;
}

// Guarded by rules_mutex; readers copy the shared_ptr under the same lock.
std::shared_ptr<const std::vector<Rule>> &rules_ptr() {
  static std::shared_ptr<const std::vector<Rule>> value;
  return value;
}

std::atomic<bool> &rules_present() {
  static std::atomic<bool> value{false};
  return value;
}

void publish_locked(std::vector<Rule> rules) {
  std::sort(rules.begin(), rules.end(),
            [](const Rule &left, const Rule &right) {
              return left.prefix.size() > right.prefix.size();
            });
  if (rules.empty()) {
    rules_ptr().reset();
    rules_present().store(false, std::memory_order_relaxed);
    return;
  }
  rules_ptr() = std::make_shared<const std::vector<Rule>>(std::move(rules));
  rules_present().store(true, std::memory_order_relaxed);
}

std::string_view trim(std::string_view text) {
  while (!text.empty() && (text.front() == ' ' || text.front() == '\t'))
    text.remove_prefix(1);
  while (!text.empty() && (text.back() == ' ' || text.back() == '\t'))
    text.remove_suffix(1);
  return text;
}

// OTTER_LOG_LEVELS="otter::lsp=debug,otter::lsp::LspClient=trace"
std::vector<Rule> parse_env_rules() {
  std::vector<Rule> rules;
  const char *raw = std::getenv("OTTER_LOG_LEVELS");
  if (raw == nullptr || *raw == '\0')
    return rules;
  std::string_view text{raw};
  while (!text.empty()) {
    const std::size_t comma = text.find(',');
    const std::string_view entry = text.substr(0, comma);
    text = comma == std::string_view::npos ? std::string_view{}
                                           : text.substr(comma + 1);
    const std::size_t eq = entry.find('=');
    if (eq == std::string_view::npos)
      continue;
    const std::string_view prefix = trim(entry.substr(0, eq));
    const std::string_view value = trim(entry.substr(eq + 1));
    if (prefix.empty())
      continue;
    if (const auto level = parse_level_strict(value))
      rules.push_back({std::string(prefix), *level});
  }
  return rules;
}

std::atomic<bool> &env_loaded() {
  static std::atomic<bool> value{false};
  return value;
}

// Parse the environment once, before the first rule lookup. The atomic fast
// path keeps later calls to a single acquire load.
void ensure_env_rules() {
  if (env_loaded().load(std::memory_order_acquire))
    return;
  std::lock_guard lock(rules_mutex());
  if (env_loaded().load(std::memory_order_relaxed))
    return;
  publish_locked(parse_env_rules());
  env_loaded().store(true, std::memory_order_release);
}

bool matches(std::string_view tag, std::string_view prefix) {
  if (prefix.size() > tag.size() || tag.substr(0, prefix.size()) != prefix)
    return false;
  return tag.size() == prefix.size() || tag[prefix.size()] == ':';
}

struct Part {
  enum class Kind { literal, level, klass, file, line };
  Kind kind = Kind::literal;
  std::string_view literal;
};

std::vector<Part> parse_format(std::string_view format) {
  std::vector<Part> parts;
  std::size_t pos = 0;
  while (pos < format.size()) {
    const std::size_t open = format.find('{', pos);
    if (open == std::string_view::npos) {
      parts.push_back({Part::Kind::literal, format.substr(pos)});
      break;
    }
    if (open > pos)
      parts.push_back({Part::Kind::literal, format.substr(pos, open - pos)});
    const std::size_t close = format.find('}', open + 1);
    if (close == std::string_view::npos) {
      parts.push_back({Part::Kind::literal, format.substr(open)});
      break;
    }
    const std::string_view name = format.substr(open + 1, close - open - 1);
    if (name == "level")
      parts.push_back({Part::Kind::level, {}});
    else if (name == "class")
      parts.push_back({Part::Kind::klass, {}});
    else if (name == "file")
      parts.push_back({Part::Kind::file, {}});
    else if (name == "line")
      parts.push_back({Part::Kind::line, {}});
    else // unknown field: keep the braces literally
      parts.push_back(
          {Part::Kind::literal, format.substr(open, close - open + 1)});
    pos = close + 1;
  }
  return parts;
}

const std::vector<Part> &parts() {
  static const std::vector<Part> value = parse_format(prefix_format);
  return value;
}

void append(char *buffer, std::size_t capacity, std::size_t &length,
            std::string_view text) {
  const std::size_t room = capacity > length ? capacity - length : 0;
  const std::size_t count = text.size() < room ? text.size() : room;
  std::memcpy(buffer + length, text.data(), count);
  length += count;
}

} // namespace

Checked check(Level level, std::source_location loc) {
  ensure_env_rules();
  const Level root = level_state().load(std::memory_order_relaxed);
  if (!rules_present().load(std::memory_order_relaxed)) {
    const bool on = level >= root;
    return {on, on ? function_tag(loc.function_name()) : std::string_view{}};
  }

  std::shared_ptr<const std::vector<Rule>> snapshot;
  {
    std::lock_guard lock(rules_mutex());
    snapshot = rules_ptr();
  }
  if (!snapshot || snapshot->empty()) {
    const bool on = level >= root;
    return {on, on ? function_tag(loc.function_name()) : std::string_view{}};
  }

  const std::string_view tag = function_tag(loc.function_name());
  for (const Rule &rule : *snapshot) {
    if (matches(tag, rule.prefix))
      return {level >= rule.level, tag};
  }
  return {level >= root, tag};
}

bool enabled(Level level, std::source_location loc) {
  return check(level, loc).enabled;
}

void set_level(Level level) {
  level_state().store(level, std::memory_order_relaxed);
}

void set_level(std::string_view prefix, Level level) {
  ensure_env_rules();
  if (prefix.empty()) {
    set_level(level);
    return;
  }
  std::lock_guard lock(rules_mutex());
  std::vector<Rule> rules;
  if (rules_ptr())
    rules = *rules_ptr();
  bool replaced = false;
  for (Rule &rule : rules) {
    if (rule.prefix == prefix) {
      rule.level = level;
      replaced = true;
      break;
    }
  }
  if (!replaced)
    rules.push_back({std::string(prefix), level});
  publish_locked(std::move(rules));
}

void clear_levels() {
  ensure_env_rules();
  std::lock_guard lock(rules_mutex());
  publish_locked({});
}

void reload_env() {
  level_state().store(parse_root_level(std::getenv("OTTER_LOG_LEVEL")),
                      std::memory_order_relaxed);
  std::vector<Rule> rules = parse_env_rules();
  std::lock_guard lock(rules_mutex());
  publish_locked(std::move(rules));
  env_loaded().store(true, std::memory_order_release);
}

void write(Level level, std::source_location loc, std::string_view tag,
           std::string_view text) {
  // The caller already ran check(); this only formats and writes.
  if (!text.empty() && text.back() == '\n')
    text.remove_suffix(1);
  if (!text.empty() && text.back() == '\r')
    text.remove_suffix(1);

  const std::string_view file = basename(loc.file_name());

  char prefix[1024];
  std::size_t length = 0;
  for (const Part &part : parts()) {
    if (part.kind == Part::Kind::literal) {
      append(prefix, sizeof prefix, length, part.literal);
      continue;
    }
    switch (part.kind) {
    case Part::Kind::level:
      append(prefix, sizeof prefix, length, level_name(level));
      break;
    case Part::Kind::klass:
      append(prefix, sizeof prefix, length, tag);
      break;
    case Part::Kind::file:
      append(prefix, sizeof prefix, length, file);
      break;
    case Part::Kind::line: {
      char number[16];
      const auto result =
          std::to_chars(number, number + sizeof number, loc.line());
      append(prefix, sizeof prefix, length,
             std::string_view(number,
                              static_cast<std::size_t>(result.ptr - number)));
      break;
    }
    case Part::Kind::literal:
      break;
    }
  }

  // One write per line keeps the syscall count low; longer lines (rare) fall
  // back to separate writes.
  char line[4096];
  std::lock_guard lock(sink_mutex());
  if (length + text.size() + 1 <= sizeof line) {
    std::memcpy(line, prefix, length);
    std::memcpy(line + length, text.data(), text.size());
    line[length + text.size()] = '\n';
    std::fwrite(line, 1, length + text.size() + 1, stderr);
  } else {
    std::fwrite(prefix, 1, length, stderr);
    std::fwrite(text.data(), 1, text.size(), stderr);
    std::fputc('\n', stderr);
  }
  std::fflush(stderr);
}

} // namespace otter::log

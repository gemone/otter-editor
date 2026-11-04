// The Lua configuration bridge: exposes otter.key / otter.keymap /
// otter.state / otter.command / otter.mx to init.lua. sol2 types never
// leave this directory (pimpl), so nothing else in the tree sees Lua.
//
// Script failures are values: load() returns Result<void>. The detail
// carries the script error; rollback carries a failure from restoring
// the pre-script keymaps, if any. No exception crosses this boundary.

#pragma once

#include <expected>
#include <memory>
#include <string>

namespace otter::app {
class App;
}

namespace otter::lua {

struct Error {
  std::string detail;   // script / Lua error text
  std::string rollback; // non-empty when the rollback itself failed
};

template <class T> using Result = std::expected<T, Error>;

std::string message(const Error &error);

class Config {
public:
  explicit Config(app::App &app);
  ~Config();

  Config(const Config &) = delete;
  Config &operator=(const Config &) = delete;

  // Run an init.lua. A missing file is a quiet success; a broken one is
  // an error AFTER the keymaps/commands/aliases rolled back to their
  // pre-script state (the editor stays on working defaults).
  [[nodiscard]] Result<void> load(const std::string &path);

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace otter::lua

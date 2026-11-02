// The Lua configuration bridge: exposes otter.key / otter.keymap /
// otter.state / otter.command / otter.mx to init.lua. sol2 types never
// leave this directory (pimpl), so nothing else in the tree sees Lua.

#pragma once

#include <memory>
#include <string>

namespace otter::app {
class App;
}

namespace otter::lua {

class Config {
public:
  explicit Config(app::App &app);
  ~Config();

  Config(const Config &) = delete;
  Config &operator=(const Config &) = delete;

  // Run an init.lua. A missing file is a quiet success; a broken one is
  // a failure AFTER the keymaps/commands/aliases rolled back to their
  // pre-script state (the editor stays on working defaults).
  bool load(const std::string &path);
  const std::string &last_error() const { return last_error_; }

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
  std::string last_error_;
};

} // namespace otter::lua

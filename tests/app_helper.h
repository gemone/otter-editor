// Shared test helper for the app-level suites (app_test, tabs_test,
// config_test): the full-width editor setup, small fixture files and the
// event/command seams. Kept in one header so the suites cannot drift.

#pragma once

#include <doctest/doctest.h>

#include <fstream>
#include <iterator>
#include <string>

#include "app/app.h"
#include "command/command.h"
#include "document/document.h"
#include "document_helpers.h"
#include "env_helper.h"
#include "sdl/sdl.h"

namespace otter::test {

// Hide the file sidebar through the public C++ API. Production no longer
// reads an env escape, so a test that assumes a full-width editor calls
// this right after constructing the App.
inline void hide_files_panel(otter::app::App &app) {
  // set_panel_visible is idempotent (true when the panel is already hidden).
  REQUIRE(app.set_panel_visible("files", false));
}

// A fixture file with `text` under the temp directory; returns its
// canonical path.
inline std::string write_file(const char *name, const char *text) {
  const std::string path = temp_path(name);
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out << text;
  return path;
}

inline std::string read_file(const std::string &path) {
  std::ifstream in(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in),
                     std::istreambuf_iterator<char>());
}

// The quit chord (C-x C-c), as a user would type it.
inline void push_quit_cmd() {
  sdl::push_ctrl_key('x');
  sdl::push_ctrl_key('c');
}

// Run a registered command through the registry (what a key or M-x does,
// minus the dispatch chain's busy gates).
inline void run_command(otter::app::App &app, const char *name) {
  auto *cmd = app.commands().find_by_name(name);
  REQUIRE(cmd != nullptr);
  REQUIRE(app.commands().execute(cmd->id).has_value());
}

} // namespace otter::test

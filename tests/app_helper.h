// Shared test helper for the app-level suites (app_test, tabs_test,
// config_test): the full-width editor setup, small fixture files and the
// event/command seams. Kept in one header so the suites cannot drift.

#pragma once

#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "app/app.h"
#include "command/command.h"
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

// Emacs-chord seams: each helper pushes the events of one binding. macOS
// composes Option chords into text (Option+x emits "≈"): the app swallows
// that text at the chord, so tests must mirror the platform or the swallow
// flag eats the next pushed text instead.
inline void push_alt(char c, const char *composed) {
  sdl::push_raw_key(c, false, false, /*alt=*/true);
  if (sdl::composes_alt())
    sdl::push_text_input(composed);
}
// M-x (alt-x), the one chord every suite spells the same way.
inline void push_alt_x() { push_alt('x', "≈"); }
inline void push_forget() {
  push_alt_x();
  sdl::push_text_input("quit_forget");
  sdl::push_key(sdl::Key::enter);
}

// Keeps offering M-x quit_forget from a helper thread while `done` is
// false: after a failed save the guard re-asks instead of quitting (the
// failure's retry card presses itself away on the way), so one round must
// land in a no-save, no-card window. The caller sets `done` and joins
// after run() returns.
inline std::thread keep_offering_forget(std::atomic<bool> &done) {
  return std::thread([&done] {
    while (!done.load(std::memory_order_relaxed)) {
      std::this_thread::sleep_for(std::chrono::milliseconds(25));
      if (!done.load(std::memory_order_relaxed))
        push_forget();
    }
  });
}

#ifndef _WIN32
// The failed-write scaffolding both app-level suites share: a temp
// directory whose mode blocks the save's tmp file, restored to 0700 and
// removed on scope exit. Root ignores the directory mode (the write cannot
// be made to fail), so each failing-save case skips itself under
// ::geteuid() == 0 before constructing this.
class Scoped_unwritable_dir {
public:
  explicit Scoped_unwritable_dir(const char *name)
      : dir_(temp_path(name)), file_(dir_ + "/file.txt") {
    std::filesystem::create_directories(dir_);
    ::chmod(dir_.c_str(), 0700); // reset a mode a previous run may have left
    {
      std::ofstream out(file_, std::ios::binary | std::ios::trunc);
      out << "original\n";
    }
  }
  // chmod BEFORE remove_all: the 0500 mode that blocks writes would also
  // block deleting the directory's entries. Errors are ignored — a leftover
  // temp dir must not fail the case that already passed.
  ~Scoped_unwritable_dir() {
    ::chmod(dir_.c_str(), 0700);
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
  }
  Scoped_unwritable_dir(const Scoped_unwritable_dir &) = delete;
  Scoped_unwritable_dir &operator=(const Scoped_unwritable_dir &) = delete;
  // Writes fail from here on: the save's tmp file cannot be created.
  void block_writes() { REQUIRE(::chmod(dir_.c_str(), 0500) == 0); }
  // Open the write path again (the retry-save case's mid-test unlock).
  void make_writable() { ::chmod(dir_.c_str(), 0700); }
  const std::string &dir() const { return dir_; }
  const std::string &file() const { return file_; }

private:
  std::string dir_;
  std::string file_;
};
#endif

// Run a registered command through the registry (what a key or M-x does,
// minus the dispatch chain's busy gates).
inline void run_command(otter::app::App &app, const char *name) {
  auto *cmd = app.commands().find_by_name(name);
  REQUIRE(cmd != nullptr);
  REQUIRE(app.commands().execute(cmd->id).has_value());
}

} // namespace otter::test

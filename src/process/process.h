// Process primitives: spawn a child with piped stdin/stdout/stderr and
// observe it without blocking the caller. One implementation per platform
// (posix/ and win32/), chosen at build time; business code sees only this
// header. The LSP stdio transport and the compiler invocation share it.

#pragma once

#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace otter::process {

struct Spawn_options {
  std::string command;
  std::vector<std::string> args;
  std::string cwd; // empty = inherit the parent's directory

  // Invoked on the I/O thread while the child runs; the view is valid for
  // the duration of the call only. Both callbacks may be empty. stdout and
  // stderr are delivered by one thread, in arrival order per stream.
  std::function<void(std::string_view)> on_stdout;
  std::function<void(std::string_view)> on_stderr;

  // UTF-8 name/value overrides merged over the inherited environment.
  // Empty keeps today's behaviour (the child inherits verbatim). A pair
  // with an empty value sets the variable to "": callers that need to
  // remove a variable must be explicit elsewhere — requiring an unset is
  // not part of the contract yet.
  //
  // Declared last so the positional aggregate initialisers above keep
  // their meaning.
  std::vector<std::pair<std::string, std::string>> env;
};

class Child {
public:
  virtual ~Child() = default;

  // Writes all bytes (documents can be several MB), in chunks with a
  // per-chunk timeout. False when the child is gone or stops draining its
  // input, so a hung server cannot block the caller forever.
  virtual bool write(std::string_view bytes) = 0;

  // Non-blocking. False once the child has exited; exit_code() then holds
  // the status (-1 when it was killed by a signal).
  virtual bool alive() = 0;
  virtual int exit_code() const = 0;

  // Closes stdin, asks the child to exit, terminates it (and, on Windows,
  // the whole job tree) after a grace period, and joins the I/O thread.
  virtual void stop() = 0;
};

// Starts the child. On Windows the command may be an .exe, a .cmd/.bat
// shim (wrapped through cmd.exe), or a bare name resolved on PATH with the
// PATHEXT order. nullptr when it cannot be spawned (fork/CreateProcess
// failure, or an unreadable working directory).
std::unique_ptr<Child> spawn(Spawn_options options);

} // namespace otter::process

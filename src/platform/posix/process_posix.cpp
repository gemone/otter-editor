// POSIX liveness probe: kill(pid, 0) delivers no signal, it only runs the
// kernel's permission checks. ESRCH ("no such process") is the one answer
// that proves death; EPERM means the process exists but is not ours to
// signal, and any other failure is unknown. Every non-proven-dead answer
// reports alive: the sweep may only leak, never destroy.

#include "platform/process.h"

#include <cerrno>
#include <signal.h>

namespace otter::platform {

bool process_alive(const std::uint64_t pid) {
  // pid_t may be narrower than the parameter; anything beyond the
  // platform's pid range cannot name a real process, but "cannot name"
  // is not proof, so report alive (fail-safe).
  const auto narrow = static_cast<pid_t>(pid);
  if (static_cast<std::uint64_t>(narrow) != pid)
    return true;
  if (::kill(narrow, 0) == 0)
    return true;
  // Only ESRCH proves death; EPERM and anything else is unknown → alive.
  return errno != ESRCH;
}

} // namespace otter::platform

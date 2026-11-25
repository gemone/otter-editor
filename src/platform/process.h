// Process liveness: the payload sweep's only OS dependency. A payload
// temp file carries the pid of the (formerly live) writer; that pid was
// stamped while the writer was alive and its liveness only ever
// decreases, so a dead pid proves its file is an orphan. An "alive"
// answer can always be a pid-reuse misread, which at worst leaves a
// bounded leak — the sweep may only leak, never destroy.
//
// One implementation per platform (posix/ and win32/), chosen at build
// time; business code sees only this header.

#pragma once

#include <cstdint>

namespace otter::platform {

// True if a process with this pid exists NOW. Unknown states (permission
// denied on the POSIX kill-signal probe, non-ERROR_INVALID_PARAMETER
// OpenProcess failure) return true: the sweep may only leak, never destroy.
[[nodiscard]] bool process_alive(std::uint64_t pid);

} // namespace otter::platform

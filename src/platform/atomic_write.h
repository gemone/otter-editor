// Atomic replace at the platform layer: content either fully lands or the
// previous file survives untouched.
//
// atomic_write is the temp + sync + rename sequence. The temp name carries
// the process id so two processes (or two threads) writing the same target
// never share an inode — the document's plain ".tmp" would collide.
//
// atomic_rename retries on Windows, where a handle still held by another
// process makes the rename fail transiently (ERROR_SHARING_VIOLATION /
// LOCK_VIOLATION / ACCESS_DENIED); the backoff is 10/20/40/80/160 ms.
// POSIX rename is atomic in one call and never retries.

#pragma once

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <span>

namespace otter::platform {

bool atomic_rename(const std::filesystem::path &from,
                   const std::filesystem::path &to,
                   std::chrono::milliseconds initial_retry =
                       std::chrono::milliseconds(10),
                   int max_retries = 5);

bool atomic_write(const std::filesystem::path &target,
                  std::span<const std::byte> content);

// The temp name atomic_write uses for `target` on this platform (exposed
// for tests and for callers that sweep leftovers).
std::filesystem::path atomic_temp_path(const std::filesystem::path &target);

} // namespace otter::platform

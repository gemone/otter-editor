// Process-wide allocator housekeeping. Freed pages stay in the allocator's
// arenas by default; trim_heap() hands them back where the platform can
// (glibc's malloc_trim — a no-op elsewhere). allocator_stats() feeds the
// debug memory report; `known == false` where the platform cannot report.

#pragma once

#include <cstdint>

namespace otter::platform {

void trim_heap();

struct Allocator_stats {
  std::uint64_t in_use = 0;  // bytes the program currently holds
  std::uint64_t arena = 0;   // bytes the allocator reserved from the OS
  std::uint64_t mmapped = 0; // of which large mmap'd blocks
  bool known = false;        // false when the platform cannot report
};

Allocator_stats allocator_stats();

} // namespace otter::platform

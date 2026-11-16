#include "platform/heap.h"

#if defined(__GLIBC__)
#include <malloc.h>
#endif

namespace otter::platform {

void trim_heap() {
#if defined(__GLIBC__)
  malloc_trim(0);
#endif
}

Allocator_stats allocator_stats() {
  Allocator_stats out;
#if defined(__GLIBC__)
  const struct mallinfo2 mi = mallinfo2();
  out.in_use = static_cast<std::uint64_t>(mi.uordblks);
  out.arena = static_cast<std::uint64_t>(mi.arena + mi.hblkhd);
  out.mmapped = static_cast<std::uint64_t>(mi.hblkhd);
  out.known = true;
#endif
  return out;
}

} // namespace otter::platform

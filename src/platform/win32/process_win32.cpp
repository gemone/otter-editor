// Windows liveness probe: OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION)
// succeeds for a live pid (and for an exited pid whose handle is still
// held — an "alive" misread is the fail-safe direction). A pid that does
// not exist fails with ERROR_INVALID_PARAMETER; any other failure is
// unknown and reports alive: the sweep may only leak, never destroy.

#include "platform/process.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace otter::platform {

bool process_alive(const std::uint64_t pid) {
  // DWORD is 32-bit: a pid beyond 32 bits cannot name a Windows process,
  // but "cannot name" is not proof of death, so report alive (fail-safe).
  if (pid > 0xFFFFFFFFu)
    return true;
  const HANDLE handle = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                                      static_cast<DWORD>(pid));
  if (handle != nullptr) {
    ::CloseHandle(handle);
    return true;
  }
  // ERROR_INVALID_PARAMETER is what OpenProcess reports for "no such
  // process"; everything else (permissions, sanitizer hooks) is unknown
  // and keeps the file: alive is the fail-safe answer.
  return ::GetLastError() != ERROR_INVALID_PARAMETER;
}

} // namespace otter::platform

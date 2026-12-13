#include "platform/atomic_write.h"

#include "platform/file.h"
#include "platform/path.h"
#include "platform/win32/win32_string.h"

#include <string>
#include <system_error>
#include <thread>

namespace otter::platform {

std::filesystem::path atomic_temp_path(const std::filesystem::path &target) {
  return platform::path_from_utf8(
      platform::path_to_utf8(target) + ".tmp-" +
      std::to_string(::GetCurrentProcessId()));
}

bool atomic_rename(const std::filesystem::path &from,
                   const std::filesystem::path &to,
                   std::chrono::milliseconds initial_retry,
                   int max_retries) {
  const std::wstring wide_from = long_path(from).wstring();
  const std::wstring wide_to = long_path(to).wstring();
  std::chrono::milliseconds delay = initial_retry;
  for (int attempt = 0; attempt <= max_retries; ++attempt) {
    if (::MoveFileExW(wide_from.c_str(), wide_to.c_str(),
                      MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
      return true;
    const DWORD error = ::GetLastError();
    // Only a handle held elsewhere is transient; everything else is final.
    if (error != ERROR_SHARING_VIOLATION && error != ERROR_LOCK_VIOLATION &&
        error != ERROR_ACCESS_DENIED)
      return false;
    if (attempt == max_retries)
      return false;
    std::this_thread::sleep_for(delay);
    delay *= 2;
  }
  return false;
}

bool atomic_write(const std::filesystem::path &target,
                  std::span<const std::byte> content) {
  const std::filesystem::path temp = atomic_temp_path(target);
  auto file = File::open(temp, File::Mode::write, File::Share::read);
  if (!file)
    return false;
  const auto *bytes = reinterpret_cast<const char *>(content.data());
  std::size_t done = 0;
  bool wrote = true;
  while (done < content.size()) {
    const std::size_t put = file->write(bytes + done, content.size() - done);
    if (put == 0) {
      wrote = false;
      break;
    }
    done += put;
  }
  if (wrote)
    file->sync();
  file->close();
  if (!wrote) {
    std::error_code ec;
    std::filesystem::remove(temp, ec);
    return false;
  }
  if (!atomic_rename(temp, target)) {
    std::error_code ec;
    std::filesystem::remove(temp, ec);
    return false;
  }
  return true;
}

} // namespace otter::platform

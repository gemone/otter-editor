#include "platform/atomic_write.h"

#include "platform/file.h"

#include <unistd.h>

#include <cstdio>
#include <string>
#include <system_error>

namespace otter::platform {

std::filesystem::path atomic_temp_path(const std::filesystem::path &target) {
  return std::filesystem::path(target.string() + ".tmp-" +
                               std::to_string(::getpid()));
}

bool atomic_rename(const std::filesystem::path &from,
                   const std::filesystem::path &to,
                   std::chrono::milliseconds initial_retry,
                   int max_retries) {
  (void)initial_retry;
  (void)max_retries; // POSIX rename is atomic; a failure is permanent
  return ::rename(from.c_str(), to.c_str()) == 0;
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

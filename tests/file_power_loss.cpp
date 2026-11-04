// Manual power-loss harness for file::write_atomic. Not part of
// `xmake test`: it needs an external hard reset at the exact moment the
// save completes, which only a VM watcher can do.
//
//   xmake build test_file_power_loss
//   test_file_power_loss <target-file> <marker-file> <new-MiB>
//
// The program writes a small old file, atomically replaces it with a large
// new one, then drops the marker. A host watcher sees the marker and hard
// resets the VM. After reboot the target must be the whole old file or the
// whole new file, never a mix or a truncated tail.
//
// A kill of this process is not a power cut: the OS page cache survives,
// so the file reads back fine. Only a hard reset (or power loss) exposes a
// missing FlushFileBuffers in the Windows write path.

#include "file/file.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <thread>

int main(int argc, char **argv) {
  if (argc < 4) {
    std::fprintf(stderr, "usage: %s <target-file> <marker-file> <new-MiB>\n",
                 argv[0]);
    return 2;
  }
  const std::string target = argv[1];
  const std::string marker = argv[2];
  const std::size_t mb = std::strtoull(argv[3], nullptr, 10);
  if (mb == 0) {
    std::fprintf(stderr, "new-MiB must be positive\n");
    return 2;
  }

  std::error_code ec;
  std::filesystem::remove(marker, ec);
  std::filesystem::create_directories(
      std::filesystem::path(target).parent_path(), ec);

  // Old content: small and all 'O'. New content: large and all 'N'. After
  // a power cut the size alone tells old from new; the sampled bytes catch
  // a tail that never left the guest cache.
  const std::string old_content(std::size_t{8} << 20, 'O');
  if (auto r = otter::file::write_atomic(target, old_content); !r) {
    std::fprintf(stderr, "%s\n", otter::file::message(r.error()).c_str());
    return 1;
  }
  std::fprintf(stderr, "old written\n");

  const std::string new_content(mb << 20, 'N');
  if (auto r = otter::file::write_atomic(target, new_content); !r) {
    std::fprintf(stderr, "%s\n", otter::file::message(r.error()).c_str());
    return 1;
  }

  if (std::FILE *m = std::fopen(marker.c_str(), "wb")) {
    std::fprintf(m, "%zu\n", new_content.size());
    std::fclose(m);
  }
  std::fprintf(stderr, "new written, marker dropped\n");

  // The host resets the VM as soon as it sees the marker. If it does not,
  // staying alive keeps the process from exiting and flushing anything.
  std::this_thread::sleep_for(std::chrono::minutes(2));
  return 0;
}

// Manual large-file benchmark for the streaming Rope. Not a test:
//   xmake run bench_stream -- <file> [edit-offset]
// Opens the file through the mmap skeleton, measures open / first line
// queries / a middle edit / save, and prints the numbers. RSS is measured
// externally (ps, Task Manager) because the OS accounting differs.

#include "document/document.h"
#include "file/file.h"
#include "history/blake3.h"
#include "history/sha256.h"
#include "platform/mmap.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>

#ifdef _WIN32
#include <windows.h>

#include <psapi.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#endif

namespace {

using Clock = std::chrono::steady_clock;

double ms_since(Clock::time_point start) {
  return std::chrono::duration<double, std::milli>(Clock::now() - start)
      .count();
}

// Current RSS in KiB (0 when the platform query is unavailable).
std::size_t rss_kb() {
#ifdef __linux__
  std::ifstream in("/proc/self/status");
  std::string line;
  while (std::getline(in, line)) {
    if (line.rfind("VmRSS:", 0) == 0)
      return static_cast<std::size_t>(
          std::strtoull(line.c_str() + 6, nullptr, 10));
  }
#elif defined(_WIN32)
  PROCESS_MEMORY_COUNTERS info{};
  if (::GetProcessMemoryInfo(::GetCurrentProcess(), &info, sizeof info))
    return static_cast<std::size_t>(info.WorkingSetSize / 1024);
#elif defined(__APPLE__)
  // phys_footprint (Activity Monitor's number) drops after
  // MADV_FREE_REUSABLE; resident_size keeps counting the marked pages.
  task_vm_info_data_t info{};
  mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
  if (::task_info(mach_task_self(), TASK_VM_INFO,
                  reinterpret_cast<task_info_t>(&info), &count) == KERN_SUCCESS)
    return static_cast<std::size_t>(info.phys_footprint / 1024);
#endif
  return 0;
}

} // namespace

int main(int argc, char **argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: bench_stream <file> [edit-offset]\n");
    return 2;
  }
  const std::string path = argv[1];

  auto opened = otter::platform::Mapped_file::open(path);
  if (!opened) {
    std::fprintf(stderr, "open failed: %s\n",
                 otter::platform::message(opened.error()).c_str());
    return 1;
  }
  const auto t_open = Clock::now();
  auto file =
      std::make_shared<const otter::platform::Mapped_file>(std::move(*opened));
  otter::document::Document doc;
  doc.open_mapped(file);
  const double open_ms = ms_since(t_open);
  std::printf("size=%zu open_ms=%.3f leaves=%zu rss_kb=%zu\n",
              doc.byte_length(), open_ms, doc.mapped_leaf_count(), rss_kb());

  auto t = Clock::now();
  const bool has10k = doc.line_exists(10000);
  std::printf("line_exists(10000)=%d ms=%.3f scanned=%zu\n", has10k,
              ms_since(t), doc.line_index_scanned_bytes());

  t = Clock::now();
  const std::size_t lines = doc.line_count();
  std::printf("line_count=%zu ms=%.3f complete=%d scanned=%zu\n", lines,
              ms_since(t), doc.line_index_complete(),
              doc.line_index_scanned_bytes());

  const bool open_only = argc > 2 && std::string_view(argv[2]) == "open-only";
  if (open_only) {
    std::printf("open-only done rss_kb=%zu\n", rss_kb());
    return 0;
  }

  // Hash passes over the same mapped bytes: the old whole-file SHA-256,
  // BLAKE3, and the journal's 4 MiB block list (what a save actually does).
  const double mib = static_cast<double>(doc.byte_length()) / (1024 * 1024);
  auto hash_pass = [&](auto &hasher) {
    const auto started = Clock::now();
    doc.for_each_span(0, doc.byte_length(),
                      [&](std::size_t, std::string_view chunk) {
                        hasher.update(chunk);
                        return true;
                      });
    return ms_since(started);
  };
  otter::history::Sha256 sha;
  const double sha_ms = hash_pass(sha);
  otter::history::Blake3 blake;
  const double blake_ms = hash_pass(blake);
  otter::history::Block_hash_builder blocks;
  const double block_ms = hash_pass(blocks);
  const auto &block_digests = blocks.finish();
  const auto rate = [&](double ms) { return ms > 0 ? mib * 1000 / ms : 0.0; };
  std::printf("sha256_ms=%.3f (%.1f MiB/s) blake3_ms=%.3f (%.1f MiB/s) "
              "blocks=%zu block_ms=%.3f (%.1f MiB/s)\n",
              sha_ms, rate(sha_ms), blake_ms, rate(blake_ms),
              block_digests.size(), block_ms, rate(block_ms));

  const std::size_t mid = doc.byte_length() / 2;
  t = Clock::now();
  const auto point = doc.offset_to_line_col(mid);
  std::printf("mid offset %zu -> line=%zu col=%zu ms=%.3f\n", mid, point.first,
              point.second, ms_since(t));

  const std::size_t edit_at =
      argc > 2 ? std::strtoull(argv[2], nullptr, 10) : mid;
  t = Clock::now();
  doc.insert(edit_at, "XYZ");
  const double insert_ms = ms_since(t);
  t = Clock::now();
  doc.erase(edit_at, 3);
  const double erase_ms = ms_since(t);
  std::printf("insert@%zu ms=%.3f erase ms=%.3f\n", edit_at, insert_ms,
              erase_ms);

  // Save to a sibling path through the streaming writer (no whole-file
  // buffer) and report the wall time.
  const std::string out = path + ".bench-out";
  t = Clock::now();
  auto saved = otter::file::write_atomic_stream(
      out, [&](const otter::file::Sink &sink) -> otter::file::Result<void> {
        otter::file::Result<void> result;
        doc.for_each_span(0, doc.byte_length(),
                          [&](std::size_t offset, std::string_view chunk) {
                            auto written = sink(chunk);
                            if (!written) {
                              result = written;
                              return false;
                            }
                            doc.drop_cache(offset, chunk.size());
                            return true;
                          });
        return result;
      });
  std::printf("save_ms=%.3f ok=%d rss_kb=%zu\n", ms_since(t), saved.has_value(),
              rss_kb());
  return saved ? 0 : 1;
}

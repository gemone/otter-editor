// Manual log benchmark (not a test). Run with stderr discarded so the
// numbers measure the logger, not the terminal:
//   xmake run bench_log short 200000 2>/dev/null
// Modes: short, long, plain, disabled, threads, init, rules_on, rules_off.

#include "env_helper.h"
#include "log/log.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

const otter::log::Logger log_;

std::atomic<unsigned long long> g_allocs{0};
std::atomic<unsigned long long> g_bytes{0};

struct Sample {
  unsigned long long allocs = 0;
  unsigned long long bytes = 0;
};

Sample counters() {
  return {g_allocs.load(std::memory_order_relaxed),
          g_bytes.load(std::memory_order_relaxed)};
}
void reset_counters() {
  g_allocs.store(0, std::memory_order_relaxed);
  g_bytes.store(0, std::memory_order_relaxed);
}

long rss_kb() {
#if defined(__linux__)
  std::FILE *f = std::fopen("/proc/self/statm", "re");
  if (f == nullptr)
    return 0;
  long pages = 0;
  long resident = 0;
  const int got = std::fscanf(f, "%ld %ld", &pages, &resident);
  std::fclose(f);
  return got == 2 ? resident * 4 : 0; // pages are 4 KiB on the bench hosts
#else
  return 0;
#endif
}

void report(const char *mode, int calls, double ms, const Sample &delta,
            long rss_delta_kb) {
  const double ns = ms * 1'000'000.0 / static_cast<double>(calls);
  std::printf("mode=%s calls=%d total_ms=%.3f ns_per_call=%.1f "
              "allocs_per_call=%.3f bytes_per_call=%.1f rss_delta_kb=%ld\n",
              mode, calls, ms, ns, static_cast<double>(delta.allocs) / calls,
              static_cast<double>(delta.bytes) / calls, rss_delta_kb);
}

} // namespace

void *operator new(std::size_t size) {
  g_allocs.fetch_add(1, std::memory_order_relaxed);
  g_bytes.fetch_add(size, std::memory_order_relaxed);
  if (void *p = std::malloc(size))
    return p;
  throw std::bad_alloc();
}
void *operator new[](std::size_t size) { return ::operator new(size); }
void operator delete(void *p) noexcept { std::free(p); }
void operator delete[](void *p) noexcept { std::free(p); }
void operator delete(void *p, std::size_t) noexcept { std::free(p); }
void operator delete[](void *p, std::size_t) noexcept { std::free(p); }

int main(int argc, char **argv) {
  const std::string mode = argc > 1 ? argv[1] : "short";
  const int calls = argc > 2 ? std::atoi(argv[2]) : 200000;

  if (mode == "disabled")
    otter::test::set_env_var("OTTER_LOG_LEVEL", "error"); // before first call
  if (mode == "rules_on" || mode == "rules_off") {
    otter::test::set_env_var("OTTER_LOG_LEVEL", "error");
    otter::log::set_level("main", mode == "rules_on"
                                      ? otter::log::Level::info
                                      : otter::log::Level::error);
    // Decoy rules: the matching tag ("main") sorts last, so the lookup
    // scans the whole table.
    for (int i = 0; i < 8; ++i)
      otter::log::set_level("dummy" + std::to_string(i),
                            otter::log::Level::error);
  }

  if (mode == "init") {
    const long rss0 = rss_kb();
    reset_counters();
    const auto t0 = std::chrono::steady_clock::now();
    log_.info("init probe {}", 1);
    const auto t1 = std::chrono::steady_clock::now();
    const Sample delta = counters();
    const double ms =
        std::chrono::duration<double, std::milli>(t1 - t0).count();
    std::printf("mode=init first_call_us=%.1f allocs=%llu "
                "bytes=%llu rss_delta_kb=%ld\n",
                ms * 1000.0, delta.allocs, delta.bytes, rss_kb() - rss0);
    return 0;
  }

  log_.info("warmup {}", 0);
  reset_counters();
  const long rss0 = rss_kb();
  const auto t0 = std::chrono::steady_clock::now();

  if (mode == "threads") {
    constexpr int kThreads = 4;
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
      threads.emplace_back([t, calls] {
        for (int i = 0; i < calls / kThreads; ++i)
          log_.info("thread {} value {}", t, i);
      });
    }
    for (auto &thread : threads)
      thread.join();
  } else if (mode == "long") {
    const std::string payload(400, 'x');
    for (int i = 0; i < calls; ++i)
      log_.info("{}", payload);
  } else if (mode == "plain") {
    const std::string message = "runtime message";
    for (int i = 0; i < calls; ++i)
      log_.info(message);
  } else {
    for (int i = 0; i < calls; ++i)
      log_.info("value {}", i);
  }

  const auto t1 = std::chrono::steady_clock::now();
  const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
  report(mode.c_str(), calls, ms, counters(), rss_kb() - rss0);
  return 0;
}

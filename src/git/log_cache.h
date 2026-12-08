// The log cache: commit pages and immutable commit details behind a
// pull-based policy, separate from the status State_cache.
//
// Log_cache owns no thread and never installs on its own. Callers ask
// ensure_page()/ensure_detail() (a log viewer is visible, a detail panel is
// open, Lua read a page) and drain poll() on the frame seam. All policy —
// TTL, LRU budgets, in-flight dedupe, generation guards, install/clear —
// lives here so Client stays a sealed execute-and-parse seam.
//
// THREAD CONTRACT. Every method is main-thread only. A submitted job carries
// only its shared slot and root/oid; the worker never touches this object.
// The owning state declares Client BEFORE Log_cache, so the executor
// outlives the cache and its worker joins after the cache is gone.
//
// CACHE SHAPE.
//   Pages    keyed (offset, limit), TTL 60s from the last attempt (a failed
//            attempt is retried after the TTL too), LRU by whole page with a
//            500-entry budget. The just-installed page is never evicted; a
//            page larger than the whole budget is kept alone.
//   Details  keyed by oid, immutable and never TTL-expired, LRU by estimated
//            bytes with a 16 MiB budget and a 5s failure backoff.

#pragma once

#include "git/log.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace otter::git {

class Client;
struct Log_page; // defined by the client seam (git/client.h)

class Log_cache {
public:
  static constexpr std::size_t k_default_page = 100;

  explicit Log_cache(Client &client);
  ~Log_cache();

  Log_cache(const Log_cache &) = delete;
  Log_cache &operator=(const Log_cache &) = delete;

  // Points the cache at a repository root (or clears it). A changed root
  // bumps the generation, drops every page and detail, and cancels all
  // pending jobs (a queued one skips its git process; a running one finishes
  // but its result is dropped). An unchanged root is a no-op.
  void bind(std::optional<std::filesystem::path> repo_root);

  const std::optional<std::filesystem::path> &root() const;

  // The cached page, or nullptr when (offset, limit) has no page. The page
  // may be TTL-stale: the viewer shows it until ensure_page() refetches.
  // Holding the pointer across poll()/invalidate_all() is unsafe; it stays
  // valid while the cache lives but its node may be evicted.
  const Log_page *page(std::size_t offset,
                       std::size_t limit = k_default_page) const;

  // Submits only when the page is cold, TTL-expired, or evicted AND no job
  // for the same key is in flight. True iff a job was submitted.
  bool ensure_page(std::size_t offset, std::size_t limit = k_default_page);

  // The cached detail, or nullptr. A cached detail is immutable and never
  // refetched.
  const Commit_detail *detail(std::string_view oid) const;

  // Submits only when the detail is neither cached nor in flight and the
  // last failure is older than the 5s backoff. True iff a job was submitted.
  bool ensure_detail(std::string oid);

  // Installs every completed, generation-matching job. A no-repository
  // result clears pages and details; a failure keeps the last value. True
  // iff a page or detail installed (or a non-empty cache was cleared).
  bool poll();

  // checkout/reset/merge: pages are stale, details are not. Bumps the page
  // generation, clears pages and cancels pending page jobs only.
  void invalidate_all();

  bool in_flight() const;

  // Bumped by bind() and invalidate_all(); a pending detail job survives an
  // invalidate_all() because details are immutable.
  std::uint64_t generation() const;

  // Diagnostics/tests: one per accepted page or detail job.
  std::uint64_t submissions() const;

  // Total entries across cached pages (the quantity the budget bounds).
  std::size_t cached_entries() const;

  bool has_page(std::size_t offset, std::size_t limit) const;

  void set_page_ttl(std::chrono::milliseconds ttl);
  void set_budget(std::size_t entries);
  void set_detail_budget(std::size_t bytes);

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace otter::git

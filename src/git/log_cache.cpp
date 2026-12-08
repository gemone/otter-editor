#include "git/log_cache.h"

#include "git/client.h"
#include "log/log.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace otter::git {

namespace {

const otter::log::Logger log_ = {};

// Phase 18's log TTL: a page older than this is refetched on the next
// ensure_page(), even with no commit activity.
constexpr std::chrono::milliseconds k_default_page_ttl{60'000};
constexpr std::size_t k_default_budget = 500;
constexpr std::size_t k_default_detail_budget = 16 * 1024 * 1024;
constexpr std::chrono::milliseconds k_detail_failure_backoff{5'000};

// The client clamps a page request to this many rows; the cache keys on the
// same clamped value, so has_page(offset, page->limit) and a viewer paging
// by page->limit always agree with what was stored.
constexpr std::size_t k_max_page = 1000;
constexpr std::size_t k_max_empty_states = 64;

std::size_t clamped_limit(std::size_t limit) {
  return limit < k_max_page ? limit : k_max_page;
}

// The byte estimate the detail budget bounds: the fixed fields plus every
// owned string and one record header per changed file.
std::size_t detail_bytes(const Commit_detail &detail) {
  std::size_t total = sizeof(Commit_detail);
  total += detail.entry.oid.size() + detail.entry.short_oid.size() +
           detail.entry.author.size() + detail.entry.email.size() +
           detail.entry.subject.size();
  total += detail.patch.size();
  for (const Changed_file &file : detail.files)
    total += sizeof(Changed_file) + file.path.size() + file.orig_path.size();
  return total;
}

} // namespace

struct Log_cache::Impl {
  using Page_key = std::pair<std::size_t, std::size_t>;

  struct Page_state {
    std::optional<Log_page> page;
    std::optional<std::chrono::steady_clock::time_point> last_attempt;
    mutable std::uint64_t access_seq = 0;
  };

  struct Page_job {
    std::uint64_t id = 0;
    std::uint64_t generation = 0;
    std::shared_ptr<Log_slot> slot;
  };

  struct Detail_state {
    Commit_detail detail;
    std::size_t bytes = 0;
    mutable std::uint64_t access_seq = 0;
  };

  struct Detail_job {
    std::uint64_t id = 0;
    std::uint64_t root_generation = 0;
    std::shared_ptr<Detail_slot> slot;
  };

  explicit Impl(Client &client) : client(client) {}

  // Non-owning: the owner declares Client before Log_cache.
  Client &client;
  std::optional<std::filesystem::path> root;

  std::map<Page_key, Page_state> pages;
  std::map<Page_key, Page_job> page_jobs;
  std::map<std::string, Detail_state, std::less<>> details;
  std::map<std::string, Detail_job, std::less<>> detail_jobs;
  std::map<std::string, std::chrono::steady_clock::time_point, std::less<>>
      detail_failures;

  std::chrono::milliseconds page_ttl{k_default_page_ttl};
  std::size_t budget{k_default_budget};
  std::size_t detail_budget{k_default_detail_budget};
  std::size_t detail_bytes_used = 0;

  // Pages are guarded by `generation` (bind + invalidate_all); immutable
  // details only by `root_generation` (bind), so invalidate_all leaves an
  // in-flight detail alone.
  std::uint64_t generation = 0;
  std::uint64_t root_generation = 0;
  std::uint64_t access_seq = 0;
  std::uint64_t submissions = 0;

  // A root that keeps failing must not write a line per frame. Main-thread
  // only, so no lock is needed.
  std::optional<std::chrono::steady_clock::time_point> last_failure_log;

  void note_failure(std::string_view message) {
    const auto now = std::chrono::steady_clock::now();
    if (last_failure_log && now - *last_failure_log < std::chrono::seconds(5))
      return;
    last_failure_log = now;
    log_.warning("git log cache: {}", message);
  }

  // Marks every pending job cancelled (a queued one skips its git process)
  // and forgets them: their results no longer belong to this cache state.
  template <typename Jobs> static void cancel_all(Jobs &jobs) {
    for (auto &[key, job] : jobs) {
      std::lock_guard lock(job.slot->mutex);
      job.slot->cancelled = true;
    }
    jobs.clear();
  }

  std::size_t total_entries() const {
    std::size_t total = 0;
    for (const auto &[key, state] : pages) {
      if (state.page)
        total += state.page->entries.size();
    }
    return total;
  }

  // Whole-page LRU: evict the least recently used page until the entry
  // budget holds. Never evict the just-installed page, so a page larger than
  // the whole budget stays alone. (The scan is quadratic in the worst case;
  // the 500-entry budget keeps it bounded and installs are rare.)
  void enforce_page_budget(const Page_key &just) {
    while (total_entries() > budget) {
      auto victim = pages.end();
      for (auto it = pages.begin(); it != pages.end(); ++it) {
        if (it->first == just || !it->second.page)
          continue;
        if (victim == pages.end() ||
            it->second.access_seq < victim->second.access_seq)
          victim = it;
      }
      if (victim == pages.end())
        break;
      pages.erase(victim);
    }
    // Page-less states only remember a failed attempt's retry gate; keep that
    // table bounded too so paging far past the end cannot grow it forever.
    std::size_t empty_states = 0;
    for (const auto &[key, state] : pages)
      if (!state.page)
        ++empty_states;
    while (empty_states > k_max_empty_states) {
      auto victim = pages.end();
      for (auto it = pages.begin(); it != pages.end(); ++it) {
        if (it->second.page)
          continue;
        if (victim == pages.end() ||
            it->second.access_seq < victim->second.access_seq)
          victim = it;
      }
      if (victim == pages.end())
        break;
      pages.erase(victim);
      --empty_states;
    }
  }

  // Byte-budget LRU for immutable details; the just-installed detail is kept
  // even when it alone exceeds the budget.
  void enforce_detail_budget(const std::string &just) {
    while (detail_bytes_used > detail_budget) {
      auto victim = details.end();
      for (auto it = details.begin(); it != details.end(); ++it) {
        if (it->first == just)
          continue;
        if (victim == details.end() ||
            it->second.access_seq < victim->second.access_seq)
          victim = it;
      }
      if (victim == details.end())
        break;
      detail_bytes_used -= victim->second.bytes;
      details.erase(victim);
    }
  }

  // A "not a repository" answer drops every value. Page attempt times are
  // kept so the TTL still throttles retries on an unchanged non-repository
  // root; details have no such gate and are simply cleared.
  bool clear_for_no_repo() {
    bool cleared = false;
    for (auto &[key, state] : pages) {
      if (state.page) {
        state.page.reset();
        cleared = true;
      }
    }
    if (!details.empty()) {
      details.clear();
      detail_bytes_used = 0;
      cleared = true;
    }
    detail_failures.clear();
    cancel_all(page_jobs);
    cancel_all(detail_jobs);
    return cleared;
  }
};

Log_cache::Log_cache(Client &client) : impl_(std::make_unique<Impl>(client)) {}

Log_cache::~Log_cache() = default;

void Log_cache::bind(std::optional<std::filesystem::path> repo_root) {
  if (impl_->root == repo_root)
    return;
  impl_->root = std::move(repo_root);
  ++impl_->generation;
  ++impl_->root_generation;
  impl_->pages.clear();
  impl_->details.clear();
  impl_->detail_bytes_used = 0;
  impl_->detail_failures.clear();
  impl_->last_failure_log.reset(); // fresh root, fresh log budget
  Impl::cancel_all(impl_->page_jobs);
  Impl::cancel_all(impl_->detail_jobs);
}

const std::optional<std::filesystem::path> &Log_cache::root() const {
  return impl_->root;
}

const Log_page *Log_cache::page(std::size_t offset, std::size_t limit) const {
  auto it = impl_->pages.find({offset, clamped_limit(limit)});
  if (it == impl_->pages.end() || !it->second.page)
    return nullptr;
  it->second.access_seq = ++impl_->access_seq;
  return &*it->second.page;
}

bool Log_cache::ensure_page(std::size_t offset, std::size_t limit) {
  // A shutting-down client drops queued jobs unstarted; their slots never
  // settle, so forget them instead of reporting in_flight forever.
  if (impl_->client.shutting_down()) {
    impl_->page_jobs.clear();
    impl_->detail_jobs.clear();
    return false;
  }
  if (!impl_->root)
    return false;

  const Impl::Page_key key{offset, clamped_limit(limit)};
  if (impl_->page_jobs.contains(key))
    return false; // one job per (offset, limit)

  // A state may exist with no page: that is a previous failed attempt, and
  // its timestamp keeps the retry behind the TTL.
  auto &state = impl_->pages[key];
  const auto now = std::chrono::steady_clock::now();
  const bool cold = !state.last_attempt;
  const bool expired =
      impl_->page_ttl <= std::chrono::milliseconds(0) ||
      (state.last_attempt && now - *state.last_attempt >= impl_->page_ttl);
  if (!cold && !expired)
    return false;

  Log_request request =
      impl_->client.request_log(*impl_->root, offset, key.second);
  if (!request.slot)
    return false; // client shutting down: nothing was queued
  state.last_attempt = now;
  impl_->page_jobs.emplace(key, Impl::Page_job{request.id, impl_->generation,
                                               std::move(request.slot)});
  ++impl_->submissions;
  return true;
}

const Commit_detail *Log_cache::detail(std::string_view oid) const {
  auto it = impl_->details.find(oid);
  if (it == impl_->details.end())
    return nullptr;
  it->second.access_seq = ++impl_->access_seq;
  return &it->second.detail;
}

bool Log_cache::ensure_detail(std::string oid) {
  if (impl_->client.shutting_down()) {
    impl_->page_jobs.clear();
    impl_->detail_jobs.clear();
    return false;
  }
  if (!impl_->root)
    return false;
  if (impl_->details.contains(oid))
    return false; // immutable: a cached detail is never refetched
  if (impl_->detail_jobs.contains(oid))
    return false;

  const auto now = std::chrono::steady_clock::now();
  const auto failure = impl_->detail_failures.find(oid);
  if (failure != impl_->detail_failures.end() &&
      now - failure->second < k_detail_failure_backoff)
    return false;

  Detail_request request = impl_->client.request_show(*impl_->root, oid);
  if (!request.slot)
    return false;
  auto &job = impl_->detail_jobs[oid];
  job.id = request.id;
  job.root_generation = impl_->root_generation;
  job.slot = std::move(request.slot);
  ++impl_->submissions;
  return true;
}

bool Log_cache::poll() {
  if (impl_->client.shutting_down()) {
    impl_->page_jobs.clear();
    impl_->detail_jobs.clear();
    return false;
  }

  struct Page_outcome {
    Impl::Page_key key;
    std::uint64_t generation = 0;
    bool cancelled = false;
    bool no_repo = false;
    bool failed = false;
    std::string error;
    std::optional<Log_page> page;
  };
  struct Detail_outcome {
    std::string oid;
    std::uint64_t root_generation = 0;
    bool cancelled = false;
    bool no_repo = false;
    bool failed = false;
    std::string error;
    std::optional<Commit_detail> detail;
  };

  // Take every completed job out of the pending maps first: a no-repository
  // outcome clears the maps, which must not happen while iterating them.
  std::vector<Page_outcome> pages_ready;
  for (auto it = impl_->page_jobs.begin(); it != impl_->page_jobs.end();) {
    const std::shared_ptr<Log_slot> slot = it->second.slot;
    Page_outcome outcome;
    {
      std::lock_guard lock(slot->mutex);
      if (!slot->done) {
        ++it;
        continue;
      }
      outcome.key = it->first;
      outcome.generation = it->second.generation;
      outcome.cancelled = slot->cancelled;
      outcome.no_repo = slot->no_repo;
      outcome.failed = slot->failed;
      outcome.error = slot->error;
      outcome.page = std::move(slot->page);
    }
    pages_ready.push_back(std::move(outcome));
    it = impl_->page_jobs.erase(it);
  }

  std::vector<Detail_outcome> details_ready;
  for (auto it = impl_->detail_jobs.begin(); it != impl_->detail_jobs.end();) {
    const std::shared_ptr<Detail_slot> slot = it->second.slot;
    Detail_outcome outcome;
    {
      std::lock_guard lock(slot->mutex);
      if (!slot->done) {
        ++it;
        continue;
      }
      outcome.oid = it->first;
      outcome.root_generation = it->second.root_generation;
      outcome.cancelled = slot->cancelled;
      outcome.no_repo = slot->no_repo;
      outcome.failed = slot->failed;
      outcome.error = slot->error;
      outcome.detail = std::move(slot->detail);
    }
    details_ready.push_back(std::move(outcome));
    it = impl_->detail_jobs.erase(it);
  }

  bool no_repo = false;
  for (const auto &outcome : pages_ready)
    no_repo = no_repo || (!outcome.cancelled && outcome.no_repo);
  for (const auto &outcome : details_ready)
    no_repo = no_repo || (!outcome.cancelled && outcome.no_repo);
  if (no_repo)
    return impl_->clear_for_no_repo();

  bool installed = false;

  for (auto &outcome : pages_ready) {
    if (outcome.cancelled || outcome.no_repo)
      continue; // the worker stopped, or a superseded root
    if (outcome.generation != impl_->generation)
      continue; // invalidate_all or bind happened while this ran
    if (outcome.failed) {
      impl_->note_failure(outcome.error.empty() ? "git log failed"
                                                : outcome.error);
      continue; // transient: keep the last good page
    }
    if (!outcome.page)
      continue;

    auto &state = impl_->pages[outcome.key];
    state.page = std::move(outcome.page);
    state.access_seq = ++impl_->access_seq;
    impl_->enforce_page_budget(outcome.key);
    installed = true;
  }

  const auto now = std::chrono::steady_clock::now();
  for (auto &outcome : details_ready) {
    if (outcome.cancelled || outcome.no_repo)
      continue;
    if (outcome.root_generation != impl_->root_generation)
      continue; // a different repository root
    if (outcome.failed) {
      impl_->detail_failures[outcome.oid] = now;
      impl_->note_failure(outcome.error.empty() ? "git show failed"
                                                : outcome.error);
      continue; // keep the last good detail, retry after the backoff
    }
    if (!outcome.detail)
      continue;

    auto it = impl_->details.find(outcome.oid);
    if (it == impl_->details.end()) {
      it = impl_->details.emplace(outcome.oid, Impl::Detail_state{}).first;
    } else {
      impl_->detail_bytes_used -= it->second.bytes;
    }
    it->second.detail = std::move(*outcome.detail);
    it->second.bytes = detail_bytes(it->second.detail);
    impl_->detail_bytes_used += it->second.bytes;
    it->second.access_seq = ++impl_->access_seq;
    impl_->detail_failures.erase(outcome.oid); // success clears the backoff
    impl_->enforce_detail_budget(outcome.oid);
    installed = true;
  }

  return installed;
}

void Log_cache::invalidate_all() {
  ++impl_->generation;
  impl_->pages.clear();
  Impl::cancel_all(impl_->page_jobs);
  // Details are immutable and remain valid across an invalidation.
}

bool Log_cache::in_flight() const {
  if (impl_->client.shutting_down())
    return false;
  return !impl_->page_jobs.empty() || !impl_->detail_jobs.empty();
}

std::uint64_t Log_cache::generation() const { return impl_->generation; }

std::uint64_t Log_cache::submissions() const { return impl_->submissions; }

std::size_t Log_cache::cached_entries() const { return impl_->total_entries(); }

bool Log_cache::has_page(std::size_t offset, std::size_t limit) const {
  const auto it = impl_->pages.find({offset, clamped_limit(limit)});
  return it != impl_->pages.end() && it->second.page.has_value();
}

void Log_cache::set_page_ttl(std::chrono::milliseconds ttl) {
  impl_->page_ttl = ttl;
}

void Log_cache::set_budget(std::size_t entries) { impl_->budget = entries; }

void Log_cache::set_detail_budget(std::size_t bytes) {
  impl_->detail_budget = bytes;
}

} // namespace otter::git

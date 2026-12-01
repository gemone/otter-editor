// Background parallel search. The UI thread materializes immutable chunk
// bytes (rope reads are single-threaded by contract), the pool scans them
// with the vectorized candidate matcher, and results surface progressively:
// the caller schedules chunks starting at the search origin (the caret) and
// walking forward first, so the matches nearest the user land first, then
// wraps around for the rest of the document.
//
// Boundaries and memory: each chunk is scanned with context on each side;
// a match is attributed to the chunk that contains its START byte (the
// overlap context lets a chunk see matches that begin in its range and end
// past it, and no match starts in two chunks). The match list is capped —
// past the cap the scan keeps COUNTING but stops storing, so a pathological
// document can never blow memory up.

#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "editor/regex.h"
#include "editor/search.h"

namespace otter::editor {

struct Search_query {
  std::string text;
  bool regex = false;
  bool case_sensitive = false;
  bool whole_word = false;
  // The caller schedules chunks from here (the caret); the engine itself
  // only records it for the snapshot.
  std::size_t origin = 0;
};

class Search_engine {
public:
  // Everything a scan needs, owned by the JOB instead of the engine: a new
  // start() must never wait for (or race with) the previous job's workers
  // still finishing a window.
  struct Job_context {
    Search_query query;
    Regex_program program; // valid only for regex queries
  };
  // What the caller materializes per feed: the chunk's own range plus
  // `overlap()` bytes of context on each side (a literal match can then be
  // seen whole by the window that owns it).
  static constexpr std::size_t kChunk_bytes = 4u << 20;
  static constexpr std::size_t kRegex_overlap = 256;
  // The match list never grows past this; beyond it the count continues.
  static constexpr std::size_t kMatch_cap = 100'000;

  struct Snapshot {
    std::vector<Search_match> matches; // document order, capped
    // Parallel to `matches` in regex mode with capturing groups (index-
    // aligned replacement reads \0..\9 from here); empty for literal
    // searches and groupless patterns.
    std::vector<Regex_captures> captures;
    std::uint64_t count = 0;           // every hit, including past the cap
    std::size_t scanned = 0;           // bytes whose chunks are done
    std::size_t total = 0;             // document bytes for this query
    bool running = false;
    bool complete = false;
    std::string error; // regex compile failure (query rejected)
    bool timed_out = false;
  };

  Search_engine() = default;
  ~Search_engine();
  Search_engine(const Search_engine &) = delete;
  Search_engine &operator=(const Search_engine &) = delete;

  // Begin scanning `total` bytes for `query`; cancels any running scan.
  // The regex program compiles HERE, on the caller's thread; a bad pattern
  // leaves a snapshot with `error` and nothing running.
  void start(const Search_query &query, std::size_t total);
  // Stop the current job and join the pool.
  void stop();
  bool running() const { return running_.load(std::memory_order_relaxed); }
  // UI thread only: the job's query/options (the caller avoids restarting
  // a scan whose query it just re-set through the prompt).
  const Search_query &query() const {
    static const Search_query kEmpty;
    return context_ ? context_->query : kEmpty;
  }

  std::size_t total() const { return total_; }
  std::size_t chunk_count() const {
    return total_ == 0 ? 0 : (total_ + kChunk_bytes - 1) / kChunk_bytes;
  }
  std::size_t chunk_end(std::size_t chunk_index) const {
    return std::min((chunk_index + 1) * kChunk_bytes, total_);
  }
  // Context each side of a chunk: a literal match never exceeds the query
  // length; a regex one is bounded by a small constant.
  std::size_t overlap() const {
    if (!context_)
      return 0;
    return context_->query.regex ? kRegex_overlap : context_->query.text.size();
  }

  // UI thread only: hand over one materialized window (ownership moves).
  // `window_start`/`window_end` are the chunk's own range inside the
  // document; `bytes` span [doc_offset, doc_offset + bytes.size()).
  // `inline_scan` runs the scan on THIS thread instead of queueing it for
  // the pool — tiny jobs publish on the same event as the keystroke, and
  // the queue race (a worker stealing the chunk after notify) cannot
  // happen.
  void feed(std::string bytes, std::size_t window_start,
            std::size_t window_end, std::size_t doc_offset,
            std::size_t chunk_index, bool inline_scan = false);

  // UI thread only: merge chunk results that finished since the last call.
  // Fills `out`; true when the snapshot changed since the previous poll.
  bool poll(Snapshot &out);


  // Test hook: force the worker count (0 = hardware default).
  void set_worker_count(std::size_t workers) { worker_count_ = workers; }

private:
  void spawn_workers(std::size_t count);
  // One chunk's scan; runs on a pool thread.
  struct Pending_meta {
    std::size_t window_start = 0;
    std::size_t window_end = 0;
    std::size_t doc_offset = 0;
    std::size_t chunk_index = 0;
    std::uint64_t generation = 0;
    std::shared_ptr<const Job_context> context;
  };
  struct Done_chunk {
    std::size_t chunk_index = 0;
    std::uint64_t generation = 0;
    std::vector<Search_match> matches;
    std::vector<Regex_captures> captures;
    std::uint64_t hits = 0;
    bool timed_out = false;
  };
  void scan_chunk(Pending_meta meta, std::string bytes);

  std::mutex queue_mutex_;
  std::condition_variable queue_cv_;
  std::deque<std::string> pending_;
  std::deque<Pending_meta> pending_meta_;

  std::mutex results_mutex_;
  std::deque<Done_chunk> done_;

  std::vector<std::jthread> workers_;
  // Guarded by queue_mutex_: stop() raises it and wakes the pool; start()
  // clears it under the same mutex before spawning the next pool. (No
  // std::stop_token; see stop().)
  bool stopping_ = false;
  std::atomic<std::uint64_t> generation_{0};
  std::atomic<bool> running_{false};
  std::size_t worker_count_ = 0; // 0 = hardware default

  // UI-thread-only job state. The running job's context also rides each
  // queued window (workers never read these members).
  std::shared_ptr<const Job_context> context_;
  std::size_t total_ = 0;
  std::vector<std::vector<Search_match>> chunk_matches_;
  std::vector<std::vector<Regex_captures>> chunk_captures_;
  std::vector<std::uint64_t> chunk_hits_;
  std::size_t completed_chunks_ = 0;
  std::size_t completed_bytes_ = 0;
  bool timed_out_ = false;
  bool published_ = false;
  Snapshot last_;
};

} // namespace otter::editor

#include "editor/search_engine.h"

#include <algorithm>
#include <chrono>
#include <utility>

namespace otter::editor {

namespace {
// Per regex window: the deadline the synchronous path used, so a
// catastrophic pattern cannot pin a worker; a query change cancels anyway.
constexpr std::chrono::milliseconds kRegex_deadline{100};
} // namespace

Search_engine::~Search_engine() { stop(); }

void Search_engine::stop() {
  if (workers_.empty() && !running_.load(std::memory_order_relaxed))
    return;
  generation_.fetch_add(1, std::memory_order_relaxed);
  // A plain `stopping_` flag under the queue mutex, not std::stop_token:
  // libstdc++'s condition_variable_any/stop_token wait has a deadlock window
  // (workers stuck on the CV's internal mutex while the UI thread joins), seen
  // intermittently in the app tests. The classic predicate loop is simpler.
  {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    stopping_ = true;
    pending_.clear();
    pending_meta_.clear();
  }
  queue_cv_.notify_all();
  for (std::jthread &worker : workers_)
    if (worker.joinable())
      worker.join();
  workers_.clear();
  running_.store(false, std::memory_order_relaxed);
}

void Search_engine::start(const Search_query &query, std::size_t total) {
  // Light cancel: bump the generation and drop queued work. The pool stays
  // alive — joining it here would park the UI thread behind a worker's
  // in-flight window (up to the regex deadline), which is exactly the
  // "second search freezes" report.
  generation_.fetch_add(1, std::memory_order_relaxed);
  {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    pending_.clear();
    pending_meta_.clear();
  }
  total_ = total;
  timed_out_ = false;
  completed_chunks_ = 0;
  completed_bytes_ = 0;
  published_ = false;
  chunk_matches_.clear();
  chunk_hits_.clear();
  chunk_captures_.clear();
  last_ = Snapshot{};
  last_.total = total;
  // One engine for both modes: literal queries compile through PCRE2 with
  // PCRE2_LITERAL (JIT's first-byte fast-forward is the literal scanner).
  auto context = std::make_shared<Job_context>();
  context->query = query;
  std::string error;
  context->program = compile_regex(query.text, query.case_sensitive,
                                   /*literal=*/!query.regex, error);
  if (!context->program.valid()) {
    context_ = std::move(context);
    last_.error = std::move(error);
    running_.store(false, std::memory_order_relaxed);
    return;
  }
  context_ = std::move(context);
  const std::size_t chunks = chunk_count();
  chunk_matches_.resize(chunks);
  chunk_hits_.assign(chunks, 0);
  chunk_captures_.resize(chunks);
  running_.store(true, std::memory_order_relaxed);
  if (workers_.empty()) {
    // A previous stop() retired the pool; clear its latch under the same
    // mutex the workers read it behind (no worker exists yet, but the
    // documented invariant stays true and the ordering is explicit).
    {
      std::lock_guard<std::mutex> lock(queue_mutex_);
      stopping_ = false;
    }
    const std::size_t workers =
        worker_count_ != 0
            ? worker_count_
            : std::max<std::size_t>(1, std::thread::hardware_concurrency() - 1);
    spawn_workers(std::min<std::size_t>(workers, 8));
  }
}

void Search_engine::spawn_workers(std::size_t count) {
  for (std::size_t i = 0; i < count; ++i)
    workers_.emplace_back([this] {
      for (;;) {
        Pending_meta meta;
        std::string bytes;
        {
          std::unique_lock<std::mutex> lock(queue_mutex_);
          queue_cv_.wait(lock,
                         [this] { return stopping_ || !pending_.empty(); });
          if (stopping_)
            return;
          meta = pending_meta_.front();
          pending_meta_.pop_front();
          bytes = std::move(pending_.front());
          pending_.pop_front();
        }
        if (meta.generation != generation_.load(std::memory_order_relaxed))
          continue; // a chunk of a cancelled job
        scan_chunk(meta, std::move(bytes));
      }
    });
}

void Search_engine::scan_chunk(Pending_meta meta, std::string bytes) {
  Done_chunk done;
  done.chunk_index = meta.chunk_index;
  done.generation = meta.generation;
  // A match belongs to the chunk that contains its START: the overlap
  // context lets every chunk see the matches that begin in its own range
  // even when they end past it, and the next chunk's window begins after
  // them (a match can never start in two chunks).
  const auto keep = [&](std::size_t local_start) {
    const std::size_t start = meta.doc_offset + local_start;
    return start >= meta.window_start && start < meta.window_end;
  };
  // Whole-word is a scan-time boundary filter; captures only exist for
  // regex patterns with groups.
  Regex_window_result window = scan_regex_window(
      meta.context->program, bytes, meta.context->query.whole_word,
      /*bol=*/meta.doc_offset == 0,
      /*eol=*/meta.doc_offset + bytes.size() >= total_, kRegex_deadline);
  done.timed_out = window.timed_out;
  const bool has_captures = !window.captures.empty();
  for (std::size_t i = 0; i < window.matches.size(); ++i) {
    const Search_match &match = window.matches[i];
    if (!keep(match.start))
      continue;
    ++done.hits;
    if (done.matches.size() < kMatch_cap) {
      done.matches.push_back(
          {meta.doc_offset + match.start, meta.doc_offset + match.end});
      if (has_captures && i < window.captures.size())
        done.captures.push_back(window.captures[i]);
    }
  }
  std::lock_guard<std::mutex> lock(results_mutex_);
  done_.push_back(std::move(done));
}

void Search_engine::feed(std::string bytes, std::size_t window_start,
                         std::size_t window_end, std::size_t doc_offset,
                         std::size_t chunk_index, bool inline_scan) {
  Pending_meta meta{window_start, window_end, doc_offset, chunk_index,
                    generation_.load(std::memory_order_relaxed), context_};
  if (inline_scan) {
    // Same-thread scan: no queue, no notify, no race with the pool.
    scan_chunk(meta, std::move(bytes));
    return;
  }
  {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    pending_meta_.push_back(meta);
    pending_.push_back(std::move(bytes));
  }
  queue_cv_.notify_one();
}

bool Search_engine::poll(Snapshot &out) {
  std::vector<Done_chunk> drained;
  {
    std::lock_guard<std::mutex> lock(results_mutex_);
    drained.assign(std::make_move_iterator(done_.begin()),
                   std::make_move_iterator(done_.end()));
    done_.clear();
  }
  bool changed = false;
  const std::uint64_t generation = generation_.load(std::memory_order_relaxed);
  for (Done_chunk &done : drained) {
    if (done.generation != generation)
      continue; // a stale chunk from a cancelled job
    if (done.chunk_index >= chunk_matches_.size())
      continue; // the range no longer belongs to this job
    if (chunk_hits_[done.chunk_index] != 0 ||
        !chunk_matches_[done.chunk_index].empty()) {
      // Already merged under this index (should not happen, but never
      // double count).
      continue;
    }
    chunk_hits_[done.chunk_index] = done.hits;
    chunk_matches_[done.chunk_index] = std::move(done.matches);
    chunk_captures_[done.chunk_index] = std::move(done.captures);
    completed_bytes_ +=
        chunk_end(done.chunk_index) - done.chunk_index * kChunk_bytes;
    ++completed_chunks_;
    timed_out_ = timed_out_ || done.timed_out;
    changed = true;
  }
  if (!changed && published_) {
    out = last_;
    out.running = running_.load(std::memory_order_relaxed);
    out.complete = completed_chunks_ >= chunk_matches_.size();
    return false;
  }
  // Rebuild the ordered, capped view.
  std::vector<Search_match> matches;
  std::uint64_t count = 0;
  for (std::size_t k = 0; k < chunk_matches_.size(); ++k) {
    count += chunk_hits_[k];
    for (const Search_match &match : chunk_matches_[k]) {
      if (matches.size() >= kMatch_cap)
        break; // the hits are already counted; the rest only counts
      matches.push_back(match);
    }
  }
  last_.matches = std::move(matches);
  last_.captures.clear();
  for (std::size_t k = 0; k < chunk_matches_.size(); ++k)
    last_.captures.insert(last_.captures.end(), chunk_captures_[k].begin(),
                          chunk_captures_[k].end());
  if (last_.captures.size() > last_.matches.size())
    last_.captures.resize(last_.matches.size());
  last_.count = count;
  last_.scanned = completed_bytes_;
  last_.timed_out = timed_out_;
  last_.running = running_.load(std::memory_order_relaxed);
  last_.complete = completed_chunks_ >= chunk_matches_.size();
  if (last_.complete)
    running_.store(false, std::memory_order_relaxed);
  last_.running = running_.load(std::memory_order_relaxed);
  published_ = true;
  out = last_;
  return true;
}

} // namespace otter::editor

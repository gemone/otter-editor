// Fuzzy file finder: a background index of one directory tree plus a
// deterministic subsequence scorer. Same contract as tree.h/operations.h —
// SDL-free, no exceptions escaping, failures are values.
//
// Why a background thread: indexing a 100k-entry tree is I/O bound and must
// never block typing. The worker publishes an immutable snapshot; scoring
// runs on the caller's thread against a shared_ptr copy, so search() never
// takes the mutex while it matches. A generation counter makes a stale scan
// unable to overwrite a newer one (rebuild twice, only the last result is
// ever visible).

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace otter::file {

// Score `query` against one name with the same subsequence rules search()
// uses. Returns false when the query is not a subsequence; otherwise writes
// the score and, when `positions` is non-null, the matched byte offsets.
// Callers that rank a handful of names (the file manager's per-directory
// filter) reuse this instead of maintaining a second matcher.
bool score_name(std::string_view name, std::string_view query,
                std::vector<std::size_t> *positions, int *score);

// One ranked hit. `path` is RELATIVE to the scan root and always uses '/'
// separators (generic form), so scoring is platform-neutral.
struct Fuzzy_match {
  std::string path;
  int score = 0;
  std::vector<std::size_t> positions; // byte offsets into path, ascending
};

class Fuzzy_finder {
public:
  Fuzzy_finder() = default;
  ~Fuzzy_finder();

  Fuzzy_finder(const Fuzzy_finder &) = delete;
  Fuzzy_finder &operator=(const Fuzzy_finder &) = delete;
  Fuzzy_finder(Fuzzy_finder &&) = delete;
  Fuzzy_finder &operator=(Fuzzy_finder &&) = delete;

  // Start a fresh scan of `root`. Bumps the generation first, so a scan that
  // is still running can never publish over this one. The previous worker is
  // stopped and joined before the new one starts; the scan checks its stop
  // token every entry, so the join is bounded by one directory step.
  void rebuild_index(const std::filesystem::path &root);

  // The generation whose snapshot is published (0 = never built). The App
  // polls this to know when a late index should repopulate the popup.
  std::uint64_t index_ready() const noexcept;
  // True once any generation published (an empty tree still counts).
  bool has_index() const noexcept;
  // A scan is in flight (requested generation differs from the published
  // one). Distinguishes "indexing…" from "no matches" in the popup.
  bool building() const noexcept;
  std::size_t index_size() const noexcept;

  // Rank `query` against the published snapshot. Takes a shared_ptr copy
  // under the mutex and scores OUTSIDE it, so a rebuild can publish
  // concurrently. Returns nothing while a scan for a NEW root is in flight:
  // the published snapshot then holds the old root's relative paths and
  // joining them to the requested root would open the wrong file. An empty
  // query returns the first `max_results` paths in index order (score 0,
  // no positions). `want_positions` false skips the second alignment pass
  // that fills `positions`: the popup renders plain paths, so the
  // interactive keystroke path pays no per-result allocation.
  std::vector<Fuzzy_match> search(std::string_view query,
                                  std::size_t max_results = 50,
                                  bool want_positions = true) const;

  // Stop and join the worker; idempotent (the destructor calls it too).
  void stop();

  // The root of the newest requested scan (empty before the first rebuild).
  std::filesystem::path root() const;

private:
  void scan(std::stop_token stop, std::uint64_t generation,
            const std::filesystem::path &root);

  // Greedy left-to-right subsequence alignment. Returns false when `query`
  // is not a subsequence of `path`; otherwise writes the score and fills
  // `hits` with the matched byte offsets. `hits` is scratch owned by the
  // caller and reused across paths, so a search does not allocate a vector
  // per candidate. ASCII case-folded; non-ASCII bytes compare exactly.
  static bool score_path(std::string_view path, std::string_view query,
                         std::vector<std::size_t> &hits, int *score);

  mutable std::mutex mutex_;
  // Published, immutable snapshot. Never mutated after publication: search
  // copies the pointer and can read it lock-free.
  std::shared_ptr<const std::vector<std::string>> index_;
  std::uint64_t generation_ = 0; // guarded by mutex_
  std::atomic<std::uint64_t> ready_{0};
  std::filesystem::path requested_root_; // guarded by mutex_
  // The root `index_`'s relative paths were collected under. Compared with
  // requested_root_ in search(): a mismatch means a root change is still
  // scanning, so the published paths must not be joined to the new root.
  std::filesystem::path published_root_; // guarded by mutex_
  std::jthread worker_;
};

} // namespace otter::file

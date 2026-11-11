#include "file/fuzzy.h"

#include <algorithm>
#include <iterator>
#include <optional>
#include <system_error>
#include <utility>

namespace otter::file {

namespace {

namespace fs = std::filesystem;

// Same rule as the sidebar tree: hide dot-names and prune these build/VCS
// directories with their subtrees. The cap keeps a pathological tree from
// unbounded index memory.
constexpr std::string_view kIgnoredNames[] = {".git", "node_modules", "target",
                                              "build"};
constexpr std::size_t kMaxFiles = 100000;

bool is_ignored_name(std::string_view name) {
  return std::find(std::begin(kIgnoredNames), std::end(kIgnoredNames), name) !=
         std::end(kIgnoredNames);
}

// ASCII-only case folding; non-ASCII bytes compare exactly. Fuzzy matching
// is intentionally byte-oriented (UTF-8 bytes), so a CJK query still matches
// the same bytes it was typed as and its positions stay byte offsets.
constexpr unsigned char ascii_lower(unsigned char c) {
  return (c >= 'A' && c <= 'Z') ? static_cast<unsigned char>(c + 32) : c;
}

bool is_boundary(char c) {
  return c == '/' || c == '_' || c == '-' || c == '.';
}

bool starts_with_fold(std::string_view text, std::string_view prefix) {
  if (prefix.size() > text.size())
    return false;
  for (std::size_t i = 0; i < prefix.size(); ++i) {
    if (ascii_lower(static_cast<unsigned char>(text[i])) !=
        ascii_lower(static_cast<unsigned char>(prefix[i])))
      return false;
  }
  return true;
}

// path::string() can throw std::system_error on Windows for names that are
// not representable in the active code page. The finder promises no
// exceptions escape, so such an entry is skipped rather than propagated
// The narrow name is used only for the hidden/ignore checks ('.' and the
// ASCII ignore list), so it must be UTF-8, not the ANSI code page: on Windows
// path::string() throws for a name the code page cannot represent, which used
// to drop every non-ASCII file from the index.
std::optional<std::string> filename_narrow(const fs::path &path) {
  try {
    const std::u8string u8 = path.filename().u8string();
    return std::string(reinterpret_cast<const char *>(u8.data()), u8.size());
  } catch (const std::system_error &) {
    return std::nullopt;
  }
}

// Store the relative path as UTF-8 bytes with generic ('/') separators, so
// the index and the boundary scoring are platform-neutral. u8string() is
// used instead of string(): the latter throws on Windows for a name the
// narrow code page cannot represent.
std::string to_utf8_generic(const fs::path &path) {
  try {
    const std::u8string u8 = path.generic_u8string();
    return std::string(reinterpret_cast<const char *>(u8.data()), u8.size());
  } catch (const std::system_error &) {
    return {};
  }
}

} // namespace

Fuzzy_finder::~Fuzzy_finder() { stop(); }

void Fuzzy_finder::rebuild_index(const std::filesystem::path &root) {
  std::uint64_t generation = 0;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    generation = ++generation_;
    requested_root_ = root;
  }
  // Stop and join the previous scan BEFORE starting the new one. The join
  // must not hold mutex_: the outgoing worker takes it to publish, so a join
  // under the lock would deadlock. stop() only joins, so the lock above is
  // already released by here.
  stop();
  worker_ = std::jthread([this, generation, root](std::stop_token stop) {
    scan(stop, generation, root);
  });
}

std::uint64_t Fuzzy_finder::index_ready() const noexcept {
  return ready_.load(std::memory_order_acquire);
}

bool Fuzzy_finder::has_index() const noexcept { return index_ready() != 0; }

bool Fuzzy_finder::building() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return generation_ != ready_.load(std::memory_order_acquire);
}

std::size_t Fuzzy_finder::index_size() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return index_ ? index_->size() : 0;
}

std::filesystem::path Fuzzy_finder::root() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return requested_root_;
}

std::vector<Fuzzy_match> Fuzzy_finder::search(std::string_view query,
                                              std::size_t max_results,
                                              bool want_positions) const {
  std::shared_ptr<const std::vector<std::string>> snapshot;
  std::filesystem::path requested;
  std::filesystem::path published;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    snapshot = index_; // a pointer copy, never the data
    requested = requested_root_;
    published = published_root_;
  }
  std::vector<Fuzzy_match> matches;
  // A scan for a NEW root is still running: snapshot holds the old root's
  // relative paths, and accepting one would join it to the new root and open
  // the wrong file. Serve nothing until that scan publishes.
  if (!snapshot || published != requested)
    return matches;
  if (query.empty()) {
    const std::size_t count = std::min(max_results, snapshot->size());
    matches.reserve(count);
    for (std::size_t i = 0; i < count; ++i)
      matches.push_back(Fuzzy_match{(*snapshot)[i], 0, {}});
    return matches;
  }
  if (max_results == 0)
    return matches;

  const std::vector<std::string> &paths = *snapshot;
  // Score every candidate into a bounded top-K heap. `hits` is scratch reused
  // across candidates, so the per-keystroke pass allocates no per-path vector;
  // only the K winners build a Fuzzy_match (and re-derive their positions).
  // Iterating in index order (paths are sorted) plus a strict "better" test
  // makes tie handling at the cutoff deterministic: the path-smaller entry
  // survives, matching the final sort's path-ascending tie-break.
  std::vector<std::size_t> hits;
  hits.reserve(query.size());
  struct Scored {
    int score;
    std::size_t index;
  };
  const auto better = [&paths](const Scored &a, const Scored &b) {
    if (a.score != b.score)
      return a.score > b.score;
    return paths[a.index] < paths[b.index];
  };
  const auto worse = [&better](const Scored &a, const Scored &b) {
    return better(b, a);
  };
  std::vector<Scored> heap;
  heap.reserve(std::min(snapshot->size(), max_results));
  for (std::size_t i = 0; i < paths.size(); ++i) {
    int score = 0;
    if (!score_path(paths[i], query, hits, &score))
      continue;
    const Scored candidate{score, i};
    if (heap.size() < max_results) {
      heap.push_back(candidate);
      std::push_heap(heap.begin(), heap.end(), worse);
    } else if (better(candidate, heap.front())) {
      // The heap's front is the worst kept candidate: replace it.
      std::pop_heap(heap.begin(), heap.end(), worse);
      heap.back() = candidate;
      std::push_heap(heap.begin(), heap.end(), worse);
    }
  }
  std::sort(heap.begin(), heap.end(), better);

  matches.reserve(heap.size());
  for (const Scored &scored : heap) {
    const std::string &path = paths[scored.index];
    if (!want_positions) {
      // The popup renders plain paths: skip the alignment pass (and its
      // allocation) that only exists to recover match offsets.
      matches.push_back(Fuzzy_match{path, scored.score, {}});
      continue;
    }
    int ignored = 0;
    // Re-run the cheap alignment for the survivors to recover the matched
    // byte offsets; the filter pass only needed the score.
    score_path(path, query, hits, &ignored);
    matches.push_back(Fuzzy_match{path, scored.score, hits});
  }
  return matches;
}

void Fuzzy_finder::stop() {
  worker_.request_stop();
  if (worker_.joinable())
    worker_.join();
}

void Fuzzy_finder::scan(std::stop_token stop, std::uint64_t generation,
                        const std::filesystem::path &root) {
  std::vector<std::string> paths;
  // A throw here (allocation failure, a throwing directory_iterator step)
  // must not escape the jthread entry point: escaping calls std::terminate.
  // Bail out and leave the previous snapshot published instead.
  try {
    paths.reserve(1024);
    std::error_code ec;
    std::filesystem::recursive_directory_iterator it(
        root, std::filesystem::directory_options::skip_permission_denied, ec);
    const std::filesystem::recursive_directory_iterator end;
    while (!ec && it != end) {
      if (stop.stop_requested())
        return; // the join in rebuild_index/destructor waits on this
      const std::filesystem::directory_entry &entry = *it;
      const std::optional<std::string> name = filename_narrow(entry.path());
      if (!name) {
        it.increment(ec);
        continue;
      }
      const bool hidden = !name->empty() && (*name)[0] == '.';
      if (hidden || is_ignored_name(*name)) {
        // Prune the subtree, not just the entry: .git and node_modules contain
        // thousands of files that must never enter the index.
        std::error_code type_ec;
        if (entry.is_directory(type_ec) && !type_ec)
          it.disable_recursion_pending();
        // Check just before the (possibly slow) step so a join is not stuck
        // behind a large directory listing.
        if (stop.stop_requested())
          return;
        it.increment(ec);
        continue;
      }
      std::error_code file_ec;
      if (entry.is_regular_file(file_ec) && !file_ec) {
        const std::filesystem::path rel = entry.path().lexically_relative(root);
        std::string stored = rel.empty() ? std::string() : to_utf8_generic(rel);
        if (!stored.empty()) {
          paths.push_back(std::move(stored));
          if (paths.size() >= kMaxFiles)
            break; // cap keeps the index (and its memory) bounded
        }
      }
      if (stop.stop_requested())
        return;
      it.increment(ec);
    }
    // A read error ends the walk; the entries collected so far are still a
    // valid partial index, so publish them instead of discarding the scan.
    // Sorting here makes the index order deterministic (the empty query
    // returns it verbatim).
    std::sort(paths.begin(), paths.end());
    std::lock_guard<std::mutex> lock(mutex_);
    if (generation_ != generation)
      return; // a newer rebuild owns the slot: never publish stale results
    auto next =
        std::make_shared<const std::vector<std::string>>(std::move(paths));
    index_.swap(next);
    published_root_ = root;
    ready_.store(generation, std::memory_order_release);
  } catch (...) {
    return;
  }
}

bool score_name(std::string_view name, std::string_view query,
                std::vector<std::size_t> *positions, int *score) {
  if (query.empty()) {
    // Universe match, score 0: the caller keeps its own ordering.
    if (positions != nullptr)
      positions->clear();
    if (score != nullptr)
      *score = 0;
    return true;
  }
  // Greedy: consume each query byte at its first case-insensitive
  // occurrence. Missing one means the query is not a subsequence.
  std::vector<std::size_t> hits;
  std::size_t p = 0;
  for (std::size_t q = 0; q < query.size(); ++q) {
    const unsigned char wanted =
        ascii_lower(static_cast<unsigned char>(query[q]));
    while (p < name.size() &&
           ascii_lower(static_cast<unsigned char>(name[p])) != wanted)
      ++p;
    if (p >= name.size())
      return false;
    hits.push_back(p);
    ++p;
  }

  int total = static_cast<int>(hits.size()) * 16;
  int run = 0;
  for (std::size_t i = 0; i < hits.size(); ++i) {
    const std::size_t at = hits[i];
    if (i > 0 && at == hits[i - 1] + 1) {
      ++run;
      total += 12 * std::min(run, 6); // consecutive characters are strongest
    } else {
      run = 0;
    }
    if (at == 0 || is_boundary(name[at - 1]))
      total += 24; // word/path boundary start
    if (name[at] == query[i])
      total += 6; // case-exact beat case-folded
  }
  total -= static_cast<int>(std::min<std::size_t>(hits.front(), 40));
  total -= static_cast<int>(name.size() / 32); // long names rank lower
  const std::size_t slash = name.rfind('/');
  const std::string_view basename =
      slash == std::string_view::npos ? name : name.substr(slash + 1);
  if (starts_with_fold(basename, query))
    total += 60; // basename prefix is what a file search usually means
  if (starts_with_fold(name, query))
    total += 40;
  if (positions != nullptr)
    *positions = std::move(hits);
  if (score != nullptr)
    *score = total;
  return true;
}

bool Fuzzy_finder::score_path(std::string_view path, std::string_view query,
                              std::vector<std::size_t> &hits, int *score) {
  return score_name(path, query, &hits, score);
}

} // namespace otter::file

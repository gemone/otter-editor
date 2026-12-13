// The diff split view (phase 18, V3b). `open_diff` validates and queues a
// unified-diff read; the service tick then fetches both side texts (git show
// or a direct worktree read), builds a row split with one generated
// read-only tab per side, and records the pair. The pair lives until one of
// its tabs closes; a second `open_diff` for the same range re-focuses it.
//
// Every stage runs on the main thread: the client's worker only settles its
// slot, and this module reads that slot from service_diff_jobs(). Scroll
// synchronization maps the focused side's anchor through the parsed diff
// (git/diff_map.h) and hands it to the sibling pane.

#include "app/app.h"

#include "file/file.h"
#include "git/cache.h"
#include "git/client.h"
#include "git/diff_map.h"
#include "platform/config.h"
#include "platform/path.h"
#include "ui/editor_view.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <fstream>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace otter::app {
namespace {

// The runner's capture cap: a side above it fails closed instead of showing
// a silently truncated prefix.
constexpr std::size_t kDiffSideCap = 8 * 1024 * 1024;

bool worktree_range(git::Diff_range range) {
  return range == git::Diff_range::worktree_vs_index ||
         range == git::Diff_range::worktree_vs_head;
}

// The exact side labels the split tabs carry: the pre-image and the
// post-image name of the comparison.
std::string old_label(git::Diff_range range, const std::string &a) {
  switch (range) {
  case git::Diff_range::worktree_vs_index:
    return "index";
  case git::Diff_range::index_vs_head:
  case git::Diff_range::worktree_vs_head:
    return "HEAD";
  case git::Diff_range::commit_range:
    return a.substr(0, 7);
  }
  return {};
}

std::string new_label(git::Diff_range range, const std::string &b) {
  switch (range) {
  case git::Diff_range::worktree_vs_index:
  case git::Diff_range::worktree_vs_head:
    return "worktree";
  case git::Diff_range::index_vs_head:
    return "index";
  case git::Diff_range::commit_range:
    return b.substr(0, 7);
  }
  return {};
}

std::string side_name(const char *prefix, const std::string &path,
                      const std::string &label) {
  return std::string(prefix) + path + " (" + label + ")";
}

// The `git show <rev>:<path>` spec: an empty revision is the index (`:path`).
std::string show_spec(const std::string &rev, const std::string &path) {
  return rev.empty() ? ":" + path : rev + ":" + path;
}

struct Side_poll {
  bool pending = false;
  bool ok = false;
  bool truncated = false;
  std::string text;
  std::string error;
};

// Reads one settled raw slot on the main thread. The slot is moved out of
// because the build never reads it again.
Side_poll poll_git_side(const std::shared_ptr<git::Git_slot> &slot) {
  Side_poll out;
  if (!slot) {
    out.ok = true;
    return out;
  }
  std::lock_guard lock(slot->mutex);
  if (!slot->done) {
    out.pending = true;
    return out;
  }
  if (slot->cancelled) {
    out.error = "cancelled";
    return out;
  }
  if (slot->no_repo) {
    out.error = "not a git repository";
    return out;
  }
  if (slot->failed) {
    out.error = slot->error.empty() ? "git show failed" : slot->error;
    out.truncated = out.error.find("truncated") != std::string::npos;
    return out;
  }
  out.ok = true;
  out.text = std::move(slot->out);
  return out;
}

// One settled index-blob read for the buffer form. Unlike a git-write slot,
// an empty `out` is a valid (empty) index file, so success carries the bytes
// verbatim instead of treating emptiness as a missing side.
struct Blob_poll {
  bool pending = false;
  bool ok = false;
  bool cancelled = false;
  bool no_repo = false;
  std::string error;
  std::string text;
};

Blob_poll poll_blob(const std::shared_ptr<git::Blob_slot> &slot) {
  Blob_poll out;
  if (!slot) {
    out.ok = true;
    return out;
  }
  std::lock_guard lock(slot->mutex);
  if (!slot->done) {
    out.pending = true;
    return out;
  }
  out.cancelled = slot->cancelled;
  out.no_repo = slot->no_repo;
  if (out.cancelled) {
    out.error = "cancelled";
    return out;
  }
  if (out.no_repo) {
    out.error = "not a git repository";
    return out;
  }
  if (slot->failed) {
    out.error = slot->error.empty() ? "git show failed" : slot->error;
    return out;
  }
  out.ok = true;
  out.text = std::move(slot->out);
  return out;
}

// A caller-owned temp file under the cache dir holding `bytes` verbatim
// (binary-safe). An empty `bytes` is the untracked comparison's empty side;
// the buffer form writes its snapshot and the index blob to two of these.
// service_diff_jobs removes every queued build's temps (an aborted quit may
// leave one file behind, which the startup sweep does not target — harmless,
// but the buffer bytes are only ever there until the pair is built).
std::filesystem::path make_diff_temp(std::string_view bytes) {
  const std::filesystem::path cache = platform::cache_dir();
  if (cache.empty())
    return {};
  const std::filesystem::path dir = cache / "git-diff";
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  if (ec)
    return {};
  static std::atomic<std::uint64_t> sequence{0};
  const auto stamp =
      std::chrono::steady_clock::now().time_since_epoch().count();
  const std::filesystem::path file =
      dir / ("diff-" + std::to_string(stamp) + "-" +
             std::to_string(sequence.fetch_add(1)) + ".tmp");
  std::ofstream out(file, std::ios::binary | std::ios::trunc);
  if (!out.good()) {
    std::filesystem::remove(file, ec);
    return {};
  }
  if (!bytes.empty())
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  out.close();
  if (!out.good()) {
    std::filesystem::remove(file, ec);
    return {};
  }
  return file;
}

void remove_temp_paths(std::vector<std::string> &paths) {
  for (const std::string &path : paths) {
    if (path.empty())
      continue;
    std::error_code ec;
    std::filesystem::remove(platform::path_from_utf8(path), ec);
  }
  paths.clear();
}

// EXT19's in-process identity of one snapshot: a 64-bit FNV-1a over the
// bytes with the size folded in, so two lengths always differ and a stable
// snapshot reuses its pair.
std::uint64_t buffer_content_key(std::string_view text) {
  std::uint64_t hash = 1469598103934665603ULL;
  for (const unsigned char c : text) {
    hash ^= c;
    hash *= 1099511628211ULL;
  }
  hash ^= static_cast<std::uint64_t>(text.size()) + 0x9e3779b97f4a7c15ULL;
  hash *= 1099511628211ULL;
  return hash;
}

} // namespace

bool App::open_diff(std::string path, git::Diff_range range, std::string a,
                    std::string b) {
  return open_diff_impl(std::move(path), range, std::move(a), std::move(b),
                        /*untracked=*/false);
}

bool App::open_diff_untracked(std::string path) {
  return open_diff_impl(std::move(path), git::Diff_range::worktree_vs_index,
                        std::string{}, std::string{}, /*untracked=*/true);
}

bool App::open_diff_impl(std::string path, git::Diff_range range, std::string a,
                         std::string b, bool untracked) {
  if (path.empty() || path.find('\0') != std::string::npos) {
    status_notice_ = "No file path";
    return false;
  }
  if (range == git::Diff_range::commit_range && (a.empty() || b.empty())) {
    status_notice_ = "A commit range needs two revisions";
    return false;
  }
  git::Client *client = git_client();
  git::State_cache *cache = git_cache();
  if (client == nullptr || cache == nullptr || !cache->root()) {
    status_notice_ = "Not a git repository";
    return false;
  }
  // Prune first: a half-dead pair's surviving side is retired there, so a
  // rebuild reuses the pane without stacking another stale snapshot.
  prune_diff_pairs();
  // EXT19: an explicit disk request supersedes a buffer-generated pane for
  // the same worktree view (after a save, the disk is the current answer).
  if (range == git::Diff_range::worktree_vs_index)
    retire_buffer_diff(path, /*buffer_only=*/true);
  // A live pair for the identical request is re-focused, never duplicated.
  // A buffer-generated pair is not this request's answer: its bytes are a
  // snapshot, not the disk.
  for (const Diff_pair &pair : diff_pairs_) {
    if (pair.path == path && pair.range == range && pair.a == a &&
        pair.b == b && pair.untracked == untracked && !pair.from_buffer &&
        reuse_diff_pair(pair)) {
      return true;
    }
  }
  // An identical request already in flight (the diff or a side fetch still
  // pending) must not queue a second build: that would open a duplicate
  // split when both settle. A build from an older generation is about to
  // be dropped, so it never answers the new request. A buffer build is a
  // different comparison and never dedupes against this one.
  for (const Diff_build &build : diff_builds_)
    if (build.path == path && build.range == range && build.a == a &&
        build.b == b && build.untracked == untracked && !build.from_buffer &&
        build.generation == cache->generation())
      return true;

  Diff_build build;
  build.id = next_diff_id_++;
  build.path = std::move(path);
  build.range = range;
  build.a = std::move(a);
  build.b = std::move(b);
  build.generation = cache->generation();
  build.untracked = untracked;

  git::Diff_request request;
  if (untracked) {
    // `git diff` has no index side for a file git does not know: compare an
    // empty temp file against the worktree path with --no-index (exit 1
    // means "there are differences", which the client treats as success).
    const std::filesystem::path temp = make_diff_temp(std::string_view{});
    if (temp.empty()) {
      status_notice_ = "Cannot read the diff";
      return false;
    }
    // The client's request takes the path's narrow spelling (the std::string
    // member keeps the temp removable; std::filesystem::path does not
    // convert to std::string on MSVC).
    build.temp_paths.push_back(platform::path_to_utf8(temp));
    request = client->request_diff_no_index(*cache->root(),
                                            build.temp_paths.back(),
                                            build.path);
  } else {
    request = client->request_diff(*cache->root(), range, build.path, build.a,
                                   build.b);
  }
  if (request.slot == nullptr || request.id == 0) {
    remove_temp_paths(build.temp_paths);
    status_notice_ = "Cannot read the diff";
    return false;
  }
  build.diff_slot = std::move(request.slot);
  diff_builds_.push_back(std::move(build));
  return true;
}

bool App::open_buffer_diff(std::string path) {
  git::Client *client = git_client();
  git::State_cache *cache = git_cache();
  if (client == nullptr || cache == nullptr || !cache->root())
    return false;
  if (path.empty() || path.find('\0') != std::string::npos)
    return false; // the disk form reports the invalid path

  const std::filesystem::path file =
      *cache->root() / platform::path_from_utf8(path);
  Tab *tab = find_tab_by_path(platform::path_to_utf8(file));
  if (tab == nullptr || !tab->doc.modified())
    return false; // no dirty buffer: the disk diff is the answer
  // Every diff side is bounded: a streaming or oversized document would
  // copy/snapshot gigabytes on the UI thread, so it keeps the disk diff.
  if (tab->doc.streaming() || tab->doc.byte_length() > kDiffSideCap)
    return false;

  std::string snapshot =
      tab->doc.text_in_range(0, tab->doc.byte_length());
  const std::uint64_t key = buffer_content_key(snapshot);
  const std::uint64_t generation = cache->generation();
  constexpr git::Diff_range kRange = git::Diff_range::worktree_vs_index;

  prune_diff_pairs();
  // A live pair of the SAME snapshot re-focuses; a later edit's bytes never
  // answer as if they were current (and must not leave the stale pane up).
  for (const Diff_pair &pair : diff_pairs_) {
    if (pair.from_buffer && pair.path == path && pair.range == kRange &&
        pair.generation == generation && pair.buffer_key == key &&
        reuse_diff_pair(pair))
      return true;
  }
  // An identical snapshot already in flight rides that build.
  for (const Diff_build &build : diff_builds_)
    if (build.from_buffer && build.path == path && build.range == kRange &&
        build.generation == generation && build.buffer_key == key)
      return true;

  // Queue the snapshot temp and the index read BEFORE retiring the old
  // state: a synchronous failure leaves the previous pair alive and lets the
  // caller fall back to the disk diff.
  const std::filesystem::path buffer_temp = make_diff_temp(snapshot);
  if (buffer_temp.empty())
    return false;
  git::Blob_request request = client->request_index_blob(*cache->root(), path);
  if (request.slot == nullptr || request.id == 0) {
    std::error_code ec;
    std::filesystem::remove(buffer_temp, ec);
    return false;
  }

  // A different snapshot supersedes any older view of the same path and
  // range, live or in flight: the new pair must be the only pane for it.
  retire_buffer_diff(path);

  Diff_build build;
  build.id = next_diff_id_++;
  build.path = std::move(path);
  build.range = kRange;
  build.generation = generation;
  build.from_buffer = true;
  build.buffer_key = key;
  build.buffer_text = std::move(snapshot);
  build.temp_paths.push_back(platform::path_to_utf8(buffer_temp));
  build.blob_slot = std::move(request.slot);
  diff_builds_.push_back(std::move(build));
  return true;
}

void App::retire_buffer_diff(const std::string &path, bool buffer_only) {
  // Collect the side tabs first: teardown_tab runs user hooks, and a hook
  // may call back into the pair vectors.
  const auto matches = [&](const Diff_pair &pair) {
    return pair.path == path &&
           pair.range == git::Diff_range::worktree_vs_index &&
           (!buffer_only || pair.from_buffer);
  };
  std::vector<std::uint64_t> retiring;
  for (auto it = diff_pairs_.begin(); it != diff_pairs_.end();) {
    if (matches(*it)) {
      retiring.push_back(it->left_tab);
      retiring.push_back(it->right_tab);
      it = diff_pairs_.erase(it);
    } else {
      ++it;
    }
  }
  // Retire the builds (and their temps) BEFORE the tab hooks run: a hook
  // may queue a fresh diff for the same path, and that new build must not be
  // erased by this sweep.
  for (auto it = diff_builds_.begin(); it != diff_builds_.end();) {
    if ((!buffer_only || it->from_buffer) && it->path == path &&
        it->range == git::Diff_range::worktree_vs_index) {
      remove_temp_paths(it->temp_paths);
      it = diff_builds_.erase(it);
    } else {
      ++it;
    }
  }
  for (const std::uint64_t id : retiring)
    if (find_tab_by_id(id) != nullptr)
      static_cast<void>(teardown_tab(id));
}

void App::clear_diff_temp_files() {
  for (Diff_build &build : diff_builds_)
    remove_temp_paths(build.temp_paths);
  diff_builds_.clear();
}

std::size_t App::diff_pair_count() {
  prune_diff_pairs();
  return diff_pairs_.size();
}

bool App::service_diff_jobs() {
  if (diff_builds_.empty())
    return false;
  // Pick one build with a settled stage. Building a pair opens tabs and
  // fires hooks (which may queue another diff), so a local moved-out copy
  // keeps this pass independent of vector reallocation.
  std::size_t pick = diff_builds_.size();
  for (std::size_t i = 0; i < diff_builds_.size(); ++i) {
    Diff_build &build = diff_builds_[i];
    if (!build.diff_settled) {
      // The buffer form reads the index blob first; the no-index diff starts
      // only once that read settled.
      if (build.blob_slot && !build.blob_settled) {
        std::lock_guard lock(build.blob_slot->mutex);
        if (build.blob_slot->done) {
          pick = i;
          break;
        }
        continue;
      }
      if (build.diff_slot) {
        std::lock_guard lock(build.diff_slot->mutex);
        if (build.diff_slot->done) {
          pick = i;
          break;
        }
      }
      continue;
    }
    if (build.old_slot && !build.old_ready) {
      std::lock_guard lock(build.old_slot->mutex);
      if (build.old_slot->done) {
        pick = i;
        break;
      }
    }
    if (build.new_slot && !build.new_ready) {
      std::lock_guard lock(build.new_slot->mutex);
      if (build.new_slot->done) {
        pick = i;
        break;
      }
    }
  }
  if (pick == diff_builds_.size())
    return false;
  Diff_build build = std::move(diff_builds_[pick]);
  diff_builds_.erase(diff_builds_.begin() +
                     static_cast<std::ptrdiff_t>(pick));

  // Every stage re-checks the workspace: a switch while the diff or a side
  // fetch was pending must drop the build, never open the old repository's
  // side texts in the new workspace.
  if (git_cache_ == nullptr || !git_cache_->root() ||
      build.generation != git_cache_->generation()) {
    // The stale build went away; every temp it owned goes with it.
    remove_temp_paths(build.temp_paths);
    return true;
  }

  bool keep = true;
  bool acted = false;
  bool fallback_to_disk = false;
  if (!build.diff_settled && build.blob_slot && !build.blob_settled) {
    // EXT19 stage one: the index blob. On a read failure the disk diff is
    // still available, so the build falls back to it instead of erroring.
    acted = true;
    Blob_poll blob = poll_blob(build.blob_slot);
    if (blob.pending) {
      diff_builds_.push_back(std::move(build));
      return acted;
    }
    build.blob_settled = true;
    if (blob.cancelled) {
      keep = false;
    } else if (blob.no_repo) {
      status_notice_ = "Not a git repository";
      keep = false;
    } else if (!blob.ok) {
      fallback_to_disk = true;
      keep = false;
    } else {
      build.index_text = std::move(blob.text);
      // The snapshot temp must exist before a second temp is written; a
      // missing one means the build is already unusable.
      if (build.temp_paths.empty()) {
        fallback_to_disk = true;
        keep = false;
      } else {
        const std::filesystem::path index_temp =
            make_diff_temp(build.index_text);
        if (index_temp.empty()) {
          fallback_to_disk = true;
          keep = false;
        } else {
          // Old = index blob, new = the buffer snapshot (the first temp).
          build.temp_paths.push_back(platform::path_to_utf8(index_temp));
          git::Client *client = git_client();
          git::Diff_request request =
              client != nullptr
                  ? client->request_diff_no_index(*git_cache_->root(),
                                                  build.temp_paths.back(),
                                                  build.temp_paths.front())
                  : git::Diff_request{};
          if (request.slot == nullptr || request.id == 0) {
            fallback_to_disk = true;
            keep = false;
          } else {
            build.diff_slot = std::move(request.slot);
            diff_builds_.push_back(std::move(build));
            return true;
          }
        }
      }
    }
  } else if (!build.diff_settled) {
    acted = true; // every path below settles, fails or drops the build
    std::optional<git::File_diff> diff;
    bool cancelled = false;
    bool no_repo = false;
    bool failed = false;
    std::string error;
    {
      std::lock_guard lock(build.diff_slot->mutex);
      cancelled = build.diff_slot->cancelled;
      no_repo = build.diff_slot->no_repo;
      failed = build.diff_slot->failed;
      error = build.diff_slot->error;
      diff = std::move(build.diff_slot->diff);
    }
    // The temp files have done their job once the diff settled, whatever
    // the outcome (an untracked empty side, or the buffer/index pair).
    remove_temp_paths(build.temp_paths);
    if (cancelled ||
        (git_cache_ != nullptr && build.generation != git_cache_->generation())) {
      keep = false;
    } else if (no_repo) {
      status_notice_ = "Not a git repository";
      keep = false;
    } else if (failed) {
      status_notice_ = error.empty() ? "git diff failed" : error;
      keep = false;
    } else if (!diff) {
      status_notice_ = "No changes: " + build.path;
      keep = false;
    } else if (diff->binary) {
      status_notice_ = "Binary file: " + build.path;
      keep = false;
    } else {
      // The no-index diff names the temp as its old side; the pair's own
      // sides come from the form (empty for untracked; index/buffer for the
      // buffer form; the header paths for a range diff).
      build.old_path = build.untracked ? std::string{} : diff->old_path;
      build.new_path = build.untracked ? build.path : diff->new_path;
      build.diff = std::move(*diff);
      build.diff_settled = true;
      if (build.from_buffer) {
        // Both sides are already in hand: old = the index blob, new = the
        // snapshot. No side fetch runs for this form.
        build.old_path = build.path;
        build.new_path = build.path;
        build.old_text = std::move(build.index_text);
        build.new_text = std::move(build.buffer_text);
        build.old_ready = true;
        build.new_ready = true;
        keep = true;
      } else {
        keep = start_diff_side_fetches(build);
      }
    }
  }

  if (keep && build.diff_settled) {
    if (build.old_slot && !build.old_ready) {
      Side_poll side = poll_git_side(build.old_slot);
      if (side.pending) {
        diff_builds_.push_back(std::move(build));
        return acted;
      }
      if (!side.ok) {
        status_notice_ =
            side.truncated ? "Diff too large: " + build.path : side.error;
        keep = false;
      } else {
        build.old_text = std::move(side.text);
        build.old_ready = true;
        acted = true;
      }
    }
    if (keep && build.new_slot && !build.new_ready) {
      Side_poll side = poll_git_side(build.new_slot);
      if (side.pending) {
        diff_builds_.push_back(std::move(build));
        return acted;
      }
      if (!side.ok) {
        status_notice_ =
            side.truncated ? "Diff too large: " + build.path : side.error;
        keep = false;
      } else {
        build.new_text = std::move(side.text);
        build.new_ready = true;
        acted = true;
      }
    }
  }

  if (keep && build.diff_settled && build.old_ready && build.new_ready) {
    static_cast<void>(build_diff_pair(build));
    keep = false;
  }
  if (!keep)
    remove_temp_paths(build.temp_paths);
  if (!keep && fallback_to_disk)
    static_cast<void>(open_diff(std::move(build.path), build.range));
  if (keep)
    diff_builds_.push_back(std::move(build));
  return true; // built a pair or dropped the build with a notice
}

bool App::start_diff_side_fetches(Diff_build &build) {
  git::Client *client = git_client();
  if (client == nullptr || git_cache_ == nullptr || !git_cache_->root()) {
    status_notice_ = "Not a git repository";
    return false;
  }
  const std::filesystem::path root = *git_cache_->root();

  // Old side.
  if (build.old_path.empty()) {
    build.old_ready = true;
  } else {
    std::string rev;
    switch (build.range) {
    case git::Diff_range::worktree_vs_index:
      rev.clear(); // the index spec
      break;
    case git::Diff_range::index_vs_head:
    case git::Diff_range::worktree_vs_head:
      rev = "HEAD";
      break;
    case git::Diff_range::commit_range:
      rev = build.a;
      break;
    }
    git::Git_request request =
        client->request_raw(root, {"show", show_spec(rev, build.old_path)});
    if (request.slot == nullptr) {
      status_notice_ = "Cannot read the old side";
      return false;
    }
    build.old_slot = std::move(request.slot);
  }

  // New side.
  if (build.new_path.empty()) {
    build.new_ready = true;
  } else if (worktree_range(build.range)) {
    const std::filesystem::path file =
        root / platform::path_from_utf8(build.new_path);
    std::error_code ec;
    const auto size = std::filesystem::file_size(file, ec);
    if (ec) {
      status_notice_ =
          "Cannot read '" + platform::path_to_utf8(file) + "': " + ec.message();
      return false;
    }
    if (size > kDiffSideCap) {
      status_notice_ = "Diff too large: " + build.path;
      return false;
    }
    auto content = file::read_all(platform::path_to_utf8(file));
    if (!content) {
      status_notice_ = file::message(content.error());
      return false;
    }
    if (content->size() > kDiffSideCap) {
      status_notice_ = "Diff too large: " + build.path;
      return false;
    }
    build.new_text = std::move(*content);
    build.new_ready = true;
  } else {
    std::string rev;
    switch (build.range) {
    case git::Diff_range::index_vs_head:
      rev.clear(); // the index spec
      break;
    case git::Diff_range::commit_range:
      rev = build.b;
      break;
    case git::Diff_range::worktree_vs_index:
    case git::Diff_range::worktree_vs_head:
      break;
    }
    git::Git_request request =
        client->request_raw(root, {"show", show_spec(rev, build.new_path)});
    if (request.slot == nullptr) {
      status_notice_ = "Cannot read the new side";
      return false;
    }
    build.new_slot = std::move(request.slot);
  }
  return true;
}

bool App::build_diff_pair(Diff_build &build) {
  Editor_pane *left = focused_editor_pane();
  if (left == nullptr) {
    status_notice_ = "No editor pane";
    return false;
  }
  const std::string left_id = left->id;
  // The right side returns to the pane the last pair used while that pane
  // still exists: closing one side and reopening must not nest another
  // split (repeated cycles would hit the pane/depth caps and orphan
  // generated tabs).
  Editor_pane *right = nullptr;
  bool created_split = false;
  if (!diff_right_pane_.empty() && diff_right_pane_ != left_id) {
    for (const auto &pane : editor_panes_)
      if (pane->id == diff_right_pane_)
        right = pane.get();
    if (right != nullptr && !focus_manager_.set_focus(right->id))
      right = nullptr;
  }
  if (right == nullptr) {
    const std::size_t before = editor_panes_.size();
    // Row split (side by side); focus lands in the new right pane. Both side
    // tabs open AFTER the split, so the user's tab is carried, never
    // replaced.
    split_editor_pane(ui::Split_direction::row);
    if (editor_panes_.size() <= before)
      return false; // refused; split_editor_pane set the notice
    right = focused_editor_pane();
    if (right == nullptr || right->id == left_id) {
      status_notice_ = "Cannot split this editor pane";
      return false;
    }
    created_split = true;
    diff_right_pane_ = right->id;
  }
  const std::string right_id = right->id;

  // A refusal must not leave a half-built pair: the side tab opened in THIS
  // build is destroyed, and a split created in THIS build is collapsed
  // (its only other tab is the carried user tab, still held by the left
  // pane). A pane reused from an earlier pair is never closed — it may
  // hold clean user tabs of its own.
  std::uint64_t opened_side = 0;
  const auto abandon = [&]() {
    if (opened_side != 0)
      static_cast<void>(teardown_tab(opened_side));
    if (created_split && focus_manager_.set_focus(right_id))
      close_focused_editor_pane();
    return false;
  };

  const std::string left_name =
      side_name("a/", build.old_path, old_label(build.range, build.a));
  const std::string right_name =
      side_name("b/", build.new_path, new_label(build.range, build.b));

  // Right side first (focus is already there), then the left pane.
  if (!open_buffer_text(right_name, std::move(build.new_text), true)) {
    status_notice_ = "Cannot open the diff side";
    return abandon();
  }
  opened_side = tab().id;
  const std::uint64_t right_tab = opened_side;
  if (!focus_manager_.set_focus(left_id) || focused_editor_pane() == nullptr ||
      focused_editor_pane()->id != left_id) {
    status_notice_ = "Cannot focus the diff pane";
    return abandon();
  }
  if (!open_buffer_text(left_name, std::move(build.old_text), true)) {
    status_notice_ = "Cannot open the diff side";
    return abandon();
  }
  const std::uint64_t left_tab = tab().id;

  Diff_pair pair;
  pair.left_tab = left_tab;
  pair.right_tab = right_tab;
  pair.left_pane = left_id;
  pair.right_pane = right_id;
  pair.path = build.path;
  pair.range = build.range;
  pair.a = build.a;
  pair.b = build.b;
  pair.generation = build.generation;
  pair.untracked = build.untracked;
  pair.from_buffer = build.from_buffer;
  pair.buffer_key = build.buffer_key;
  pair.diff = std::move(build.diff);
  diff_pairs_.push_back(std::move(pair));
  return true;
}

bool App::reuse_diff_pair(const Diff_pair &pair) {
  Editor_pane *left = nullptr;
  Editor_pane *right = nullptr;
  for (const auto &pane : editor_panes_) {
    if (pane->id == pair.left_pane)
      left = pane.get();
    else if (pane->id == pair.right_pane)
      right = pane.get();
  }
  if (left == nullptr || right == nullptr)
    return false;
  if (find_tab_by_id(pair.left_tab) == nullptr ||
      find_tab_by_id(pair.right_tab) == nullptr)
    return false;
  if (!left->tabs.holds_id(pair.left_tab) ||
      !right->tabs.holds_id(pair.right_tab))
    return false;
  // Activate each side tab, then leave focus on the left pane.
  if (focus_manager_.set_focus(right->id)) {
    const std::size_t index = right->tabs.index_of_id(pair.right_tab);
    if (index != Pane_tabs::npos && right->tabs.active != index)
      activate_tab(index);
  }
  if (!focus_manager_.set_focus(left->id))
    return false;
  const std::size_t index = left->tabs.index_of_id(pair.left_tab);
  if (index != Pane_tabs::npos && left->tabs.active != index)
    activate_tab(index);
  return true;
}

void App::prune_diff_pairs() {
  // A pair from another workspace generation shows the old repository's
  // bytes: it is not the current repository's view, so it never re-focuses
  // or sync-scrolls (its tabs stay open as standalone snapshots).
  const bool bound = git_cache_ != nullptr && bool(git_cache_->root());
  const std::uint64_t generation =
      git_cache_ != nullptr ? git_cache_->generation() : 0;
  const auto alive = [this](const std::string &pane_id,
                            std::uint64_t tab_id) {
    if (find_tab_by_id(tab_id) == nullptr)
      return false;
    for (const auto &pane : editor_panes_)
      if (pane->id == pane_id)
        return pane->tabs.holds_id(tab_id);
    return false;
  };
  // A half-dead pair (one side closed) leaves the other side's generated
  // tab behind; retiring it here keeps a rebuild from stacking stale
  // snapshots into the reused pane. The survivors are collected first —
  // teardown_tab runs user hooks, and a hook may call back in.
  std::vector<std::uint64_t> retiring;
  for (auto it = diff_pairs_.begin(); it != diff_pairs_.end();) {
    const bool left = alive(it->left_pane, it->left_tab);
    const bool right = alive(it->right_pane, it->right_tab);
    if (!bound || it->generation != generation) {
      it = diff_pairs_.erase(it); // stale workspace: keep both snapshots
      continue;
    }
    if (!left && !right) {
      it = diff_pairs_.erase(it);
      continue;
    }
    if (left && right) {
      ++it;
      continue;
    }
    retiring.push_back(left ? it->left_tab : it->right_tab);
    it = diff_pairs_.erase(it);
  }
  for (const std::uint64_t tab_id : retiring)
    static_cast<void>(teardown_tab(tab_id));
}

bool App::sync_diff_scroll() {
  Editor_pane *focused = focused_editor_pane();
  if (focused == nullptr || focused->tab() == nullptr)
    return false;
  const std::uint64_t tab_id = focused->tab()->id;
  for (const Diff_pair &pair : diff_pairs_) {
    bool from_old = false;
    std::uint64_t sibling_tab = 0;
    std::string sibling_pane_id;
    if (pair.left_pane == focused->id && pair.left_tab == tab_id) {
      from_old = true;
      sibling_tab = pair.right_tab;
      sibling_pane_id = pair.right_pane;
    } else if (pair.right_pane == focused->id && pair.right_tab == tab_id) {
      from_old = false;
      sibling_tab = pair.left_tab;
      sibling_pane_id = pair.left_pane;
    } else {
      continue;
    }
    Editor_pane *sibling = nullptr;
    for (const auto &pane : editor_panes_)
      if (pane->id == sibling_pane_id)
        sibling = pane.get();
    Tab *target = find_tab_by_id(sibling_tab);
    if (sibling == nullptr || target == nullptr ||
        sibling->tab() == nullptr || sibling->tab()->id != sibling_tab)
      continue;
    const editor::Visual_row anchor = focused->view->scroll_anchor();
    const std::int64_t target_lines =
        static_cast<std::int64_t>(target->doc.line_count());
    const std::int64_t mapped =
        git::map_line(pair.diff, from_old,
                      static_cast<std::int64_t>(anchor.line) + 1, target_lines);
    editor::Visual_row out;
    out.line = static_cast<std::size_t>(mapped > 0 ? mapped - 1 : 0);
    out.segment = 0;
    sibling->view->set_scroll_anchor(out);
    sibling->scroll_by_tab[sibling_tab] = out;
    return true;
  }
  return false;
}

} // namespace otter::app

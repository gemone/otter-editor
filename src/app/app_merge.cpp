// Merge view wiring (phase 18, G-V4): the conflict-marker faces the draw
// path paints, and the three Accept commands that replace one region as a
// single undo step and stage the file when its last conflict resolves.

#include "app/app.h"

#include "git/cache.h"
#include "git/client.h"
#include "git/merge_markers.h"
#include "git/status.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace otter::app {
namespace {

// Git reports paths as UTF-8 bytes; the narrow constructor would decode them
// through the Windows ANSI code page (the same shape git/presentation.cpp
// uses).
std::filesystem::path from_git_path(const std::string &raw) {
  std::u8string bytes;
  bytes.assign(reinterpret_cast<const char8_t *>(raw.data()), raw.size());
  return std::filesystem::path(bytes).lexically_normal();
}

std::filesystem::path canonical_or_lexical(const std::filesystem::path &path) {
  std::error_code ec;
  const std::filesystem::path canonical =
      std::filesystem::weakly_canonical(path, ec);
  return ec ? path.lexically_normal() : canonical;
}

// The tab path relative to the repository root, or empty when it lies
// outside the repository (or cannot be compared).
std::filesystem::path repo_relative(const std::string &path,
                                    const std::filesystem::path &root) {
  if (path.empty())
    return {};
  const std::filesystem::path target =
      canonical_or_lexical(std::filesystem::path(path));
  const std::filesystem::path base = canonical_or_lexical(root);
  const std::filesystem::path relative = target.lexically_relative(base);
  if (relative.empty() || relative == std::filesystem::path(".") ||
      *relative.begin() == std::filesystem::path(".."))
    return {};
  return relative.lexically_normal();
}

// True when a line begins with one of git's four 7-character marker
// prefixes. Eight '<' (or '=') is ordinary text.
bool marker_prefix(std::string_view text, std::size_t start,
                   std::size_t content_end) {
  if (content_end - start < 7)
    return false;
  static constexpr std::string_view kPrefixes[] = {
      "<<<<<<<", "|||||||", "=======", ">>>>>>>"};
  for (const std::string_view prefix : kPrefixes) {
    if (text.substr(start, 7) != prefix)
      continue;
    if (content_end > start + 7 && text[start + 7] == prefix.front())
      return false;
    return true;
  }
  return false;
}

} // namespace

std::vector<document::PropertySpan> merge_marker_spans(std::string_view text,
                                                       std::size_t from,
                                                       std::size_t to) {
  std::vector<document::PropertySpan> spans;
  to = std::min(to, text.size());
  from = std::min(from, text.size());
  if (from >= to)
    return spans;
  // Start at the line holding `from`; the scan touches only lines that
  // intersect [from, to).
  std::size_t pos = from;
  while (pos > 0 && text[pos - 1] != '\n')
    --pos;
  while (pos < to) {
    const std::size_t newline = text.find('\n', pos);
    const std::size_t raw_end =
        newline == std::string_view::npos ? text.size() : newline;
    std::size_t end = raw_end;
    if (end > pos && text[end - 1] == '\r')
      --end;
    if (end > from && marker_prefix(text, pos, raw_end)) {
      document::PropertySpan span;
      span.start_byte = pos;
      span.end_byte = end;
      span.source = "merge-marker";
      // Over the text faces (syntax, Lua rules and LSP land at 10) so the
      // marker line reads even inside highlighted code; diagnostics (100)
      // still paint over it.
      span.priority = 20;
      span.props.emplace("face", std::string("diag.error"));
      spans.push_back(std::move(span));
    }
    if (newline == std::string_view::npos)
      break;
    pos = newline + 1;
  }
  return spans;
}

void App::merge_accept(git::Accept_side side) {
  Tab &active = tab();
  if (document_read_only(active.doc)) {
    status_notice_ = "Read-only buffer";
    return;
  }
  const std::string text =
      active.doc.text_in_range(0, active.doc.byte_length());
  const std::size_t caret = active.editor.cursor().byte();
  const std::vector<git::Conflict_region> regions =
      git::find_conflict_regions(text);
  const git::Conflict_region *hit = nullptr;
  for (const git::Conflict_region &region : regions)
    if (caret >= region.begin && caret < region.end) {
      hit = &region;
      break;
    }
  if (hit == nullptr) {
    status_notice_ = "No conflict at the cursor";
    return;
  }
  const std::string replacement = git::accept_replacement(text, *hit, side);
  // One undo record; the caret lands at the range start by replace_ranges'
  // contract and is never moved afterwards.
  if (!active.editor.replace_ranges({{hit->begin, hit->end}}, replacement,
                                    "merge"))
    return;
  if (git::has_conflict_markers(
          active.doc.text_in_range(0, active.doc.byte_length())))
    return;
  queue_merge_stage(active);
}

void App::queue_merge_stage(const Tab &source) {
  if (!git_client_ || !git_cache_ || !git_cache_->root() ||
      git_client_->shutting_down())
    return;
  const std::optional<git::Repo_status> &snapshot = git_cache_->get();
  if (!snapshot)
    return;
  const std::filesystem::path relative =
      repo_relative(source.session.path(), *git_cache_->root());
  if (relative.empty())
    return;
  for (const git::File_status &file : snapshot->files) {
    if (!file.unmerged)
      continue;
    if (relative != from_git_path(file.path))
      continue;
    // The snapshot's spelling is relative to the repository root, which is
    // the request's working directory.
    const git::Git_request request =
        git_client_->request_raw(*git_cache_->root(), {"add", "--", file.path});
    if (request.slot && request.id != 0)
      merge_stages_.push_back(
          Merge_stage_job{request.slot, git_cache_->generation(), file.path});
    return;
  }
}

bool App::service_merge_stages() {
  if (merge_stages_.empty())
    return false;
  bool acted = false;
  const std::uint64_t generation =
      git_cache_ ? git_cache_->generation() : 0;
  for (auto it = merge_stages_.begin(); it != merge_stages_.end();) {
    bool done = false;
    bool cancelled = false;
    bool no_repo = false;
    bool failed = false;
    std::string error;
    {
      std::lock_guard lock(it->slot->mutex);
      done = it->slot->done;
      cancelled = it->slot->cancelled;
      no_repo = it->slot->no_repo;
      failed = it->slot->failed;
      error = it->slot->error;
    }
    if (!done) {
      ++it;
      continue;
    }
    // A cancelled job or a workspace move drops without a notice.
    if (cancelled || !git_cache_ || it->generation != generation) {
      it = merge_stages_.erase(it);
      acted = true;
      continue;
    }
    if (failed || no_repo) {
      if (error.empty())
        error = no_repo ? "Not a git repository" : "git add failed";
      post_message(Severity::error, std::move(error));
    } else {
      git_cache_->mark_dirty();
      post_message(Severity::success,
                   "Conflicts resolved: " + it->path + " staged");
    }
    it = merge_stages_.erase(it);
    acted = true;
  }
  return acted;
}

} // namespace otter::app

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
#include "platform/path.h"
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
  return platform::path_from_utf8(raw).lexically_normal();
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
      canonical_or_lexical(from_git_path(path));
  const std::filesystem::path base = canonical_or_lexical(root);
  const std::filesystem::path relative = target.lexically_relative(base);
  if (relative.empty() || relative == std::filesystem::path(".") ||
      *relative.begin() == std::filesystem::path(".."))
    return {};
  return relative.lexically_normal();
}

} // namespace

namespace {

// End of `line_start`'s content (the newline excluded, a CRLF pair trimmed)
// read through the document's chunk views: no whole-buffer copy.
std::size_t line_content_end(const document::Document &doc,
                             std::size_t line_start) {
  const std::size_t total = doc.byte_length();
  for (std::size_t pos = line_start; pos < total;) {
    const std::string_view view = doc.view_at(pos);
    if (view.empty())
      break;
    const std::size_t newline = view.find('\n');
    if (newline == std::string_view::npos) {
      pos += view.size();
      continue;
    }
    std::size_t end = pos + newline;
    if (end > line_start) {
      const std::string_view before = doc.view_at(end - 1);
      if (!before.empty() && before.front() == '\r')
        --end;
    }
    return end;
  }
  return total;
}

} // namespace

std::vector<document::PropertySpan>
merge_marker_spans(const document::Document &doc) {
  // Derived from the parsed regions, never from prefixes alone: a divider
  // or an RST underline is not a conflict. One span per marker line (the
  // '|||||||' base line included when diff3), CR/LF excluded. The scan runs
  // on the document's chunk views, so draw preparation never copies the
  // buffer (the D7 zero-allocation invariant).
  std::vector<document::PropertySpan> spans;
  const auto add_line = [&](std::size_t line_start) {
    document::PropertySpan span;
    span.start_byte = line_start;
    span.end_byte = line_content_end(doc, line_start);
    span.source = "merge-marker";
    // Over the text faces (syntax, Lua rules and LSP land at 10) so the
    // marker line reads even inside highlighted code; diagnostics (100)
    // still paint over it.
    span.priority = 20;
    span.props.emplace("face", std::string("diag.error"));
    spans.push_back(std::move(span));
  };
  git::Conflict_scan scan;
  doc.for_each_span(0, doc.byte_length(),
                    [&scan](std::size_t offset, std::string_view chunk) {
                      scan.feed(offset, chunk);
                      return true;
                    });
  scan.finish();
  for (const git::Conflict_region &region : scan.take()) {
    add_line(region.begin);
    if (region.ours_end != region.separator)
      add_line(region.ours_end); // the diff3 base marker line
    add_line(region.separator);
    add_line(region.theirs_begin);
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
  // The stage must read the RESOLVED bytes: save the buffer first and let
  // the save completion queue the add (staging the disk now would stage the
  // marker file that git wrote).
  if (!active.session.has_path()) {
    status_notice_ = "Save the file before staging it";
    return;
  }
  // A vector: two tabs can resolve before either save completes.
  merge_stage_after_save_.push_back(active.session.path());
  // A refused start (another save in flight) keeps the pending path: the
  // next successful save of this file stages the resolved bytes.
  static_cast<void>(start_save(active.session.path(), /*save_as=*/false));
}

bool App::merge_tab_conflicted(const Tab &tab) const {
  if (git_cache_ == nullptr || !git_cache_->root())
    return false;
  const std::optional<git::Repo_status> &snapshot = git_cache_->get();
  if (!snapshot || !tab.session.has_path())
    return false;
  const std::filesystem::path relative =
      repo_relative(tab.session.path(), *git_cache_->root());
  if (relative.empty())
    return false;
  for (const git::File_status &file : snapshot->files)
    if (file.unmerged && relative == from_git_path(file.path))
      return true;
  return false;
}

void App::queue_merge_stage(std::string path) {
  // EXT27: the resolved-buffer save must not stage in a read-only instance.
  // The guard posts the notice and drops the staging; the buffer stays as it
  // was saved, the index is untouched, and the status row stays unmerged.
  if (git_refuse_read_only())
    return;
  if (!git_client_ || !git_cache_ || !git_cache_->root() ||
      git_client_->shutting_down())
    return;
  // "At most a few" (the plan): a stalled lane must not grow this forever.
  constexpr std::size_t kMax_merge_stages = 8;
  if (merge_stages_.size() >= kMax_merge_stages) {
    post_message(Severity::warn, "Too many pending stages");
    return;
  }
  const std::optional<git::Repo_status> &snapshot = git_cache_->get();
  if (!snapshot) {
    post_message(Severity::warn, "No status snapshot to stage from");
    return;
  }
  const std::filesystem::path relative = repo_relative(path, *git_cache_->root());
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
      merge_stages_.push_back(Merge_stage_job{
          request.slot, *git_cache_->root(), file.path});
    return;
  }
  post_message(Severity::info, "The file is no longer unmerged");
}
bool App::service_merge_stages() {
  if (merge_stages_.empty())
    return false;
  bool acted = false;
  // The root, not the generation: invalidate_status bumps the generation
  // without moving the workspace, and the add still belongs to the repo.
  const std::filesystem::path root =
      git_cache_ && git_cache_->root() ? *git_cache_->root()
                                       : std::filesystem::path{};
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
    if (cancelled || root.empty() || it->root != root) {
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

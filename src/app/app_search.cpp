#include "app/app.h"
#include "app/progress.h"
#include "app/session.h"
#include "document/property.h"
#include "editor/wrap.h"
#include "file/file.h"
#include "file/operations.h"
#include "history/blake3.h"
#include "history/linear_history.h"
#include "history/paths.h"
#include "history/payload_store.h"
#include "history/transaction.h"
#include "keymap/default_bindings.h"
#include "log/log.h"
#include "lsp/features.h"
#include "lsp/position.h"
#include "platform/config.h"
#include "platform/heap.h"
#include "platform/mmap.h"
#include "platform/uri.h"
#include "render/render.h"
#include "script/loader.h"
#include "script/mode_manager.h"
#include "script/script.h"
#include "terminal/terminal_view.h"
#include "ui/bind_defaults.h"
#include "ui/editor_view.h"
#include "ui/file_tree_view.h"
#include "ui/list_view.h"
#include "ui/metrics.h"
#include "ui/output_view.h"
#include "ui/placeholder_view.h"
#include "ui/text_fit.h"
#include <cstdio>
#include <cstdlib>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <system_error>
#include <vector>

#include "app/app_internal.h"

namespace otter::app {
namespace {
// The one progress percentage: done/total clamped, an empty total is done.
int percent_of(std::size_t done, std::size_t total) {
  return total == 0 ? 100
                    : static_cast<int>(std::min(done, total) * 100 / total);
}
} // namespace

using namespace detail;

void App::notify_prompt_change() {
  if (prompt_ && prompt_->change)
    prompt_->change(prompt_->line.buffer);
}

void App::record_nav_point() {
  record_nav_point_at(tab().editor.cursor().byte());
}

void App::record_nav_point_at(std::size_t byte) {
  if (!tab().session.has_path())
    return;
  const lsp::Position from = lsp::to_lsp_position(tab().doc, byte);
  nav_.push(history::NavEntry{tab().session.path(), from.line, from.character});
  linear_history_throttle_.mark();
}

// The shared tail of every search command: surface any engine problem, then
// land the selection on the match nearest `from` (wrapping). Returns false
// when nothing was selected — the caller decides its own fallback notice.
// `record_jump` writes the nav-timeline pair for a fresh '/' jump; incremental
// typing and n/N are plain motion and leave the timeline alone.
bool App::locate_and_select_match(std::size_t from, bool forward,
                                  bool record_jump) {
  const std::vector<editor::Search_match> &matches = search_matches();
  if (note_search_problem())
    return false;
  if (matches.empty()) {
    status_notice_ = "No matches: " + *search_.query;
    return false;
  }
  const std::optional<std::size_t> index =
      editor::next_match_index(matches, from, forward);
  if (!index)
    return false;
  if (record_jump)
    record_nav_point_at(from); // '/' is a jump entry; n/N are plain motion
  select_search_match(matches[*index]);
  if (record_jump)
    record_nav_point(); // the landing point closes the pair
  note_search_result(*index, matches.size());
  return true;
}

void App::restart_search_scan() {
  cancel_search_nav();
  reset_scan_state(); // the query stays: this is a restart, not a drop
  if (!search_.query)
    return;
  editor::Search_query job;
  job.text = *search_.query;
  job.regex = search_.regex;
  // Smart case: an all-lowercase query folds, an upper-case letter searches
  // exactly (the literal path's rule, now the only rule).
  job.case_sensitive = editor::has_upper_ascii(job.text);
  job.whole_word = search_.whole_word;
  job.origin = std::min(tab().editor.cursor().byte(), tab().doc.byte_length());
  search_.origin = job.origin;
  search_.engine.start(job, tab().doc.byte_length());
  // Publish the fresh (empty) snapshot at once so the previous query's
  // highlights disappear this frame, not one scan-tick later.
  editor::Search_engine::Snapshot fresh;
  static_cast<void>(search_.engine.poll(fresh));
  search_.scan = std::move(fresh);
  search_.feed = 0;
  search_.highlights_dirty = true;
  if (!search_.scan.error.empty())
    static_cast<void>(note_search_problem());
  // Feed + scan + publish now when the job is small enough to scan
  // inline: the query's first results (nearest the caret) land on the
  // SAME event, like the old synchronous path. Bigger jobs leave the
  // feeding to the service tick.
  service_search();
}

void App::service_search_debounce() {
  if (!search_.debounce_due)
    return;
  if (!prompt_) {
    // The prompt closed (submit/cancel/superseded): the deadline is moot.
    // Clearing it matters — a stale deadline keeps the loop in the fast
    // job cadence forever.
    search_.debounce_due.reset();
    return;
  }
  if (std::chrono::steady_clock::now() < *search_.debounce_due)
    return;
  search_.debounce_due.reset();
  // The DRAFT is the query: it runs from the prompt-open origin and selects
  // the nearest match. An emptied draft clears the search.
  if (prompt_->line.buffer.empty()) {
    // Drop the query and the stale/deadline state. A streaming replace-all
    // self-cancels on its next service tick (it checks for a missing query);
    // an n/N sweep is reset when the next search starts.
    drop_search_results();
    refresh_search_highlights();
    const std::size_t origin =
        std::min(search_.origin, tab().doc.byte_length());
    tab().editor.select_range(origin, origin);
    return;
  }
  search_.query = prompt_->line.buffer;
  search_jump_pending_ = true;
  search_jump_record_ = false; // typing is motion, not a jump
  restart_search_scan();
}

void App::service_search() {
  if (!search_.query)
    return;
  // Idle rescan of the results an edit invalidated: one full pass after the
  // typing stops, not one per keystroke.
  if (search_.rescan_due && !replace_all_active() &&
      std::chrono::steady_clock::now() >= *search_.rescan_due) {
    restart_search_scan(); // the restart's own service call feeds this tick
    return;
  }
  // Feeding below stops while the results are stale: the idle deadline will
  // discard this snapshot anyway, so its remaining windows are wasted rope
  // materialization plus PCRE2 work.
  if (search_.engine.running() && !search_.rescan_due) {
    // Feed windowed chunks within a per-frame budget: materializing 4 MiB
    // of rope costs under a millisecond, so 16 MiB per frame keeps the UI
    // at its full cadence while the scan drains about a gigabyte per
    // second of feeding.
    constexpr std::size_t kFeed_budget = 16u << 20;
    std::size_t budget = kFeed_budget;
    const std::size_t total = search_.engine.total();
    const std::size_t chunks = search_.engine.chunk_count();
    const std::size_t origin_chunk =
        total == 0 ? 0
                   : std::min(search_.origin, total - 1) /
                         editor::Search_engine::kChunk_bytes;
    // Tiny documents scan on this thread so results publish on the SAME
    // event as the keystroke; bigger jobs go through the pool.
    const bool inline_scan =
        search_.engine.total() <= 2 * editor::Search_engine::kChunk_bytes;
    while (search_.feed < chunks && budget > 0) {
      // Schedule: forward from the origin's chunk, then the wrapped
      // remainder — the matches nearest the caret land first (vim's
      // "search from here outward").
      const std::size_t chunk = origin_chunk + search_.feed < chunks
                                    ? origin_chunk + search_.feed
                                    : (origin_chunk + search_.feed) - chunks;
      ++search_.feed;
      const std::size_t start = chunk * editor::Search_engine::kChunk_bytes;
      const std::size_t end = search_.engine.chunk_end(chunk);
      const std::size_t overlap = search_.engine.overlap();
      const std::size_t window_start = start > overlap ? start - overlap : 0;
      const std::size_t window_end = std::min(end + overlap, total);
      std::string bytes = tab().doc.text_in_range(window_start, window_end);
      budget = bytes.size() >= budget ? 0 : budget - bytes.size();
      search_.engine.feed(std::move(bytes), start, end, window_start, chunk,
                          inline_scan);
    }
  }
  editor::Search_engine::Snapshot snapshot;
  if (search_.engine.poll(snapshot)) {
    search_.scan = std::move(snapshot);
    search_.highlights_dirty = true;
    refresh_search_highlights();
    // Surface scan progress; a pending jump selects the nearest partial.
    if (search_.scan.error.empty() && !search_.scan.timed_out) {
      if (search_.scan.running) {
        status_notice_ =
            "Searching... " + std::to_string(search_.scan.count) + " hits (" +
            std::to_string(percent_of(search_.scan.scanned, search_.scan.total)) +
            "%)";
      } else if (search_.scan.count != 0) {
        status_notice_ = std::to_string(search_.scan.count) + " hits";
        if (search_.scan.count > search_.scan.matches.size()) {
          status_notice_ +=
              " (" +
              std::to_string(search_.scan.count - search_.scan.matches.size()) +
              " more not listed)";
        }
      }
    }
  }
  // A queued replace-all runs as soon as the scan completes (the matches
  // it will use are the full, capped list).
  if (pending_replace_all_ && !search_.scan.running &&
      search_.scan.error.empty()) {
    const std::string text = std::move(*pending_replace_all_);
    pending_replace_all_.reset();
    replace_current(true, text);
    return;
  }
  // A pending jump lands on partial results; a scan that finished with
  // nothing must still say so ("No matches: ...") instead of leaving the
  // last notice up. Runs on EVERY call: submitting the query the prompt
  // already scanned publishes nothing new but must still land the jump
  // (and record its nav pair).
  if (search_jump_pending_ &&
      (!search_.scan.matches.empty() || !search_.scan.running)) {
    search_jump_pending_ = false;
    locate_and_select_match(std::min(search_.origin, tab().doc.byte_length()),
                            /*forward=*/true, search_jump_record_);
  }
}

void App::select_search_match(const editor::Search_match &match) {
  tab().editor.select_range(match.start, match.end);
}

void App::refresh_search_highlights() {
  search_.highlights_dirty = false;
  if (editor_panes_.empty())
    return;
  const std::size_t length = tab().doc.byte_length();
  // Compile the highlight program once for every pane's window.
  if (search_.query && length != 0) {
    if (!highlight_cache_ || highlight_cache_->query != *search_.query ||
        highlight_cache_->regex != search_.regex) {
      std::string error;
      auto program = editor::compile_regex(
          *search_.query, editor::has_upper_ascii(*search_.query),
          /*literal=*/!search_.regex, error);
      highlight_cache_ = Cached_highlight{*search_.query, search_.regex,
                                          std::move(program)};
    }
  }
  for (const auto &pane : editor_panes_) {
    std::vector<ui::Editor_view::Search_range> ranges;
    Tab *pane_tab = pane->tab();
    const std::size_t pane_length =
        pane_tab != nullptr ? pane_tab->doc.byte_length() : 0;
    const bool painted =
        search_.query && pane_length != 0 && pane->container != nullptr &&
        pane->container->visible() && !pane->container->rect().empty();
    if (painted) {
      // Only the visible window is painted — a few KiB of text per pane per
      // refresh. Each pane reads its OWN buffer (panes may show different
      // tabs); the stored match list is irrelevant here, so highlights stay
      // correct in files whose match count runs past kMatch_cap.
      const document::Document &doc = pane_tab->doc;
      editor::Viewport &vp = pane->view->viewport();
      const std::size_t first_line = pane->view->first_line();
      const std::size_t last_line = pane->view->last_visible_line();
      const std::size_t known = doc.known_line_count();
      const std::size_t first = vp.line_offset(first_line);
      const std::size_t last =
          last_line + 1 < known ? vp.line_offset(last_line + 1) : pane_length;
      const std::size_t margin =
          std::max<std::size_t>(search_.query->size(), 1);
      const std::size_t lo = first > margin ? first - margin : 0;
      const std::size_t hi = std::min(pane_length, last + margin);
      const std::string slice = doc.text_in_range(lo, hi);
      std::vector<editor::Search_match> found;
      if (highlight_cache_) {
        editor::Regex_window_result window = editor::scan_regex_window(
            highlight_cache_->program, slice, search_.whole_word,
            /*bol=*/lo == 0,
            /*eol=*/hi >= pane_length,
            std::chrono::milliseconds(search_.timeout_ms));
        found = std::move(window.matches);
      }
      constexpr std::size_t kMaxHighlights = 10000;
      for (const editor::Search_match &match : found) {
        const std::size_t start = lo + match.start;
        if (start < first || start >= last)
          continue; // a match starting in the view is the view's to paint
        ranges.push_back({start, lo + match.end});
        if (ranges.size() >= kMaxHighlights)
          break;
      }
    }
    pane->view->set_search_highlights(std::move(ranges));
    pane->search_highlight_first_line =
        painted ? pane->view->first_line() : static_cast<std::size_t>(-1);
  }
}

void App::note_search_result(std::size_t index, std::size_t count) {
  status_notice_ = std::to_string(index + 1) + "/" + std::to_string(count) +
                   ": " + *search_.query;
}

void App::start_replace_all(std::string replacement) {
  cancel_replace_all();
  replace_all_job_.replacement = std::move(replacement);
  replace_all_job_.regex = search_.regex;
  replace_all_job_.whole_word = search_.whole_word;
  replace_all_job_.expandable = false;
  replace_all_job_.program = editor::Regex_program{};
  std::string error;
  replace_all_job_.program = editor::compile_regex(
      *search_.query, editor::has_upper_ascii(*search_.query),
      /*literal=*/!replace_all_job_.regex, error);
  if (!replace_all_job_.program.valid()) {
    status_notice_ = error;
    return;
  }
  replace_all_job_.expandable =
      replace_all_job_.regex && replace_all_job_.program.group_count() > 0;
  replace_all_job_.active = true;
  replace_all_job_.cursor = 0;
  replace_all_job_.replaced = 0;
  replace_all_job_.batches = 0;
  // Small documents finish on this event (the inline-scan policy); bigger
  // ones replace one window per service tick.
  if (tab().doc.byte_length() <= 2 * editor::Search_engine::kChunk_bytes) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(20);
    while (replace_all_job_.active &&
           std::chrono::steady_clock::now() < deadline)
      service_replace_all();
  } else {
    service_replace_all();
  }
}

bool App::cancel_streaming_jobs() {
  // Esc's first job: a queued replace-all belongs to its query (a new
  // query or a cancel must not let it fire against different matches).
  const bool replacing =
      pending_replace_all_.has_value() || replace_all_active();
  if (!replacing && !nav_job_.active)
    return false;
  pending_replace_all_.reset();
  cancel_search_nav();
  if (replace_all_active()) {
    const std::size_t done = replace_all_job_.replaced;
    const std::size_t steps = replace_all_job_.batches;
    cancel_replace_all();
    status_notice_ = "Replace cancelled after " + std::to_string(done) +
                     " occurrences (" + std::to_string(steps) +
                     " undo steps)";
  } else {
    status_notice_ = replacing ? "Replace all cancelled" : "Search cancelled";
  }
  return true;
}

void App::cancel_replace_all() {
  // A QUEUED replace-all belongs to the query that queued it: a new query,
  // a cancel or Esc must not let it fire against different matches later.
  pending_replace_all_.reset();
  if (!replace_all_job_.active)
    return;
  replace_all_job_.active = false;
  replace_all_job_.program = editor::Regex_program{};
}

void App::service_replace_all() {
  if (!replace_all_job_.active)
    return;
  if (!search_.query) {
    cancel_replace_all();
    return;
  }
  const std::size_t length = tab().doc.byte_length();
  const std::size_t margin =
      replace_all_job_.regex ? editor::Search_engine::kRegex_overlap
                             : std::max<std::size_t>(search_.query->size(), 1);
  const std::size_t w0 = replace_all_job_.cursor;
  if (w0 >= length) {
    status_notice_ = "Replaced " + std::to_string(replace_all_job_.replaced) +
                     " occurrences (" +
                     std::to_string(replace_all_job_.batches) + " undo steps)";
    cancel_replace_all();
    return;
  }
  const std::size_t w1 = std::min(w0 + kReplace_window, length);
  const std::size_t lo = w0 > margin ? w0 - margin : 0;
  const std::size_t hi = std::min(length, w1 + margin);
  const std::string slice = tab().doc.text_in_range(lo, hi);
  std::vector<editor::Search_match> found;
  std::vector<editor::Regex_captures> capturers;
  editor::Regex_window_result window = editor::scan_regex_window(
      replace_all_job_.program, slice, replace_all_job_.whole_word,
      /*bol=*/lo == 0,
      /*eol=*/hi >= length, std::chrono::milliseconds(search_.timeout_ms));
  found = std::move(window.matches);
  capturers = std::move(window.captures);
  // The window's own matches, in ascending order: attribute by START,
  // exactly like the background engine.
  // Nearby matches merge into one replacement row: a dense window then
  // costs ONE document edit instead of thousands (each edit on a streamed
  // document pays ~1.5 ms in line-index/rope work), while a sparse window
  // still pays one edit per hit.
  constexpr std::size_t kRun_gap = 64u << 10;
  std::vector<editor::Text_replacement> rows;
  std::size_t last_end = w0;
  std::ptrdiff_t delta = 0;
  std::uint64_t deleted_bytes = 0;
  std::size_t replaced_matches = 0;
  std::size_t run_start = 0;
  std::size_t run_end = 0;
  std::string run_text;
  bool have_run = false;
  const auto flush_run = [&] {
    if (!have_run)
      return;
    rows.push_back({run_start, run_end, std::move(run_text)});
    delta += static_cast<std::ptrdiff_t>(run_text.size()) -
             static_cast<std::ptrdiff_t>(run_end - run_start);
    last_end = run_end;
    have_run = false;
    run_text.clear();
  };
  for (std::size_t i = 0; i < found.size(); ++i) {
    const std::size_t start = lo + found[i].start;
    if (start < w0 || start >= w1)
      continue;
    const std::size_t end = lo + found[i].end;
    const std::string text =
        replace_all_job_.expandable && i < capturers.size()
            ? expand_replacement(&capturers[i], replace_all_job_.replacement)
            : replace_all_job_.replacement;
    const bool extend = have_run && start - run_end <= kRun_gap;
    if (extend) {
      run_text.append(slice, run_end - lo, start - run_end);
    } else {
      flush_run();
      run_start = start;
      run_text.clear();
    }
    run_text += text;
    run_end = end;
    have_run = true;
    ++replaced_matches;
    deleted_bytes += end - start;
    if (replaced_matches >= kReplace_batch_max ||
        deleted_bytes >= kReplace_batch_bytes)
      break; // the rest of the window is re-found next tick
  }
  flush_run();
  if (rows.empty()) {
    replace_all_job_.cursor = w1;
    status_notice_ = "Replacing... " +
                     std::to_string(percent_of(w1, length)) + "%";
    return;
  }
  const std::size_t replaced_now = replaced_matches;
  if (!tab().editor.apply_replacements(std::move(rows), "replace-all")) {
    cancel_replace_all();
    status_notice_ = "Replace failed after " +
                     std::to_string(replace_all_job_.replaced) + " occurrences";
    return;
  }
  replace_all_job_.replaced += replaced_now;
  ++replace_all_job_.batches;
  // Each batch edits at a moving boundary; the rope splices those edits as
  // siblings, so the spine grows one level per batch. Left alone, a long
  // streamed replace builds a many-hundred-level caterpillar and overflows
  // the stack in a recursive descent (MSVC's default 1 MiB stack dies well
  // before Linux's 8 MiB one did). maintain_shape probes the depth (capped
  // at 64) and rebuilds from the leaves when it is too deep.
  tab().doc.maintain_shape();
  replace_all_job_.cursor =
      static_cast<std::size_t>(static_cast<std::ptrdiff_t>(last_end) + delta);
  const std::size_t now = tab().doc.byte_length();
  if (replace_all_job_.cursor >= now) {
    status_notice_ = "Replaced " + std::to_string(replace_all_job_.replaced) +
                     " occurrences (" +
                     std::to_string(replace_all_job_.batches) + " undo steps)";
    cancel_replace_all();
    return;
  }
  status_notice_ = "Replacing... " +
                   std::to_string(percent_of(replace_all_job_.cursor, now)) + "%";
}

const std::vector<editor::Search_match> &App::search_matches() const {
  static const std::vector<editor::Search_match> kEmpty;
  if (!search_.query)
    return kEmpty;
  // The engine's published snapshot is the only match source now: no
  // synchronous scan ever runs on the UI thread.
  search_.problem = !search_.scan.error.empty()
                        ? search_.scan.error
                        : (search_.scan.timed_out
                               ? "Search timed out after " +
                                     std::to_string(search_.timeout_ms) + " ms"
                               : std::optional<std::string>{});
  return search_.scan.matches;
}

const std::vector<editor::Regex_captures> &App::search_captures() const {
  static const std::vector<editor::Regex_captures> kEmpty;
  if (!search_.query)
    return kEmpty;
  return search_.scan.captures;
}

bool App::note_search_problem() {
  if (!search_.problem)
    return false;
  status_notice_ = *search_.problem;
  return true;
}

void App::toggle_whole_word_search() {
  search_.whole_word = !search_.whole_word;
  if (!search_.query) {
    status_notice_ =
        search_.whole_word ? "Whole-word search: on" : "Whole-word search: off";
    return;
  }
  // A replace-all belongs to the previous boundary rule, whether it is
  // already streaming or still queued behind the scan: it must not keep
  // replacing (or fire later) against matches the toggled rule changed.
  cancel_replace_all();
  // Re-run the active query from the caret with the new boundary rule; this
  // is a view refresh, not a new history entry.
  search_jump_pending_ = true;
  search_jump_record_ = false;
  restart_search_scan();
}

void App::reset_scan_state() {
  search_.rescan_due.reset();
  search_.engine.stop();
  search_.scan = {};
  search_.feed = 0;
}

void App::drop_search_results() {
  search_.query.reset();
  reset_scan_state();
  search_jump_pending_ = false;
}

void App::clear_search() {
  cancel_search_nav();
  cancel_replace_all();
  drop_search_results();
  refresh_search_highlights();
}

void App::toggle_regex_search() {
  search_.regex = !search_.regex;
  // Always say what the mode is now: with an active query the re-run used to
  // swallow the notice and the toggle looked like it did nothing.
  status_notice_ = search_.regex ? "Regex search: on" : "Regex search: off";
  if (!search_.query)
    return;
  // A replace-all belongs to the previous engine (literal vs PCRE2): cancel
  // it so a streaming or queued job cannot continue against new matches.
  cancel_replace_all();
  // Re-run the active query with the new engine from the caret.
  search_jump_pending_ = true;
  search_jump_record_ = false;
  restart_search_scan();
}

void App::apply_search(std::string query) {
  search_.highlights_dirty = true;
  last_search_query_ = query;
  if (query.empty()) {
    drop_search_results();
    refresh_search_highlights();
    return;
  }
  cancel_replace_all();         // a new query needs the document to stand still
  search_.debounce_due.reset(); // the submit replaces the pending tick
  search_.query = query;
  search_history_.touch(query);
  linear_history_throttle_.mark();
  // The jump pair goes into the nav timeline around the selection.
  search_jump_pending_ = true;
  search_jump_record_ = true;
  // Submitting the text the prompt already scanned does not restart the
  // job; the inline publish then lands the jump on the same event either
  // way (restart publishes it, or this direct tick does).
  if (search_.engine.query().text != *search_.query ||
      search_.engine.query().regex != search_.regex ||
      search_.engine.query().whole_word != search_.whole_word ||
      search_.rescan_due)
    restart_search_scan();
  else
    service_search();
}

std::string App::search_prompt_title(std::string_view base) const {
  // The sticky search modes are otherwise silent: a leftover "on" filters
  // every later query with no hint why.
  std::string badges;
  if (search_.regex)
    badges = "regex";
  if (search_.whole_word)
    badges += badges.empty() ? "whole word" : ", whole word";
  if (badges.empty())
    return std::string(base);
  return std::string(base) + " (" + badges + ")";
}

void App::open_search_prompt() {
  cancel_replace_all(); // a new query needs the document to stand still
  detail::Prompt prompt;
  prompt.title = search_prompt_title("Search:");
  for (const std::string *entry : search_history_.recent(50))
    prompt.history.push_back(*entry);
  prompt.line.buffer = last_search_query_;
  prompt.line.caret = prompt.line.buffer.size();
  search_.origin =
      std::min(tab().editor.cursor().byte(), tab().doc.byte_length());
  // Typing edits the draft and arms the debounce (default 150 ms): the
  // scan runs from the service tick when it expires, so a fast burst of
  // keystrokes starts at most one scan. Enter flushes immediately; Esc
  // drops the draft and the pending deadline.
  prompt.change = [this](const std::string &) {
    search_.debounce_due = std::chrono::steady_clock::now() +
                           std::chrono::milliseconds(search_.debounce_ms);
    // A zero debounce runs on this very edit (tests/config); the default
    // 150 ms waits for the service tick.
    service_search_debounce();
  };
  prompt.cancel = [this] {
    search_.debounce_due.reset();
    const std::size_t origin =
        std::min(search_.origin, tab().doc.byte_length());
    tab().editor.select_range(origin, origin);
    // Persistent highlights (vim's hlsearch): cancelling discards the DRAFT,
    // not the last submitted pattern. The highlights stay until
    // search_clear.
    search_jump_pending_ = false;
    // (set BEFORE the restart below; the restart's publish must not jump)
    if (last_search_query_.empty()) {
      clear_search();
    } else {
      if (!search_.query || *search_.query != last_search_query_) {
        search_.query = last_search_query_;
        restart_search_scan();
      }
      search_.highlights_dirty = true;
      refresh_search_highlights();
    }
  };
  prompt.submit = [this](const std::string &text) { apply_search(text); };
  open_prompt(std::move(prompt));
}

void App::search_move(bool forward) {
  if (!search_.query) {
    status_notice_ = "No active search";
    return;
  }
  const auto [first, second] =
      tab().editor.selections().front().range(tab().doc);
  // The stored offsets are unusable — an edit invalidated them, or the match
  // count outgrew kMatch_cap — so find the next hit with the windowed sweep
  // from the caret. A full rescan would re-materialize the whole document
  // (and publish an empty snapshot first on a large file); the idle deadline
  // still refreshes the stored list in the background.
  if (search_.rescan_due ||
      (!search_.scan.running &&
       search_.scan.count > search_.scan.matches.size())) {
    cancel_search_nav();
    nav_job_.active = true;
    nav_job_.forward = forward;
    nav_job_.wrapped = false;
    nav_job_.from = forward ? second : first;
    nav_job_.swept = 0;
    nav_job_.whole_word = search_.whole_word;
    nav_job_.cursor = forward
                          ? nav_job_.from
                          : std::min(nav_job_.from, tab().doc.byte_length());
    nav_job_.program = {};
    {
      std::string error;
      nav_job_.program = editor::compile_regex(
          *search_.query, editor::has_upper_ascii(*search_.query),
          /*literal=*/!search_.regex, error);
      if (!nav_job_.program.valid()) {
        nav_job_.active = false;
        status_notice_ = error;
        return;
      }
    }
    status_notice_ = kSearching_notice;
    // A small document finds it on this frame: one window is the whole
    // thing, same policy as the inline scan.
    if (tab().doc.byte_length() <= 2 * editor::Search_engine::kChunk_bytes)
      service_search_nav();
    return;
  }
  // Forward starts after the current match (or caret); backward starts at
  // its beginning, so a repeated press always advances.
  locate_and_select_match(forward ? second : first, forward);
}

void App::cancel_search_nav() {
  if (!nav_job_.active)
    return;
  nav_job_.active = false;
  nav_job_.program = {};
}

void App::service_search_nav() {
  if (!nav_job_.active)
    return;
  if (!search_.query) {
    cancel_search_nav();
    return;
  }
  constexpr std::size_t kWindow = 4u << 20;
  const std::size_t length = tab().doc.byte_length();
  if (length == 0) {
    cancel_search_nav();
    status_notice_ = "No matches: " + *search_.query;
    return;
  }
  // One window per tick: forward walks up, backward walks down, each wraps
  // once at its edge (a wrapped sweep looks for ANY match — the first/last
  // one in the document).
  const bool forward = nav_job_.forward;
  std::size_t w0 =
      forward ? nav_job_.cursor
              : (nav_job_.cursor > kWindow ? nav_job_.cursor - kWindow : 0);
  std::size_t w1 = forward ? std::min(w0 + kWindow, length) : nav_job_.cursor;
  if (w1 <= w0) { // past the end: wrap once and start over from the far edge
    if (nav_job_.wrapped) {
      cancel_search_nav();
      status_notice_ = "No matches: " + *search_.query;
      return;
    }
    nav_job_.wrapped = true;
    nav_job_.cursor = forward ? 0 : length;
    w0 = forward ? 0 : (length > kWindow ? length - kWindow : 0);
    w1 = forward ? std::min(kWindow, length) : length;
  }
  const std::size_t margin = std::max<std::size_t>(search_.query->size(), 1);
  const std::size_t lo = w0 > margin ? w0 - margin : 0;
  const std::size_t hi = std::min(length, w1 + margin);
  const std::string slice = tab().doc.text_in_range(lo, hi);
  // One engine for both modes: the compiled program covers literal queries
  // (PCRE2_LITERAL) as well as regexes.
  std::vector<editor::Search_match> found;
  if (!nav_job_.program.valid()) {
    cancel_search_nav();
    return;
  }
  editor::Regex_window_result window = editor::scan_regex_window(
      nav_job_.program, slice, nav_job_.whole_word, /*bol=*/lo == 0,
      /*eol=*/hi >= length, std::chrono::milliseconds(search_.timeout_ms));
  found = std::move(window.matches);
  std::optional<editor::Search_match> best;
  for (const editor::Search_match &match : found) {
    const editor::Search_match absolute{lo + match.start, lo + match.end};
    if (absolute.start < w0 || absolute.start >= w1)
      continue; // attributed to another window
    if (forward) {
      if (!nav_job_.wrapped && absolute.start < nav_job_.from)
        continue; // the pre-wrap sweep starts at the caret
      if (!best || absolute.start < best->start)
        best = absolute;
    } else {
      if (!nav_job_.wrapped && absolute.end > nav_job_.from)
        continue;
      if (!best || absolute.end > best->end)
        best = absolute;
    }
  }
  if (best) {
    cancel_search_nav();
    select_search_match(*best);
    status_notice_ = std::to_string(search_.scan.count) + " hits (position " +
                     std::to_string(best->start) + ")";
    return;
  }
  nav_job_.cursor = forward ? w1 : w0;
  nav_job_.swept += w1 - w0;
  if (nav_job_.swept >= length + 1) { // the whole document plus the wrap step
    cancel_search_nav();
    status_notice_ = "No matches: " + *search_.query;
    return;
  }
  status_notice_ = std::string(kSearching_notice) + " " +
                   std::to_string(percent_of(nav_job_.swept, length)) + "%";
}

void App::search_select_all() {
  if (!search_.query) {
    status_notice_ = "No active search";
    return;
  }
  const std::vector<editor::Search_match> matches = search_matches();
  if (note_search_problem())
    return;
  if (matches.empty()) {
    status_notice_ = "No matches: " + *search_.query;
    return;
  }
  // A pathological query (a single letter in a huge file) must not build
  // an unbounded selection set; the cap keeps the edit model usable.
  constexpr std::size_t kMaxSelections = 10000;
  std::vector<std::pair<std::size_t, std::size_t>> ranges;
  ranges.reserve(std::min(matches.size(), kMaxSelections));
  for (std::size_t i = 0; i < matches.size() && i < kMaxSelections; ++i)
    ranges.emplace_back(matches[i].start, matches[i].end);
  const bool selected = tab().editor.select_ranges(ranges);
  if (!selected) {
    // Every range was dropped (zero-length regex matches select nothing).
    status_notice_ = "Matches have zero length — nothing to select";
    return;
  }
  if (matches.size() > kMaxSelections)
    status_notice_ = "Selected " + std::to_string(kMaxSelections) + " of " +
                     std::to_string(matches.size()) + " matches";
  else
    status_notice_ = std::to_string(matches.size()) + " matches selected";
}

void App::open_replace_prompt(bool all) {
  if (!search_.query) {
    status_notice_ = "No active search";
    return;
  }
  detail::Prompt prompt;
  prompt.title = search_prompt_title(all ? "Replace all:" : "Replace:");
  for (const history::ReplacePair *pair : replace_history_.recent(50))
    prompt.history.push_back(pair->replace);
  prompt.line.buffer = last_replace_text_;
  prompt.line.caret = prompt.line.buffer.size();
  prompt.submit = [this, all](const std::string &text) {
    last_replace_text_ = text;
    if (search_.query) {
      replace_history_.touch(history::ReplacePair{*search_.query, text});
      linear_history_throttle_.mark();
    }
    // Replace-all on a scan that is still streaming would silently cover
    // only the matches known so far. Queue it instead: "all" means all.
    if (all && search_.engine.running()) {
      pending_replace_all_ = text;
      status_notice_ = "Waiting for search to finish before replacing all";
      return;
    }
    replace_current(all, text);
  };
  open_prompt(std::move(prompt));
}

std::string App::expand_replacement(const editor::Regex_captures *captures,
                                    const std::string &template_text) const {
  std::string out;
  out.reserve(template_text.size());
  for (std::size_t i = 0; i < template_text.size();) {
    if (template_text[i] != '\\' || i + 1 >= template_text.size()) {
      out += template_text[i++];
      continue;
    }
    const char next = template_text[i + 1];
    if (next == '\\') {
      out += '\\';
      i += 2;
      continue;
    }
    if (next < '0' || next > '9') {
      out += template_text[i]; // unknown escape: keep both characters
      out += template_text[i + 1];
      i += 2;
      continue;
    }
    const std::size_t slot = static_cast<std::size_t>(next - '0');
    const bool have = captures != nullptr && slot < captures->span.size() &&
                      captures->span[slot].first != editor::k_no_group;
    if (have)
      out += tab().doc.text_in_range(captures->span[slot].first,
                                     captures->span[slot].second);
    // A slot the pattern never filled stays empty (an unset group), and a
    // backreference with no captures at all keeps its literal text.
    i += 2;
  }
  return out;
}

void App::replace_current(bool all, std::string replacement) {
  if (!search_.query)
    return;
  // Copy: apply_replacements fires the change listener, which resets the
  // cache this vector lives in.
  const std::vector<editor::Search_match> matches = search_matches();
  if (note_search_problem())
    return;
  if (matches.empty()) {
    status_notice_ = "No matches: " + *search_.query;
    return;
  }
  const std::vector<editor::Regex_captures> &captures = search_captures();
  const bool expandable = search_.regex && !captures.empty();

  if (all) {
    // A single batch is fine for a small document with a complete list;
    // the moment either bound breaks, stream the windows instead (the
    // streamed job re-finds its own matches, so kMatch_cap cannot limit
    // its coverage).
    if (tab().doc.byte_length() > 2 * editor::Search_engine::kChunk_bytes ||
        search_.scan.count > matches.size() ||
        matches.size() > kReplace_batch_max) {
      start_replace_all(std::move(replacement));
      return;
    }
    std::vector<editor::Text_replacement> rows;
    rows.reserve(matches.size());
    for (std::size_t i = 0; i < matches.size(); ++i) {
      const std::string text =
          expandable ? expand_replacement(&captures[i], replacement)
                     : replacement;
      rows.push_back({matches[i].start, matches[i].end, text});
    }
    if (!tab().editor.apply_replacements(std::move(rows), "replace-all")) {
      status_notice_ = "Replace failed";
      return;
    }
    std::string notice =
        "Replaced " + std::to_string(matches.size()) + " occurrences";
    if (search_.scan.count > matches.size()) {
      notice += " (cap reached: " +
                std::to_string(search_.scan.count - matches.size()) +
                " more not replaced)";
    }
    status_notice_ = std::move(notice);
    return;
  }

  const auto [first, second] =
      tab().editor.selections().front().range(tab().doc);
  const std::optional<std::size_t> index =
      editor::current_match_index(matches, first, second);
  if (!index)
    return;
  const editor::Search_match match = matches[*index];
  const std::string text =
      expandable ? expand_replacement(&captures[*index], replacement)
                 : replacement;
  if (!tab().editor.apply_replacements({{match.start, match.end, text}},
                                       "replace")) {
    status_notice_ = "Replace failed";
    return;
  }
  // Advance through the KNOWN list instead of waiting for a rescan: the
  // document change restarts the scan, and on a big file the fresh results
  // arrive ticks later (the old code showed "No matches" meanwhile). The
  // replaced match is gone; everything after it shifted by the edit delta.
  const std::ptrdiff_t delta =
      static_cast<std::ptrdiff_t>(text.size()) -
      static_cast<std::ptrdiff_t>(match.end - match.start);
  auto &known = search_.scan.matches;
  if (*index < known.size() && known[*index].start == match.start &&
      known[*index].end == match.end)
    known.erase(known.begin() + static_cast<std::ptrdiff_t>(*index));
  for (std::size_t i = *index; i < known.size(); ++i) {
    known[i].start = static_cast<std::size_t>(
        static_cast<std::ptrdiff_t>(known[i].start) + delta);
    known[i].end = static_cast<std::size_t>(
        static_cast<std::ptrdiff_t>(known[i].end) + delta);
  }
  auto &known_captures = search_.scan.captures;
  if (*index < known_captures.size())
    known_captures.erase(known_captures.begin() +
                         static_cast<std::ptrdiff_t>(*index));
  for (editor::Regex_captures &captures_row : known_captures) {
    for (auto &[first, second] : captures_row.span) {
      if (first == editor::k_no_group)
        continue;
      first =
          static_cast<std::size_t>(static_cast<std::ptrdiff_t>(first) + delta);
      second =
          static_cast<std::size_t>(static_cast<std::ptrdiff_t>(second) + delta);
    }
  }
  if (*index < known.size()) {
    select_search_match(known[*index]);
    note_search_result(*index, known.size());
  } else {
    status_notice_ = "No matches: " + *search_.query;
  }
}

} // namespace otter::app
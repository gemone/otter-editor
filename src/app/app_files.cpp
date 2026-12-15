#include "app/app.h"
#include "app/progress.h"
#include "app/session.h"
#include "document/property.h"
#include "editor/wrap.h"
#include "file/file.h"
#include "file/operations.h"
#include "git/cache.h"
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
#include "platform/file_stat.h"
#include "platform/heap.h"
#include "platform/mmap.h"
#include "platform/path.h"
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
using namespace detail;

// -- open-document watching -------------------------------------------------

void App::watch_path(const std::string &path) {
  // Lazily create the backend on the first successful open. Null means the
  // platform has no watcher: the editor behaves exactly as before.
  if (!watcher_) {
    watcher_ = file::File_watcher::create();
    if (!watcher_)
      return;
  }
  // An unreadable parent is not an error worth a UI: the file simply goes
  // unwatched. watch_file is idempotent for an already-registered path.
  const std::string key = watch_key(platform::path_from_utf8(path));
  if (!key.empty())
    static_cast<void>(watcher_->watch_file(key));
}

std::string App::watched_path() const {
  const Tab &active = tab();
  if (watcher_ == nullptr || !active.session.has_path())
    return {};
  const std::string key =
      watch_key(platform::path_from_utf8(active.session.path()));
  return key.empty() || !watcher_->watching(platform::path_from_utf8(key))
             ? std::string{}
             : key;
}

void App::unwatch_key(const std::string &key) {
  if (key.empty())
    return;
  if (watcher_)
    watcher_->unwatch(platform::path_from_utf8(key)); // no-op when unregistered
  pending_watch_.erase(key);
}

void App::unwatch_key_for_test(const std::filesystem::path &path) {
  unwatch_key(watch_key(path));
}

void App::rewatch_path(const std::string &old_path,
                       const std::string &new_path) {
  // A save-as or a rename moves the registration: the old name's queued
  // events would name a file the buffer no longer is.
  if (!old_path.empty())
    unwatch_key(watch_key(platform::path_from_utf8(old_path)));
  watch_path(new_path);
}

void App::forget_path(Tab &t) {
  // The buffer (and its undo history) stays; only the name and the
  // registration go, so a later save asks for a name instead of
  // recreating the deleted file.
  if (t.session.has_path())
    unwatch_key(watch_key(platform::path_from_utf8(t.session.path())));
  t.session.adopt("");
  // No path, no loaded-file baseline: a later save-as records a fresh one.
  t.loaded_stat.reset();
  // The tab's session row lost its path: the throttled session write must
  // know (the row will now serialize as untitled).
  note_session_change();
}

void App::note_save_for_watch(const std::string &path, std::uint64_t now_ms) {
  last_save_path_ = watch_key(platform::path_from_utf8(path));
  last_save_ms_ = now_ms;
}

void App::handle_watch_event(const file::Watch_event &event,
                             std::uint64_t now_ms) {
  // Metadata invalidation runs before every route and every early return:
  // the event means this path's stat changed, and a create/delete/rename
  // also changed the parent directory's entry set. The tree's next listing
  // (which may be triggered by the very debounce below) then re-stats
  // exactly the affected entries.
  stat_cache_.invalidate(event.path);
  if (!event.path.parent_path().empty())
    stat_cache_.invalidate_dir(event.path.parent_path());
  const std::string key = watch_key(event.path);
  // Tree watches route first: an event for a watched dir (the dir itself)
  // or for an entry inside one collapses to "refresh this dir" through the
  // same 150 ms trailing debounce. The event still falls through to the tab
  // path below — the same path can be an open document at once, and the
  // tree refresh must not swallow the tab's copy.
  if (!key.empty()) {
    if (tree_watched_.contains(key)) {
      const bool gone = event.kind == file::Watch_kind::deleted ||
                        event.kind == file::Watch_kind::renamed;
      // The dir_deleted flag is sticky across the debounce window: a
      // delete followed by a re-create must still re-list the parent.
      detail::Tree_pending_refresh &pending = tree_pending_[key];
      pending.due_ms = now_ms + kWatchDebounceMs;
      pending.dir_deleted |= gone;
    } else {
      const std::string parent = watch_key(event.path.parent_path());
      if (!parent.empty() && tree_watched_.contains(parent)) {
        // Bump the due time only: dir_deleted is sticky across the window,
        // and a child event must not clear a delete that landed earlier in
        // the same debounce span.
        detail::Tree_pending_refresh &pending = tree_pending_[parent];
        pending.due_ms = now_ms + kWatchDebounceMs;
      }
    }
  }
  // Git invalidation: an event for a watched repository file (index/HEAD)
  // or for an entry inside a watched refs directory marks the snapshot
  // dirty. This route does not return here: the same path can be an open
  // document too, and the event must reach that policy as well.
  const std::string parent = watch_key(event.path.parent_path());
  if (git_cache_ && git_cache_->root() &&
      (((!key.empty()) && git_watched_.contains(key)) ||
       (!parent.empty() && git_watched_.contains(parent)))) {
    git_cache_->mark_dirty();
    // A new nested ref directory (refs/heads/feature) arrives as a child
    // event of a refs root; re-register so the new directory's files are
    // event-fresh too. The handler runs on poll()'s returned copy, so
    // mutating the registration set here is safe.
    const std::filesystem::path common = git_common_dir();
    if (!common.empty()) {
      const std::string refs = watch_key(common / "refs");
      const std::string heads = watch_key(common / "refs" / "heads");
      const std::string remotes = watch_key(common / "refs" / "remotes");
      const auto names_root = [&](const std::string &name) {
        return !name.empty() &&
               (name == refs || name == heads || name == remotes);
      };
      if (names_root(key) || names_root(parent))
        git_sync_watches();
    }
  }
  // Every open tab's file is watched in this detail; an event for a path
  // nothing registered is stale (a closed tab, a retarget).
  if (key.empty() || watcher_ == nullptr || !watcher_->watching(key))
    return;
  // Our own save's temp+rename shows up as an event for the target. Ignore
  // events for the saved path inside the suppression window (a save that
  // finishes just before the event drains is still covered).
  if (!last_save_path_.empty() && key == last_save_path_ &&
      now_ms >= last_save_ms_ && now_ms - last_save_ms_ < kWatchSelfWriteMs)
    return;
  // Trailing debounce: the latest event for a path supersedes any older
  // one, so a temp+rename save (or modify-then-delete) reports its final
  // state exactly once.
  pending_watch_[key] = detail::Pending_watch_event{event, now_ms + kWatchDebounceMs};
}

// One debounce table's due entries: the (due_ms, key) pairs due at or
// before `now_ms`, due time first. The tab path applies oldest-first (the
// earliest event's state decides what the user sees); the tree path is
// order-insensitive but shares the shape.
template <typename Pending>
static std::vector<std::pair<std::uint64_t, std::string>>
drain_due(const Pending &pending, std::uint64_t now_ms) {
  std::vector<std::pair<std::uint64_t, std::string>> due;
  for (const auto &[key, entry] : pending)
    if (entry.due_ms <= now_ms)
      due.emplace_back(entry.due_ms, key);
  std::sort(due.begin(), due.end());
  return due;
}

bool App::watch_events_due(std::uint64_t now_ms) {
  bool dirty = false;

  // Tree refreshes drain first: the same batch can carry a child event
  // that both a watched dir and an open tab care about, and the tree
  // should re-list before the tab policy decides on notices.
  for (const auto &[due_ms, key] : drain_due(tree_pending_, now_ms)) {
    const auto it = tree_pending_.find(key);
    if (it == tree_pending_.end())
      continue;
    const bool dir_deleted = it->second.dir_deleted;
    tree_pending_.erase(it);
    if (apply_tree_watch(key, dir_deleted, now_ms))
      dirty = true;
  }

  // Apply in due order across every watched path.
  for (const auto &[due_ms, key] : drain_due(pending_watch_, now_ms)) {
    const auto it = pending_watch_.find(key);
    if (it == pending_watch_.end())
      continue;
    const file::Watch_event event = it->second.event;
    pending_watch_.erase(it);
    if (apply_watch_event(event))
      dirty = true;
  }
  return dirty;
}

// A clean buffer adopts the disk content silently and restores the SAVED
// BYTE (clamped to the new length): the caret is byte-authority, so the
// absolute position survives whenever the bytes above it did — the session
// pass-2 pattern, replayed when a background tab with a latched change is
// switched to. False keeps the buffer (the reload already set the notice).
bool App::adopt_external_content(const std::string &path) {
  Tab &t = tab();
  const std::size_t saved_byte = t.editor.cursor().byte();
  std::string content;
  std::shared_ptr<const platform::Mapped_file> mapped;
  std::optional<platform::File_stat> loaded_stat;
  if (!read_for_open(path, t.session, content, mapped, loaded_stat))
    return false;
  finish_buffer_swap(path, std::move(content), std::move(mapped),
                     std::move(loaded_stat));
  t.editor.select_range(saved_byte, saved_byte);
  if (Editor_pane *focused = focused_editor_pane())
    if (Tab *focused_tab = focused->tab())
      focused->view->viewport().ensure_cursor_visible(
          focused_tab->editor.cursor().line(focused_tab->doc));
  return true;
}

bool App::apply_watch_event(const file::Watch_event &event) {
  const std::string key = watch_key(event.path);
  // A closed tab or a retarget since queueing makes the event stale.
  if (key.empty() || watcher_ == nullptr || !watcher_->watching(key))
    return false;
  Tab *const owner = find_tab_by_key(key);
  if (owner == nullptr)
    return false;
  switch (event.kind) {
  case file::Watch_kind::created:
  case file::Watch_kind::renamed:
    return false; // open-document watching ignores these for now
  case file::Watch_kind::deleted:
    forget_path(*owner);
    if (owner != &tab()) {
      // The notice waits for the switch-in; the path is already gone.
      owner->external_change = Tab::External_change::deleted;
      return false;
    }
    update_title();
    return announce_change(Tab::External_change::deleted);
  case file::Watch_kind::modified:
    break;
  }
  if (owner != &tab()) {
    // A background tab only latches: prompts and the silent adopt are the
    // active tab's, so the switch-in path resolves it then.
    owner->external_change = Tab::External_change::modified;
    return false;
  }
  // The tab's own save is writing: its events are expected (the self-write
  // window covers the ones that follow). Another tab's save does not
  // concern this file.
  if (save_in_flight_for(*owner))
    return false;
  if (announce_change(Tab::External_change::modified))
    return true;
  // A clean buffer adopts the disk content silently; while an edit job or
  // a streaming edit works on it the change latches for the service tick.
  if (reload_blocked()) {
    owner->external_change = Tab::External_change::modified;
    return false;
  }
  const std::string path =
      path_string(event.path).value_or(owner->session.path());
  return adopt_external_content(path);
}

// -- tree watching ----------------------------------------------------------

void App::sync_tree_watches() {
  // The generation gate first: only a tree mutation since the last
  // reconcile can have changed the wanted set, so the per-frame call is
  // otherwise a no-op — and an App that never roots a tree never pays for
  // a watcher backend at all.
  const std::uint64_t generation = file_tree_.generation();
  if (generation == tree_watch_generation_)
    return;
  tree_watch_generation_ = generation;
  // The wanted list, pre-order: the root first, then the visible
  // expanded dirs — the same derivation apply_tree_watch's
  // watched_tree_node uses (the root qualifies even though visible()
  // excludes it). Empty keys (unrepresentable names) are skipped: the
  // reconcile maps keys, not nodes.
  std::vector<std::string> wanted;
  if (const file::TreeNode *root = file_tree_.root_node()) {
    const std::string root_key = watch_key(root->path);
    if (!root_key.empty())
      wanted.push_back(root_key);
  }
  for (const file::TreeNode *node : file_tree_.visible())
    if (node->is_dir && node->expanded) {
      const std::string key = watch_key(node->path);
      if (!key.empty())
        wanted.push_back(key);
    }
  // Nothing to watch: an App that never rooted a tree (or has every dir
  // collapsed) never pays for a watcher backend.
  if (wanted.empty())
    return;
  // Tree watching is independent of open documents: the backend is created
  // on the first reconcile with something to watch — the same lazy
  // construction watch_path uses — so browse-only sessions watch their
  // expanded dirs too. A failed create leaves the generation consumed, so
  // the per-frame call does not retry the construction in a loop.
  if (!watcher_) {
    watcher_ = file::File_watcher::create();
    if (!watcher_)
      return;
  }
  const std::set<std::string> wanted_keys(wanted.begin(), wanted.end());
  const std::uint64_t now = history::now_ms();
  const detail::Tree_watch_diff diff =
      tree_watch_reconcile(std::move(wanted), tree_watched_, tree_touch_stamps_,
                           now, kMaxTreeWatchDirs);
  for (const std::string &key : diff.evict) {
    watcher_->unwatch(key);
    tree_watched_.erase(key);
  }
  for (const std::string &key : diff.add) {
    // A failed registration stays unregistered and unstamped; the next
    // generation bump reconciles again. No notice: a vanished directory is
    // the reconcile's normal degrade, like the one-shot degraded() latch.
    if (watcher_->watch_dir(key)) {
      tree_watched_.insert(key);
      tree_touch_stamps_[key] = now;
    }
  }
  // Prune the stamps of keys that left the wanted set (collapsed, rooted
  // away). A cap eviction is NOT a prune: the evicted dir keeps its stamp,
  // so it stays ranked old instead of rotating back in as "touched now".
  for (auto it = tree_touch_stamps_.begin(); it != tree_touch_stamps_.end();) {
    if (!wanted_keys.contains(it->first))
      it = tree_touch_stamps_.erase(it);
    else
      ++it;
  }
}

detail::Tree_watch_diff
App::tree_watch_reconcile(std::vector<std::string> wanted,
                          const std::set<std::string> &registered,
                          const std::map<std::string, std::uint64_t> &stamps,
                          std::uint64_t now, std::size_t cap) {
  detail::Tree_watch_diff out;
  // A dir not yet stamped (just expanded) ranks as touched now, so the
  // newest expansions win the cap; ties fall back to the traversal order,
  // which puts the root — and every ancestor — ahead of its descendants.
  auto rank = [&](const std::string &key) {
    const auto it = stamps.find(key);
    return it == stamps.end() ? now : it->second;
  };
  // The root — always wanted[0] by the caller's contract — is PINNED: it
  // never competes for the cap, so the always-watching root can never be
  // the first cap casualty.
  std::size_t pinned = 0;
  std::set<std::string> kept_keys;
  if (!wanted.empty()) {
    kept_keys.insert(wanted.front());
    pinned = 1;
  }
  std::vector<std::size_t> order(wanted.size() - pinned);
  for (std::size_t i = 0; i < order.size(); ++i)
    order[i] = i + pinned;
  std::stable_sort(order.begin(), order.end(),
                   [&](std::size_t a, std::size_t b) {
                     return rank(wanted[a]) > rank(wanted[b]);
                   });
  // kept_count bounds the NON-ROOT keeps: the pinned head rides outside
  // the cap, so kMaxTreeWatchDirs bounds expanded dirs beyond the root.
  const std::size_t kept_count = std::min(cap, order.size());
  for (std::size_t i = 0; i < kept_count; ++i)
    kept_keys.insert(wanted[order[i]]);
  // add: kept but not (yet) registered — a new expansion, or a dir whose
  // earlier registration died (self-deleted). evict: registered but no
  // longer kept — collapsed, rooted away, or pushed out by the cap.
  for (const std::string &key : wanted)
    if (kept_keys.contains(key) && !registered.contains(key))
      out.add.push_back(key);
  for (const std::string &key : registered)
    if (!kept_keys.contains(key))
      out.evict.push_back(key);
  return out;
}

bool App::apply_tree_watch(const std::string &key, bool dir_deleted,
                           std::uint64_t now_ms) {
  // A root swap or an unwatch since queueing: the event is stale.
  // tree_watched_ is the registration record; a watching(key) re-check
  // would only re-ask the watcher what the set already knows.
  if (watcher_ == nullptr || !tree_watched_.contains(key))
    return false;
  if (dir_deleted) {
    // The watched directory itself vanished (deleted or renamed aside):
    // the watch is dead, and the parent's listing must re-read to show the
    // removal.
    watcher_->unwatch(key);
    tree_watched_.erase(key);
    const std::string parent_key =
        watch_key(platform::path_from_utf8(key).parent_path());
    if (!parent_key.empty() && tree_watched_.contains(parent_key) &&
        watched_tree_node(parent_key) != nullptr) {
      tree_pending_[parent_key] = {now_ms + kWatchDebounceMs, false};
      return true;
    }
    // Nothing watches the parent (cap-evicted, or the watched dir was the
    // root itself): a full refresh re-lists the removal.
    file_tree_.refresh();
    return true;
  }
  // A child event: the node must still be a materialized expanded
  // directory — a collapse (or a rebuild that dropped it) between event
  // and apply wins; sync_tree_watches already unwatched it on the
  // collapse's own generation bump.
  if (watched_tree_node(key) == nullptr)
    return false;
  file_tree_.refresh_node(platform::path_from_utf8(key));
  return true;
}

const file::TreeNode *App::watched_tree_node(const std::string &key) const {
  const file::TreeNode *root = file_tree_.root_node();
  if (root == nullptr)
    return nullptr;
  if (key == watch_key(root->path))
    return root;
  // A materialized expanded dir is exactly a visible() node with both
  // flags set (the root is excluded from visible() and handled above).
  for (const file::TreeNode *node : file_tree_.visible())
    if (node->is_dir && node->expanded && watch_key(node->path) == key)
      return node;
  return nullptr;
}

void App::clear_tree_watches() {
  tree_pending_.clear();
  if (watcher_ != nullptr)
    for (const std::string &key : tree_watched_)
      watcher_->unwatch(key);
  tree_watched_.clear();
  tree_touch_stamps_.clear();
}

bool App::announce_change(Tab::External_change kind) {
  if (kind == Tab::External_change::deleted) {
    post_message(Severity::warn, "file deleted on disk");
    return true;
  }
  if (unsaved(tab())) {
    // Local edits are newer than the disk copy: never discard them
    // silently, just say the file changed.
    post_message(Severity::warn, "file changed on disk");
    return true;
  }
  return false;
}

// A settled git status read just walked the worktree: a checkout, a stash
// pop or an external tool can rewrite open files with no watcher event this
// App can route. Stat every open document against the metadata it was
// loaded/saved with and latch the existing stale notice. This mirrors the
// watcher policy instead of inventing a second reload path:
//   - an ACTIVE tab that can resolve now only latches; the same tick's
//     resolve_external_change owns the decision (clean -> silent adopt,
//     dirty -> announce posts once, busy -> latch stays);
//   - a BACKGROUND tab, or an active tab whose resolve has to wait (edit
//     job, streaming edit, git edit lock), also posts the notice now.
// The re-check itself NEVER reloads, so a dirty buffer keeps its bytes.
//
// Tradeoff (A6): the gate is a real install (install_seq advanced). A
// rewrite whose porcelain status is unchanged (e.g. one modified file
// rewritten again) produces no new install, so this fallback cannot see it;
// the file watcher owns open documents, and this re-check is the fallback
// for real installs. A stat failure (the file is gone) does NOT latch:
// deletion stays the watcher's case, so a missed delete is reported by the
// watcher path rather than guessed here.
void App::recheck_stale_tabs() {
  const std::uint64_t active_id = active_tab_id();
  for (const auto &holder : tabs_) {
    Tab &t = *holder;
    if (!t.session.has_path())
      continue;
    // The write owns the file; its completion records the fresh metadata.
    if (save_in_flight_for(t))
      continue;
    // Already latched by a watcher event or an earlier install: the notice
    // was posted then (idempotent against a later watcher event).
    if (t.external_change != Tab::External_change::none)
      continue;
    // Without a load/save baseline there is nothing to compare against
    // (GIT_EDITOR's message.txt tab and other generated buffers).
    if (!t.loaded_stat)
      continue;
    ++stale_recheck_stats_;
    // Follow symlinks: the reader consumed the target's bytes.
    const std::optional<platform::File_stat> now =
        platform::stat_follow(platform::path_from_utf8(t.session.path()));
    if (!now)
      continue; // gone (A5): the watcher owns the deleted case
    if (now->mtime_ns == t.loaded_stat->mtime_ns &&
        now->size == t.loaded_stat->size)
      continue;
    t.external_change = Tab::External_change::modified;
    // Latch-time baseline refresh (A2): this disk state is now the reported
    // one, so the next unrelated install does not warn again; a FURTHER
    // rewrite still differs.
    t.loaded_stat = now;
    // An active, unblocked tab resolves in the same service tick: its
    // policy decides adopt-vs-notice, so posting here would double-report.
    if (t.id == active_id && !reload_blocked() && !git_edit_lock_)
      continue;
    post_message(Severity::warn, "file changed on disk");
  }
}

// -- file operations ---------------------------------------------------------

std::optional<std::filesystem::path> App::file_selection() const {
  // A focused sidebar OWNS the target: with nothing selected it has no answer
  // and must not silently fall back to the open document (`d` would delete a
  // file the user never picked).
  if (focused_file_tree() != nullptr) {
    if (file_tree_.selected().empty())
      return std::nullopt;
    return absolute_path(file_tree_.selected());
  }
  if (tab().session.has_path()) {
    try {
      // Absolute so file_base_dir and resolve_typed_path() join onto one base
      // even when the document was opened with a relative path.
      return absolute_path(platform::path_from_utf8(tab().session.path()));
    } catch (const std::exception &) {
      return std::nullopt;
    }
  }
  return std::nullopt;
}

std::optional<std::filesystem::path> App::file_base_dir() const {
  std::error_code ec;
  if (const auto selection = file_selection()) {
    // A selected directory is its own base; a selected file's parent is.
    if (std::filesystem::is_directory(*selection, ec) && !ec)
      return *selection;
    return selection->parent_path();
  }
  // No selection and no document: fall back to the tree root itself, but only
  // when a valid root exists (an empty root must surface as a notice).
  if (file_tree_.root_node() != nullptr && !file_tree_.root().empty())
    return absolute_path(file_tree_.root());
  return std::nullopt;
}

std::optional<std::filesystem::path>
App::resolve_typed_path(const std::filesystem::path &base,
                        const std::string &typed) {
  if (typed.empty())
    return std::nullopt;
  std::filesystem::path path(typed);
  // A prefill carries the absolute base, so most submits are already
  // absolute; a bare name typed over it resolves inside the base directory.
  if (path.is_relative())
    path = base / path;
  return path.lexically_normal();
}

void App::refresh_tree_after_operation(const std::filesystem::path &select) {
  // Whole-tree refresh: create/rename/delete can touch any expanded node, and
  // this model's refresh preserves the expanded set and the selection.
  file_tree_.refresh();
  if (!select.empty())
    static_cast<void>(file_tree_.select_path(select));
}

bool App::apply_file_new(const std::filesystem::path &target, bool directory) {
  const auto text = path_string(target);
  if (!text) {
    status_notice_ = "Cannot use this path";
    return false;
  }
  const file::Result<void> created =
      directory ? file::create_directory(*text) : file::create_file(*text);
  if (!created) {
    status_notice_ = file::message(created.error());
    return false;
  }
  refresh_tree_after_operation(target);
  post_message(Severity::success,
               (directory ? "Created directory " : "Created file ") + *text);
  return true;
}

bool App::rename_on_disk(const std::filesystem::path &from,
                         const std::filesystem::path &to, const char *verb) {
  const auto from_text = path_string(from);
  const auto to_text = path_string(to);
  if (!from_text || !to_text) {
    status_notice_ = "Cannot use this path";
    return false;
  }
  // Which tabs hold the file is decided BEFORE the operation: the identity
  // compare needs both paths to still exist.
  const auto holders = tabs_holding(from);
  if (auto renamed = file::rename(*from_text, *to_text); !renamed) {
    status_notice_ = file::message(renamed.error());
    return false;
  }
  // An open document must move its tab(s) with it: otherwise a later save
  // writes the OLD name and the buffer is orphaned from the tree.
  if (tabs_follow_rename(holders, from, *to_text))
    update_title();
  refresh_tree_after_operation(to);
  post_message(Severity::success, std::string(verb) + " to " + *to_text);
  return true;
}

bool App::apply_file_rename(const std::filesystem::path &old_path,
                            const std::filesystem::path &new_path) {
  return rename_on_disk(old_path, new_path, "Renamed");
}

bool App::apply_file_delete(const std::filesystem::path &target) {
  const auto text = path_string(target);
  if (!text) {
    status_notice_ = "Cannot use this path";
    return false;
  }
  // Which tabs hold the file is decided BEFORE removing it: the identity
  // compare needs the file to exist.
  const auto holders = tabs_holding(target);
  // symlink_status, not is_directory: is_directory follows the link and would
  // send a symlink-to-directory to remove_directory, which rejects it as
  // not_a_directory. A link is removed as the link (remove_file).
  std::error_code ec;
  const auto status = std::filesystem::symlink_status(target, ec);
  const bool is_dir =
      !ec && status.type() == std::filesystem::file_type::directory;
  // Empty-directory-only by design: remove_directory refuses a populated
  // directory and the notice says why.
  const file::Result<void> removed =
      is_dir ? file::remove_directory(*text) : file::remove_file(*text);
  if (!removed) {
    status_notice_ = file::message(removed.error());
    return false;
  }
  // Deleting an open document leaves a live buffer naming a missing path;
  // drop the name (in every tab holding it) so a later save prompts for a
  // name instead of silently recreating the file just deleted.
  if (!holders.empty()) {
    // The registration was made under the tab's own spelling of the name
    // and under the operation's; both go. A background tab's notice waits
    // for its switch-in.
    const Tab *active = &tab();
    bool active_affected = false;
    for (Tab *holder : holders) {
      forget_path(*holder);
      if (holder != active)
        holder->external_change = Tab::External_change::deleted;
      active_affected |= holder == active;
    }
    unwatch_key(watch_key(target));
    if (active_affected)
      update_title();
  }
  refresh_tree_after_operation({});
  post_message(Severity::success, "Deleted " + *text);
  return true;
}

bool App::apply_file_copy(const std::filesystem::path &source,
                          const std::filesystem::path &destination) {
  const auto source_text = path_string(source);
  const auto destination_text = path_string(destination);
  if (!source_text || !destination_text) {
    status_notice_ = "Cannot use this path";
    return false;
  }
  if (auto copied = file::copy_file(*source_text, *destination_text); !copied) {
    status_notice_ = file::message(copied.error());
    return false;
  }
  // A copy leaves the original as the document's path.
  refresh_tree_after_operation(destination);
  post_message(Severity::success, "Copied to " + *destination_text);
  return true;
}

bool App::apply_file_move(const std::filesystem::path &source,
                          const std::filesystem::path &destination) {
  return rename_on_disk(source, destination, "Moved");
}

void App::start_file_new(bool directory) {
  const auto base = file_base_dir();
  if (!base) {
    status_notice_ = "No directory to create in";
    return;
  }
  const auto base_text = path_string(*base);
  if (!base_text) {
    status_notice_ = "Cannot use this path";
    return;
  }
  // Prefill with the base directory plus a separator: the user types the
  // name straight after it, and an absolute typed path still overrides it.
  std::filesystem::path prefill = *base;
  if (base_text->empty() ||
      (base_text->back() != '/' && base_text->back() != '\\'))
    prefill += std::filesystem::path::preferred_separator;
  const auto prefill_text = path_string(prefill);

  detail::Prompt prompt;
  prompt.title = directory ? "New directory: " : "New file: ";
  prompt.line.buffer = prefill_text.value_or(*base_text);
  prompt.line.caret = prompt.line.buffer.size();
  prompt.cancel = [] {};
  const bool as_directory = directory;
  prompt.submit = [this, base = *base, as_directory](const std::string &typed) {
    const auto target = resolve_typed_path(base, typed);
    if (!target) {
      status_notice_ = "No path given";
      return;
    }
    static_cast<void>(apply_file_new(*target, as_directory));
  };
  open_prompt(std::move(prompt));
}

void App::start_file_rename() {
  const auto selection = file_selection();
  if (!selection) {
    status_notice_ = "No file selected";
    return;
  }
  const auto name = path_string(selection->filename());
  if (!name) {
    status_notice_ = "Cannot use this path";
    return;
  }
  detail::Prompt prompt;
  prompt.title = "Rename to: ";
  prompt.line.buffer = *name;
  prompt.line.caret = prompt.line.buffer.size();
  prompt.cancel = [] {};
  prompt.submit = [this, old_path = *selection,
                   base = selection->parent_path()](const std::string &typed) {
    const auto target = resolve_typed_path(base, typed);
    if (!target) {
      status_notice_ = "No path given";
      return;
    }
    static_cast<void>(apply_file_rename(old_path, *target));
  };
  open_prompt(std::move(prompt));
}

void App::start_file_delete() {
  const auto selection = file_selection();
  if (!selection) {
    status_notice_ = "No file selected";
    return;
  }
  const auto text = path_string(*selection);
  if (!text) {
    status_notice_ = "Cannot use this path";
    return;
  }
  // The card appends its own " [y/N]" hint (the default is no), so the
  // confirmation reads "Delete <path>?" with Enter declining.
  open_modal_popup(
      "Delete", "Delete " + *text + "?", /*default_yes=*/false,
      [this, path = *selection] { static_cast<void>(apply_file_delete(path)); },
      [] {}, Severity::warn);
}

void App::start_file_copy(bool move) {
  const auto selection = file_selection();
  if (!selection) {
    status_notice_ = "No file selected";
    return;
  }
  const auto source_text = path_string(*selection);
  if (!source_text) {
    status_notice_ = "Cannot use this path";
    return;
  }
  detail::Prompt prompt;
  prompt.title = move ? "Move to: " : "Copy to: ";
  prompt.line.buffer = *source_text;
  prompt.line.caret = prompt.line.buffer.size();
  prompt.cancel = [] {};
  prompt.submit = [this, source = *selection, base = selection->parent_path(),
                   move](const std::string &typed) {
    const auto target = resolve_typed_path(base, typed);
    if (!target) {
      status_notice_ = "No path given";
      return;
    }
    static_cast<void>(move ? apply_file_move(source, *target)
                           : apply_file_copy(source, *target));
  };
  open_prompt(std::move(prompt));
}

bool App::start_save(const std::string &path, bool save_as) {
  if (save_)
    return false;
  // Any save start clears the last failure: the save-all batch reads it only
  // for the write it just waited on.
  last_save_failed_path_.clear();
  // Two tabs must never name one file: the watch registration, the disk
  // watcher's owner routing and the open-or-switch lookup all key by it.
  if (save_as) {
    if (Tab *other = find_tab_by_path(path);
        other != nullptr && other != &tab()) {
      status_notice_ = "That file is open in another tab";
      return false;
    }
  }
  // (B2) The veto hook: any callback returning boolean false abandons
  // this save with a status notice — the write (and the typing-run seal
  // below it) never happens.
  if (emit_script_hook(*this, "on_before_save", path)) {
    status_notice_ = "save canceled by hook";
    return false;
  }
  // Seal the open typing burst first: the snapshot seq must name a journal
  // node, and the saved bytes include that burst.
  tab().editor.end_typing_run();
  // (B3, ruling 8) format-before-save: the slot's replacement batch
  // applies as ONE undo group before the snapshot, so the saved bytes are
  // the formatted ones (and one undo step brings the user back). Any
  // failure — no slot, nil, an error, an empty or malformed batch — skips
  // formatting and saves as-is. This runs after the veto hook, on both
  // the save and save-as paths (they share start_save).
  if (script_ != nullptr) {
    if (auto edits = script_->format_before_save(tab().doc)) {
      std::vector<editor::Text_replacement> rows;
      rows.reserve(edits->size());
      for (script::Format_edit &edit : *edits)
        rows.push_back(editor::Text_replacement{edit.start, edit.finish,
                                                std::move(edit.text)});
      tab().editor.apply_replacements(std::move(rows), "format-before-save");
    }
  }
  const std::optional<std::uint64_t> token = tab().editor.save_point();
  document::Document_snapshot snapshot = tab().doc.snapshot();

  auto job = std::make_unique<detail::Save_job>();
  job->owner = &tab(); // the completion routes back to this tab
  job->total = snapshot.byte_length;
  job->path = path;
  job->save_as = save_as;
  job->token = token;
  job->revision = snapshot.revision;

  // The worker touches only the immutable snapshot: no Document, no rope,
  // no Editor. The buffer stays editable while the write runs.
  detail::Save_job *raw = job.get();
  job->thread = std::jthread([raw, snap = std::move(snapshot),
                              path](std::stop_token stop) {
    constexpr std::size_t kChunk = 1024 * 1024;
    history::Block_hash_builder blocks;
    file::Error error{file::Error_code::write_failed, path, 0,
                      "save cancelled"};
    auto written = file::write_atomic_stream(
        path, [&](const file::Sink &sink) -> file::Result<void> {
          const auto emit = [&](std::string_view chunk) {
            if (stop.stop_requested())
              return false;
            blocks.update(chunk);
            if (auto put = sink(chunk); !put) {
              error = put.error();
              return false;
            }
            raw->progress.fetch_add(chunk.size(), std::memory_order_relaxed);
            return true;
          };
          for (const auto &span : snap.spans) {
            bool ok = true;
            if (span.mapping) {
              for (std::uint64_t off = 0; off < span.length; off += kChunk) {
                const std::uint64_t n =
                    std::min<std::uint64_t>(kChunk, span.length - off);
                if (!emit(span.mapping->view(span.file_offset + off, n))) {
                  ok = false;
                  break;
                }
                // pages just copied out are not needed again this pass
                span.mapping->drop_cache(span.file_offset + off, n);
              }
            } else {
              const std::string_view text = span.text;
              for (std::size_t off = 0; off < text.size(); off += kChunk) {
                if (!emit(text.substr(off, kChunk))) {
                  ok = false;
                  break;
                }
              }
            }
            if (!ok)
              return std::unexpected(error);
          }
          return {};
        });
    detail::Save_outcome outcome;
    if (written)
      outcome.blocks = blocks.finish();
    outcome.written = std::move(written);
    std::lock_guard<std::mutex> lock(raw->mutex);
    raw->outcome = std::move(outcome);
  });
  save_ = std::move(job);
  return true;
}

void App::trim_heap() { platform::trim_heap(); }

void App::debug_memory_dump(const char *when) const {
  if (!debug_mem_)
    return;
  std::size_t rss_kb = 0;
  if (FILE *f = fopen("/proc/self/statm", "r")) {
    long total_pages = 0;
    long resident = 0;
    if (fscanf(f, "%ld %ld", &total_pages, &resident) == 2)
      rss_kb = static_cast<std::size_t>(resident) * 4; // 4 KiB pages
    fclose(f);
  }
  const platform::Allocator_stats alloc = platform::allocator_stats();
  if (alloc.known)
    fprintf(stderr,
            "[mem] %s rss=%.1fMiB inuse=%.1fMiB arena=%.1fMiB mmap=%.1fMiB "
            "%s\n",
            when, rss_kb / 1024.0, alloc.in_use / 1048576.0,
            alloc.arena / 1048576.0, alloc.mmapped / 1048576.0,
            tab().editor.debug_memory().c_str());
  else
    fprintf(stderr, "[mem] %s rss=%.1fMiB allocator=n/a %s\n", when,
            rss_kb / 1024.0, tab().editor.debug_memory().c_str());
}

std::vector<std::string> App::sample_progress() const {
  Progress_readings readings;
  readings.saving = save_ != nullptr;
  readings.save_percent = save_percent();
  readings.cutting = tab().editor.has_pending_edit_job();
  readings.cut_percent = tab().editor.pending_edit_percent();
  readings.replaying = tab().editor.history_replay_active();
  readings.replay_redo = tab().editor.history_replay_redo();
  readings.replay_percent = tab().editor.history_replay_percent();
  readings.pasting = tab().editor.paste_active();
  readings.paste_percent = tab().editor.paste_percent();
  readings.paste_pending = tab().editor.paste_pending();
  return otter::app::progress_badges(readings);
}

void App::sample_completions() {
  for (const auto &t : tabs_) {
    const editor::Editor &editor = t->editor;
    if (const auto done = t->paste_tracker.sample(editor.paste_active(),
                                                  editor.paste_total())) {
      // The badge vanishing is the signal for a small paste; a large one gets
      // the positive toast the docs promise (docs/notifications.md §3c).
      if (done->bytes >= kProgressive_paste_min)
        post_message(Severity::success, "Pasted " + format_size(done->bytes));
    }

    const std::optional<editor::Editor::Pending_edit_info> cut =
        editor.pending_edit_info();
    if (const auto done = t->cut_tracker.sample(cut && cut->completes_as_cut,
                                                cut ? cut->total : 0)) {
      if (done->bytes >= kCut_toast_min)
        post_message(Severity::success, "Cut " + format_size(done->bytes));
    }

    if (const auto done = t->replay_tracker.sample(
            editor.history_replay_active(), editor.history_replay_bytes(),
            editor.history_replay_redo())) {
      // A metadata-only chain would read "0 KiB": stay silent. A quick replay
      // is already its own feedback through the content change.
      const auto elapsed = std::chrono::steady_clock::now() - done->started;
      if (elapsed >= kReplay_toast_min && done->bytes > 0)
        post_message(Severity::success, (done->redo ? "Redid " : "Undid ") +
                                            format_size(done->bytes));
    }
  }
}

bool App::service_save() {
  if (!save_)
    return false;
  std::optional<detail::Save_outcome> outcome;
  {
    std::lock_guard<std::mutex> lock(save_->mutex);
    if (!save_->outcome)
      return false;
    outcome = std::move(*save_->outcome);
    save_->outcome.reset();
  }
  save_->thread.join();

  const std::string path = save_->path;
  const bool save_as = save_->save_as;
  const std::optional<std::uint64_t> token = save_->token;
  const std::uint64_t revision = save_->revision;
  // The tab the snapshot came from. It is still open: close_tab refuses a
  // tab whose save is in flight. It may no longer be the active one (the
  // user switched tabs mid-save), so every buffer write below goes to it
  // by address, never through tab().
  Tab *owner = save_->owner;
  save_.reset(); // the worker is joined
  // One read, before anything below can close `owner`: every drift check
  // compares against the revision the worker snapshotted, and the quit gate
  // must not touch `owner` after a latch close tore it down.
  const bool at_saved_revision = owner->doc.revision() == revision;
  // The close intent, read before the save hooks run: a hook that executes
  // a command (e.g. tab_close) can tear `owner` down mid-completion, so the
  // latch below must not read the flag through `owner` afterwards. The id is
  // hoisted with it (and while `owner` is provably live) for the same
  // reason: the retry card and the close branch outlive this frame's
  // liveness proof and must re-locate the tab by identity, never by a
  // possibly-freed pointer.
  const bool wants_close = owner->close_after_save;
  const std::uint64_t owner_id = owner->id;

  if (!outcome->written) {
    last_save_failed_path_ = path;
    const std::string why = file::message(outcome->written.error());
    log_.error("save failed for " + path + ": " + why);
    // Keep the sticky error (the failure must not vanish on its own) and
    // offer the retry on a modal card. The action must be non-throwing, like
    // every command handler. Retry dismisses the failure it answers and
    // re-runs the same save; Esc leaves the message alone.
    const std::uint64_t message_id =
        post_message(Severity::error, "Save failed — " + why);
    open_action_popup(
        "Save failed", why,
        {Popup_action{"Retry save",
                      [this, path, save_as, owner_id, message_id] {
                        // The retry saves the SAME buffer: its
                        // tab must still exist (it can have
                        // been closed after this job ended).
                        // Re-locate by the hoisted monotonic id
                        // — the captured pointer may be dead.
                        // The dead-tab case keeps its own
                        // dismissal here; everything else is
                        // the shared activate-before-save
                        // validation.
                        if (!index_of_tab(owner_id)) {
                          notifications_.dismiss(message_id);
                          return;
                        }
                        if (!activate_for_save_by_id(owner_id))
                          return; // refused: the error stays up
                        // Only a retry that actually started
                        // consumes the failure it answers; a
                        // refused start (another save in
                        // flight) leaves the sticky error up.
                        if (start_save(path, save_as))
                          notifications_.dismiss(message_id);
                      }}},
        Severity::error);
  } else {
    bool history_warned = false;
    if (!outcome->written->empty())
      deferred_unlink_ = *outcome->written; // Windows: old file moved aside
    if (save_as) {
      const std::string old_path = owner->session.path();
      owner->session.adopt(path);
      // The buffer changed identity: watch the new name, not the old one.
      // Do this before the suppression note so the fresh registration is
      // what the note applies to.
      rewatch_path(old_path, path);
      // The row's path changed identity: the throttled session write must
      // know.
      note_session_change();
    }
    // Our own temp+rename save lands as events; suppress them for a short
    // window so a subsequent external change is not lost behind them.
    note_save_for_watch(path, history::now_ms());
    // The suppression also hides the save's own metadata invalidation, so
    // drop the cached stat here: the next listing must see the new size.
    stat_cache_.invalidate(platform::path_from_utf8(path));
    stat_cache_.invalidate_dir(platform::path_from_utf8(path).parent_path());
    // The bytes on disk are now this buffer's: record the metadata the
    // status-install re-check compares against (a save-as lands at `path`;
    // following symlinks matches the read side).
    owner->loaded_stat = platform::stat_follow(platform::path_from_utf8(path));
    history::Save_anchor anchor;
    anchor.blocks = std::move(outcome->blocks);
    if (auto meta = platform::file_metadata(path); meta)
      anchor.meta = *meta;
    // Edits made while the worker wrote are not in the file: keep dirty.
    if (at_saved_revision) {
      owner->doc.mark_clean();
      // An interactive-editor tab is live: only a save that landed at the
      // snapshotted revision lets a later destruction accept the message.
      note_git_editor_saved(owner_id);
    }
    // A resolved conflict waits for exactly this: the disk now carries the
    // resolved bytes, so the `git add` can run.
    if (at_saved_revision) {
      const auto pending = std::find(merge_stage_after_save_.begin(),
                                     merge_stage_after_save_.end(), path);
      if (pending != merge_stage_after_save_.end()) {
        std::string stage_path = *pending;
        merge_stage_after_save_.erase(pending);
        queue_merge_stage(std::move(stage_path));
      }
    }
    // The notice lane belongs to the ACTIVE tab: a background owner's
    // completion leaves whatever the user is looking at alone.
    if (owner == &tab())
      status_notice_.clear();
    if (save_as) {
      // the buffer changed identity: carry its history to the new path's
      // journal (an untitled or streamed RAM history migrates here)
      const std::string undo_dir = history::undo_dir_for(path);
      if (!undo_dir.empty()) {
        if (auto moved =
                owner->editor.relocate_history(undo_dir, anchor, token);
            !moved) {
          // the bytes are saved; the old path's history stays behind (a
          // live instance owns the target, or the target is not writable)
          log_.warning("save-as: " + history::message(moved.error()));
          post_message(Severity::warn,
                       "Saved — undo history did not move to the new path");
          history_warned = true;
          owner->history_deferred_dir = undo_dir; // retry on the next save
        } else {
          owner->history_deferred_dir.clear();
        }
      } else {
        owner->editor.mark_saved(anchor,
                                 token); // no usable data dir: RAM anchor
        owner->history_deferred_dir.clear();
      }
    } else {
      history_warned = finish_save_history(*owner, anchor, token);
    }
    // Completion signal: a plain save's badge vanishing is otherwise the
    // only feedback, so success names the outcome. The undo-history warning
    // (if the same completion posted one) already says the bytes landed, so
    // it stands alone.
    if (!history_warned)
      post_message(Severity::success, "Saved");
    update_title();
    // (B2) The save hooks (path argument), once the write landed and the
    // history anchor settled — save and save-as both pass here. They fire
    // for a background owner too (the file WAS saved): the hooks get the
    // path, while otter.buffer still names the ACTIVE tab.
    static_cast<void>(emit_script_hook(*this, "on_save", path));
    static_cast<void>(emit_script_hook(*this, "on_after_save", path));
    debug_memory_dump("save");
    trim_heap();
  }
  // A close the user confirmed with Save. The intent lives ON the owner tab
  // (Tab::close_after_save), so this completion can only ever act on the
  // tab it wrote: a different tab's save cannot close a tab it does not
  // own, and a failed write leaves the intent for that tab's next save.
  // Consume it after the outcome branch (mark_clean, the notice lane and
  // the history anchor settled) and BEFORE the quit gate: a confirmed close
  // of the last tab appends a fresh untitled whose clean state is what lets
  // the quit gate run. The intent and the id were hoisted before the hooks
  // ran, and a hook may have closed this very tab since (a command tears
  // `owner` down): re-locate by id before the first dereference — the
  // captured pointer itself may be dead. A gone tab has nothing left to
  // close, so only a live one reaches the branches below; the quit gate
  // reads only hoisted values either way.
  if (wants_close && outcome->written) {
    if (const auto index = index_of_tab(owner_id)) {
      Tab &owner_tab = *tabs_[*index];
      if (!at_saved_revision) {
        owner_tab.close_after_save = false;
        post_message(Severity::warn,
                     "Buffer changed while saving — close again to confirm");
      } else if (unsaved(owner_tab)) {
        // Defensive: mark_clean ran above on the same condition, so only a
        // hook that edited the buffer mid-completion reaches this. Name the
        // state instead of silently dropping the confirmed close.
        owner_tab.close_after_save = false;
        post_message(Severity::warn, std::string(kUnsaved_close_notice));
      } else if (owner_tab.editor.has_pending_edit_job() ||
                 save_in_flight_for(owner_tab)) {
        // A cut job still writes the owner after the save: keep the tab
        // until it drains.
        owner_tab.close_after_save = false;
        post_message(Severity::warn, std::string(kBusy_close_notice));
      } else {
        static_cast<void>(teardown_tab(owner_id));
      }
    }
  }
  // The revision and the discard below name the buffer the worker wrote
  // (the owner's); the quit gates wait for every tab's cut job and the
  // active tab's streaming edit.
  if (quit_after_save_ && !save_ && !any_tab_busy() &&
      !active_streaming_edit()) {
    quit_after_save_ = false;
    if (quit_forget_after_save_) {
      quit_forget_after_save_ = false;
      // quit_forget named the snapshot the worker is writing, not the edits
      // that landed after it (or a failed write, which saved nothing).
      // Discarding now would lose those silently, so re-ask through the
      // normal unsaved guard.
      if (!outcome->written || !at_saved_revision) {
        request_quit();
      } else {
        // The anchor (if the write succeeded) is the new base: discarding
        // now moves the journal to the saved bytes, not their predecessor.
        discard_all_unsaved();
        quit_requested_ = true;
      }
    } else {
      request_quit();
    }
  }
  return true;
}

bool App::git_save_all_dirty(std::uint64_t job_id) {
  if (save_all_)
    return false;
  // A failed write from an earlier, unrelated save must not abort this batch.
  last_save_failed_path_.clear();
  Save_all_job job;
  job.callback_id = job_id;
  job.generation = git_cache_ ? git_cache_->generation() : 0;
  job.started_tab = tab().id;
  // Pathless (untitled) dirty buffers are skipped: their bytes are not on
  // disk, so a stash has nothing to preserve for them (documented non-goal).
  for (const auto &candidate : tabs_) {
    if (!candidate->session.has_path() || !unsaved(*candidate) ||
        candidate->editor.read_only())
      continue;
    job.queue.push_back(candidate->id);
  }
  save_all_ = std::move(job);
  return true;
}

bool App::service_save_all() {
  if (!save_all_)
    return false;
  const std::uint64_t generation = git_cache_ ? git_cache_->generation() : 0;
  if (save_all_->generation != generation) {
    // The workspace moved: the batch (and its callback) belong to the old
    // repository. Settle cancelled without touching the tabs.
    const std::uint64_t callback_id = save_all_->callback_id;
    save_all_.reset();
    if (script_ != nullptr) {
      script::Git_job_result result;
      result.cancelled = true;
      script_->complete_git_job(callback_id, std::move(result));
    }
    return true;
  }
  if (save_)
    return false; // the in-flight write completes first
  if (!last_save_failed_path_.empty()) {
    save_all_->failed_path = std::move(last_save_failed_path_);
    last_save_failed_path_.clear();
  }

  std::string failed = std::move(save_all_->failed_path);
  if (failed.empty()) {
    while (!save_all_->queue.empty()) {
      const std::uint64_t tab_id = save_all_->queue.front();
      save_all_->queue.erase(save_all_->queue.begin());
      // A user hook (on_save, on_tab_switched) can close tabs mid-batch:
      // every id is re-located, and a stale one is skipped.
      Tab *candidate = find_tab_by_id(tab_id);
      if (candidate == nullptr)
        continue;
      if (!candidate->session.has_path() || !unsaved(*candidate) ||
          candidate->editor.read_only())
        continue; // already saved, or changed identity meanwhile
      if (!activate_for_save_by_id(tab_id)) {
        // The helper may run Lua (on_tab_switched): re-locate for the path.
        if (Tab *current = find_tab_by_id(tab_id))
          failed = current->session.path();
        break;
      }
      Tab *current = find_tab_by_id(tab_id);
      if (current == nullptr)
        continue;
      const std::string path = current->session.path();
      if (!start_save(path, false)) {
        failed = path;
        break;
      }
      return true; // wait for this write's outcome
    }
  }

  // The queue drained (or a save/activation failed): restore the tab the
  // batch started on, then settle the callback exactly once.
  const std::uint64_t callback_id = save_all_->callback_id;
  const std::uint64_t started_tab = save_all_->started_tab;
  save_all_.reset();
  if (find_tab_by_id(started_tab) != nullptr)
    static_cast<void>(activate_for_save_by_id(started_tab));
  if (script_ != nullptr) {
    script::Git_job_result result;
    if (failed.empty()) {
      result.code = 0;
    } else {
      result.code = 1;
      result.err = std::move(failed);
    }
    script_->complete_git_job(callback_id, std::move(result));
  }
  return true;
}

void App::stop_save() {
  if (!save_)
    return;
  save_->thread.request_stop();
  save_->thread.join();
  save_.reset();
}

int App::save_percent() const {
  if (!save_ || save_->total == 0)
    return 100;
  const std::size_t done =
      std::min(save_->progress.load(std::memory_order_relaxed), save_->total);
  return static_cast<int>(done * 100 / save_->total);
}

bool App::finish_save_history(Tab &owner, const history::Save_anchor &anchor,
                              std::optional<std::uint64_t> token) {
  if (!owner.history_deferred_dir.empty()) {
    if (auto attached = owner.editor.relocate_history(
            owner.history_deferred_dir, anchor, token);
        !attached) {
      log_.warning("history attach failed: " +
                   history::message(attached.error()));
      post_message(Severity::warn,
                   "Saved — undo history did not attach to this path");
      return true; // retried on the next save
    }
    owner.history_deferred_dir.clear();
    return false;
  }
  owner.editor.mark_saved(anchor, token);
  return false;
}

void App::try_remove_aside() {
  if (deferred_unlink_.empty())
    return;
  std::error_code ec;
  std::filesystem::remove(deferred_unlink_, ec);
  if (!ec || !std::filesystem::exists(deferred_unlink_, ec))
    deferred_unlink_.clear();
}

ui::Output_view &App::output_panel() { return *output_view_; }

// -- terminal ----------------------------------------------------------------

bool App::ensure_frame_target() {
  if (backend_ == nullptr || window_ == nullptr)
    return false;
  // A/B switch (benchmarks and bug reports): force the direct-to-window path.
  if (no_frame_target_)
    return false;
  // The app draws in WINDOW coordinates (update_geometry uses size()), so the
  // frame target must match that space exactly — an output-size target would
  // mismatch when the renderer's pixel ratio differs from the window size.
  const int width = window_->size().first;
  const int height = window_->size().second;
  if (frame_target_ && frame_target_w_ == width && frame_target_h_ == height)
    return true;
  frame_target_ = backend_->create_target(width, height);
  frame_target_w_ = frame_target_ ? width : 0;
  frame_target_h_ = frame_target_ ? height : 0;
  if (frame_target_)
    log_.info("frame target: " + std::to_string(width) + "x" +
              std::to_string(height));
  else
    log_.info("frame target unsupported; drawing direct to the window");
  return frame_target_ != nullptr;
}

bool App::terminal_open() {
  if (terminal_container_ == nullptr || terminal_view_ == nullptr)
    return false;
  if (!set_panel_visible(terminal_container_->id(), true))
    return false;
  focus_manager_.set_focus(terminal_container_->id());
  // The visible terminal is the one layout whose frames are frequently
  // region-small (a chunk of output changes nothing else): compose through
  // an offscreen target so such a frame repaints only the terminal rect.
  // Backends without target support simply keep the direct path.
  static_cast<void>(ensure_frame_target());
  // A hidden panel may hold a DEAD surface (the shell exited while hidden):
  // running() polls librio's close latch, so the open path restarts it.
  if (!terminal_view_->running()) {
    terminal_view_->stop();
    if (!terminal_view_->start(workspace_root_string())) {
      if (!terminal_view_->last_error().empty())
        show_status_notice(terminal_view_->last_error());
      return false;
    }
  }
  return true;
}

bool App::terminal_close() {
  if (terminal_container_ == nullptr || terminal_view_ == nullptr)
    return false;
  const bool was_focused = focus_manager_.focus() == terminal_container_ &&
                           terminal_container_->visible();
  terminal_view_->stop();
  const bool hidden = set_panel_visible(terminal_container_->id(), false);
  // No visible terminal, no small-region frames: drop the target so the
  // normal direct-to-window path (and its zero copy cost) resumes.
  frame_target_.reset();
  frame_target_w_ = 0;
  frame_target_h_ = 0;
  // A closed terminal hands the keyboard back to the editor, not to the
  // next visible panel in registration order (which is the sidebar).
  if (was_focused) {
    if (Editor_pane *editor = focused_editor_pane())
      focus_manager_.set_focus(editor->container->id());
  }
  return hidden;
}

bool App::terminal_running() {
  return terminal_view_ != nullptr && terminal_view_->running();
}

bool App::terminal_send(std::string_view text) {
  if (!terminal_running())
    return false;
  terminal_view_->send_text(text);
  return true;
}

bool App::terminal_spawn(const std::string &shell,
                         const std::string &working_dir) {
  if (terminal_container_ == nullptr || terminal_view_ == nullptr)
    return false;
  terminal_view_->stop();
  terminal_view_->set_shell(shell);
  if (!set_panel_visible(terminal_container_->id(), true))
    return false;
  focus_manager_.set_focus(terminal_container_->id());
  const std::string cwd =
      working_dir.empty() ? workspace_root_string() : working_dir;
  if (!terminal_view_->start(cwd)) {
    if (!terminal_view_->last_error().empty())
      show_status_notice(terminal_view_->last_error());
    return false;
  }
  return true;
}

void App::append_output(std::string line) {
  if (output_view_ == nullptr)
    return;
  output_view_->append(std::move(line));
  // The FIRST line of output reveals a log that has never been shown, but
  // never focuses it: set_panel_visible(show) only flags the layout, so the
  // keyboard stays where it was. The latch makes it one-shot -- otherwise the
  // next line would un-hide a panel the user deliberately toggled off.
  if (!output_container_->visible() && !output_auto_shown_) {
    output_auto_shown_ = true;
    set_panel_visible(output_container_->id(), true);
  }
}

void App::set_file_tree_root(const std::filesystem::path &path) {
  // set_root clears the selection; the panel re-clamps its scroll offset on
  // its next geometry/render pass, so no stale row index survives the swap.
  file_tree_.set_root(path);
  // The mark keys are tree-root-relative: a re-rooted tree needs a rebuild
  // even when the repository and snapshot stayed the same.
  git_display_stale_ = true;
  // The watched set described the old root: drop it (registrations and any
  // queued refreshes). The reconcile re-adds after the new root's first
  // generation bump.
  clear_tree_watches();
}

bool App::set_workspace(const std::filesystem::path &dir) {
  std::error_code ec;
  const std::filesystem::path absolute = std::filesystem::absolute(dir, ec);
  const std::filesystem::path target = ec ? dir : absolute;
  if (!std::filesystem::is_directory(target, ec) || ec)
    return false;
  workspace_root_ = target.lexically_normal();
  // Language servers index the workspace: every server instance is keyed
  // and launched by this root (documents from outside get their own).
  lsp_.set_workspace_root(path_string(workspace_root_).value_or(""));
  // The file tree is the workspace view: re-root it. A script that wants a
  // DIFFERENT tree root uses otter.filetree.set_root without moving the
  // workspace's notion of "current directory".
  file_tree_.set_root(workspace_root_);
  // The watched set described the old root: drop it, like set_file_tree_root
  // (the reconcile re-adds after the new root's first generation bump).
  clear_tree_watches();
  // A workspace change moves the session file's identity (the hash key),
  // so the change is a session change too.
  note_session_change();
  // Git discovery runs last: the workspace root is settled and the previous
  // repository binding (and its .git watches) must not survive the switch.
  git_bind_workspace();
  // WP5: the loader keeps the workspace root for its trusted-plugin pass;
  // the switch does not reload automatically (Plugins: Reload is the
  // explicit apply path), but records from the old root are marked stale.
  if (script_ != nullptr && script_->loader() != nullptr) {
    script_->loader()->set_workspace_root(workspace_root_string());
    script_->plugins().mark_workspace_stale(workspace_root_string());
    notify_workspace_changed();
  }
  return true;
}

std::string App::workspace_root_string() const {
  return path_string(workspace_root_).value_or("");
}

void App::workspace_switch() {
  // The chooser starts at the current directory and never leaves the surface
  // on Enter: browsing is Enter, Ctrl-Enter commits the viewed directory.
  open_browser(workspace_start(), detail::Browser_mode::choose_workspace);
}

std::filesystem::path App::workspace_start() const {
  if (!workspace_root_.empty())
    return workspace_root_;
  std::error_code ec;
  const std::filesystem::path cwd = std::filesystem::current_path(ec);
  return ec ? std::filesystem::path("/") : cwd;
}

} // namespace otter::app
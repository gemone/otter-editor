// Document-level undo history: an append-only WAL of checksummed records,
// folded into cold segments by checkpoint, anchored to one exact document
// content (base_doc_hash at base_seq).
//
// Hot path: append one record to the active WAL — no manifest, no segment,
// no random writes. Checkpoint (on save, on a WAL-size threshold) writes
// the prefix into a segment and swaps manifest.json atomically. Recovery
// replays segments + WAL, trims a torn tail at the last good record, and
// rebuilds the seq/parent tree.
//
// Threading: the document stack runs on the UI thread; this journal adds
// one serial background worker for its slow disk writes (the save anchor's
// blocks file and the checkpoint's segment + manifest + WAL rotation). WAL
// appends stay synchronous on the UI thread, and every file-side access
// (append, flush, sync, rotation, close) passes through the journal mutex,
// so a UI append at worst waits for an in-flight checkpoint job to finish
// (the documented v1 trade; the worker only ever moves the anchor +
// checkpoint writes OFF the UI thread). The tree and the payload
// bookkeeping stay UI-thread-owned; the worker never reads them. The
// head/base seqs are relaxed atomics: the UI writes head_seq_ outside the
// mutex (the tree bookkeeping in record() precedes the append's mutex
// window) and the worker reads it under the mutex for a threshold job's
// live_view() re-capture; the one unlocked UI read is
// at_saved_position()'s base_seq() compare (see
// Editor::at_saved_position). Writes the job needs are captured at enqueue
// (the save's blocks bytes and anchor view); threshold jobs re-capture the
// live anchor at run time instead — FIFO puts any earlier save ahead of
// them, so a failed save's rollback has landed before they publish, and no
// manifest ever carries a failed save's uncommitted anchor. Failures latch
// degraded_ / write_failed_ for the App's per-frame polls, and a FAILED
// SAVE rolls the in-memory anchor back to published_view_ — the anchor as
// it stood at the last successful manifest write, never to an intermediate
// never-published anchor a later queued save captured (see
// restore_anchor) — and the NEWEST queued save's success re-applies its
// captured view, so memory converges to the manifest the next job
// committed.

#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include "history/anchor.h"
#include "history/manifest.h"
#include "history/payload_store.h"
#include "history/record.h"
#include "history/transaction.h"
#include "platform/file_lock.h"

namespace otter::document {
class Document;
}

namespace otter::platform {
class Mapped_file;
}

namespace otter::history {

// Change sides at or under this ride inside the record payload; bigger
// ones (and large register texts) spill into payloads.bin.
inline constexpr std::size_t kInline_payload_max = 4096;

// What the editor needs back from a node (no payload exposure).
struct Entry_info {
  std::size_t cursor_before = 0;
  std::size_t cursor_after = 0;
  std::uint64_t parent_seq = 0;
  std::string tag;
};

class UndoJournal {
public:
  // Open (or create) the journal for a document. `dir` empty = memory
  // mode. `doc_hash` is an opaque content string (tests / plain anchors);
  // a mismatch with the manifest's base anchor means the history belongs
  // to another document state and the directory starts over.
  static Result<std::unique_ptr<UndoJournal>>
  open(const std::string &dir, std::string_view doc_hash,
       std::size_t payload_cache_bytes = 32u << 20);

  // Open with the layered anchor check: a metadata match restores without
  // hashing; otherwise the persisted block hashes are verified against
  // `witness` (required blocks + random samples). A refused anchor starts
  // a fresh journal and reports anchor_discarded().
  static Result<std::unique_ptr<UndoJournal>>
  open(const std::string &dir, const Anchor_witness &witness,
       std::size_t payload_cache_bytes = 32u << 20);
  ~UndoJournal();

  UndoJournal(const UndoJournal &) = delete;
  UndoJournal &operator=(const UndoJournal &) = delete;

  // Record one complete user action (a closed editor group). Returns the
  // new seq; head moves to it and the redo path is cleared.
  std::uint64_t record(Transaction txn);

  std::optional<Entry_info> entry(std::uint64_t seq) const;
  // Relaxed loads: head_seq_ is UI-thread-owned (the worker reads it only
  // under the mutex for a threshold job's re-capture), and base_seq_ is
  // the one cross-thread word (Editor::at_saved_position reads it
  // unlocked). Relaxed suffices: both values are only compared — the
  // dirty flag re-polls per frame — and no other state is derived from
  // the ordering.
  std::uint64_t head_seq() const {
    return head_seq_.load(std::memory_order_relaxed);
  }
  std::uint64_t base_seq() const {
    return base_seq_.load(std::memory_order_relaxed);
  }
  std::size_t entry_count() const { return tree_.size(); }
  bool persistent() const { return !dir_.empty(); }
  const std::string &dir() const { return dir_; }
  // True once a WAL append or fsync failed: the in-memory timeline still
  // works, but nothing after that point is durable. Sticky for the
  // journal's lifetime (the on-disk tail may already be torn).
  bool write_failed() const { return write_failed_; }

  // True when a checkpoint or anchor write failed while the WAL itself
  // stayed intact: appends and in-session undo keep working, but the
  // on-disk journal lags behind until a later checkpoint succeeds. The
  // caller surfaces a notice; this does not gate appends.
  bool degraded() const { return degraded_; }

  // True when the base was accepted by Layer 2 rather than the O(1)
  // metadata check (the file changed but the checked blocks matched).
  bool weak_base() const { return weak_base_; }
  // True when an existing anchor failed verification and the journal was
  // reset to the current disk content. The caller surfaces a notice.
  bool anchor_discarded() const { return anchor_discarded_; }

  bool can_undo() const;
  bool can_redo() const;
  bool undo(document::Document &doc);
  bool redo(document::Document &doc);
  // The seqs redo would walk, nearest first at the BACK (redo() pops the
  // back). The Editor uses it to replay a whole coalesced typing run.
  const std::vector<std::uint64_t> &redo_path() const { return redo_path_; }
  Result<void> jump_to(std::uint64_t seq, document::Document &doc);

  // The document was just loaded at the base state; move it to head by
  // replaying the tree (crash recovery of unsaved edits and head). False
  // leaves the document untouched and resets head to base.
  Result<void> restore_to_head(document::Document &doc);

  // The content just written to disk: anchor the history to it
  // (base_seq = head). Async since the journal-writer work: the in-memory
  // anchor moves at the call; the blocks file, the checkpoint and the
  // manifest commit run on the journal's worker and the call returns
  // immediately. The Result always succeeds — a failure latches degraded()
  // (the App's per-frame poll) and rolls the in-memory anchor back to the
  // last published one under the mutex, so the next manifest publishes a
  // consistent anchor again. (The RAM journal's first save is the
  // exception: migrate_to still runs synchronously on the UI thread.)
  Result<void> mark_saved(std::string_view doc_hash);
  Result<void> mark_saved(const Save_anchor &anchor);
  // Async save: the written bytes correspond to the head captured when the
  // save started; edits may have moved the head while the write ran.
  Result<void> mark_saved(const Save_anchor &anchor, std::uint64_t base_seq);

  // The buffer's unsaved edits are being abandoned (quit_forget): move the
  // head back to the save anchor, clear the redo path and persist that
  // decision as a HEAD_MOVE. The abandoned branch stays in the tree but is
  // unreachable; the document is not rewound, so call only when the buffer
  // is about to be discarded.
  Result<void> discard_unsaved();

  // fsync the WAL (durable_seq catches up); the manifest is untouched.
  Result<void> flush();

  // Wait until every queued write job (save anchors and checkpoints) has
  // committed. Tests and teardown paths use this to make the on-disk state
  // deterministic; the destructor drains the same way before it joins.
  void drain_writes();

  // TEST-ONLY seam for deterministic worker-lag pins: hold the next job
  // the worker pops BEFORE it runs, until the gate callable returns. Set
  // it before the first enqueue (before the worker thread exists, so no
  // synchronization is needed); it fires once and clears itself. The
  // callable runs ON THE WORKER with no locks held, and it must not wait
  // on the main thread for anything the main thread does only after it
  // enters drain_writes() (or the destructor's drain): the worker parks
  // in the gate while drain_writes waits for the job, so a gate blocked
  // on a post-drain main-thread signal deadlocks — gates unblock on a
  // condition the test establishes BEFORE draining (the self-releasing
  // shape in history_test.cpp's crossing pin). Not called by production
  // code.
  void set_first_job_gate(std::function<void()> gate);

  // Session-level payload access for the editor's registers: a large
  // yank/delete lands in payloads.bin and the register keeps only the
  // reference. Register payloads are journal-private garbage after the
  // session (nothing outside cites them). The write flushes the store
  // before returning so a group-close covers the bytes too.
  Result<Payload_ref> append_payload(std::string_view bytes);
  // Streaming variant: `fill` is called with empty scratch until it
  // returns false; every filled chunk lands at the append position and
  // the whole run becomes ONE reference. The streaming-cut entry.
  Result<Payload_ref>
  append_stream(const std::function<bool(std::string &)> &fill);
  Result<bool>
  read_payload(const Payload_ref &ref,
               const std::function<bool(std::string_view)> &sink) const;
  // Windowed variant for the progressive paste.
  Result<bool>
  read_payload_range(std::uint64_t offset, std::uint64_t length,
                     const std::function<bool(std::string_view)> &sink) const;

  // Progress for long replays (giant undo/redo): invoked every ~8 MiB
  // with the bytes done and the transaction's total replay size. The
  // callback runs ON THE UI THREAD from inside apply — it must only draw.
  // One undo/redo replay, resumable across frames (the same idle-slot
  // flow as the progressive paste): prepare() snapshots the txn and the
  // head bookkeeping; apply_step() advances a byte budget; commit() moves
  // the head once the last step lands.
  struct Replay {
    std::uint64_t from = 0;
    std::uint64_t target = 0;
    bool redo = false;
    Transaction txn;
    std::size_t change = 0;   // next change, in application order
    std::uint64_t within = 0; // bytes of the current side already applied
    std::uint64_t total = 0;  // replay bytes (both sides of every change)
    std::uint64_t done = 0;
    std::size_t cursor_after = 0; // the record's post-action caret
    // insert-side position tracking (line/col at the insert point)
    std::uint64_t line = 0;
    std::uint64_t col = 0;
    bool positioned = false;
  };
  // The next undo (or redo) as a resumable replay. Empty optional when
  // there is nothing to do.
  std::optional<Replay> prepare_undo() const;
  // N consecutive undos (a typing run), in application order.
  std::vector<Replay> prepare_undo_chain(std::size_t steps) const;
  std::optional<Replay> prepare_redo() const;
  // The typing run a redo must replay together (the mirror of the undo
  // chain): the first target plus following "typing+" continuations.
  std::vector<Replay> prepare_redo_chain() const;
  // Apply up to `budget` bytes. Returns true when the replay complete;
  // the caller then commit()s.
  bool apply_step(Replay &replay, document::Document &doc,
                  std::uint64_t budget);
  // Head bookkeeping for a completed replay (no document work).
  void commit(Replay &replay);

  using Replay_progress = std::function<void(std::uint64_t, std::uint64_t)>;
  void set_replay_progress(Replay_progress progress) {
    replay_progress_ = std::move(progress);
  }
  // The background worker's split: reserve the extent (the reference is
  // valid immediately), then fill it window by window. Reserve is cheap;
  // each window write takes the store lock briefly.
  Result<Payload_ref> reserve_payload(std::uint64_t length);
  Result<void> write_payload_window(std::uint64_t at, std::string_view bytes);
  // Re-bound the running payload cache mid-session: the member (what a
  // rotation's Payload_store::open reuses) and the already-open store in
  // one call. WHY both: the Lua history-cache option is callable at any
  // time, and a bound frozen at open would make it advisory-only for
  // every journal the session has running.
  void set_payload_cache_bytes(std::size_t bytes) {
    payload_cache_bytes_ = bytes;
    store_.set_cache_bytes(bytes);
  }
  // Bytes the running store's read LRU holds (diagnostics/tests: the
  // re-bind's observable effect).
  std::size_t payload_cache_used() const { return store_.cache_used(); }
  // True when payload references are usable (the store is open — a
  // persistent journal's payloads.bin or a RAM journal's temp file).
  bool payload_spill_available() const { return store_.opened(); }
  // Debug (OTTER_DEBUG_MEM): bytes written into the payload store.
  std::uint64_t payload_bytes() const { return store_.size(); }
  // Zero-copy reads: a read-only mapping of the payload store (see
  // Payload_store::mapping). The replay and the progressive paste splice
  // payload ranges into the document as mapped leaves through this.
  Result<std::shared_ptr<const platform::Mapped_file>> payload_mapping() const {
    return store_.mapping();
  }
  // Push buffered records to the OS without fsync. Appends batch on a
  // 64 KiB / 100 ms policy; a caller that needs a closed group visible to
  // a process crash (the Editor) calls this at the group boundary.
  void flush_buffers();

  // The buffer now belongs to a new path: anchor the saved content, then
  // move the journal directory (a RAM journal is written to disk instead).
  Result<void> move_to(const std::string &new_dir, std::string_view doc_hash);
  Result<void> move_to(const std::string &new_dir, const Save_anchor &anchor);
  Result<void> move_to(const std::string &new_dir, const Save_anchor &anchor,
                       std::uint64_t base_seq);

  // Auto-checkpoint trigger (records appended since the last checkpoint).
  void set_checkpoint_threshold(std::size_t records);

private:
  UndoJournal() = default;

  // Shared open scaffold: dir/doc_id setup, lock, and manifest read. The
  // two anchors differ only in how they judge the loaded manifest.
  struct Open_scaffold {
    std::unique_ptr<UndoJournal> journal;
    std::optional<Manifest> manifest;
  };
  static Result<Open_scaffold> open_scaffold(const std::string &dir,
                                             std::size_t payload_cache_bytes);

  struct Entry {
    std::uint64_t parent_seq = 0;
    Transaction txn;
  };

  // Path between two tree states (0 = base). Validates every transaction
  // before touching the document.
  Result<void> apply_path(std::uint64_t from, std::uint64_t to,
                          document::Document &doc);
  Result<void> apply(document::Document &doc, const Transaction &txn,
                     bool reverse);

  Result<void> append(const Record &record);
  // Change sides above the inline cap become payloads.bin references.
  void spill_oversized_sides(Transaction &txn);
  // True when every payload reference points inside payloads.bin.
  bool refs_valid(const Transaction &txn) const;
  Result<void> append_head_move(std::uint64_t from, std::uint64_t to);
  Result<void> sync_wal();
  Result<void> open_wal(const std::string &name);
  void close_wal();
  Result<void> write_manifest_now();
  std::vector<Record> collect_records(std::uint64_t from,
                                      std::uint64_t upto) const;
  Result<void> write_segment_records(std::vector<Record> records,
                                     std::string &name);
  Result<void> compact_segments(const std::vector<std::string> &files,
                                std::string &name);
  Result<void> migrate_to(const std::string &new_dir,
                          std::string_view doc_hash);
  Result<void> migrate_to(const std::string &new_dir,
                          const Save_anchor &anchor);
  Result<void> migrate_to(const std::string &new_dir, const Save_anchor &anchor,
                          std::uint64_t base_seq);
  Result<void> prepare_target(const std::string &dir,
                              platform::File_lock &target_lock);
  Result<void> load_existing(const Manifest &manifest);
  Result<void> initialize_fresh(std::string_view doc_hash);
  Result<void> initialize_fresh(const platform::File_metadata &meta);

  // Anchor helpers: write the block file, update the in-memory anchor, and
  // judge an existing manifest against the caller's witness.
  Result<void> apply_anchor(const Save_anchor &anchor);
  bool anchor_matches(const Manifest &manifest, const Anchor_witness &witness);
  Result<void> relocate_to(const std::string &new_dir);
  Result<void> begin_migration(const std::string &new_dir);
  Result<void> open_active_wal();
  void remove_stale_files();
  std::string path_of(std::string_view name) const;

  std::string dir_;
  platform::File_lock lock_; // held for the journal's lifetime
  // Latched by whichever thread writes files (UI appends or the worker):
  // sticky booleans surfaced through per-frame App polls.
  std::atomic<bool> write_failed_{false};
  std::atomic<bool> degraded_{false};
  std::string doc_id_;
  std::string base_doc_hash_;
  platform::File_metadata base_meta_;
  std::uint64_t base_block_size_ = 0;
  std::uint64_t base_block_count_ = 0;
  std::string base_blocks_file_;
  std::string base_blocks_digest_;
  bool weak_base_ = false;
  bool anchor_discarded_ = false;
  std::uint64_t generation_ = 1;
  // Relaxed atomics — see the class-head comment. The UI writes head_seq_
  // outside the mutex (record()'s tree bookkeeping precedes the append's
  // mutex window), the worker reads both under the mutex (live_view), and
  // Editor::at_saved_position reads base_seq_ unlocked. Relaxed is
  // sufficient: both values are only compared, every other consumer is
  // serialized by the journal mutex, and a std::atomic cannot tear — so a
  // threshold job's re-capture never observes a torn sequence; it clamps
  // the re-captured head to last_appended_seq_ (a plain mutex-guarded
  // member) so no manifest ever names a head whose record is still
  // waiting behind the job's mutex window.
  std::atomic<std::uint64_t> base_seq_{0};
  std::atomic<std::uint64_t> head_seq_{0};
  std::uint64_t durable_seq_ = 0;
  std::uint64_t last_appended_seq_ = 0;
  // Enqueue order of save jobs: mark_saved bumps it under the mutex; a
  // save's success compares its epoch under the mutex and re-applies its
  // view only when it is still the newest save of the chain.
  std::uint64_t save_epoch_ = 0;
  std::uint64_t next_seq_ = 1;
  std::uint64_t segment_seq_max_ = 0;
  std::vector<std::string> segment_files_;
  std::vector<std::string> wal_files_;
  std::unordered_map<std::uint64_t, Entry> tree_;
  std::vector<std::uint64_t> redo_path_;
  // The payloads.bin stream (closed for memory journals, which inline
  // every change side).
  Payload_store store_;
  Replay_progress replay_progress_;
  std::size_t payload_cache_bytes_ = 32u << 20;
  std::FILE *wal_ = nullptr;
  std::string wal_name_;
  std::size_t records_since_checkpoint_ = 0;
  std::size_t checkpoint_threshold_ = 2048;
  std::size_t unflushed_bytes_ = 0;
  std::uint64_t last_flush_ms_ = 0;

  // -- serial write worker ----------------------------------------------------
  // The manifest fields the UI thread owns (anchor + head): a job carries
  // them captured at enqueue, so the worker never reads UI bookkeeping.
  // generation, segments, wals and durable_seq stay live: only the mutex
  // holder (UI flush/sync or the worker) touches them.
  struct Manifest_view {
    std::string base_doc_hash;
    platform::File_metadata base_meta;
    std::uint64_t base_block_size = 0;
    std::uint64_t base_block_count = 0;
    std::string base_blocks_file;
    std::string base_blocks_digest;
    std::uint64_t base_seq = 0;
    std::uint64_t head_seq = 0;
  };

  // One FIFO unit of worker work: a save anchor (the blocks file) and/or a
  // checkpoint (segment fold + manifest commit + WAL rotation). Everything
  // the job reads from UI-owned state was captured at enqueue under the
  // journal mutex; the worker runs the job under the same mutex, so no UI
  // append interleaves with the file-side effects.
  struct Write_job {
    bool is_save = false;
    // The blocks payload of a save anchor (empty when the anchor carries
    // no block list): written BEFORE the manifest switch, so a failure
    // leaves the previous anchor (and its manifest) fully intact.
    bool has_blocks = false;
    std::string blocks_name;
    std::string blocks_raw;
    std::string blocks_digest;
    // The anchor + head a save publishes, captured at enqueue. Threshold
    // jobs leave it empty and re-capture live_view() at run time instead
    // (clamped to last_appended_seq_ — see run_checkpoint_job).
    Manifest_view view;
    // The save's enqueue order (mark_saved bumps save_epoch_ under the
    // mutex). The worker re-applies a SUCCESSFUL save's view only when
    // its epoch still matches save_epoch_ — the newest save of a queued
    // chain — so an earlier failure's rollback is undone exactly once, by
    // the save whose manifest actually committed.
    std::uint64_t save_epoch = 0;
    // The checkpoint payload: the tree snapshot taken at enqueue, limited
    // to (segment_seq_max_ + 1 .. upto). The worker folds only entries
    // above the live segment_seq_max_ (an earlier job in the FIFO may
    // have folded part of the range already).
    std::vector<Record> records;
    std::uint64_t upto = 0;
    // The WAL's stream position at enqueue: any difference at run time
    // means something appended after the enqueue (including seq-0
    // HEAD_MOVEs the seq counter cannot see) and the WAL must be kept.
    std::uint64_t wal_pos = 0;
    // The previous save's blocks file, unlinked only after this job's
    // manifest commit (the old manifest may still reference it).
    std::string old_blocks_file;
  };

  // The anchor as it stood at the last successful manifest write (a job's
  // publish, an open's initialize, or a migrate — write_manifest_view
  // keeps it in lockstep). Mutex-guarded: the worker writes it at every
  // successful publish; the UI writes it only where the mutex already
  // holds queued jobs off (open/migrate). A failed save rolls the
  // in-memory anchor back to this (never to an intermediate,
  // never-published anchor a later queued save captured), and the newest
  // save's success re-applies its captured view — which
  // write_manifest_view just made equal to it — so memory converges to
  // the manifest.
  Manifest_view published_view_;

  // Worker-side helpers. The enqueue-side snapshots (mark_saved /
  // enqueue_checkpoint) take the journal mutex; if a job is mid-run the
  // snapshot waits for the window to close (exclusion, not recursion —
  // enqueue_write itself never takes mutex_).
  void enqueue_write(Write_job job);
  void enqueue_checkpoint(std::uint64_t upto);
  void ensure_worker();
  void worker_loop(std::stop_token stop);
  void run_write_job(Write_job &job);
  // A failed save job: the on-disk manifest never left published_view_
  // (the anchor as it stood at the last successful manifest write), so
  // the in-memory view rolls back to it (under the job's mutex) — never
  // to an intermediate, never-published anchor a later queued save
  // captured. The newest save's success re-applies its view (see
  // Write_job::save_epoch), so memory converges to the manifest again.
  // The one worker->UI crossing: base_seq() is read unlocked (a relaxed
  // atomic) by Editor::at_saved_position — at worst one frame of
  // staleness on the dirty flag.
  void restore_anchor();
  // The anchor fields of a Manifest_view written into the members: the
  // shared body of restore_anchor (the failed-save rollback) and
  // run_write_job's newest-save convergence. Mutex-held both times.
  void apply_view(const Manifest_view &view);
  bool run_checkpoint_job(Write_job &job);
  // The live in-memory anchor under the held mutex: what a manifest
  // written right now must say. Threshold jobs capture this at run time
  // (a failed save's rollback has landed by then — FIFO); save jobs
  // publish the enqueue-time capture (job.view).
  Manifest_view live_view() const;
  Result<void> write_manifest_view(const Manifest_view &view);

  // The journal mutex: guards every file-side access (append, flush,
  // sync, rotation, close) on both threads. Recursive because the UI
  // entry points legitimately nest (record -> append -> flush_buffers).
  std::recursive_mutex mutex_;

  // TEST-ONLY one-shot gate the worker pops with its next job (see
  // set_first_job_gate). Set before the first enqueue (no worker thread
  // exists yet — no synchronization needed); the worker moves it out
  // under cv_mutex_ and runs it with no locks held.
  std::function<void()> first_job_gate_;

  // The FIFO job queue (guarded by cv_mutex_; jobs themselves run one at
  // a time under mutex_). drain_cv_ wakes drain_writes() whenever a job
  // finishes.
  std::mutex cv_mutex_;
  std::condition_variable write_cv_;
  std::condition_variable drain_cv_;
  std::deque<Write_job> write_queue_;
  bool job_running_ = false;

  // Declared LAST: joins before every field above is destroyed (the same
  // discipline as Save_job / Pending_edit_job).
  std::jthread worker_;
};

} // namespace otter::history

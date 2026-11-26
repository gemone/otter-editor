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
// Single-threaded by contract (like the rest of the document stack). The
// write side appends into the stdio buffer (auto-flushed at its size) and
// fsyncs at explicit points; the Editor forces a buffer flush when a user
// action closes, so closed actions reach the OS without an fsync.

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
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
  std::uint64_t head_seq() const { return head_seq_; }
  std::uint64_t base_seq() const { return base_seq_; }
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
  // (base_seq = head) and checkpoint.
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
  Result<std::shared_ptr<const platform::Mapped_file>>
  payload_mapping() const {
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
  Result<void> checkpoint(std::uint64_t upto);
  std::vector<Record> collect_records(std::uint64_t from,
                                      std::uint64_t upto) const;
  Result<void> write_segment_for(std::uint64_t from, std::uint64_t upto,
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
  bool write_failed_ = false;
  bool degraded_ = false;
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
  std::uint64_t base_seq_ = 0;
  std::uint64_t head_seq_ = 0;
  std::uint64_t durable_seq_ = 0;
  std::uint64_t last_appended_seq_ = 0;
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
};

} // namespace otter::history

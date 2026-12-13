#include "history/undo_journal.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <random>
#include <unordered_set>

#ifdef _WIN32
#include <share.h> // _SH_DENYNO
#else
#include <fcntl.h>  // fcntl, FD_CLOEXEC
#include <unistd.h> // fileno
#endif

#include "document/document.h"
#include "file/file.h"
#include "history/blake3.h"
#include "history/sha256.h"
#include "platform/config.h"
#include "platform/path.h"

#ifdef _WIN32
#include "platform/win32/win32_string.h"
#endif

namespace otter::history {

namespace {
// Merge cold segments once this many have accumulated.
constexpr std::size_t kMaxSegments = 8;

// Append-binary fopen that lets another handle read the WAL: crash
// snapshots (and backup tools) copy the live files. _SH_DENYNO is the
// Windows spelling; POSIX descriptors are already readable. POSIX opens
// close-on-exec ('e') so a spawned child (LSP, shell) never inherits the
// WAL descriptor; a libc without 'e' gets the fcntl fallback.
std::FILE *open_append(const std::string &path) {
#ifdef _WIN32
  return ::_wfsopen(platform::utf8_to_utf16(path).c_str(), L"ab",
                    _SH_DENYNO);
#else
  if (std::FILE *file = std::fopen(path.c_str(), "abe"))
    return file;
  std::FILE *file = std::fopen(path.c_str(), "ab");
  if (file != nullptr)
    (void)::fcntl(::fileno(file), F_SETFD, FD_CLOEXEC);
  return file;
#endif
}

std::string numbered(const char *prefix, const char *suffix, std::uint64_t n) {
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%s%06llu%s", prefix,
                static_cast<unsigned long long>(n), suffix);
  return buf;
}

// One naming grammar for validation and both cleanup paths: `%06llu`
// pads to six digits but may grow past it.
bool valid_journal_name(std::string_view name, std::string_view prefix,
                        std::string_view suffix) {
  if (name.size() < prefix.size() + 6 + suffix.size() ||
      !name.starts_with(prefix) || !name.ends_with(suffix))
    return false;
  const auto digits =
      name.substr(prefix.size(), name.size() - prefix.size() - suffix.size());
  return std::all_of(digits.begin(), digits.end(),
                     [](char c) { return c >= '0' && c <= '9'; });
}

enum class Journal_file { foreign, manifest, segment, wal, blocks, temp };

Journal_file classify(std::string_view name) {
  if (name == "manifest.json")
    return Journal_file::manifest;
  // A crash inside file::write_atomic leaves `<journal file><kTemp_infix>...`;
  // the same constant keeps the name and its cleanup from drifting apart.
  if (name.find(file::kTemp_infix) != std::string_view::npos)
    return Journal_file::temp;
  // Temps written before the infix was introduced still need sweeping.
  if (name.size() > 4 && name.ends_with(".tmp"))
    return Journal_file::temp;
  if (valid_journal_name(name, "seg-", ".undo"))
    return Journal_file::segment;
  if (valid_journal_name(name, "wal-", ".log"))
    return Journal_file::wal;
  if (valid_journal_name(name, "blocks-", ".bin"))
    return Journal_file::blocks;
  return Journal_file::foreign;
}

Error io_error(std::string path, std::string detail) {
  return Error{Error_code::io, std::move(path), std::move(detail)};
}

Error corrupt_error(std::string path, std::string detail) {
  return Error{Error_code::corrupt, std::move(path), std::move(detail)};
}

Error platform_error(const platform::Error &error, std::string dir) {
  return Error{error.code == platform::Error_code::lock_busy
                   ? Error_code::locked
                   : Error_code::directory,
               std::move(dir), platform::message(error)};
}

// Replay one WAL file, stopping at the first torn/corrupt record and
// truncating the file back to the last complete record.
std::vector<Record> read_wal(const std::string &path) {
  std::vector<Record> records;
  auto bytes = file::read_all(path);
  if (!bytes)
    return records;
  const auto buf = std::as_bytes(std::span(bytes->data(), bytes->size()));
  std::size_t pos = 0;
  while (pos + kRecordHeaderSize <= bytes->size()) {
    auto decoded = decode_record(buf.subspan(pos));
    if (!decoded)
      break;
    records.push_back(std::move(decoded->record));
    pos += decoded->used;
  }
  if (pos != bytes->size()) {
    std::error_code ec;
    std::filesystem::resize_file(path, pos, ec);
  }
  return records;
}

} // namespace

UndoJournal::~UndoJournal() {
  // Drain-then-join — deliberately NOT the stop_save / stop_pending_edits
  // cancellation shape. Those jobs stream payload windows whose result a
  // quitting editor drops, so they are cancellable mid-run; the journal's
  // jobs carry already-committed decisions (the anchor moved in memory at
  // the save, the threshold crossing was consumed at enqueue), and their
  // outcome is what keeps the on-disk state matching the in-memory view.
  // A job holds the journal mutex whole — there is no cancellation point
  // inside a job — so shutdown drains the queue and lets a running job
  // finish before the join. (The RAM journal's first save is the one
  // synchronous exception: migrate_to runs on the UI thread.)
  if (worker_.joinable()) {
    worker_.request_stop();
    write_cv_.notify_all();
    worker_.join();
  }
  std::lock_guard<std::recursive_mutex> guard(mutex_);
  (void)flush(); // destructors cannot report; a failed tail is already latched
  close_wal();
}

void UndoJournal::ensure_worker() {
  if (!worker_.joinable())
    worker_ = std::jthread([this](std::stop_token stop) { worker_loop(stop); });
}

void UndoJournal::enqueue_write(Write_job job) {
  ensure_worker();
  {
    std::lock_guard<std::mutex> lk(cv_mutex_);
    write_queue_.push_back(std::move(job));
  }
  write_cv_.notify_one();
}

void UndoJournal::drain_writes() {
  std::unique_lock<std::mutex> lk(cv_mutex_);
  drain_cv_.wait(lk, [&] { return write_queue_.empty() && !job_running_; });
}

void UndoJournal::set_first_job_gate(std::function<void()> gate) {
  // Documented seam: a test sets this before the first enqueue, when no
  // worker thread exists — no synchronization needed.
  first_job_gate_ = std::move(gate);
}

void UndoJournal::worker_loop(std::stop_token stop) {
  std::unique_lock<std::mutex> lk(cv_mutex_);
  for (;;) {
    write_cv_.wait(
        lk, [&] { return stop.stop_requested() || !write_queue_.empty(); });
    if (write_queue_.empty())
      break; // stop with the queue drained
    Write_job job = std::move(write_queue_.front());
    write_queue_.pop_front();
    job_running_ = true;
    // One-shot TEST-ONLY gate (set before the first enqueue — the worker
    // cannot be mid-run yet, so moving it under cv_mutex_ races with
    // nothing): holds the job BEFORE it runs, with no locks held, so the
    // UI thread keeps appending while the gate's own unblock condition
    // lands. Contract: the callable never waits on a signal the draining
    // main thread would owe it (see set_first_job_gate).
    const auto gate = std::move(first_job_gate_);
    lk.unlock();
    if (gate)
      gate();
    run_write_job(job);
    lk.lock();
    job_running_ = false;
    drain_cv_.notify_all();
  }
}

std::string UndoJournal::path_of(std::string_view name) const {
  return platform::path_to_utf8(platform::path_from_utf8(dir_) /
                                std::string(name));
}

Result<UndoJournal::Open_scaffold>
UndoJournal::open_scaffold(const std::string &dir,
                           std::size_t payload_cache_bytes) {
  auto journal = std::unique_ptr<UndoJournal>(new UndoJournal());
  journal->payload_cache_bytes_ = payload_cache_bytes;
  journal->dir_ = dir;
  journal->doc_id_ = platform::path_to_utf8(
      platform::path_from_utf8(dir).filename());

  if (dir.empty()) {
    // RAM journal: the payload store lives in the system temp directory
    // (ruling: RAM payloads are not kept inline; the first save migrates
    // the file into the journal directory). A failed temp store refuses
    // the journal the same way a failed payloads.bin does.
    if (auto opened = Payload_store::open("", payload_cache_bytes); !opened)
      return std::unexpected(opened.error());
    else
      journal->store_ = std::move(*opened);
    return Open_scaffold{std::move(journal), std::nullopt};
  }

  if (auto made = platform::ensure_dir(dir); !made)
    return std::unexpected(platform_error(made.error(), dir));
  // One writer per journal directory: a second instance would interleave
  // WAL appends and manifest swaps with the first. It falls back to
  // in-memory history instead (the Editor keeps its RAM journal).
  if (auto locked =
          journal->lock_.try_acquire(platform::path_from_utf8(dir) /
                                     "lock");
      !locked)
    return std::unexpected(platform_error(locked.error(), dir));

  // payloads.bin opens before any replay: reference validation reads the
  // file's real size (the torn-tail rule). A store that cannot open
  // refuses the journal (the Editor keeps its RAM journal instead).
  if (auto opened = Payload_store::open(dir, payload_cache_bytes); !opened)
    return std::unexpected(opened.error());
  else
    journal->store_ = std::move(*opened);

  std::optional<Manifest> manifest;
  if (auto read = read_manifest(journal->path_of("manifest.json")); read)
    manifest = std::move(*read);
  return Open_scaffold{std::move(journal), std::move(manifest)};
}

Result<std::unique_ptr<UndoJournal>>
UndoJournal::open(const std::string &dir, std::string_view doc_hash,
                  std::size_t payload_cache_bytes) {
  auto scaffold = open_scaffold(dir, payload_cache_bytes);
  if (!scaffold)
    return std::unexpected(scaffold.error());
  auto journal = std::move(scaffold->journal);
  journal->base_doc_hash_ = std::string(doc_hash);
  if (dir.empty())
    return journal; // untitled buffer: the same tree without files

  bool valid = false;
  if (scaffold->manifest && scaffold->manifest->base_doc_hash == doc_hash)
    valid = journal->load_existing(*scaffold->manifest).has_value();

  if (!valid) {
    // the history belongs to another document state (or is corrupt):
    // replaying it would apply offsets to the wrong text. Start from a
    // fresh object so no partially loaded field can leak into it.
    auto fresh = std::unique_ptr<UndoJournal>(new UndoJournal());
    fresh->dir_ = dir;
    fresh->doc_id_ = journal->doc_id_;
    fresh->lock_ = std::move(journal->lock_);   // the directory stays ours
    fresh->store_ = std::move(journal->store_); // payloads.bin stays ours
    fresh->remove_stale_files(); // empty keep-lists: every journal file goes
    if (auto initialized = fresh->initialize_fresh(doc_hash); !initialized)
      return std::unexpected(initialized.error());
    return fresh;
  }
  journal->remove_stale_files();
  if (auto active = journal->open_active_wal(); !active)
    return std::unexpected(active.error());
  return journal;
}

Result<std::unique_ptr<UndoJournal>>
UndoJournal::open(const std::string &dir, const Anchor_witness &witness,
                  std::size_t payload_cache_bytes) {
  auto scaffold = open_scaffold(dir, payload_cache_bytes);
  if (!scaffold)
    return std::unexpected(scaffold.error());
  auto journal = std::move(scaffold->journal);
  if (dir.empty())
    return journal; // untitled buffer: the same tree without files

  bool valid = false;
  if (scaffold->manifest) {
    // Load first: the required-block set comes from the journal's own
    // changesets, and a failed check simply throws the candidate away.
    if (journal->load_existing(*scaffold->manifest).has_value()) {
      // A journal that never recorded an edit and never saved carries only
      // the file identity: there is no history to protect and no anchor to
      // verify against, so a touched file (mtime changed, content the same)
      // must not raise a spurious "disk file changed" notice. Any recorded
      // history or saved anchor still goes through the full check.
      const Manifest &manifest = *scaffold->manifest;
      const bool has_anchor =
          manifest.base_block_count > 0 || !manifest.base_doc_hash.empty();
      if (!has_anchor && journal->entry_count() == 0 &&
          journal->redo_path().empty())
        valid = true;
      else if (journal->anchor_matches(manifest, witness))
        valid = true;
      else
        journal->anchor_discarded_ = true;
    }
  }

  if (!valid) {
    auto fresh = std::unique_ptr<UndoJournal>(new UndoJournal());
    fresh->dir_ = dir;
    fresh->doc_id_ = journal->doc_id_;
    fresh->lock_ = std::move(journal->lock_);   // the directory stays ours
    fresh->store_ = std::move(journal->store_); // payloads.bin stays ours
    fresh->remove_stale_files(); // empty keep-lists: every journal file goes
    if (auto initialized = fresh->initialize_fresh(witness.meta); !initialized)
      return std::unexpected(initialized.error());
    fresh->anchor_discarded_ = journal->anchor_discarded_;
    return fresh;
  }
  journal->remove_stale_files();
  if (auto active = journal->open_active_wal(); !active)
    return std::unexpected(active.error());
  return journal;
}

Result<void> UndoJournal::initialize_fresh(std::string_view doc_hash) {
  base_doc_hash_ = std::string(doc_hash);
  generation_ = 1;
  const auto wal_name = numbered("wal-", ".log", generation_);
  if (auto opened = open_wal(wal_name); !opened)
    return opened;
  wal_files_ = {wal_name};
  return write_manifest_now();
}

Result<void>
UndoJournal::initialize_fresh(const platform::File_metadata &meta) {
  // A fresh journal has no block metadata yet; the cheap metadata check
  // still works on the next open. Block hashes arrive with the first save.
  base_meta_ = meta;
  base_block_size_ = 0;
  base_block_count_ = 0;
  base_blocks_file_.clear();
  base_blocks_digest_.clear();
  return initialize_fresh(std::string_view{});
}

Result<void> UndoJournal::open_active_wal() {
  if (!wal_files_.empty() &&
      std::filesystem::exists(path_of(wal_files_.back())))
    return open_wal(wal_files_.back());
  // no usable WAL: start one and make the manifest authoritative
  const auto name = numbered("wal-", ".log", generation_ + 1);
  if (auto opened = open_wal(name); !opened)
    return opened;
  ++generation_;
  wal_files_.push_back(name);
  return write_manifest_now();
}

Result<void> UndoJournal::load_existing(const Manifest &manifest) {
  for (const auto &name : manifest.segments)
    if (classify(name) != Journal_file::segment)
      return std::unexpected(corrupt_error(path_of(name), "bad segment name"));
  for (const auto &name : manifest.wals)
    if (classify(name) != Journal_file::wal)
      return std::unexpected(corrupt_error(path_of(name), "bad WAL name"));
  generation_ = manifest.generation;
  base_seq_.store(manifest.base_seq, std::memory_order_relaxed);
  head_seq_.store(manifest.head_seq, std::memory_order_relaxed);
  durable_seq_ = manifest.durable_seq;
  segment_files_ = manifest.segments;
  wal_files_ = manifest.wals;
  base_doc_hash_ = manifest.base_doc_hash;
  base_meta_.size = manifest.base_doc_size;
  base_meta_.mtime_ns = manifest.base_doc_mtime_ns;
  base_meta_.id = manifest.base_doc_file_id;
  base_block_size_ = manifest.base_block_size;
  base_block_count_ = manifest.base_block_count;
  base_blocks_file_ = manifest.base_blocks_file;
  base_blocks_digest_ = manifest.base_blocks_digest;

  for (const auto &name : segment_files_) {
    auto segment = read_segment(path_of(name));
    if (!segment)
      return std::unexpected(segment.error()); // the base may live there
    for (Record &record : *segment) {
      if (record.type != Record_type::changeset || record.seq == 0)
        return std::unexpected(
            corrupt_error(path_of(name), "non-changeset record"));
      if (!refs_valid(record.txn))
        return std::unexpected(corrupt_error(
            path_of(name), "segment cites missing payload bytes"));
      tree_.try_emplace(record.seq,
                        Entry{record.parent_seq, std::move(record.txn)});
      segment_seq_max_ = std::max(segment_seq_max_, record.seq);
    }
  }
  if (base_seq() != 0 &&
      (base_seq() > segment_seq_max_ || !tree_.contains(base_seq())))
    return std::unexpected(
        corrupt_error(dir_, "base sequence is not in the segments"));

  std::uint64_t max_seq = segment_seq_max_;
  for (const auto &name : wal_files_) {
    for (Record &record : read_wal(path_of(name))) {
      if (record.type == Record_type::changeset) {
        if (record.seq == 0)
          continue;
        // A record citing bytes beyond payloads.bin's real size means the
        // store tail did not survive; like a torn WAL record, replay
        // stops here and drops this record and everything after it.
        if (!refs_valid(record.txn))
          break;
        tree_.try_emplace(record.seq,
                          Entry{record.parent_seq, std::move(record.txn)});
        head_seq_.store(record.seq, std::memory_order_relaxed);
        max_seq = std::max(max_seq, record.seq);
      } else if (record.move_to == 0 || tree_.contains(record.move_to)) {
        head_seq_.store(record.move_to, std::memory_order_relaxed);
      }
    }
  }
  next_seq_ = max_seq + 1;
  durable_seq_ = std::max(durable_seq_, max_seq);
  last_appended_seq_ = max_seq;
  if (head_seq() != 0 && !tree_.contains(head_seq()))
    head_seq_.store(0, std::memory_order_relaxed);
  if (base_seq() != 0 && !tree_.contains(base_seq()))
    return std::unexpected(
        corrupt_error(dir_, "base sequence is not in the tree"));
  // The manifest on disk names exactly this anchor: it is the published
  // view a failed save would roll back to.
  published_view_ = live_view();
  return {};
}

void UndoJournal::remove_stale_files() {
  std::error_code ec;
  const auto keep = [](const std::vector<std::string> &files,
                       const std::string &name) {
    return std::find(files.begin(), files.end(), name) != files.end();
  };
  for (const auto &entry : std::filesystem::directory_iterator(
           platform::path_from_utf8(dir_), ec)) {
    const std::string name = platform::path_to_utf8(entry.path().filename());
    const bool remove = [&] {
      switch (classify(name)) {
      case Journal_file::segment:
        return !keep(segment_files_, name);
      case Journal_file::wal:
        return !keep(wal_files_, name);
      case Journal_file::blocks:
        return name != base_blocks_file_;
      case Journal_file::temp:
        return true;
      case Journal_file::manifest:
      case Journal_file::foreign:
        return false;
      }
      return false;
    }();
    if (remove)
      std::filesystem::remove(entry.path(), ec);
  }
}

Result<void> UndoJournal::open_wal(const std::string &name) {
  std::lock_guard<std::recursive_mutex> guard(mutex_);
  const auto path = path_of(name);
  std::FILE *file = open_append(path);
  if (file == nullptr)
    return std::unexpected(io_error(path, "cannot open WAL"));
  close_wal();
  wal_ = file;
  wal_name_ = name;
  unflushed_bytes_ = 0;
  last_flush_ms_ = now_ms();
  return {};
}

void UndoJournal::close_wal() {
  std::lock_guard<std::recursive_mutex> guard(mutex_);
  if (wal_ != nullptr) {
    std::fclose(wal_);
    wal_ = nullptr;
  }
}

Result<void> UndoJournal::append(const Record &record) {
  // A memory journal keeps its timeline in the tree only (untitled buffers,
  // a streamed file whose disk journal is deferred to the first save):
  // there is no WAL to grow and nothing to report as failed.
  if (!persistent())
    return {};
  if (wal_ == nullptr || write_failed_) {
    write_failed_ = true;
    return std::unexpected(
        io_error(path_of(wal_name_),
                 "WAL is not writable; a failed tail must not grow"));
  }
  // The reader rejects a payload past the shared cap, so writing one would
  // make the next replay stop here and truncate every later record.
  if (!payload_fits(encoded_payload_size(record))) {
    write_failed_ = true;
    return std::unexpected(
        io_error(path_of(wal_name_), "record payload exceeds the " +
                                         std::to_string(kMax_record_payload) +
                                         "-byte cap"));
  }
  const std::string bytes = encode_record(record);
  if (std::fwrite(bytes.data(), 1, bytes.size(), wal_) != bytes.size()) {
    write_failed_ = true;
    return std::unexpected(io_error(path_of(wal_name_), "short WAL write"));
  }
  // One write syscall per record is the hot path of a bulk history. Batch
  // by size or age; interactive callers force visibility at group close.
  unflushed_bytes_ += bytes.size();
  if (unflushed_bytes_ >= 64 * 1024 || now_ms() - last_flush_ms_ >= 100)
    flush_buffers();
  if (write_failed_)
    return std::unexpected(io_error(path_of(wal_name_), "WAL flush failed"));
  last_appended_seq_ = std::max(last_appended_seq_, record.seq);
  ++records_since_checkpoint_;
  return {};
}

void UndoJournal::flush_buffers() {
  std::lock_guard<std::recursive_mutex> guard(mutex_);
  store_.flush_buffers(); // payload bytes before the records that cite them
  if (wal_ == nullptr)
    return;
  if (std::fflush(wal_) != 0) {
    write_failed_ = true;
    return;
  }
  unflushed_bytes_ = 0;
  last_flush_ms_ = now_ms();
}

Result<void> UndoJournal::sync_wal() {
  std::lock_guard<std::recursive_mutex> guard(mutex_);
  if (!persistent())
    return {};
  if (auto synced = store_.flush(); !synced) {
    // The payload bytes a WAL record cites must reach disk too: a failed
    // store flush is a durability failure like a failed WAL fsync, and a
    // later record would cite bytes whose tail did not survive.
    write_failed_ = true;
    return synced;
  }
  auto synced = file::sync_stream(wal_);
  if (!synced) {
    write_failed_ = true;
    return std::unexpected(
        io_error(path_of(wal_name_), file::message(synced.error())));
  }
  unflushed_bytes_ = 0;
  last_flush_ms_ = now_ms();
  durable_seq_ = std::max(durable_seq_, last_appended_seq_);
  return {};
}

// Change sides above the inline cap become payloads.bin references: the
// tree then holds metadata-sized entries and replay streams the bytes on
// demand. A failed store append keeps the side inline (undo still works
// in-session; the text just is not durable) and latches write_failed_.
void UndoJournal::spill_oversized_sides(Transaction &txn) {
  for (Change &change : txn.changes) {
    const auto spill = [this](Text_slot &slot) {
      if (auto *text = inline_text(slot);
          text != nullptr && text->size() > kInline_payload_max) {
        if (auto ref = store_.append(*text))
          slot = *ref;
        else
          write_failed_ = true;
      }
    };
    spill(change.del_text);
    spill(change.ins_text);
  }
  // The referencing WAL record must never be OS-visible before its bytes
  // (the crash-ordering contract the torn-tail replay relies on).
  store_.flush_buffers();
}

// Every payload reference must point inside payloads.bin: replay drops
// records whose bytes did not survive (torn store tail), and a segment
// citing missing bytes means the store was truncated externally — the
// journal refuses to open rather than replay a history it cannot restore.
bool UndoJournal::refs_valid(const Transaction &txn) const {
  const std::uint64_t size = store_.size();
  for (const Change &change : txn.changes) {
    for (const Text_slot *slot : {&change.del_text, &change.ins_text}) {
      if (const Payload_ref *ref = payload_of(*slot);
          ref != nullptr && ref->offset + ref->length > size)
        return false;
    }
  }
  return true;
}

std::uint64_t UndoJournal::record(Transaction txn) {
  if (txn.changes.empty())
    return head_seq();
  const std::uint64_t seq = next_seq_++;
  Entry &entry = tree_[seq];
  entry.parent_seq = head_seq();
  head_seq_.store(seq, std::memory_order_relaxed);
  redo_path_.clear();

  if (persistent()) {
    // move the transaction through the record and back: one copy for the
    // payload instead of a copy into the tree plus another into the record
    Record record;
    record.type = Record_type::changeset;
    record.seq = seq;
    record.parent_seq = entry.parent_seq;
    record.txn = std::move(txn);
    spill_oversized_sides(record.txn);
    {
      // The mutex closes over the append (and its auto-flush): a worker
      // job holding it for a checkpoint window makes a group close wait,
      // which is the documented v1 trade.
      std::lock_guard<std::recursive_mutex> guard(mutex_);
      (void)append(record); // a failure latches write_failed_
    }
    entry.txn = std::move(record.txn);
  } else {
    // RAM journal: no WAL, but large sides still spill into the temp
    // store so the tree holds references.
    spill_oversized_sides(txn);
    entry.txn = std::move(txn);
  }

  // The threshold check runs inside enqueue_checkpoint under the mutex:
  // the counter is worker-visible bookkeeping, not a UI-owned read.
  enqueue_checkpoint(next_seq_ - 1);
  return seq;
}

std::optional<Entry_info> UndoJournal::entry(std::uint64_t seq) const {
  const auto it = tree_.find(seq);
  if (it == tree_.end())
    return std::nullopt;
  return Entry_info{it->second.txn.cursor_before, it->second.txn.cursor_after,
                    it->second.parent_seq, it->second.txn.tag};
}

bool UndoJournal::can_undo() const {
  return head_seq() != 0 && tree_.contains(head_seq());
}

bool UndoJournal::can_redo() const {
  if (redo_path_.empty())
    return false;
  const auto it = tree_.find(redo_path_.back());
  return it != tree_.end() && it->second.parent_seq == head_seq();
}

Result<void> UndoJournal::append_head_move(std::uint64_t from,
                                           std::uint64_t to) {
  // The mutex covers the append only; the tree/head bookkeeping around it
  // stays UI-owned.
  std::lock_guard<std::recursive_mutex> guard(mutex_);
  Record record;
  record.type = Record_type::head_move;
  record.seq = 0; // meta records do not own a tree node
  record.parent_seq = head_seq();
  record.move_from = from;
  record.move_to = to;
  return append(record);
}

std::optional<UndoJournal::Replay> UndoJournal::prepare_undo() const {
  if (!can_undo())
    return std::nullopt;
  const auto it = tree_.find(head_seq());
  Replay replay;
  replay.from = head_seq();
  replay.target = it->second.parent_seq;
  replay.redo = false;
  replay.txn = it->second.txn; // copy: the tree entry stays untouched
  replay.cursor_after = it->second.txn.cursor_after;
  for (const Change &c : replay.txn.changes)
    replay.total += slot_length(c.del_text) + slot_length(c.ins_text);
  return replay;
}

std::vector<UndoJournal::Replay>
UndoJournal::prepare_undo_chain(std::size_t steps) const {
  std::vector<Replay> chain;
  std::uint64_t seq = head_seq();
  for (std::size_t i = 0; i < steps; ++i) {
    const auto it = tree_.find(seq);
    if (it == tree_.end())
      break;
    Replay replay;
    replay.from = seq;
    replay.target = it->second.parent_seq;
    replay.redo = false;
    replay.txn = it->second.txn;
    replay.cursor_after = it->second.txn.cursor_after;
    for (const Change &c : replay.txn.changes)
      replay.total += slot_length(c.del_text) + slot_length(c.ins_text);
    chain.push_back(std::move(replay));
    seq = it->second.parent_seq;
  }
  return chain;
}

std::vector<UndoJournal::Replay> UndoJournal::prepare_redo_chain() const {
  std::vector<Replay> chain;
  for (auto it = redo_path_.rbegin(); it != redo_path_.rend(); ++it) {
    const auto entry = tree_.find(*it);
    if (entry == tree_.end())
      break;
    const std::string &tag = entry->second.txn.tag;
    const bool typing = tag == "typing" || tag == "typing+";
    if (!chain.empty() && tag != "typing+")
      break; // the run ends at the first non-continuation
    Replay replay;
    replay.from = head_seq(); // unused for redo ordering; commit updates
    replay.target = *it;
    replay.redo = true;
    replay.txn = entry->second.txn;
    replay.cursor_after = entry->second.txn.cursor_after;
    for (const Change &c : replay.txn.changes)
      replay.total += slot_length(c.del_text) + slot_length(c.ins_text);
    chain.push_back(std::move(replay));
    if (!typing)
      break;
  }
  return chain;
}

std::optional<UndoJournal::Replay> UndoJournal::prepare_redo() const {
  if (!can_redo())
    return std::nullopt;
  const std::uint64_t target = redo_path_.back();
  const auto it = tree_.find(target);
  Replay replay;
  replay.from = head_seq();
  replay.target = target;
  replay.redo = true;
  replay.txn = it->second.txn;
  replay.cursor_after = it->second.txn.cursor_after;
  for (const Change &c : replay.txn.changes)
    replay.total += slot_length(c.del_text) + slot_length(c.ins_text);
  return replay;
}

bool UndoJournal::apply_step(Replay &replay, document::Document &doc,
                             std::uint64_t budget) {
  const auto count_cp = [](std::string_view text) {
    std::size_t chars = 0;
    for (const char c : text)
      if ((static_cast<unsigned char>(c) & 0xC0) != 0x80)
        ++chars;
    return chars;
  };
  std::uint64_t spent = 0;
  const std::size_t n = replay.txn.changes.size();
  while (replay.change < n && spent < budget) {
    // Application order: forward for redo, backwards for undo. Each change
    // erases its "removal" side at the offset, then inserts the other side
    // at the same offset (the same order the whole-transaction apply uses).
    const std::size_t idx = replay.redo ? replay.change : n - 1 - replay.change;
    const Change &change = replay.txn.changes[idx];
    const Text_slot &erase_slot =
        replay.redo ? change.del_text : change.ins_text;
    const Text_slot &insert_slot =
        replay.redo ? change.ins_text : change.del_text;
    const std::uint64_t erase_len = slot_length(erase_slot);
    const std::uint64_t insert_len = slot_length(insert_slot);
    if (replay.within < erase_len) {
      // bounded sub-erases keep every tick a consistent state
      const std::uint64_t take = std::min<std::uint64_t>(
          erase_len - replay.within,
          std::min<std::uint64_t>(budget - spent, 1u << 20));
      // each sub-erase removes from the SAME point (the remaining bytes
      // of the range shift down by `within`)
      doc.erase(change.offset, static_cast<std::size_t>(take));
      replay.within += take;
      replay.done += take;
      spent += take;
      continue;
    }
    if (replay.within < erase_len + insert_len) {
      const std::uint64_t offset_in_side = replay.within - erase_len;
      const std::size_t at =
          change.offset + static_cast<std::size_t>(offset_in_side);
      std::uint64_t take;
      std::string_view chunk;
      const std::string *text = inline_text(insert_slot);
      if (text != nullptr) {
        take = std::min<std::uint64_t>(
            static_cast<std::uint64_t>(text->size()) - offset_in_side,
            budget - spent);
        chunk = std::string_view(*text).substr(
            static_cast<std::size_t>(offset_in_side),
            static_cast<std::size_t>(take));
      } else {
        const Payload_ref &ref = *payload_of(insert_slot);
        take = std::min<std::uint64_t>(ref.length - offset_in_side,
                                       budget - spent);
        // Zero copy: splice the payload range in as MAPPED leaves. The old
        // path read the bytes into a string first, which is why undoing a
        // 2 GiB cut materialized 2 GiB of heap text (4.5M leaves, ~1.7 GiB
        // of nodes on top).
        const auto mapped = store_.mapping();
        if (mapped && *mapped != nullptr) {
          const auto &mapping = *mapped;
          if (!replay.positioned) {
            const auto pos = doc.offset_to_line_col(at);
            replay.line = pos.first;
            replay.col = pos.second;
            replay.positioned = true;
          }
          const document::Document::Mapped_scan info =
              document::Document::scan_mapped(*mapping,
                                              ref.offset + offset_in_side,
                                              static_cast<std::size_t>(take));
          doc.insert_mapped(at, mapping, ref.offset + offset_in_side,
                            static_cast<std::size_t>(take),
                            static_cast<std::size_t>(replay.line),
                            static_cast<std::size_t>(replay.col), info);
          if (info.newlines == 0) {
            replay.col += info.chars;
          } else {
            replay.line += info.newlines;
            replay.col = info.chars_after_last;
          }
          replay.within += take;
          replay.done += take;
          spent += take;
          continue;
        }
        std::string window;
        (void)store_.read_bytes(ref.offset + offset_in_side, take,
                                [&](std::string_view piece) {
                                  window += piece;
                                  return true;
                                });
        chunk = window;
        if (!replay.positioned) {
          const auto pos = doc.offset_to_line_col(at);
          replay.line = pos.first;
          replay.col = pos.second;
          replay.positioned = true;
        }
        doc.insert(at, chunk, static_cast<std::size_t>(replay.line),
                   static_cast<std::size_t>(replay.col));
        const auto nl = static_cast<std::uint64_t>(
            std::count(chunk.begin(), chunk.end(), '\n'));
        if (nl == 0) {
          replay.col += count_cp(chunk);
        } else {
          replay.line += nl;
          replay.col = count_cp(
              chunk.substr(static_cast<std::size_t>(chunk.rfind('\n') + 1)));
        }
        replay.within += take;
        replay.done += take;
        spent += take;
        continue;
      }
      if (!replay.positioned) {
        const auto pos = doc.offset_to_line_col(at);
        replay.line = pos.first;
        replay.col = pos.second;
        replay.positioned = true;
      }
      doc.insert(at, chunk, static_cast<std::size_t>(replay.line),
                 static_cast<std::size_t>(replay.col));
      const auto nl = static_cast<std::uint64_t>(
          std::count(chunk.begin(), chunk.end(), '\n'));
      if (nl == 0) {
        replay.col += count_cp(chunk);
      } else {
        replay.line += nl;
        replay.col = count_cp(
            chunk.substr(static_cast<std::size_t>(chunk.rfind('\n') + 1)));
      }
      replay.within += take;
      replay.done += take;
      spent += take;
      continue;
    }
    ++replay.change;
    replay.within = 0;
    replay.positioned = false;
  }
  return replay.change >= n;
}

void UndoJournal::commit(Replay &replay) {
  if (!replay.redo) {
    redo_path_.push_back(replay.from);
    head_seq_.store(replay.target, std::memory_order_relaxed);
    (void)append_head_move(replay.from, replay.target);
    return;
  }
  head_seq_.store(replay.target, std::memory_order_relaxed);
  redo_path_.pop_back();
  (void)append_head_move(replay.from, replay.target);
}

bool UndoJournal::undo(document::Document &doc) {
  if (!can_undo())
    return false;
  const auto it = tree_.find(head_seq());
  const std::uint64_t from = head_seq();
  apply(doc, it->second.txn, true);
  redo_path_.push_back(from);
  head_seq_.store(it->second.parent_seq, std::memory_order_relaxed);
  (void)append_head_move(from, head_seq()); // persistence latches write_failed_
  return true;
}

bool UndoJournal::redo(document::Document &doc) {
  if (!can_redo())
    return false;
  const std::uint64_t target = redo_path_.back();
  const auto it = tree_.find(target);
  const std::uint64_t from = head_seq();
  apply(doc, it->second.txn, false);
  head_seq_.store(target, std::memory_order_relaxed);
  redo_path_.pop_back();
  (void)append_head_move(from, target);
  return true;
}

Result<void> UndoJournal::jump_to(std::uint64_t target,
                                  document::Document &doc) {
  if (target == head_seq())
    return {};
  if (target != 0 && !tree_.contains(target))
    return std::unexpected(Error{Error_code::not_found, dir_,
                                 "sequence " + std::to_string(target)});
  const std::uint64_t from = head_seq();
  if (auto applied = apply_path(from, target, doc); !applied)
    return applied;
  head_seq_.store(target, std::memory_order_relaxed);
  redo_path_.clear();
  (void)append_head_move(from, target);
  return {};
}

Result<void> UndoJournal::restore_to_head(document::Document &doc) {
  if (head_seq() == base_seq())
    return {};
  const std::uint64_t target = head_seq();
  if (auto applied = apply_path(base_seq(), target, doc); !applied) {
    // the document is at base; leave the journal consistent with it
    head_seq_.store(base_seq(), std::memory_order_relaxed);
    redo_path_.clear();
    return applied;
  }
  return {};
}

Result<void> UndoJournal::apply_path(std::uint64_t from, std::uint64_t to,
                                     document::Document &doc) {
  if (from == to)
    return {};
  const std::size_t limit = tree_.size() + 2;
  const auto corrupt = [&](std::string detail) {
    return std::unexpected(corrupt_error(dir_, std::move(detail)));
  };

  // ancestor chain of `from` (0 is the document base and always present)
  std::unordered_set<std::uint64_t> from_path;
  for (std::uint64_t id = from, steps = 0;; ++steps) {
    if (steps > limit)
      return corrupt("undo tree cycle");
    from_path.insert(id);
    if (id == 0)
      break;
    const auto it = tree_.find(id);
    if (it == tree_.end())
      return corrupt("missing ancestor");
    id = it->second.parent_seq;
  }

  std::uint64_t lca = 0;
  bool connected = false;
  for (std::uint64_t id = to, steps = 0;; ++steps) {
    if (steps > limit)
      return corrupt("target tree cycle");
    if (from_path.contains(id)) {
      lca = id;
      connected = true;
      break;
    }
    if (id == 0)
      break;
    const auto it = tree_.find(id);
    if (it == tree_.end())
      return corrupt("missing target ancestor");
    id = it->second.parent_seq;
  }
  if (!connected)
    return corrupt("disconnected tree branches");

  // Validate both legs before mutating anything: a half-applied path
  // would desynchronize the document from head.
  std::vector<const Transaction *> up;
  std::vector<const Transaction *> down;
  for (std::uint64_t id = from, steps = 0; id != lca; ++steps) {
    if (steps > limit)
      return corrupt("undo leg too long");
    const auto it = tree_.find(id);
    if (it == tree_.end())
      return corrupt("missing undo leg node");
    up.push_back(&it->second.txn);
    id = it->second.parent_seq;
  }
  for (std::uint64_t id = to, steps = 0; id != lca; ++steps) {
    if (steps > limit)
      return corrupt("redo leg too long");
    const auto it = tree_.find(id);
    if (it == tree_.end())
      return corrupt("missing redo leg node");
    down.push_back(&it->second.txn);
    id = it->second.parent_seq;
  }

  for (const Transaction *txn : up)
    apply(doc, *txn, true);
  std::reverse(down.begin(), down.end());
  for (const Transaction *txn : down)
    apply(doc, *txn, false);
  return {};
}

Result<void> UndoJournal::apply(document::Document &doc, const Transaction &txn,
                                bool reverse) {
  // The erase side needs only the length; the insert side reads inline
  // bytes directly and streams payload references through the store in
  // chunks (a 128 MiB cut replays without ever holding its text whole).
  // Bounds were validated before the document was touched; a store read
  // can still fail on I/O mid-apply, which leaves the document and tree
  // inconsistent — the caller (apply_path) reports it and the failure
  // latch keeps the journal from appending further.
  std::uint64_t replay_total = 0;
  for (const Change &c : txn.changes)
    replay_total += slot_length(c.del_text) + slot_length(c.ins_text);
  std::uint64_t replay_done = 0;
  std::uint64_t replay_tick_at = 0;
  const auto tick = [&] {
    if (replay_progress_ && replay_done - replay_tick_at >= (8u << 20)) {
      replay_tick_at = replay_done;
      replay_progress_(replay_done, replay_total);
    }
  };
  const auto erase_side = [&](const Text_slot &slot,
                              std::size_t at) -> Result<void> {
    const std::size_t length = slot_length(slot);
    if (length != 0) {
      doc.erase(at, length);
      replay_done += length;
      tick();
    }
    return {};
  };
  const auto insert_side = [&](const Text_slot &slot,
                               std::size_t at) -> Result<void> {
    if (const std::string *text = inline_text(slot)) {
      if (!text->empty())
        doc.insert(at, *text);
      return {};
    }
    const Payload_ref &ref = *payload_of(slot);
    // The chunked replay tracks the insert point's (line, col) so every
    // chunk skips the line-index resolution (the same O(distance) cost
    // the progressive paste shed: a GiB redo held the UI for minutes).
    auto start = doc.offset_to_line_col(at);
    std::size_t line = start.first;
    std::size_t col = start.second;
    std::size_t written = 0;
    auto got = store_.read(ref, [&](std::string_view chunk) {
      doc.insert(at + written, chunk, line, col);
      const auto newlines = static_cast<std::size_t>(
          std::count(chunk.begin(), chunk.end(), '\n'));
      if (newlines == 0) {
        for (const char c : chunk)
          if ((static_cast<unsigned char>(c) & 0xC0) != 0x80)
            ++col;
      } else {
        line += newlines;
        col = 0;
        const std::size_t last = chunk.rfind('\n');
        for (std::size_t i = last + 1; i < chunk.size(); ++i)
          if ((static_cast<unsigned char>(chunk[i]) & 0xC0) != 0x80)
            ++col;
      }
      written += chunk.size();
      replay_done += chunk.size();
      tick();
      return true;
    });
    if (!got)
      return std::unexpected(got.error());
    return {};
  };
  if (!reverse) {
    for (const Change &c : txn.changes) {
      if (auto r = erase_side(c.del_text, c.offset); !r)
        return r;
      if (auto r = insert_side(c.ins_text, c.offset); !r)
        return r;
    }
    return {};
  }
  // inverse: newest change first, with both sides swapped
  for (auto it = txn.changes.rbegin(); it != txn.changes.rend(); ++it) {
    const Change &c = *it;
    if (auto r = erase_side(c.ins_text, c.offset); !r)
      return r;
    if (auto r = insert_side(c.del_text, c.offset); !r)
      return r;
  }
  return {};
}

// The live in-memory anchor under the held mutex: what a manifest written
// right now must say. Threshold jobs capture this at run time (a failed
// save's rollback has landed by then — FIFO), save jobs publish their
// enqueue-time capture, and the open/migrate paths use it directly.
UndoJournal::Manifest_view UndoJournal::live_view() const {
  Manifest_view view;
  view.base_doc_hash = base_doc_hash_;
  view.base_meta = base_meta_;
  view.base_block_size = base_block_size_;
  view.base_block_count = base_block_count_;
  view.base_blocks_file = base_blocks_file_;
  view.base_blocks_digest = base_blocks_digest_;
  view.base_seq = base_seq();
  view.head_seq = head_seq();
  return view;
}

Result<void> UndoJournal::write_manifest_now() {
  // Open and migrate paths only — no worker job can be in flight here:
  // open runs before any worker exists for this journal, and the
  // migrate/relocate/move paths hold the journal mutex so queued jobs
  // wait. The worker side never uses this path: threshold jobs re-capture
  // live_view() at run time, save jobs publish job.view.
  return write_manifest_view(live_view());
}

// The worker's manifest write: the anchor and head come from the view the
// caller passes (a save's enqueue-time capture, a threshold job's run-time
// re-capture clamped to last_appended_seq_, or an open/migrate's live
// view), the file-side state from the live (mutex-held) members, so the
// two never disagree. On success published_view_ moves with it — the
// rollback source the next failed save restores to.
Result<void> UndoJournal::write_manifest_view(const Manifest_view &view) {
  Manifest manifest;
  manifest.version = 3;
  manifest.doc_id = doc_id_;
  manifest.base_doc_hash = view.base_doc_hash;
  manifest.base_doc_size = view.base_meta.size;
  manifest.base_doc_mtime_ns = view.base_meta.mtime_ns;
  manifest.base_doc_file_id = view.base_meta.id;
  manifest.base_block_size = view.base_block_size;
  manifest.base_block_count = view.base_block_count;
  manifest.base_blocks_file = view.base_blocks_file;
  manifest.base_blocks_digest = view.base_blocks_digest;
  manifest.generation = generation_;
  manifest.base_seq = view.base_seq;
  manifest.head_seq = view.head_seq;
  manifest.durable_seq = durable_seq_;
  manifest.segments = segment_files_;
  manifest.wals = wal_files_;
  // A failed manifest write leaves the WAL and all segments intact; the
  // caller decides whether that is a degraded anchor or a dead journal.
  if (auto saved = save_manifest(path_of("manifest.json"), manifest); !saved)
    return saved;
  // Committed: published_view_ moves with the manifest — the rollback
  // source the next failed save restores to.
  published_view_ = view;
  return {};
}

std::vector<Record> UndoJournal::collect_records(std::uint64_t from,
                                                 std::uint64_t upto) const {
  std::vector<Record> records;
  if (from > upto)
    return records;
  records.reserve(static_cast<std::size_t>(upto - from + 1));
  for (std::uint64_t seq = from; seq <= upto; ++seq) {
    const auto it = tree_.find(seq);
    if (it == tree_.end())
      continue;
    Record record;
    record.type = Record_type::changeset;
    record.seq = seq;
    record.parent_seq = it->second.parent_seq;
    record.txn = it->second.txn;
    records.push_back(std::move(record));
  }
  return records;
}

Result<void> UndoJournal::write_segment_records(std::vector<Record> records,
                                                std::string &name) {
  if (records.empty())
    return std::unexpected(corrupt_error(dir_, "no records to fold"));
  // A record the reader rejects must not reach a segment: the next open
  // would fail read_segment and wipe the journal. Keep both sides on one cap.
  for (const Record &record : records) {
    if (payload_fits(encoded_payload_size(record)))
      continue;
    write_failed_ = true;
    return std::unexpected(
        io_error(dir_, "record payload exceeds the " +
                           std::to_string(kMax_record_payload) + "-byte cap"));
  }
  name = numbered("seg-", ".undo", generation_ + 1);
  return write_segment(path_of(name), records);
}

Result<void>
UndoJournal::compact_segments(const std::vector<std::string> &files,
                              std::string &name) {
  std::vector<Record> all;
  for (const auto &file : files) {
    auto records = read_segment(path_of(file));
    if (!records)
      return std::unexpected(records.error());
    for (Record &record : *records)
      all.push_back(std::move(record));
  }
  if (all.empty())
    return std::unexpected(corrupt_error(dir_, "no records to compact"));
  std::sort(all.begin(), all.end(),
            [](const Record &a, const Record &b) { return a.seq < b.seq; });
  all.erase(std::unique(all.begin(), all.end(),
                        [](const Record &a, const Record &b) {
                          return a.seq == b.seq;
                        }),
            all.end());
  name = numbered("seg-", ".undo", generation_ + 1);
  return write_segment(path_of(name), all);
}

void UndoJournal::run_write_job(Write_job &job) {
  std::lock_guard<std::recursive_mutex> guard(mutex_);
  if (job.is_save && job.has_blocks) {
    // The blocks file lands before the manifest switch: a failure leaves
    // the previous anchor (and its manifest) fully intact.
    if (auto written =
            file::write_atomic(path_of(job.blocks_name), job.blocks_raw);
        !written) {
      restore_anchor(); // the disk never left the published anchor
      degraded_ = true;
      return;
    }
  }
  if (!run_checkpoint_job(job)) {
    if (job.is_save) {
      // The synchronous path's rollback, now on the worker under this
      // mutex: the manifest never left published_view_, so the in-memory
      // view rolls back to exactly that — not to the intermediate,
      // never-published anchor a later queued save's enqueue switch had
      // moved it to.
      restore_anchor();
      // The anchor's blocks payload (if it landed) is an orphan now; a
      // reused name stays: the old manifest still points at it.
      if (job.has_blocks && job.blocks_name != job.old_blocks_file) {
        std::error_code ec;
        std::filesystem::remove(path_of(job.blocks_name), ec);
      }
    }
    return;
  }
  if (job.is_save && !job.old_blocks_file.empty() &&
      job.old_blocks_file != job.blocks_name) {
    std::error_code ec;
    std::filesystem::remove(path_of(job.old_blocks_file), ec);
  }
  // A successful save whose epoch is still the newest re-applies its
  // captured view: an earlier save's failure rolled the in-memory anchor
  // back to published_view_, and this job's manifest just committed with
  // the same view — memory converges to the manifest. (Not the newest: a
  // later save is queued behind; its own success converges. No earlier
  // failure: memory already holds this view from the enqueue-time switch
  // — the re-apply is idempotent.)
  if (job.is_save && job.save_epoch == save_epoch_)
    apply_view(job.view);
}

// The memory anchor fields of a Manifest_view: the shared body of the
// failed-save rollback and the newest-save convergence (run_write_job
// holds the journal mutex for both).
void UndoJournal::apply_view(const Manifest_view &view) {
  base_seq_.store(view.base_seq, std::memory_order_relaxed);
  base_doc_hash_ = view.base_doc_hash;
  base_meta_ = view.base_meta;
  base_block_size_ = view.base_block_size;
  base_block_count_ = view.base_block_count;
  base_blocks_file_ = view.base_blocks_file;
  base_blocks_digest_ = view.base_blocks_digest;
}

// A save job failed: the on-disk manifest never left published_view_ —
// the anchor as it stood at the last successful manifest write — so the
// in-memory view rolls back to exactly that under the job's mutex (never
// to the intermediate, never-published anchor a later queued save's
// enqueue switch had moved it to). The one worker->UI crossing — see
// Editor::at_saved_position for the unlocked base_seq() read.
void UndoJournal::restore_anchor() { apply_view(published_view_); }

// Queue a threshold-triggered checkpoint (no anchor move). The threshold
// check and the tree snapshot happen under the mutex: the counter is
// worker-visible bookkeeping, not a UI-owned read.
void UndoJournal::enqueue_checkpoint(std::uint64_t upto) {
  Write_job job;
  {
    std::lock_guard<std::recursive_mutex> guard(mutex_);
    if (!persistent() || records_since_checkpoint_ < checkpoint_threshold_)
      return;
    job.upto = upto;
    job.records = collect_records(segment_seq_max_ + 1, upto);
    job.wal_pos =
        wal_ != nullptr ? static_cast<std::uint64_t>(std::ftell(wal_)) : 0;
    // The manifest view is captured at RUN time (run_checkpoint_job calls
    // live_view() for threshold jobs): FIFO puts any earlier save ahead,
    // so a failed save's rollback has landed before this job publishes,
    // and no manifest carries a failed save's uncommitted anchor.
    // The crossing is consumed here, not at the worker's publish: a job
    // that cannot rotate (late appends) or fails must not leave the
    // threshold latched, or every later record re-enqueues a no-op job
    // (each an fsync round trip behind the mutex).
    records_since_checkpoint_ = 0;
  }
  enqueue_write(std::move(job));
}

// The worker's checkpoint: fold the enqueue-time snapshot above the live
// segment_seq_max_ into a new segment, commit the manifest, and rotate the
// WAL. Records appended after the enqueue went into the SAME WAL, so a
// rotation that would strand them is skipped: the fold + manifest commit
// still land, the WAL is kept, and the next checkpoint folds the rest.
// Nothing the WAL holds is ever deleted uncovered.
bool UndoJournal::run_checkpoint_job(Write_job &job) {
  if (auto synced = sync_wal(); !synced) {
    // sync_wal latched write_failed_ (a failed WAL fsync or a failed
    // payload-store flush): durability is broken and no checkpoint can
    // make it whole.
    return false;
  }

  // Everything the WAL held at enqueue time (changesets, including
  // abandoned branches) must land in the cold segments before the WAL may
  // be dropped.
  const std::uint64_t covered = std::max(job.upto, segment_seq_max_);
  std::vector<Record> delta;
  delta.reserve(job.records.size());
  for (Record &record : job.records)
    if (record.seq > segment_seq_max_)
      delta.push_back(std::move(record));

  // Nothing foldable and only the anchor moved: refresh the manifest from
  // the job's captured view and leave the WAL generation alone.
  if (delta.empty() && covered == segment_seq_max_ &&
      segment_files_.size() <= kMaxSegments) {
    if (job.is_save) {
      if (auto written = write_manifest_view(job.view); !written) {
        degraded_ = true; // the WAL is still valid; only the anchor lags
        return false;
      }
    }
    return true;
  }
  std::string new_segment;
  bool wrote_segment = false;
  if (!delta.empty()) {
    if (auto wrote = write_segment_records(std::move(delta), new_segment);
        !wrote) {
      degraded_ = true; // the WAL is intact; only this checkpoint failed
      return false;
    }
    wrote_segment = true;
  }

  std::vector<std::string> next_segments = segment_files_;
  if (wrote_segment)
    next_segments.push_back(new_segment);
  std::string merged;
  if (next_segments.size() > kMaxSegments &&
      compact_segments(next_segments, merged).has_value()) {
    // the merged file replaces every cold segment
    next_segments = {merged};
  }

  // The view this job publishes: saves carry the enqueue-time capture (the
  // anchor at the save call); threshold jobs re-capture the live anchor —
  // FIFO put any earlier save before them, so a failed save's rollback has
  // landed and the published manifest stays consistent. The re-captured
  // head is clamped to last_appended_seq_: the UI writes head_seq_ (a
  // relaxed atomic) BEFORE the record's WAL append, so the read can see a
  // head whose record is still waiting behind this job's mutex window —
  // publishing it would name a seq the manifest's own files never
  // covered, and the next open clamps head to base, dropping the undo
  // position. (last_appended_seq_ is updated by append() under the same
  // mutex this job holds, so the clamp cannot race.)
  Manifest_view view = job.is_save ? job.view : live_view();
  if (!job.is_save)
    view.head_seq = std::min<std::uint64_t>(view.head_seq, last_appended_seq_);

  // Something appended after the enqueue - changesets or seq-0 HEAD_MOVEs
  // the seq counter cannot see - shares the old WAL: keep it. A rotation
  // would delete records the snapshot never saw; the fold and the manifest
  // commit still land, and the late writes fold at the next checkpoint.
  // Detected by stream position, which catches every append kind (and the
  // conservative false positives — a WAL rotated by an earlier FIFO job —
  // are safe: keeping the WAL only defers the rotation).
  if (job.wal_pos !=
      (wal_ != nullptr ? static_cast<std::uint64_t>(std::ftell(wal_)) : 0)) {
    if (!wrote_segment && !job.is_save)
      return true; // nothing landed; the WAL keeps everything
    const auto old_generation = generation_;
    const auto old_segments = segment_files_;
    const auto old_max = segment_seq_max_;
    ++generation_; // folds without rotation still need fresh file names
    segment_files_ = next_segments;
    // Records <= covered are in the committed segment; the rest stay in
    // the kept WAL for the next job's fold. Skipping this leaves
    // segment_seq_max_ behind the manifest's base_seq forever: under
    // sustained recording the WAL never rotates, and every threshold
    // crossing re-folds the whole unrotated range under the mutex — the
    // stall this worker exists to remove — and a save anchored past the
    // segments' reach fails the next open outright ("base sequence is not
    // in the segments"), wiping the history on reopen.
    if (wrote_segment)
      segment_seq_max_ = covered;
    if (auto written = write_manifest_view(view); !written) {
      generation_ = old_generation;
      segment_files_ = old_segments;
      segment_seq_max_ = old_max;
      degraded_ = true;
      return false;
    }
    // committed: sweep segment files the new list dropped
    std::error_code ec;
    for (const auto &old : old_segments)
      if (std::find(segment_files_.begin(), segment_files_.end(), old) ==
          segment_files_.end())
        std::filesystem::remove(path_of(old), ec);
    return true;
  }

  const std::uint64_t new_gen = generation_ + 1;
  const auto new_wal = numbered("wal-", ".log", new_gen);
  std::FILE *new_file = open_append(path_of(new_wal));
  if (new_file == nullptr) {
    degraded_ = true; // the old WAL is still valid and appendable
    return false;
  }

  const auto old_generation = generation_;
  const auto old_segments = segment_files_;
  const auto old_max = segment_seq_max_;
  const auto old_wals = wal_files_;
  generation_ = new_gen;
  // Unconditional: when no segment was written (an earlier FIFO job
  // already folded the range) covered == segment_seq_max_, so the
  // assignment is a no-op; a successful compaction still publishes.
  segment_files_ = next_segments;
  segment_seq_max_ = covered;
  wal_files_.push_back(new_wal);

  if (auto written = write_manifest_view(view); !written) {
    generation_ = old_generation;
    segment_files_ = old_segments;
    segment_seq_max_ = old_max;
    wal_files_ = old_wals;
    std::fclose(new_file);
    std::error_code ec;
    std::filesystem::remove(path_of(new_wal), ec);
    degraded_ = true; // the WAL is intact; only the manifest update failed
    return false;
  }

  // committed: switch the append stream, then delete superseded files
  close_wal();
  wal_ = new_file;
  wal_name_ = new_wal;
  wal_files_ = {new_wal};

  std::error_code ec;
  for (const auto &old : old_wals)
    if (old != new_wal)
      std::filesystem::remove(path_of(old), ec);
  for (const auto &old : old_segments)
    if (std::find(segment_files_.begin(), segment_files_.end(), old) ==
        segment_files_.end())
      std::filesystem::remove(path_of(old), ec);
  return true;
}

// Async save (string anchor): the in-memory anchor switches right here
// (the UI sees the new base immediately); the checkpoint and the manifest
// commit run on the worker, and a failure latches degraded_ and rolls the
// in-memory view back to the published anchor (restore_anchor). A later
// queued save's success re-applies its own view, so memory converges to
// the manifest it committed.
Result<void> UndoJournal::mark_saved(std::string_view doc_hash) {
  if (!persistent()) {
    base_seq_.store(head_seq(), std::memory_order_relaxed);
    return {};
  }
  Write_job job;
  job.is_save = true;
  {
    std::lock_guard<std::recursive_mutex> guard(mutex_);
    job.upto = next_seq_ - 1;
    job.records = collect_records(segment_seq_max_ + 1, job.upto);
    job.old_blocks_file = base_blocks_file_;
    base_seq_.store(head_seq(), std::memory_order_relaxed);
    job.wal_pos =
        wal_ != nullptr ? static_cast<std::uint64_t>(std::ftell(wal_)) : 0;
    // A save job covers the accumulated WAL as well: consume the crossing
    // (see enqueue_checkpoint for why this cannot wait for the publish).
    records_since_checkpoint_ = 0;
    base_doc_hash_ = std::string(doc_hash);
    // A plain-string anchor describes neither blocks nor a file identity.
    base_meta_ = {};
    base_block_size_ = 0;
    base_block_count_ = 0;
    base_blocks_file_.clear();
    base_blocks_digest_.clear();
    job.save_epoch = ++save_epoch_;
    job.view = live_view();
  }
  enqueue_write(std::move(job));
  return {};
}

Result<void> UndoJournal::apply_anchor(const Save_anchor &anchor) {
  std::string new_file;
  std::string new_digest;
  if (!anchor.blocks.empty()) {
    new_file = numbered("blocks-", ".bin", base_seq());
    std::string raw(anchor.blocks.size() * sizeof(Block_digest), '\0');
    std::memcpy(raw.data(), anchor.blocks.data(), raw.size());
    if (auto written = file::write_atomic(path_of(new_file), raw); !written)
      return std::unexpected(
          io_error(path_of(new_file), file::message(written.error())));
    new_digest = sha256_hex(raw);
  }
  base_doc_hash_ = anchor.strong_hash;
  base_meta_ = anchor.meta;
  base_block_size_ = anchor.blocks.empty() ? 0 : hash_block_size;
  base_block_count_ = anchor.blocks.size();
  base_blocks_file_ = std::move(new_file);
  base_blocks_digest_ = std::move(new_digest);
  return {};
}

Result<void> UndoJournal::mark_saved(const Save_anchor &anchor) {
  return mark_saved(anchor, head_seq());
}

// The async save: same contract as the string variant. The blocks payload
// (name, bytes, digest) is prepared here and handed to the worker; its
// write lands before the job's manifest commit, so a failure leaves the
// previous anchor's manifest fully intact.
Result<void> UndoJournal::mark_saved(const Save_anchor &anchor,
                                     std::uint64_t base_seq) {
  if (!persistent()) {
    base_seq_.store(base_seq, std::memory_order_relaxed);
    return {};
  }
  Write_job job;
  job.is_save = true;
  {
    std::lock_guard<std::recursive_mutex> guard(mutex_);
    job.upto = next_seq_ - 1;
    job.records = collect_records(segment_seq_max_ + 1, job.upto);
    job.old_blocks_file = base_blocks_file_;
    base_seq_.store(base_seq, std::memory_order_relaxed);
    job.wal_pos =
        wal_ != nullptr ? static_cast<std::uint64_t>(std::ftell(wal_)) : 0;
    // A save job covers the accumulated WAL as well: consume the crossing
    // (see enqueue_checkpoint for why this cannot wait for the publish).
    records_since_checkpoint_ = 0;
    if (anchor.blocks.empty()) {
      base_block_size_ = 0;
      base_block_count_ = 0;
      base_blocks_file_.clear();
      base_blocks_digest_.clear();
    } else {
      job.has_blocks = true;
      job.blocks_name = numbered("blocks-", ".bin", base_seq);
      std::string raw(anchor.blocks.size() * sizeof(Block_digest), '\0');
      std::memcpy(raw.data(), anchor.blocks.data(), raw.size());
      job.blocks_raw = std::move(raw);
      job.blocks_digest = sha256_hex(job.blocks_raw);
      base_block_size_ = hash_block_size;
      base_block_count_ = anchor.blocks.size();
      base_blocks_file_ = job.blocks_name;
      base_blocks_digest_ = job.blocks_digest;
    }
    base_doc_hash_ = anchor.strong_hash;
    base_meta_ = anchor.meta;
    job.save_epoch = ++save_epoch_;
    job.view = live_view();
  }
  enqueue_write(std::move(job));
  return {};
}

bool UndoJournal::anchor_matches(const Manifest &manifest,
                                 const Anchor_witness &witness) {
  const bool has_blocks = manifest.base_block_count > 0 &&
                          manifest.base_block_size == hash_block_size &&
                          !manifest.base_blocks_file.empty();

  // Layer 1: the file identity is unchanged. This also covers a journal
  // that has metadata but no save anchor yet (opened, never saved): the
  // same file must not look like an external change on the next open.
  if (!manifest.base_doc_file_id.empty() &&
      manifest.base_doc_size == witness.meta.size &&
      manifest.base_doc_mtime_ns == witness.meta.mtime_ns &&
      manifest.base_doc_file_id == witness.meta.id)
    return true;

  if (!has_blocks) {
    // No block metadata: the whole-document hash is the only evidence.
    if (manifest.base_doc_hash.empty() || !witness.strong_hash)
      return false;
    return witness.strong_hash() == manifest.base_doc_hash;
  }

  // Layer 2 samples blocks, so it cannot see a tail appended past the last
  // full block: every sampled block still matches. The saved file's size is
  // the cheap, complete proof that no such tail exists.
  if (!witness.meta.id.empty() && manifest.base_doc_size != witness.meta.size)
    return false;

  // Layer 2: the block list itself must be intact...
  auto raw = file::read_all(path_of(manifest.base_blocks_file));
  if (!raw || static_cast<std::uint64_t>(raw->size()) !=
                  manifest.base_block_count * sizeof(Block_digest))
    return false;
  if (sha256_hex(*raw) != manifest.base_blocks_digest || !witness.block_hash)
    return false;
  std::vector<Block_digest> stored(manifest.base_block_count);
  std::memcpy(stored.data(), raw->data(), raw->size());

  // ...then every block the replay touches, plus block 0 and the last one.
  std::vector<std::uint64_t> required = {0, manifest.base_block_count - 1};
  for (const auto &[seq, entry] : tree_) {
    for (const Change &change : entry.txn.changes) {
      const std::uint64_t length =
          std::max(slot_length(change.del_text), slot_length(change.ins_text));
      const std::uint64_t first = change.offset / hash_block_size;
      if (first >= manifest.base_block_count)
        continue;
      const std::uint64_t last = std::min<std::uint64_t>(
          (change.offset + (length == 0 ? 0 : length - 1)) / hash_block_size,
          manifest.base_block_count - 1);
      for (std::uint64_t block = first; block <= last; ++block)
        required.push_back(block);
    }
  }
  std::sort(required.begin(), required.end());
  required.erase(std::unique(required.begin(), required.end()), required.end());

  // Random samples cover the regions no change touches; deterministic per
  // journal so tests can reason about them.
  std::vector<std::uint64_t> candidates;
  if (stored.size() > required.size()) {
    candidates.reserve(stored.size() - required.size());
    for (std::uint64_t block = 0; block < stored.size(); ++block)
      if (!std::binary_search(required.begin(), required.end(), block))
        candidates.push_back(block);
    constexpr std::size_t kRandomSamples = 8;
    if (candidates.size() > kRandomSamples) {
      std::mt19937_64 rng(static_cast<std::uint64_t>(
          std::hash<std::string>{}(doc_id_) ^
          (manifest.base_seq * 0x9e3779b97f4a7c15ull)));
      std::shuffle(candidates.begin(), candidates.end(), rng);
      candidates.resize(kRandomSamples);
    }
  }

  const auto matches = [&](std::uint64_t block) {
    Block_digest actual{};
    return witness.block_hash(block, actual) && actual == stored[block];
  };
  for (std::uint64_t block : required)
    if (!matches(block))
      return false;
  for (std::uint64_t block : candidates)
    if (!matches(block))
      return false;
  weak_base_ = true;
  return true;
}

Result<void> UndoJournal::discard_unsaved() {
  redo_path_.clear(); // an undo back to base can still hold a redo path
  if (head_seq() == base_seq())
    return {};
  const std::uint64_t from = head_seq();
  head_seq_.store(base_seq(), std::memory_order_relaxed);
  if (!persistent())
    return {};
  return append_head_move(from, base_seq());
}

Result<Payload_ref> UndoJournal::append_payload(std::string_view bytes) {
  if (!persistent())
    return std::unexpected(
        Error{Error_code::io, dir_, "no store in a memory journal"});
  auto ref = store_.append(bytes);
  if (ref)
    store_.flush_buffers();
  return ref;
}

Result<Payload_ref>
UndoJournal::append_stream(const std::function<bool(std::string &)> &fill) {
  if (!payload_spill_available())
    return std::unexpected(
        Error{Error_code::io, dir_, "no store for a streamed append"});
  auto ref = store_.append_stream(fill);
  if (ref)
    store_.flush_buffers();
  return ref;
}

Result<bool> UndoJournal::read_payload(
    const Payload_ref &ref,
    const std::function<bool(std::string_view)> &sink) const {
  return store_.read(ref, sink);
}

Result<Payload_ref> UndoJournal::reserve_payload(std::uint64_t length) {
  if (!payload_spill_available())
    return std::unexpected(
        Error{Error_code::io, dir_, "no store for a streamed append"});
  auto ref = store_.reserve(length);
  if (ref)
    store_.flush_buffers();
  return ref;
}

Result<void> UndoJournal::write_payload_window(std::uint64_t at,
                                               std::string_view bytes) {
  return store_.write_window(at, bytes);
}

Result<bool> UndoJournal::read_payload_range(
    std::uint64_t offset, std::uint64_t length,
    const std::function<bool(std::string_view)> &sink) const {
  return store_.read_bytes(offset, length, sink);
}

Result<void> UndoJournal::flush() {
  if (!persistent())
    return {};
  return sync_wal();
}

void UndoJournal::set_checkpoint_threshold(std::size_t records) {
  std::lock_guard<std::recursive_mutex> guard(mutex_);
  checkpoint_threshold_ = records == 0 ? 1 : records;
}

// The journal directory is about to change identity (save-as). An existing
// journal there describes the file content we just overwrote, so it is
// stale — unless another instance still holds its lock. Empties the
// directory (keeping its lock file, which `target_lock` takes) and leaves
// the target ready for the journal's files.
Result<void> UndoJournal::prepare_target(const std::string &dir,
                                         platform::File_lock &target_lock) {
  const auto parent = platform::path_from_utf8(dir).parent_path();
  std::error_code ec;
  if (!parent.empty()) {
    if (auto made = platform::ensure_dir(parent); !made)
      return std::unexpected(
          platform_error(made.error(), platform::path_to_utf8(parent)));
  }
  if (auto made = platform::ensure_dir(dir); !made)
    return std::unexpected(platform_error(made.error(), dir));
  if (auto locked =
          target_lock.try_acquire(platform::path_from_utf8(dir) / "lock");
      !locked)
    return std::unexpected(platform_error(locked.error(), dir));
  for (const auto &entry : std::filesystem::directory_iterator(
           platform::path_from_utf8(dir), ec)) {
    if (entry.path().filename() == "lock")
      continue;
    std::error_code remove_ec;
    std::filesystem::remove_all(entry.path(), remove_ec);
    if (remove_ec)
      return std::unexpected(
          io_error(platform::path_to_utf8(entry.path()),
                   remove_ec.message()));
  }
  if (ec)
    return std::unexpected(io_error(dir, ec.message()));
  return {};
}

Result<void> UndoJournal::begin_migration(const std::string &new_dir) {
  // The directory preparation holds the mutex: queued jobs wait until the
  // new journal is ready before they touch it.
  std::lock_guard<std::recursive_mutex> guard(mutex_);
  if (!dir_.empty() || new_dir.empty())
    return std::unexpected(
        Error{Error_code::no_path, new_dir, "not a memory journal"});
  if (auto prepared = prepare_target(new_dir, lock_); !prepared)
    return prepared;
  const std::string old_dir = dir_;
  dir_ = new_dir;
  remove_stale_files(); // raced leftovers; the RAM journal keeps no files
  doc_id_ = platform::path_to_utf8(platform::path_from_utf8(new_dir).filename());
  generation_ = 1;

  // every in-memory node (branches included) becomes one cold segment;
  // the current document content anchors it at the head
  auto records = collect_records(1, next_seq_ - 1);
  std::string segment_name;
  if (!records.empty()) {
    segment_name = numbered("seg-", ".undo", generation_);
    if (auto wrote = write_segment(path_of(segment_name), records); !wrote) {
      dir_ = old_dir;
      lock_.release();
      return wrote;
    }
    segment_files_ = {segment_name};
    segment_seq_max_ = next_seq_ - 1;
  }
  const auto wal_name = numbered("wal-", ".log", generation_);
  if (auto opened = open_wal(wal_name); !opened) {
    dir_ = old_dir;
    lock_.release();
    return opened;
  }
  wal_files_ = {wal_name};
  return {};
}

Result<void> UndoJournal::migrate_to(const std::string &new_dir,
                                     std::string_view doc_hash) {
  std::lock_guard<std::recursive_mutex> guard(mutex_);
  if (auto begun = begin_migration(new_dir); !begun)
    return begun;
  // The formerly-RAM journal persists: the temp payloads.bin moves into
  // the journal directory (same-fs rename, cross-device chunk copy).
  if (auto moved = store_.move_into(new_dir); !moved) {
    close_wal();
    dir_.clear();
    lock_.release();
    return std::unexpected(moved.error());
  }
  base_seq_.store(head_seq(), std::memory_order_relaxed);
  base_doc_hash_ = std::string(doc_hash);
  base_meta_ = {};
  base_block_size_ = 0;
  base_block_count_ = 0;
  base_blocks_file_.clear();
  base_blocks_digest_.clear();
  if (auto written = write_manifest_now(); !written) {
    close_wal();
    dir_.clear();
    lock_.release();
    return written;
  }
  return {};
}

Result<void> UndoJournal::migrate_to(const std::string &new_dir,
                                     const Save_anchor &anchor) {
  return migrate_to(new_dir, anchor, head_seq());
}

Result<void> UndoJournal::migrate_to(const std::string &new_dir,
                                     const Save_anchor &anchor,
                                     std::uint64_t base_seq) {
  std::lock_guard<std::recursive_mutex> guard(mutex_);
  if (auto begun = begin_migration(new_dir); !begun)
    return begun;
  // Same as the string-hash migrate: the temp payloads.bin moves into
  // the journal directory.
  if (auto moved = store_.move_into(new_dir); !moved) {
    close_wal();
    dir_.clear();
    lock_.release();
    return std::unexpected(moved.error());
  }
  base_seq_.store(base_seq, std::memory_order_relaxed);
  if (auto applied = apply_anchor(anchor); !applied) {
    close_wal();
    dir_.clear();
    lock_.release();
    return applied;
  }
  if (auto written = write_manifest_now(); !written) {
    close_wal();
    dir_.clear();
    lock_.release();
    return written;
  }
  return {};
}

Result<void> UndoJournal::relocate_to(const std::string &new_dir) {
  if (dir_ == new_dir)
    return {}; // same path: only the anchor moves

  // The whole file shuffle (sync, close, move, reopen) holds the mutex:
  // queued jobs wait until the journal sits at its new path.
  std::lock_guard<std::recursive_mutex> guard(mutex_);

  // Validate and empty the target *before* touching our own journal: a
  // refused move must leave the old path's history exactly as it was.
  platform::File_lock target_lock;
  if (auto prepared = prepare_target(new_dir, target_lock); !prepared)
    return prepared;

  // The WAL bytes must be durable before the files move, and Windows
  // needs the stream closed to rename them.
  if (auto synced = sync_wal(); !synced)
    return synced;
  const std::string old_dir = dir_;
  close_wal();
  store_.close(); // the directory move carries payloads.bin

  // Move the files, not the directory: the target already exists (it
  // holds the lock this instance just took), and Windows cannot rename a
  // directory that contains an open lock file.
  std::error_code ec;
  std::vector<std::filesystem::path> moved;
  for (const auto &entry : std::filesystem::directory_iterator(old_dir, ec)) {
    if (entry.path().filename() == "lock")
      continue;
    const auto target =
        platform::path_from_utf8(new_dir) / entry.path().filename();
    std::error_code move_ec;
    std::filesystem::rename(entry.path(), target, move_ec);
    if (move_ec) {
      ec = move_ec;
      break;
    }
    moved.push_back(target);
  }
  if (ec) {
    // put back what already moved; the old directory is still ours
    std::error_code back_ec;
    for (const auto &path : moved)
      std::filesystem::rename(
          path, platform::path_from_utf8(old_dir) / path.filename(), back_ec);
    (void)open_wal(wal_name_);
    return std::unexpected(
        io_error(old_dir, "cannot move journal files: " + ec.message()));
  }

  // the target lock becomes ours; dropping the old one frees the emptied
  // old directory for removal
  lock_ = std::move(target_lock);
  std::filesystem::remove_all(old_dir, ec); // holds only the old lock file
  dir_ = new_dir;
  doc_id_ = platform::path_to_utf8(platform::path_from_utf8(new_dir).filename());
  if (auto opened = Payload_store::open(new_dir, payload_cache_bytes_); !opened)
    return std::unexpected(opened.error());
  else
    store_ = std::move(*opened);
  if (auto opened = open_wal(wal_name_); !opened) {
    write_failed_ = true; // the files moved but cannot be appended to
    return opened;
  }
  return {};
}

Result<void> UndoJournal::move_to(const std::string &new_dir,
                                  std::string_view doc_hash) {
  // The dispatch and everything it chains into holds the mutex; queued
  // jobs wait until the move has settled.
  std::lock_guard<std::recursive_mutex> guard(mutex_);
  if (new_dir.empty())
    return std::unexpected(Error{Error_code::no_path, new_dir, "empty path"});
  if (!persistent())
    return migrate_to(new_dir, doc_hash);
  if (auto moved = relocate_to(new_dir); !moved)
    return moved;
  return mark_saved(doc_hash);
}

Result<void> UndoJournal::move_to(const std::string &new_dir,
                                  const Save_anchor &anchor) {
  return move_to(new_dir, anchor, head_seq());
}

Result<void> UndoJournal::move_to(const std::string &new_dir,
                                  const Save_anchor &anchor,
                                  std::uint64_t base_seq) {
  // The dispatch and everything it chains into holds the mutex; queued
  // jobs wait until the move has settled.
  std::lock_guard<std::recursive_mutex> guard(mutex_);
  if (new_dir.empty())
    return std::unexpected(Error{Error_code::no_path, new_dir, "empty path"});
  if (!persistent())
    return migrate_to(new_dir, anchor, base_seq);
  if (auto moved = relocate_to(new_dir); !moved)
    return moved;
  return mark_saved(anchor, base_seq);
}

} // namespace otter::history

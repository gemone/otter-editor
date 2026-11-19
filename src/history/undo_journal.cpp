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
  return ::_fsopen(path.c_str(), "ab", _SH_DENYNO);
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
  (void)flush(); // destructors cannot report; a failed tail is already latched
  close_wal();
}

std::string UndoJournal::path_of(std::string_view name) const {
  return (std::filesystem::path(dir_) / std::string(name)).string();
}

Result<UndoJournal::Open_scaffold>
UndoJournal::open_scaffold(const std::string &dir,
                           std::size_t payload_cache_bytes) {
  auto journal = std::unique_ptr<UndoJournal>(new UndoJournal());
  journal->payload_cache_bytes_ = payload_cache_bytes;
  journal->dir_ = dir;
  journal->doc_id_ = std::filesystem::path(dir).filename().string();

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
          journal->lock_.try_acquire(std::filesystem::path(dir) / "lock");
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
  base_seq_ = manifest.base_seq;
  head_seq_ = manifest.head_seq;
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
  if (base_seq_ != 0 &&
      (base_seq_ > segment_seq_max_ || !tree_.contains(base_seq_)))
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
        head_seq_ = record.seq;
        max_seq = std::max(max_seq, record.seq);
      } else if (record.move_to == 0 || tree_.contains(record.move_to)) {
        head_seq_ = record.move_to;
      }
    }
  }
  next_seq_ = max_seq + 1;
  durable_seq_ = std::max(durable_seq_, max_seq);
  last_appended_seq_ = max_seq;
  if (head_seq_ != 0 && !tree_.contains(head_seq_))
    head_seq_ = 0;
  if (base_seq_ != 0 && !tree_.contains(base_seq_))
    return std::unexpected(
        corrupt_error(dir_, "base sequence is not in the tree"));
  return {};
}

void UndoJournal::remove_stale_files() {
  std::error_code ec;
  const auto keep = [](const std::vector<std::string> &files,
                       const std::string &name) {
    return std::find(files.begin(), files.end(), name) != files.end();
  };
  for (const auto &entry : std::filesystem::directory_iterator(dir_, ec)) {
    const std::string name = entry.path().filename().string();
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
  if (!persistent())
    return {};
  if (auto synced = store_.flush(); !synced)
    return synced;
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
    return head_seq_;
  const std::uint64_t seq = next_seq_++;
  Entry &entry = tree_[seq];
  entry.parent_seq = head_seq_;
  head_seq_ = seq;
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
    (void)append(record); // a failure latches write_failed_
    entry.txn = std::move(record.txn);
  } else {
    // RAM journal: no WAL, but large sides still spill into the temp
    // store so the tree holds references.
    spill_oversized_sides(txn);
    entry.txn = std::move(txn);
  }

  if (persistent() && records_since_checkpoint_ >= checkpoint_threshold_)
    (void)checkpoint(next_seq_ - 1); // failures latch degraded_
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
  return head_seq_ != 0 && tree_.contains(head_seq_);
}

bool UndoJournal::can_redo() const {
  if (redo_path_.empty())
    return false;
  const auto it = tree_.find(redo_path_.back());
  return it != tree_.end() && it->second.parent_seq == head_seq_;
}

Result<void> UndoJournal::append_head_move(std::uint64_t from,
                                           std::uint64_t to) {
  Record record;
  record.type = Record_type::head_move;
  record.seq = 0; // meta records do not own a tree node
  record.parent_seq = head_seq_;
  record.move_from = from;
  record.move_to = to;
  return append(record);
}

std::optional<UndoJournal::Replay> UndoJournal::prepare_undo() const {
  if (!can_undo())
    return std::nullopt;
  const auto it = tree_.find(head_seq_);
  Replay replay;
  replay.from = head_seq_;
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
  std::uint64_t seq = head_seq_;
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
    replay.from = head_seq_; // unused for redo ordering; commit updates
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
  replay.from = head_seq_;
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
              document::Document::scan_mapped(
                  *mapping, ref.offset + offset_in_side,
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
    head_seq_ = replay.target;
    (void)append_head_move(replay.from, replay.target);
    return;
  }
  head_seq_ = replay.target;
  redo_path_.pop_back();
  (void)append_head_move(replay.from, replay.target);
}

bool UndoJournal::undo(document::Document &doc) {
  if (!can_undo())
    return false;
  const auto it = tree_.find(head_seq_);
  const std::uint64_t from = head_seq_;
  apply(doc, it->second.txn, true);
  redo_path_.push_back(from);
  head_seq_ = it->second.parent_seq;
  (void)append_head_move(from, head_seq_); // persistence latches write_failed_
  return true;
}

bool UndoJournal::redo(document::Document &doc) {
  if (!can_redo())
    return false;
  const std::uint64_t target = redo_path_.back();
  const auto it = tree_.find(target);
  const std::uint64_t from = head_seq_;
  apply(doc, it->second.txn, false);
  head_seq_ = target;
  redo_path_.pop_back();
  (void)append_head_move(from, target);
  return true;
}

Result<void> UndoJournal::jump_to(std::uint64_t target,
                                  document::Document &doc) {
  if (target == head_seq_)
    return {};
  if (target != 0 && !tree_.contains(target))
    return std::unexpected(Error{Error_code::not_found, dir_,
                                 "sequence " + std::to_string(target)});
  const std::uint64_t from = head_seq_;
  if (auto applied = apply_path(from, target, doc); !applied)
    return applied;
  head_seq_ = target;
  redo_path_.clear();
  (void)append_head_move(from, target);
  return {};
}

Result<void> UndoJournal::restore_to_head(document::Document &doc) {
  if (head_seq_ == base_seq_)
    return {};
  const std::uint64_t target = head_seq_;
  if (auto applied = apply_path(base_seq_, target, doc); !applied) {
    // the document is at base; leave the journal consistent with it
    head_seq_ = base_seq_;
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

Result<void> UndoJournal::write_manifest_now() {
  Manifest manifest;
  manifest.version = 3;
  manifest.doc_id = doc_id_;
  manifest.base_doc_hash = base_doc_hash_;
  manifest.base_doc_size = base_meta_.size;
  manifest.base_doc_mtime_ns = base_meta_.mtime_ns;
  manifest.base_doc_file_id = base_meta_.id;
  manifest.base_block_size = base_block_size_;
  manifest.base_block_count = base_block_count_;
  manifest.base_blocks_file = base_blocks_file_;
  manifest.base_blocks_digest = base_blocks_digest_;
  manifest.generation = generation_;
  manifest.base_seq = base_seq_;
  manifest.head_seq = head_seq_;
  manifest.durable_seq = durable_seq_;
  manifest.segments = segment_files_;
  manifest.wals = wal_files_;
  // A failed manifest write leaves the WAL and all segments intact; the
  // caller decides whether that is a degraded anchor or a dead journal.
  return save_manifest(path_of("manifest.json"), manifest);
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

Result<void> UndoJournal::write_segment_for(std::uint64_t from,
                                            std::uint64_t upto,
                                            std::string &name) {
  auto records = collect_records(from, upto);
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

Result<void> UndoJournal::checkpoint(std::uint64_t upto) {
  if (!persistent())
    return {};
  if (auto synced = sync_wal(); !synced)
    return synced;

  // Everything the WAL holds (changesets, including abandoned branches)
  // must land in the cold segments before the WAL may be dropped.
  const std::uint64_t covered = std::max(upto, segment_seq_max_);
  if (records_since_checkpoint_ == 0 && covered == segment_seq_max_ &&
      segment_files_.size() <= kMaxSegments) {
    // nothing new to fold in: only the base anchor can have moved, so
    // refresh the manifest and leave the WAL generation alone
    if (auto written = write_manifest_now(); !written) {
      degraded_ = true; // the WAL is still valid; only the anchor lags
      return written;
    }
    return {};
  }
  std::string new_segment;
  bool wrote_segment = false;
  if (covered > segment_seq_max_) {
    if (auto wrote =
            write_segment_for(segment_seq_max_ + 1, covered, new_segment);
        !wrote) {
      degraded_ = true; // the WAL is intact; only this checkpoint failed
      return wrote;     // keep the WAL; nothing is lost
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

  const std::uint64_t new_gen = generation_ + 1;
  const auto new_wal = numbered("wal-", ".log", new_gen);
  std::FILE *new_file = open_append(path_of(new_wal));
  if (new_file == nullptr) {
    degraded_ = true; // the old WAL is still valid and appendable
    return std::unexpected(io_error(path_of(new_wal), "cannot open new WAL"));
  }

  const auto old_generation = generation_;
  const auto old_segments = segment_files_;
  const auto old_max = segment_seq_max_;
  const auto old_wals = wal_files_;
  generation_ = new_gen;
  segment_files_ = next_segments;
  segment_seq_max_ = covered;
  wal_files_.push_back(new_wal);

  if (auto written = write_manifest_now(); !written) {
    generation_ = old_generation;
    segment_files_ = old_segments;
    segment_seq_max_ = old_max;
    wal_files_ = old_wals;
    std::fclose(new_file);
    std::error_code ec;
    std::filesystem::remove(path_of(new_wal), ec);
    degraded_ = true; // the WAL is intact; only the manifest update failed
    return written;
  }

  // committed: switch the append stream, then delete superseded files
  close_wal();
  wal_ = new_file;
  wal_name_ = new_wal;
  wal_files_ = {new_wal};
  records_since_checkpoint_ = 0;

  std::error_code ec;
  for (const auto &old : old_wals)
    if (old != new_wal)
      std::filesystem::remove(path_of(old), ec);
  for (const auto &old : old_segments)
    if (std::find(segment_files_.begin(), segment_files_.end(), old) ==
        segment_files_.end())
      std::filesystem::remove(path_of(old), ec);
  return {};
}

Result<void> UndoJournal::mark_saved(std::string_view doc_hash) {
  const std::uint64_t old_base_seq = base_seq_;
  base_seq_ = head_seq_;
  if (!persistent())
    return {};
  const std::string old_hash = base_doc_hash_;
  const platform::File_metadata old_meta = base_meta_;
  const std::uint64_t old_size = base_block_size_;
  const std::uint64_t old_count = base_block_count_;
  const std::string old_blocks_file = base_blocks_file_;
  const std::string old_digest = base_blocks_digest_;
  base_doc_hash_ = std::string(doc_hash);
  // A plain-string anchor describes neither blocks nor a file identity.
  base_meta_ = {};
  base_block_size_ = 0;
  base_block_count_ = 0;
  base_blocks_file_.clear();
  base_blocks_digest_.clear();
  if (auto saved = checkpoint(next_seq_ - 1); !saved) {
    // The old manifest is still on disk and still points at the old
    // anchor: restore the in-memory view to match it.
    base_seq_ = old_base_seq;
    base_doc_hash_ = old_hash;
    base_meta_ = old_meta;
    base_block_size_ = old_size;
    base_block_count_ = old_count;
    base_blocks_file_ = old_blocks_file;
    base_blocks_digest_ = old_digest;
    return saved;
  }
  if (!old_blocks_file.empty()) {
    std::error_code ec;
    std::filesystem::remove(path_of(old_blocks_file), ec);
  }
  return {};
}

Result<void> UndoJournal::apply_anchor(const Save_anchor &anchor) {
  std::string new_file;
  std::string new_digest;
  if (!anchor.blocks.empty()) {
    new_file = numbered("blocks-", ".bin", base_seq_);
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
  return mark_saved(anchor, head_seq_);
}

Result<void> UndoJournal::mark_saved(const Save_anchor &anchor,
                                     std::uint64_t base_seq) {
  const std::uint64_t old_base_seq = base_seq_;
  base_seq_ = base_seq;
  if (!persistent())
    return {};

  // The new blocks file is written before the manifest switch; a failure
  // leaves the previous anchor (and its manifest) fully intact.
  const std::string old_blocks_file = base_blocks_file_;
  const std::string old_hash = base_doc_hash_;
  const platform::File_metadata old_meta = base_meta_;
  const std::uint64_t old_size = base_block_size_;
  const std::uint64_t old_count = base_block_count_;
  const std::string old_digest = base_blocks_digest_;
  if (auto applied = apply_anchor(anchor); !applied) {
    base_seq_ = old_base_seq;
    degraded_ = true; // the WAL stays appendable; the anchor did not land
    return applied;
  }
  const std::string new_blocks_file = base_blocks_file_;
  if (auto saved = checkpoint(next_seq_ - 1); !saved) {
    base_seq_ = old_base_seq;
    base_doc_hash_ = old_hash;
    base_meta_ = old_meta;
    base_block_size_ = old_size;
    base_block_count_ = old_count;
    base_blocks_file_ = old_blocks_file;
    base_blocks_digest_ = old_digest;
    // Re-saving at the same base seq reuses the old file name; deleting it
    // would take out the file the untouched manifest still references.
    if (!new_blocks_file.empty() && new_blocks_file != old_blocks_file) {
      std::error_code ec;
      std::filesystem::remove(path_of(new_blocks_file), ec);
    }
    return saved;
  }
  if (!old_blocks_file.empty() && old_blocks_file != new_blocks_file) {
    std::error_code ec;
    std::filesystem::remove(path_of(old_blocks_file), ec);
  }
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
  if (head_seq_ == base_seq_)
    return {};
  const std::uint64_t from = head_seq_;
  head_seq_ = base_seq_;
  if (!persistent())
    return {};
  return append_head_move(from, base_seq_);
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
  checkpoint_threshold_ = records == 0 ? 1 : records;
}

// The journal directory is about to change identity (save-as). An existing
// journal there describes the file content we just overwrote, so it is
// stale — unless another instance still holds its lock. Empties the
// directory (keeping its lock file, which `target_lock` takes) and leaves
// the target ready for the journal's files.
Result<void> UndoJournal::prepare_target(const std::string &dir,
                                         platform::File_lock &target_lock) {
  const auto parent = std::filesystem::path(dir).parent_path();
  std::error_code ec;
  if (!parent.empty()) {
    if (auto made = platform::ensure_dir(parent); !made)
      return std::unexpected(platform_error(made.error(), parent.string()));
  }
  if (auto made = platform::ensure_dir(dir); !made)
    return std::unexpected(platform_error(made.error(), dir));
  if (auto locked =
          target_lock.try_acquire(std::filesystem::path(dir) / "lock");
      !locked)
    return std::unexpected(platform_error(locked.error(), dir));
  for (const auto &entry : std::filesystem::directory_iterator(dir, ec)) {
    if (entry.path().filename() == "lock")
      continue;
    std::error_code remove_ec;
    std::filesystem::remove_all(entry.path(), remove_ec);
    if (remove_ec)
      return std::unexpected(
          io_error(entry.path().string(), remove_ec.message()));
  }
  if (ec)
    return std::unexpected(io_error(dir, ec.message()));
  return {};
}

Result<void> UndoJournal::begin_migration(const std::string &new_dir) {
  if (!dir_.empty() || new_dir.empty())
    return std::unexpected(
        Error{Error_code::no_path, new_dir, "not a memory journal"});
  if (auto prepared = prepare_target(new_dir, lock_); !prepared)
    return prepared;
  const std::string old_dir = dir_;
  dir_ = new_dir;
  remove_stale_files(); // raced leftovers; the RAM journal keeps no files
  doc_id_ = std::filesystem::path(new_dir).filename().string();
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
  base_seq_ = head_seq_;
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
  return migrate_to(new_dir, anchor, head_seq_);
}

Result<void> UndoJournal::migrate_to(const std::string &new_dir,
                                     const Save_anchor &anchor,
                                     std::uint64_t base_seq) {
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
  base_seq_ = base_seq;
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
        std::filesystem::path(new_dir) / entry.path().filename();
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
          path, std::filesystem::path(old_dir) / path.filename(), back_ec);
    (void)open_wal(wal_name_);
    return std::unexpected(
        io_error(old_dir, "cannot move journal files: " + ec.message()));
  }

  // the target lock becomes ours; dropping the old one frees the emptied
  // old directory for removal
  lock_ = std::move(target_lock);
  std::filesystem::remove_all(old_dir, ec); // holds only the old lock file
  dir_ = new_dir;
  doc_id_ = std::filesystem::path(new_dir).filename().string();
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
  return move_to(new_dir, anchor, head_seq_);
}

Result<void> UndoJournal::move_to(const std::string &new_dir,
                                  const Save_anchor &anchor,
                                  std::uint64_t base_seq) {
  if (new_dir.empty())
    return std::unexpected(Error{Error_code::no_path, new_dir, "empty path"});
  if (!persistent())
    return migrate_to(new_dir, anchor, base_seq);
  if (auto moved = relocate_to(new_dir); !moved)
    return moved;
  return mark_saved(anchor, base_seq);
}

} // namespace otter::history

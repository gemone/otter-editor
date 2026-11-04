#include "history/undo_journal.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <unordered_set>

#ifdef _WIN32
#include <share.h> // _SH_DENYNO
#endif

#include "document/document.h"
#include "file/file.h"
#include "platform/config.h"

namespace otter::history {

namespace {

// Merge cold segments once this many have accumulated.
constexpr std::size_t kMaxSegments = 8;

// Append-binary fopen that lets another handle read the WAL: crash
// snapshots (and backup tools) copy the live files. _SH_DENYNO is the
// Windows spelling; POSIX descriptors are already readable.
std::FILE *open_append(const std::string &path) {
#ifdef _WIN32
  return ::_fsopen(path.c_str(), "ab", _SH_DENYNO);
#else
  return std::fopen(path.c_str(), "ab");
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

enum class Journal_file { foreign, manifest, segment, wal, temp };

Journal_file classify(std::string_view name) {
  if (name == "manifest.json")
    return Journal_file::manifest;
  if (name.size() > 4 && name.ends_with(".tmp"))
    return Journal_file::temp;
  if (valid_journal_name(name, "seg-", ".undo"))
    return Journal_file::segment;
  if (valid_journal_name(name, "wal-", ".log"))
    return Journal_file::wal;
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
  flush();
  close_wal();
}

std::string UndoJournal::path_of(std::string_view name) const {
  return (std::filesystem::path(dir_) / std::string(name)).string();
}

Result<std::unique_ptr<UndoJournal>>
UndoJournal::open(const std::string &dir, std::string_view doc_hash) {
  auto journal = std::unique_ptr<UndoJournal>(new UndoJournal());
  journal->dir_ = dir;
  journal->doc_id_ = std::filesystem::path(dir).filename().string();
  journal->base_doc_hash_ = std::string(doc_hash);

  if (dir.empty())
    return journal; // untitled buffer: the same tree without files

  if (auto made = platform::ensure_dir(dir); !made)
    return std::unexpected(platform_error(made.error(), dir));
  // One writer per journal directory: a second instance would interleave
  // WAL appends and manifest swaps with the first. It falls back to
  // in-memory history instead (the Editor keeps its RAM journal).
  if (auto locked =
          journal->lock_.try_acquire(std::filesystem::path(dir) / "lock");
      !locked)
    return std::unexpected(platform_error(locked.error(), dir));

  bool valid = false;
  if (auto manifest = read_manifest(journal->path_of("manifest.json"));
      manifest && manifest->version == 2 && manifest->base_doc_hash == doc_hash)
    valid = journal->load_existing(*manifest).has_value();

  if (!valid) {
    // the history belongs to another document state (or is corrupt):
    // replaying it would apply offsets to the wrong text. Start from a
    // fresh object so no partially loaded field can leak into it.
    auto fresh = std::unique_ptr<UndoJournal>(new UndoJournal());
    fresh->dir_ = dir;
    fresh->doc_id_ = journal->doc_id_;
    fresh->lock_ = std::move(journal->lock_); // the directory stays ours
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

Result<void> UndoJournal::initialize_fresh(std::string_view doc_hash) {
  base_doc_hash_ = std::string(doc_hash);
  generation_ = 1;
  const auto wal_name = numbered("wal-", ".log", generation_);
  if (auto opened = open_wal(wal_name); !opened)
    return opened;
  wal_files_ = {wal_name};
  return write_manifest_now();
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

  for (const auto &name : segment_files_) {
    auto segment = read_segment(path_of(name));
    if (!segment)
      return std::unexpected(segment.error()); // the base may live there
    for (Record &record : *segment) {
      if (record.type != Record_type::changeset || record.seq == 0)
        return std::unexpected(
            corrupt_error(path_of(name), "non-changeset record"));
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
  if (wal_ == nullptr || write_failed_) {
    write_failed_ = true;
    return std::unexpected(
        io_error(path_of(wal_name_),
                 "WAL is not writable; a failed tail must not grow"));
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
    (void)append(record); // a failure latches write_failed_
    entry.txn = std::move(record.txn);
  } else {
    entry.txn = std::move(txn); // nothing to persist
  }

  if (persistent() && records_since_checkpoint_ >= checkpoint_threshold_)
    (void)checkpoint(next_seq_ - 1); // failures latch write_failed_
  return seq;
}

std::optional<Entry_info> UndoJournal::entry(std::uint64_t seq) const {
  const auto it = tree_.find(seq);
  if (it == tree_.end())
    return std::nullopt;
  return Entry_info{it->second.txn.cursor_before, it->second.txn.cursor_after};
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

void UndoJournal::apply(document::Document &doc, const Transaction &txn,
                        bool reverse) {
  if (!reverse) {
    for (const Change &c : txn.changes) {
      if (!c.del_text.empty())
        doc.erase(c.offset, c.del_text.size());
      if (!c.ins_text.empty())
        doc.insert(c.offset, c.ins_text);
    }
    return;
  }
  // inverse: newest change first, with both sides swapped
  for (auto it = txn.changes.rbegin(); it != txn.changes.rend(); ++it) {
    const Change &c = *it;
    if (!c.ins_text.empty())
      doc.erase(c.offset, c.ins_text.size());
    if (!c.del_text.empty())
      doc.insert(c.offset, c.del_text);
  }
}

Result<void> UndoJournal::write_manifest_now() {
  Manifest manifest;
  manifest.version = 2;
  manifest.doc_id = doc_id_;
  manifest.base_doc_hash = base_doc_hash_;
  manifest.generation = generation_;
  manifest.base_seq = base_seq_;
  manifest.head_seq = head_seq_;
  manifest.durable_seq = durable_seq_;
  manifest.segments = segment_files_;
  manifest.wals = wal_files_;
  auto saved = save_manifest(path_of("manifest.json"), manifest);
  if (!saved) {
    write_failed_ = true;
    return saved;
  }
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

Result<void> UndoJournal::write_segment_for(std::uint64_t from,
                                            std::uint64_t upto,
                                            std::string &name) {
  auto records = collect_records(from, upto);
  if (records.empty())
    return std::unexpected(corrupt_error(dir_, "no records to fold"));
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
    return write_manifest_now();
  }
  std::string new_segment;
  bool wrote_segment = false;
  if (covered > segment_seq_max_) {
    if (auto wrote =
            write_segment_for(segment_seq_max_ + 1, covered, new_segment);
        !wrote)
      return wrote; // keep the WAL; nothing is lost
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
  if (new_file == nullptr)
    return std::unexpected(io_error(path_of(new_wal), "cannot open new WAL"));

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
  base_seq_ = head_seq_;
  if (!persistent())
    return {};
  base_doc_hash_ = std::string(doc_hash);
  return checkpoint(next_seq_ - 1);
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

Result<void> UndoJournal::migrate_to(const std::string &new_dir,
                                     std::string_view doc_hash) {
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
  base_seq_ = head_seq_;
  base_doc_hash_ = std::string(doc_hash);
  if (auto written = write_manifest_now(); !written) {
    close_wal();
    dir_ = old_dir;
    lock_.release();
    return written;
  }
  return {};
}

Result<void> UndoJournal::move_to(const std::string &new_dir,
                                  std::string_view doc_hash) {
  if (new_dir.empty())
    return std::unexpected(Error{Error_code::no_path, new_dir, "empty path"});
  if (!persistent())
    return migrate_to(new_dir, doc_hash);
  if (dir_ == new_dir)
    return mark_saved(doc_hash); // same path: only the anchor moves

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
  if (auto opened = open_wal(wal_name_); !opened) {
    write_failed_ = true; // the files moved but cannot be appended to
    return opened;
  }
  // anchor the saved content, checkpoint at the new path
  return mark_saved(doc_hash);
}

} // namespace otter::history

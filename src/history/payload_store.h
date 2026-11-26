// Append-only payload store for oversized change texts. Record payloads
// carry (offset,length) references for change texts too large to inline,
// and payloads.bin holds the bytes: one per journal directory, created
// with the journal. A memory journal (no dir) keeps texts inline in its
// records instead — the store stays closed, so the RAM path pays nothing.
//
// Durability follows the WAL's: appends are buffered and made visible by
// flush_buffers(); the journal flushes the store BEFORE the WAL at group
// boundaries, so a referencing record is never OS-visible before its
// bytes. Torn-tail semantics match the WAL's — replay validates every
// reference against the file's real size, and a lost buffered tail simply
// drops the referencing records (and everything after them) during
// replay, exactly like a torn WAL record.
//
// Reads go through a bytes-bounded LRU (small payloads stay hot; huge
// ones stream through in chunks and are never cached whole).

#pragma once

#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "history/error.h"
#include "history/transaction.h"

namespace otter::platform {
class Mapped_file;
}

namespace otter::history {

// Reads `payloads.bin`'s real size at open; appends advance it. Replay
// validates references against this, so callers must open the store
// before replaying records.
class Payload_store {
public:
  Payload_store() = default;
  ~Payload_store();
  Payload_store(Payload_store &&) noexcept;
  Payload_store &operator=(Payload_store &&) noexcept;
  Payload_store(const Payload_store &) = delete;
  Payload_store &operator=(const Payload_store &) = delete;

  // Open (create if absent) `dir`/payloads.bin; `cache_bytes` bounds the
  // read LRU (0 keeps only the most-recently-read entry). Empty bytes never
  // take the ref path, so a zero-length append is refused.
  static Result<Payload_store> open(const std::string &dir,
                                    std::size_t cache_bytes = 32u << 20);

  // Re-bound a live store mid-session (the Lua history-cache option lands
  // here through the journal). The new bound applies immediately: a shrink
  // evicts LRU entries right here, a grow only lifts the cap (cached bytes
  // are never preloaded to fill it). WHY the lock lives in the definition:
  // the assignment must share the mutex the read path already holds —
  // never read or write cache_bytes_ outside it.
  void set_cache_bytes(std::size_t bytes);
  // Bytes currently held by the read LRU (diagnostics/tests: the live
  // bound's observable effect).
  std::size_t cache_used() const;

  // Buffered append; OS-visible after flush_buffers() (which the journal
  // calls before its WAL flush). Empty appends are refused (the record
  // format inlines empty sides).
  Result<Payload_ref> append(std::string_view bytes);

  // Deliver the payload bytes through `sink` (called repeatedly; return
  // false from the sink to stop early). Unbounded payloads stream in
  // chunks and are never cached whole; payloads at or under
  // kCacheable_payload are cached and served from the LRU when hot.
  // Out-of-bounds references are refused (they mean a truncated store).
  Result<bool> read(const Payload_ref &ref,
                    const std::function<bool(std::string_view)> &sink) const;

  // Windowed read of absolute [offset, offset+length) — the progressive
  // paste reads one bounded slice per frame and resumes later.
  Result<bool>
  read_bytes(std::uint64_t offset, std::uint64_t length,
             const std::function<bool(std::string_view)> &sink) const;

  // The authoritative valid length replay validates against.
  std::uint64_t size() const { return size_; }

  // Read-only mapping of the store's bytes (cached; re-mapped when appends
  // outgrow it). The undo/redo replay and the paste splice payload ranges
  // in as MAPPED rope leaves through it, so a rebuilt cut range never
  // materializes. A store with NO file maps as a successful null mapping; a
  // file that cannot be mapped reports the I/O error (the class's Result
  // convention). The mapping stays valid across close() and a rename (the
  // inode survives); a cross-device move re-maps.
  Result<std::shared_ptr<const platform::Mapped_file>> mapping() const;
  // True while the store has an open stream.
  bool opened() const { return file_ != nullptr; }

  // Push buffered bytes to the OS (no fsync).
  void flush_buffers();
  // fsync (the save path's durability point).
  Result<void> flush();

  // Close the stream (the journal closes files before a directory move
  // and reopens the store at the new path afterwards).
  void close();

  // True when the store backs a RAM journal: the file lives in the
  // system temp directory and dies with the store unless it is moved
  // into a journal directory first.
  bool temp_mode() const { return temp_; }

  // Move payloads.bin into `dir` (the RAM journal's first save). Same
  // filesystem renames; across devices the bytes are copied in chunks.
  // The store keeps appending on the moved file.
  Result<void> move_into(const std::string &dir);

  // Sequential appends under ONE reference: `fill` is called repeatedly
  // with chunk-sized scratch to write into; each filled chunk lands in
  // the file at append position. This is the streaming-cut entry: the
  // doomed text never exists as one string. (Lock granularity = per
  // chunk: a 2 GiB stream must not pin the store against readers.)
  Result<Payload_ref>
  append_stream(const std::function<bool(std::string &)> &fill);

  // Reserve an extent up-front (the length is known for a delete run):
  // the reference is valid immediately, the bytes land window by window
  // through write_window while other threads keep reading/writing other
  // ranges. Reserved-but-unwritten tails are dead bytes on crash (the
  // referencing record only assembles after the last window).
  Result<Payload_ref> reserve(std::uint64_t length);
  Result<void> write_window(std::uint64_t at, std::string_view bytes);

private:
  struct Cache_entry {
    std::uint64_t offset = 0;
    std::uint32_t length = 0;
    std::uint64_t use_stamp = 0;
    std::string bytes;
  };

  std::FILE *file_ = nullptr;
  std::string path_;
  bool temp_ = false;
  // Buffered appends pending in stdio (mirror of the WAL's accounting).
  std::size_t unflushed_bytes_ = 0;
  std::uint64_t size_ = 0;
  // A recursive mutex: a read's sink may legally re-enter the store
  // (streaming paste inserts chunks; a big chunk's record can spill back
  // into the store from inside the read callback).
  mutable std::recursive_mutex mutex_;
  mutable std::vector<Cache_entry> cache_;
  mutable std::uint64_t use_clock_ = 0;
  std::size_t cache_bytes_ = 32u << 20;
  mutable std::size_t cache_used_ = 0;
  mutable std::shared_ptr<const platform::Mapped_file> map_;
  mutable std::uint64_t map_size_ = 0;

  // LRU helpers (const reads still mutate cache bookkeeping). trim_cache
  // is the bound's only enforcer: both the insert path and set_cache_bytes
  // land in it.
  Cache_entry *find_cache(const Payload_ref &ref) const;
  void touch(Cache_entry *entry) const;
  void insert_cache(const Payload_ref &ref, std::string bytes) const;
  void trim_cache() const;
};

// Best-effort sweep of the system temp directory: removes `otter-payloads-`
// temp files stamped by a dead pid; never reports failure.
void sweep_orphan_payloads();

} // namespace otter::history

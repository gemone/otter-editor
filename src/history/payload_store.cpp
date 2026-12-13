#include "history/payload_store.h"

#include "platform/mmap.h"
#include "platform/path.h"
#include "platform/process.h"

#ifdef _WIN32
#include "platform/win32/win32_string.h"
#endif

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string_view>
#include <thread>
#include <utility>

#include <sys/types.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "file/file.h"
#include "platform/config.h"

namespace otter::history {

// stdio through a UTF-8 path: the wide CRT call on Windows (fopen would
// decode the bytes through the ANSI code page), the plain call elsewhere.
std::FILE *open_utf8(const std::string &path, const char *mode) {
#ifdef _WIN32
  const std::wstring wide_path = platform::utf8_to_utf16(path);
  const std::wstring wide_mode(mode, mode + std::strlen(mode));
  return ::_wfopen(wide_path.c_str(), wide_mode.c_str());
#else
  return std::fopen(path.c_str(), mode);
#endif
}

namespace {
constexpr std::size_t kChunk = 128u * 1024u;
// Payloads at or under this are cached whole (LRU); bigger ones stream in
// chunks and are never held whole in the cache.
constexpr std::size_t kCacheable_payload = 1u << 20; // 1 MiB

// 64-bit stream positions (long is 32-bit on Windows).
#if defined(_WIN32)
std::uint64_t stream_end(std::FILE *f) {
  _fseeki64(f, 0, SEEK_END);
  return static_cast<std::uint64_t>(_ftelli64(f));
}
bool stream_seek(std::FILE *f, std::uint64_t at) {
  return _fseeki64(f, static_cast<long long>(at), SEEK_SET) == 0;
}
#else
std::uint64_t stream_end(std::FILE *f) {
  fseeko(f, 0, SEEK_END);
  return static_cast<std::uint64_t>(ftello(f));
}
bool stream_seek(std::FILE *f, std::uint64_t at) {
  return fseeko(f, static_cast<off_t>(at), SEEK_SET) == 0;
}
#endif
Error io_error(std::string path, std::string detail) {
  return Error{Error_code::io, std::move(path), std::move(detail)};
}

// This process's id, as it would be stamped into a temp payload name.
// One definition serves both the stamping (open) and the sweep's
// own-pid skip, so the two can never disagree about what "ours" means.
std::uint64_t own_pid() {
#ifdef _WIN32
  return ::GetCurrentProcessId();
#else
  return static_cast<std::uint64_t>(::getpid());
#endif
}

// True and the stamped pid when `name` is exactly one of open()'s temp
// names — `otter-payloads-<pid>-<tid>-<counter>`, digits only in every
// field. Anything else (a journal payloads.bin copied to temp, a
// truncated or decorated name) is not ours to judge: leave it alone.
bool temp_payload_pid(std::string_view name, std::uint64_t &pid) {
  constexpr std::string_view kPrefix = "otter-payloads-";
  if (!name.starts_with(kPrefix))
    return false;
  std::size_t pos = kPrefix.size();
  std::uint64_t fields[3] = {};
  for (int field = 0; field < 3; ++field) {
    if (field > 0) {
      if (pos >= name.size() || name[pos] != '-')
        return false;
      ++pos;
    }
    const std::size_t start = pos;
    while (pos < name.size() && name[pos] >= '0' && name[pos] <= '9')
      ++pos;
    if (pos == start)
      return false; // an empty field is not a name we stamped
    const auto [ptr, ec] =
        std::from_chars(name.data() + start, name.data() + pos, fields[field]);
    if (ec != std::errc{} || ptr != name.data() + pos)
      return false; // digit run beyond 64 bits: not a name we stamped
  }
  // trailing junk after the counter breaks the exact match; the first
  // field is the pid
  pid = fields[0];
  return pos == name.size();
}
} // namespace

Payload_store::~Payload_store() {
  if (file_ != nullptr)
    std::fclose(file_);
  // A RAM journal's store dies with it (a migrated store is the journal's
  // payloads.bin now and must stay).
  if (temp_ && !path_.empty()) {
#ifdef _WIN32
    const std::wstring wide = platform::path_from_utf8(path_).wstring();
    if (::DeleteFileW(wide.c_str()) == 0) {
      // Zero-copy rope leaves still map payloads.bin: Windows refuses to
      // delete a mapped file, so schedule it for the next reboot instead
      // of leaking it forever.
      (void)::MoveFileExW(wide.c_str(), nullptr,
                          MOVEFILE_DELAY_UNTIL_REBOOT);
    }
#else
    std::filesystem::remove(platform::path_from_utf8(path_));
#endif
  }
}

Payload_store::Payload_store(Payload_store &&other) noexcept
    : file_(std::exchange(other.file_, nullptr)), path_(std::move(other.path_)),
      temp_(other.temp_), size_(other.size_), cache_(std::move(other.cache_)),
      use_clock_(other.use_clock_), cache_bytes_(other.cache_bytes_),
      cache_used_(other.cache_used_), map_(std::move(other.map_)),
      map_size_(other.map_size_) {
  other.temp_ = false; // the moved-from store must not delete the file
  other.path_.clear();
}

Payload_store &Payload_store::operator=(Payload_store &&other) noexcept {
  if (this != &other) {
    close();
    file_ = std::exchange(other.file_, nullptr);
    path_ = std::move(other.path_);
    temp_ = other.temp_;
    other.temp_ = false;
    other.path_.clear();
    size_ = other.size_;
    cache_ = std::move(other.cache_);
    use_clock_ = other.use_clock_;
    cache_bytes_ = other.cache_bytes_;
    cache_used_ = other.cache_used_;
    map_ = std::move(other.map_);
    map_size_ = other.map_size_;
  }
  return *this;
}

Result<Payload_store> Payload_store::open(const std::string &dir,
                                          std::size_t cache_bytes) {
  Payload_store store;
  store.cache_bytes_ = cache_bytes;
  if (dir.empty()) {
    // RAM journal: payloads live in the system temp directory and die
    // with the store unless move_into() adopts them into a journal dir.
    std::error_code ec;
    const std::filesystem::path base = std::filesystem::temp_directory_path(ec);
    // process + thread identity keeps concurrent stores apart (the same
    // rule file.cpp's temp names follow)
    static std::atomic<unsigned> counter{0};
    const auto tid = std::hash<std::thread::id>{}(std::this_thread::get_id());
    store.path_ =
        platform::path_to_utf8(
            base / ("otter-payloads-" + std::to_string(own_pid()) + "-" +
                    std::to_string(tid) + "-" + std::to_string(counter++)));
    store.temp_ = true;
  } else {
    store.path_ = dir + "/payloads.bin";
    if (!platform::ensure_dir(dir)) {
      const platform::Error &made = platform::ensure_dir(dir).error();
      return std::unexpected(
          Error{Error_code::io, dir, platform::message(made)});
    }
  }
  // "e" (close-on-exec) is a glibc extension; MSVC rejects the mode string
  // and the invalid-parameter handler aborts the process (0xC0000409).
#ifdef _WIN32
  constexpr const char *kMode = "ab+";
#else
  constexpr const char *kMode = "ab+e";
#endif
  store.file_ = open_utf8(store.path_, kMode);
  if (store.file_ == nullptr)
    return std::unexpected(
        Error{Error_code::io, store.path_, "cannot open payloads.bin"});
  store.size_ = stream_end(store.file_);
  return store;
}

Result<Payload_ref> Payload_store::append(std::string_view bytes) {
  const std::lock_guard<std::recursive_mutex> guard(mutex_);
  if (bytes.empty() || file_ == nullptr)
    return std::unexpected(
        Error{Error_code::io, path_, "empty or closed store append"});
  const auto offset = size_;
  if (std::fwrite(bytes.data(), 1, bytes.size(), file_) != bytes.size()) {
    size_ = stream_end(file_); // the tail beyond size_ is not ours to use
    return std::unexpected(io_error(path_, std::string("short payloads.bin "
                                                       "write: ") +
                                               std::strerror(errno)));
  }
  size_ += bytes.size();
  unflushed_bytes_ += bytes.size();
  return Payload_ref{offset, static_cast<std::uint32_t>(bytes.size())};
}

void Payload_store::set_cache_bytes(std::size_t bytes) {
  // The bound feeds the eviction loop that the background streaming
  // threads run inside insert_cache, so the assignment shares that mutex
  // (an unlocked write would race a concurrent insert's eviction loop).
  const std::lock_guard<std::recursive_mutex> guard(mutex_);
  cache_bytes_ = bytes;
  trim_cache(); // a shrink applies immediately, not on the next insert
}

std::size_t Payload_store::cache_used() const {
  const std::lock_guard<std::recursive_mutex> guard(mutex_);
  return cache_used_;
}

Result<bool>
Payload_store::read(const Payload_ref &ref,
                    const std::function<bool(std::string_view)> &sink) const {
  const std::lock_guard<std::recursive_mutex> guard(mutex_);
  if (file_ == nullptr || ref.length == 0 || ref.offset + ref.length > size_)
    return std::unexpected(
        Error{Error_code::corrupt, path_, "payload reference out of bounds"});
  // Small payloads served from the LRU when hot.
  if (ref.length <= kCacheable_payload) {
    if (Cache_entry *hit = find_cache(ref); hit != nullptr) {
      const bool keep = sink(hit->bytes);
      touch(hit);
      return keep;
    }
  }
  std::string chunk;
  chunk.resize(std::min<std::size_t>(ref.length, kChunk));
  std::string whole;
  const bool cacheable = ref.length <= kCacheable_payload;
  if (cacheable)
    whole.reserve(ref.length);
  for (std::uint64_t done = 0; done < ref.length;) {
    const std::size_t want = std::min<std::uint64_t>(kChunk, ref.length - done);
    if (!stream_seek(file_, ref.offset + done))
      return std::unexpected(io_error(path_, "payload seek failed"));
    if (std::fread(chunk.data(), 1, want, file_) != want)
      return std::unexpected(io_error(path_, "short payloads.bin read"));
    if (!cacheable) {
      if (!sink(std::string_view(chunk.data(), want)))
        return false;
    } else {
      whole.append(chunk.data(), want);
    }
    done += want;
  }
  if (cacheable) {
    insert_cache(ref, whole);
    if (!sink(whole))
      return false;
  }
  return true;
}

void Payload_store::flush_buffers() {
  const std::lock_guard<std::recursive_mutex> guard(mutex_);
  if (file_ == nullptr)
    return;
  // A failed flush leaves the buffered tail invisible: appends counted in
  // size_ beyond the real file end drop at the next open (torn tail) and
  // replay then drops the referencing records. Keep going.
  std::fflush(file_);
  unflushed_bytes_ = 0;
  unflushed_bytes_ = 0;
}

Result<void> Payload_store::flush() {
  const std::lock_guard<std::recursive_mutex> guard(mutex_);
  flush_buffers();
  if (file_ != nullptr) {
    if (auto synced = file::sync_stream(file_); !synced)
      return std::unexpected(
          Error{Error_code::io, path_, file::message(synced.error())});
  }
  return {};
}

Result<void> Payload_store::move_into(const std::string &dir) {
  const std::lock_guard<std::recursive_mutex> guard(mutex_);
  if (file_ == nullptr)
    return {};
  if (!temp_)
    return {}; // already living in a journal directory
  flush_buffers();
  const std::string target = dir + "/payloads.bin";
  std::error_code ec;
  std::filesystem::rename(platform::path_from_utf8(path_),
                          platform::path_from_utf8(target), ec);
  if (ec) {
    // cross-device (tmpfs vs disk): copy in chunks, then switch over
    FILE *out = open_utf8(target, "wb");
    if (out == nullptr)
      return std::unexpected(
          Error{Error_code::io, target, "cannot create payloads.bin"});
    char chunk[128 * 1024];
    if (!stream_seek(file_, 0)) {
      std::fclose(out);
      return std::unexpected(Error{Error_code::io, path_, "seek failed"});
    }
    for (;;) {
      const std::size_t got = std::fread(chunk, 1, sizeof(chunk), file_);
      if (got == 0)
        break;
      if (std::fwrite(chunk, 1, got, out) != got) {
        std::fclose(out);
        return std::unexpected(
            Error{Error_code::io, target, "short payloads.bin copy"});
      }
    }
    std::fclose(out);
    std::remove(path_.c_str());
  }
  path_ = target;
  temp_ = false;
  map_.reset(); // a cross-device copy replaced the inode; re-map lazily
  map_size_ = 0;
  return {};
}

Result<Payload_ref> Payload_store::reserve(std::uint64_t length) {
  const std::lock_guard<std::recursive_mutex> guard(mutex_);
  if (file_ == nullptr || length == 0)
    return std::unexpected(
        Error{Error_code::io, path_, "closed store or empty reserve"});
  const auto offset = size_;
  size_ += length;
  return Payload_ref{offset, static_cast<std::uint32_t>(length)};
}

Result<void> Payload_store::write_window(std::uint64_t at,
                                         std::string_view bytes) {
  const std::lock_guard<std::recursive_mutex> guard(mutex_);
  if (file_ == nullptr || bytes.empty())
    return std::unexpected(
        Error{Error_code::io, path_,
              "closed store or empty window at=" + std::to_string(at) +
                  " size=" + std::to_string(bytes.size())});
  if (at + bytes.size() > size_)
    return std::unexpected(
        Error{Error_code::corrupt, path_, "write outside the reserve"});
  if (!stream_seek(file_, at))
    return std::unexpected(io_error(path_, "payload seek failed"));
  if (std::fwrite(bytes.data(), 1, bytes.size(), file_) != bytes.size())
    return std::unexpected(io_error(path_, "short payloads.bin write"));
  return {};
}

Result<Payload_ref>
Payload_store::append_stream(const std::function<bool(std::string &)> &fill) {
  const std::lock_guard<std::recursive_mutex> guard(mutex_);
  if (file_ == nullptr)
    return std::unexpected(Error{Error_code::io, path_, "closed store append"});
  const auto offset = size_;
  std::uint64_t total = 0;
  std::string chunk;
  while (fill(chunk)) {
    if (chunk.empty())
      continue;
    if (std::fwrite(chunk.data(), 1, chunk.size(), file_) != chunk.size()) {
      size_ = stream_end(file_);
      return std::unexpected(io_error(path_, "short streamed write"));
    }
    total += chunk.size();
  }
  if (total == 0)
    return std::unexpected(
        Error{Error_code::io, path_, "empty streamed append"});
  size_ += total;
  unflushed_bytes_ += total;
  return Payload_ref{offset, static_cast<std::uint32_t>(total)};
}

Result<bool> Payload_store::read_bytes(
    std::uint64_t offset, std::uint64_t length,
    const std::function<bool(std::string_view)> &sink) const {
  const std::lock_guard<std::recursive_mutex> guard(mutex_);
  if (file_ == nullptr || length == 0 || offset + length > size_)
    return std::unexpected(
        Error{Error_code::corrupt, path_, "payload window out of bounds"});
  std::string chunk;
  chunk.resize(std::min<std::uint64_t>(length, kChunk));
  std::uint64_t done = 0;
  while (done < length) {
    const std::uint64_t want = std::min<std::uint64_t>(
        static_cast<std::uint64_t>(chunk.size()), length - done);
    if (!stream_seek(file_, offset + done))
      return std::unexpected(io_error(path_, "payload seek failed"));
    if (std::fread(chunk.data(), 1, want, file_) != want)
      return std::unexpected(io_error(path_, "short payloads.bin read"));
    if (!sink(std::string_view(chunk.data(), want)))
      return false; // the caller stops early and resumes later
    done += want;
  }
  return true;
}

Result<std::shared_ptr<const platform::Mapped_file>>
Payload_store::mapping() const {
  const std::lock_guard<std::recursive_mutex> guard(mutex_);
  if (file_ == nullptr || path_.empty())
    return std::shared_ptr<const platform::Mapped_file>{}; // no store file
  if (map_ && map_size_ == size_)
    return map_;
  auto opened = platform::Mapped_file::open(path_);
  if (!opened)
    return std::unexpected(Error{Error_code::io, path_,
                                 platform::message(opened.error())});
  map_ = std::make_shared<const platform::Mapped_file>(std::move(*opened));
  map_size_ = size_;
  return map_;
}

void Payload_store::close() {
  const std::lock_guard<std::recursive_mutex> guard(mutex_);
  if (file_ != nullptr) {
    std::fclose(file_);
    file_ = nullptr;
  }
  cache_.clear();
  cache_used_ = 0;
  map_.reset();
  map_size_ = 0;
}

Payload_store::Cache_entry *
Payload_store::find_cache(const Payload_ref &ref) const {
  for (auto &entry : cache_)
    if (entry.offset == ref.offset && entry.length == ref.length)
      return &entry;
  return nullptr;
}

void Payload_store::touch(Payload_store::Cache_entry *entry) const {
  entry->use_stamp = ++use_clock_;
}

void Payload_store::insert_cache(const Payload_ref &ref,
                                 std::string bytes) const {
  cache_.push_back(
      Cache_entry{ref.offset, ref.length, ++use_clock_, std::move(bytes)});
  cache_used_ += ref.length;
  trim_cache();
}

void Payload_store::trim_cache() const {
  while (cache_used_ > cache_bytes_ && cache_.size() > 1) {
    // evict least-recently-used (the only entry stays: it is the hot one)
    auto oldest = cache_.begin();
    for (auto it = cache_.begin(); it != cache_.end(); ++it)
      if (it->use_stamp < oldest->use_stamp)
        oldest = it;
    cache_used_ -= oldest->length;
    cache_.erase(oldest);
  }
}

void sweep_orphan_payloads() {
  // Best-effort by contract: any error (no temp dir, an unreadable
  // entry, a racing delete) is a silent return or an ignored remove.
  std::error_code ec;
  const std::filesystem::path base = std::filesystem::temp_directory_path(ec);
  if (ec)
    return;
  const std::uint64_t self = own_pid();
  for (const auto &entry : std::filesystem::directory_iterator(base, ec)) {
    // WHY try/catch: filename().string() throws on Windows when a temp
    // name cannot be converted to the ACP — a name that cannot even be
    // read as bytes is certainly not one we stamped, so a throw is just
    // another "not ours" and must not break the never-fail contract.
    // (The parse input is the file name as bytes; ours are pure ASCII.)
    std::uint64_t pid = 0;
    try {
      if (!temp_payload_pid(
              platform::path_to_utf8(entry.path().filename()), pid))
        continue;
    } catch (...) {
      continue;
    }
    // The pid was stamped while its writer was alive and liveness only
    // decreases, and a temp payload's references live only in its owner's
    // memory (move_into renames a store out of temp when a journal adopts
    // it) — so a dead pid proves the file is an orphan. A pid-reuse
    // misread reports alive and leaves a bounded leak: the fail-safe
    // direction. The own-pid skip is unconditional, so any call site is
    // safe by construction.
    if (pid == self || platform::process_alive(pid))
      continue;
    std::error_code remove_ec;
    std::filesystem::remove(entry.path(), remove_ec);
  }
}

} // namespace otter::history

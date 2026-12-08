// A file handle with explicit sharing semantics.
//
// The share mask exists for Windows, where an open handle blocks other
// processes' writes/renames unless the opener allowed them — the classic
// "cannot rename while open" failure. POSIX has no share locks: the mask is
// ignored there and every opened file can be renamed at any time.
//
// Reads and writes are the raw single-system-call forms (a short count is
// normal, the caller loops); pread/pwrite address the file without moving
// the sequential position. Errors are nullptr / 0 / no-ops — this layer
// has no status type, and the callers that need error text are the existing
// file:: ones that keep std::expected.

#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>

namespace otter::platform {

class File {
public:
  enum class Mode : std::uint8_t {
    read,       // existing file, read only
    write,      // create or truncate
    append,     // create if missing, every write lands at the end
    read_write, // existing file, both directions
  };

  enum class Share : std::uint8_t {
    none = 0,
    read = 1 << 0,    // others may read
    write = 1 << 1,   // others may write
    delete_ = 1 << 2, // others may rename/delete (Windows)
  };

  // nullptr when the file cannot be opened.
  static std::unique_ptr<File> open(const std::filesystem::path &path,
                                    Mode mode,
                                    Share share = Share::read);

  ~File();
  File(const File &) = delete;
  File &operator=(const File &) = delete;

  std::size_t read(void *buffer, std::size_t length);
  std::size_t write(const void *buffer, std::size_t length);
  std::size_t pread(void *buffer, std::size_t length, std::uint64_t offset);
  std::size_t pwrite(const void *buffer, std::size_t length,
                     std::uint64_t offset);

  void sync();  // fsync / FlushFileBuffers
  void close(); // idempotent
  bool valid() const;
  std::uint64_t size() const;

private:
  File() = default;
  std::intptr_t handle_ = -1; // file descriptor / HANDLE
};

constexpr File::Share operator|(File::Share left, File::Share right) {
  return static_cast<File::Share>(static_cast<unsigned>(left) |
                                  static_cast<unsigned>(right));
}

constexpr bool has_flag(File::Share set, File::Share flag) {
  return (static_cast<unsigned>(set) & static_cast<unsigned>(flag)) != 0;
}

} // namespace otter::platform

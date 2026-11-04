// File session: the metadata and disk I/O of the document being edited.
// Pure state — no Document, no SDL — so it builds and tests standalone.
// The dirty/clean flag deliberately lives in Document (single source of
// truth for "the text changed"); this class only knows paths and bytes.
//
// Errors are values: every fallible entry point returns
// std::expected<..., Error>. No exception is thrown here, and the error
// carries the path, the OS error (errno / GetLastError) and optional
// detail for the status bar.

#pragma once

#include <cstdio>
#include <expected>
#include <string>
#include <string_view>

namespace otter::file {

enum class Error_code {
  open_failed,
  read_failed,
  write_failed,
  sync_failed,
  chmod_failed,
  rename_failed,
  no_path,
  invalid_stream,
};

struct Error {
  Error_code code = Error_code::open_failed;
  std::string path;
  int system_error = 0; // errno / GetLastError; 0 when not from the OS
  std::string detail;   // extra context for the message
};

template <class T> using Result = std::expected<T, Error>;

// Human-readable text: "cannot write '/x': No space left on device".
std::string message(const Error &error);

// Atomic replace: content lands in `path + ".tmp"`, is flushed (and, on
// POSIX, fsync'd), then renamed over `path`. A crash leaves either the
// whole old file or the whole new one. The tmp file never survives a
// failure.
[[nodiscard]] Result<void> write_atomic(const std::string &path,
                                        std::string_view content);

// Read a whole file verbatim. `open_failed` when it cannot be opened or
// stat'ed, `read_failed` when the stream ends before the recorded size.
[[nodiscard]] Result<std::string> read_all(const std::string &path);

// Flush and fsync an open stdio stream (fsync/_commit by platform).
[[nodiscard]] Result<void> sync_stream(std::FILE *stream);

class File_session {
public:
  File_session() = default;

  // Read `path` verbatim (binary mode — no newline translation; CRLF
  // stays CRLF). On failure the previous session state is untouched.
  [[nodiscard]] Result<std::string> load(const std::string &path);

  // Write `content` to the session's path atomically. `no_path` when no
  // path has been set yet (save_as adopts one).
  [[nodiscard]] Result<void> save(std::string_view content);

  // Write to `path` and adopt it as the session's path on success.
  [[nodiscard]] Result<void> save_as(const std::string &path,
                                     std::string_view content);

  const std::string &path() const { return path_; }
  bool has_path() const { return !path_.empty(); }
  // File-name part for display; "Untitled" when nothing is open.
  std::string display_name() const;

private:
  std::string path_;
};

} // namespace otter::file

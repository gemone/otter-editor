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
#include <functional>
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
  // File-tree operations (operations.h). The UI prints message(error), so
  // each of these reads as a sentence on the status bar.
  already_exists,
  not_found,
  not_a_file,      // a file operation met a directory
  not_a_directory, // a directory operation met a file
  not_empty,       // remove_directory refuses non-empty directories
  invalid_path,    // empty path
  create_failed,
  remove_failed,
  copy_failed,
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

// A chunk sink for streaming writes. A failed call must stop the producer.
using Sink = std::function<Result<void>(std::string_view)>;

// Infix every atomic-write temp name carries. Cleanup paths (the undo
// journal's stale-file sweep) recognize crashed writes by it.
inline constexpr std::string_view kTemp_infix = ".otter-tmp-";

// Path of the temp file an atomic write to `path` uses on the calling
// thread. It is unique per process and thread, so concurrent writers never
// share an inode; tests occupy it to force a write failure.
[[nodiscard]] std::string temp_path_for(const std::string &path);

// Atomic replace: content lands in `temp_path_for(path)`, is flushed (and,
// on POSIX, fsync'd), then renamed over `path`. A crash leaves either the
// whole old file or the whole new one. A handled failure removes the temp;
// a crash may leave it for recover_interrupted_save to sweep later.
[[nodiscard]] Result<void> write_atomic(const std::string &path,
                                        std::string_view content);

// ensure_dir(parent) + write_atomic in one call: the persist-small-state
// sequence (linear histories, session file) named once so callers cannot
// drift on creating the parent first. An empty path is invalid_path.
[[nodiscard]] Result<void> write_state_file(const std::string &path,
                                            std::string_view content);

// The streaming form: `produce` feeds chunks to the sink; the temp file is
// flushed/synced/renamed exactly like write_atomic. Returns the path the
// old target was renamed to when it is open/mapped and cannot be replaced
// in place (Windows only; empty otherwise). The caller owns removing that
// aside path once its mapping is gone.
[[nodiscard]] Result<std::string>
write_atomic_stream(const std::string &path,
                    const std::function<Result<void>(const Sink &)> &produce);

// Undo a half-finished Windows replace (the visible path is missing while
// `path + ".otter-old"` holds the previous content). No-op where the rename
// replacement is atomic.
void recover_interrupted_save(const std::string &path);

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

  // Streaming variants (same atomicity and path adoption). The result is
  // the Windows aside path described on write_atomic_stream.
  [[nodiscard]] Result<std::string>
  save_streaming(const std::function<Result<void>(const Sink &)> &produce);
  [[nodiscard]] Result<std::string>
  save_as_streaming(const std::string &path,
                    const std::function<Result<void>(const Sink &)> &produce);

  // Adopt a path without reading it (the caller mapped the file itself).
  void adopt(const std::string &path) { path_ = path; }

  const std::string &path() const { return path_; }
  bool has_path() const { return !path_.empty(); }
  // File-name part for display; "Untitled" when nothing is open.
  std::string display_name() const;

private:
  std::string path_;
};

} // namespace otter::file

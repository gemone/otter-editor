// File session: the metadata and disk I/O of the document being edited.
// Pure state — no Document, no SDL — so it builds and tests standalone.
// The dirty/clean flag deliberately lives in Document (single source of
// truth for "the text changed"); this class only knows paths and bytes.

#pragma once

#include <cstdio>
#include <optional>
#include <string>
#include <string_view>

namespace otter::file {

// Atomic replace: content lands in `path + ".tmp"`, is flushed (and, on
// POSIX, fsync'd), then renamed over `path`. A crash leaves either the
// whole old file or the whole new one. Throws std::runtime_error on
// failure and never leaves the tmp file behind.
void write_atomic(const std::string &path, std::string_view content);

// Read a whole file verbatim. Nullopt when it cannot be opened or read.
std::optional<std::string> read_all(const std::string &path);

// Flush and fsync an open stdio stream (fsync/_commit by platform).
bool sync_stream(std::FILE *stream);

class File_session {
public:
  File_session() = default;

  // Read `path` verbatim (binary mode — no newline translation; CRLF
  // stays CRLF). Throws runtime_error on failure, keeping the previous
  // session state untouched.
  std::string load(const std::string &path);

  // Write `content` to the session's path atomically. Throws when no
  // path has been set yet (save_as adopts one).
  void save(std::string_view content);

  // Write to `path` and adopt it as the session's path.
  void save_as(const std::string &path, std::string_view content);

  const std::string &path() const { return path_; }
  bool has_path() const { return !path_.empty(); }
  // File-name part for display; "Untitled" when nothing is open.
  std::string display_name() const;

private:
  std::string path_;
};

} // namespace otter::file

// History errors are values: journal construction, persistence and
// recovery report failures through Result instead of throwing or
// returning a bare bool. `corrupt` means the on-disk data cannot be
// trusted; the caller starts a fresh journal or keeps the memory one.

#pragma once

#include <expected>
#include <string>

namespace otter::history {

enum class Error_code {
  locked,    // another instance holds the journal's lock
  directory, // the journal directory is not usable
  io,        // file open/read/write/sync failure
  corrupt,   // manifest/segment/tree data failed validation
  not_found, // requested sequence / branch does not exist
  no_path,   // a file operation needs a path and has none
};

struct Error {
  Error_code code = Error_code::io;
  std::string path;
  std::string detail;
};

template <class T> using Result = std::expected<T, Error>;

inline std::string message(const Error &error) {
  std::string out;
  switch (error.code) {
  case Error_code::locked:
    out = "undo history is in use by another instance";
    break;
  case Error_code::directory:
    out = "undo history directory is not usable";
    break;
  case Error_code::io:
    out = "undo history I/O failed";
    break;
  case Error_code::corrupt:
    out = "undo history data is corrupt";
    break;
  case Error_code::not_found:
    out = "undo history entry not found";
    break;
  case Error_code::no_path:
    out = "no undo history path";
    break;
  }
  if (!error.path.empty())
    out += " ('" + error.path + "')";
  if (!error.detail.empty())
    out += ": " + error.detail;
  return out;
}

} // namespace otter::history

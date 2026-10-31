#include "file/file.h"

#include <filesystem>
#include <fstream>
#include <stdexcept>

namespace otter::file {

namespace {

// Atomic write: content lands in `path + ".tmp"` first, then renames
// over `path`. A crash mid-write leaves either the whole old file or the
// whole new one — never a truncated mix (same directory, so rename never
// crosses a filesystem boundary).
void write_file(const std::string &path, std::string_view content) {
  const std::string tmp = path + ".tmp";
  {
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out)
      throw std::runtime_error("cannot write '" + tmp + "'");
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.flush();
    if (!out)
      throw std::runtime_error("write error '" + tmp + "'");
  }
  std::error_code ec;
  std::filesystem::rename(tmp, path, ec);
  if (ec)
    throw std::runtime_error("cannot rename '" + tmp + "' to '" + path +
                             "': " + ec.message());
}

} // namespace

std::string File_session::load(const std::string &path) {
  std::ifstream in(path, std::ios::binary);
  if (!in)
    throw std::runtime_error("cannot open '" + path + "'");
  std::string content((std::istreambuf_iterator<char>(in)),
                      std::istreambuf_iterator<char>());
  if (in.bad())
    throw std::runtime_error("read error '" + path + "'");
  path_ = path;
  return content;
}

void File_session::save(std::string_view content) {
  if (path_.empty())
    throw std::runtime_error("no file path; use save_as");
  write_file(path_, content);
}

void File_session::save_as(const std::string &path, std::string_view content) {
  write_file(path, content);
  path_ = path; // adopted only after a successful write
}

std::string File_session::display_name() const {
  if (path_.empty())
    return "Untitled";
  const auto pos = path_.find_last_of("/\\"); // both separators, portable
  return pos == std::string::npos ? path_ : path_.substr(pos + 1);
}

} // namespace otter::file

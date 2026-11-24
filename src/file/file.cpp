#include "file/file.h"

#include <cerrno>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <system_error>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <io.h> // _commit
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00 // FILE_RENAME_INFO.Flags / FileRenameInfoEx
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "platform/win32/win32_string.h"

#ifndef FILE_RENAME_FLAG_REPLACE_IF_EXISTS
#define FILE_RENAME_FLAG_REPLACE_IF_EXISTS 0x00000001
#endif
#ifndef FILE_RENAME_FLAG_POSIX_SEMANTICS
#define FILE_RENAME_FLAG_POSIX_SEMANTICS 0x00000002
#endif
#ifndef FileRenameInfoEx
#define FileRenameInfoEx static_cast<FILE_INFO_BY_HANDLE_CLASS>(22)
#endif
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "platform/config.h"

namespace otter::file {

namespace {

Error make_error(Error_code code, std::string path, int system_error = 0,
                 std::string detail = {}) {
  return {code, std::move(path), system_error, std::move(detail)};
}

const char *describe(Error_code code) {
  switch (code) {
  case Error_code::open_failed:
    return "cannot open";
  case Error_code::read_failed:
    return "cannot read";
  case Error_code::write_failed:
    return "cannot write";
  case Error_code::sync_failed:
    return "cannot sync";
  case Error_code::chmod_failed:
    return "cannot set permissions on";
  case Error_code::rename_failed:
    return "cannot rename";
  case Error_code::no_path:
    return "no file path";
  case Error_code::invalid_stream:
    return "invalid stream";
  case Error_code::already_exists:
    return "already exists";
  case Error_code::not_found:
    return "not found";
  case Error_code::not_a_file:
    return "not a file";
  case Error_code::not_a_directory:
    return "not a directory";
  case Error_code::not_empty:
    return "directory is not empty";
  case Error_code::invalid_path:
    return "invalid path";
  case Error_code::create_failed:
    return "cannot create";
  case Error_code::remove_failed:
    return "cannot remove";
  case Error_code::copy_failed:
    return "cannot copy";
  }
  return "file error";
}

#ifdef _WIN32
// Replace `path` with `tmp`. Tries a plain replace first, then Windows 10's
// POSIX-semantics rename (which can replace an open/mapped target), then
// renames the old target aside. `aside` is set only in the last case.
Result<void> replace_target(const std::string &tmp, const std::string &path,
                            std::string &aside) {
  const std::wstring tmp_w = platform::utf8_to_utf16(tmp);
  const std::wstring path_w = platform::utf8_to_utf16(path);
  const std::wstring aside_w = platform::utf8_to_utf16(path + ".otter-old");

  if (::MoveFileExW(tmp_w.c_str(), path_w.c_str(),
                    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0)
    return {};
  const DWORD first_error = ::GetLastError();

  // FileRenameInfoEx + POSIX semantics replaces a target that is open or
  // has a mapped view (Windows 10 1607 / Server 2016 and later).
  const HANDLE handle =
      ::CreateFileW(tmp_w.c_str(), DELETE | SYNCHRONIZE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (handle != INVALID_HANDLE_VALUE) {
    std::vector<std::byte> buffer(sizeof(FILE_RENAME_INFO) +
                                  (path_w.size() + 1) * sizeof(wchar_t));
    auto *info = reinterpret_cast<FILE_RENAME_INFO *>(buffer.data());
    info->Flags =
        FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS;
    info->RootDirectory = nullptr;
    info->FileNameLength = static_cast<DWORD>(path_w.size() * sizeof(wchar_t));
    std::memcpy(info->FileName, path_w.c_str(),
                path_w.size() * sizeof(wchar_t));
    const BOOL renamed = ::SetFileInformationByHandle(
        handle, FileRenameInfoEx, info, static_cast<DWORD>(buffer.size()));
    ::CloseHandle(handle);
    if (renamed != 0)
      return {};
  }

  // Last resort: move the old target aside, then put the new file in place.
  // The mapping follows the renamed file, so it stays readable.
  if (::MoveFileExW(path_w.c_str(), aside_w.c_str(),
                    MOVEFILE_REPLACE_EXISTING) == 0)
    return std::unexpected(make_error(
        Error_code::rename_failed, path, static_cast<int>(first_error),
        "cannot move the open/mapped target aside"));
  if (::MoveFileExW(tmp_w.c_str(), path_w.c_str(), MOVEFILE_REPLACE_EXISTING) ==
      0) {
    const DWORD err = ::GetLastError();
    ::MoveFileExW(aside_w.c_str(), path_w.c_str(), MOVEFILE_REPLACE_EXISTING);
    return std::unexpected(
        make_error(Error_code::rename_failed, path, static_cast<int>(err)));
  }
  aside = path + ".otter-old";
  return {};
}
#endif

} // namespace

std::string temp_path_for(const std::string &path) {
  // Process + thread identity: two writers can never share an inode, and a
  // caller can name the temp it is about to create.
#ifdef _WIN32
  const auto pid = ::GetCurrentProcessId();
#else
  const auto pid = ::getpid();
#endif
  const auto tid = std::hash<std::thread::id>{}(std::this_thread::get_id());
  return path + std::string(kTemp_infix) + std::to_string(pid) + "-" +
         std::to_string(tid);
}

std::string message(const Error &error) {
  if (error.code == Error_code::no_path)
    return "no file path; use save_as";
  std::string out = describe(error.code);
  if (!error.path.empty())
    out += " '" + error.path + "'";
  if (error.system_error != 0)
    out += ": " + std::system_category().message(error.system_error);
  else if (!error.detail.empty())
    out += ": " + error.detail;
  return out;
}

// Atomic write: content lands in a unique temp next to `path` first, then
// renames over `path`. The streaming form feeds the temp chunk by chunk, so
// no whole-file buffer is built.
Result<std::string>
write_atomic_stream(const std::string &path,
                    const std::function<Result<void>(const Sink &)> &produce) {
  const std::string tmp = temp_path_for(path);
#ifndef _WIN32
  // POSIX: fd-based so the tmp file can be fsync'd before the rename and
  // the directory after it; on any failure the tmp file never survives.
  struct stat st{};
  const bool had_target = ::stat(path.c_str(), &st) == 0;
  int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
  if (fd < 0)
    return std::unexpected(make_error(Error_code::write_failed, tmp, errno));
  const auto fail = [&](Error_code code, int err) -> Result<std::string> {
    ::close(fd);
    ::unlink(tmp.c_str());
    return std::unexpected(make_error(code, tmp, err));
  };
  const Sink sink = [&](std::string_view chunk) -> Result<void> {
    std::size_t done = 0;
    while (done < chunk.size()) {
      const ssize_t n = ::write(fd, chunk.data() + done, chunk.size() - done);
      if (n <= 0)
        return std::unexpected(
            make_error(Error_code::write_failed, tmp, errno));
      done += static_cast<std::size_t>(n);
    }
    return {};
  };
  if (auto produced = produce(sink); !produced) {
    const Error err = produced.error();
    ::close(fd);
    ::unlink(tmp.c_str());
    return std::unexpected(err);
  }
  // keep the original file's permissions across the rename
  if (had_target && ::fchmod(fd, st.st_mode & 07777) != 0)
    return fail(Error_code::chmod_failed, errno);
  if (::fsync(fd) != 0)
    return fail(Error_code::sync_failed, errno);
  const int close_fd = fd; // close() may report EINTR yet still drop the fd
  fd = -1;
  ::close(close_fd);
  std::error_code ec;
  std::filesystem::rename(tmp, path, ec);
  if (ec) {
    ::unlink(tmp.c_str());
    return std::unexpected(make_error(Error_code::rename_failed, path, 0,
                                      "from '" + tmp + "': " + ec.message()));
  }
  // the rename itself is only durable once the directory entry is synced;
  // directory fsync is unsupported on some platforms — best effort
  const auto dir = std::filesystem::path(path).parent_path();
  const int dfd = ::open(dir.empty() ? "." : dir.c_str(), O_RDONLY);
  if (dfd >= 0) {
    ::fsync(dfd);
    ::close(dfd);
  }
  return std::string{};
#else
  // Windows: write the temp through a CRT stream so _commit can push the
  // bytes to stable storage before the rename. Unicode paths need _wfopen.
  const std::wstring tmp_wide = platform::utf8_to_utf16(tmp);
  std::FILE *out = ::_wfopen(tmp_wide.c_str(), L"wb");
  if (out == nullptr)
    return std::unexpected(make_error(Error_code::write_failed, tmp, errno));
  const Sink sink = [&](std::string_view chunk) -> Result<void> {
    if (std::fwrite(chunk.data(), 1, chunk.size(), out) != chunk.size())
      return std::unexpected(make_error(Error_code::write_failed, tmp, errno));
    return {};
  };
  if (auto produced = produce(sink); !produced) {
    const Error err = produced.error();
    std::fclose(out);
    std::error_code remove_ec;
    std::filesystem::remove(tmp, remove_ec);
    return std::unexpected(err);
  }
  Error_code code = Error_code::write_failed;
  int system_error = 0;
  bool ok = true;
  if (std::fflush(out) != 0) {
    ok = false;
    code = Error_code::sync_failed;
    system_error = errno;
  }
  if (::_commit(::_fileno(out)) != 0) {
    ok = false;
    code = Error_code::sync_failed;
    system_error = errno;
  }
  if (std::fclose(out) != 0) {
    ok = false;
    system_error = errno;
  }
  std::error_code ec;
  if (!ok) {
    std::filesystem::remove(tmp, ec);
    return std::unexpected(make_error(code, tmp, system_error));
  }
  std::string aside;
  if (auto replaced = replace_target(tmp, path, aside); !replaced) {
    std::filesystem::remove(tmp, ec);
    return std::unexpected(replaced.error());
  }
  return aside;
#endif
}

namespace {

// A crashed save leaves its unique temp next to the target. Remove only
// temps older than a generous save window: a live writer in another
// instance (or one stalled on a slow disk) is never disturbed.
void sweep_stale_temps(const std::string &path) {
  std::error_code ec;
  const std::filesystem::path target(path);
  const std::filesystem::path dir = target.parent_path().empty()
                                        ? std::filesystem::path(".")
                                        : target.parent_path();
  const std::string prefix =
      target.filename().string() + std::string(kTemp_infix);
  const auto now = std::filesystem::file_time_type::clock::now();
  for (const auto &entry : std::filesystem::directory_iterator(dir, ec)) {
    const std::string name = entry.path().filename().string();
    if (!name.starts_with(prefix))
      continue;
    std::error_code time_ec;
    const auto mtime = std::filesystem::last_write_time(entry.path(), time_ec);
    if (time_ec || now - mtime < std::chrono::hours(1))
      continue;
    std::error_code remove_ec;
    std::filesystem::remove(entry.path(), remove_ec);
  }
}

} // namespace

void recover_interrupted_save(const std::string &path) {
  sweep_stale_temps(path);
#ifndef _WIN32
  (void)path;
#else
  std::error_code ec;
  if (std::filesystem::exists(path, ec))
    return;
  const std::string aside = path + ".otter-old";
  std::error_code aside_ec;
  if (!std::filesystem::exists(aside, aside_ec))
    return;
  const std::wstring path_w = platform::utf8_to_utf16(path);
  const std::wstring aside_w = platform::utf8_to_utf16(aside);
  ::MoveFileExW(aside_w.c_str(), path_w.c_str(), MOVEFILE_REPLACE_EXISTING);
#endif
}

Result<void> write_atomic(const std::string &path, std::string_view content) {
  auto written = write_atomic_stream(
      path, [&](const Sink &sink) { return sink(content); });
  if (!written)
    return std::unexpected(written.error());
  if (!written->empty()) {
    // A mapped target was renamed aside; the old mapping keeps it alive, so
    // this removal may fail (ignored) until the document releases it.
    std::error_code ec;
    std::filesystem::remove(*written, ec);
  }
  return {};
}

Result<void> write_state_file(const std::string &path,
                              std::string_view content) {
  if (path.empty())
    return std::unexpected(
        make_error(Error_code::invalid_path, path, 0, "empty path"));
  const std::filesystem::path parent =
      std::filesystem::path(path).parent_path();
  if (!parent.empty() && !platform::ensure_dir(parent))
    return std::unexpected(make_error(Error_code::create_failed, path, 0,
                                      "cannot create the parent directory"));
  return write_atomic(path, content);
}

Result<std::string> read_all(const std::string &path) {
  std::error_code ec;
  const auto size = std::filesystem::file_size(path, ec);
  if (ec)
    return std::unexpected(
        make_error(Error_code::open_failed, path, 0, ec.message()));
  std::ifstream in(path, std::ios::binary);
  if (!in)
    return std::unexpected(make_error(Error_code::open_failed, path, errno));
  std::string content(static_cast<std::size_t>(size), '\0');
  if (!content.empty())
    in.read(content.data(), static_cast<std::streamsize>(content.size()));
  if (in.bad() || static_cast<std::size_t>(in.gcount()) != content.size())
    return std::unexpected(
        make_error(Error_code::read_failed, path, errno, "short read"));
  return content;
}

Result<void> sync_stream(std::FILE *stream) {
  if (stream == nullptr)
    return std::unexpected(
        make_error(Error_code::invalid_stream, {}, 0, "null stream"));
  if (std::fflush(stream) != 0)
    return std::unexpected(
        make_error(Error_code::sync_failed, {}, errno, "fflush failed"));
#ifdef _WIN32
  if (::_commit(::_fileno(stream)) != 0)
#else
  if (::fsync(::fileno(stream)) != 0)
#endif
    return std::unexpected(
        make_error(Error_code::sync_failed, {}, errno, "fsync failed"));
  return {};
}

Result<std::string> File_session::load(const std::string &path) {
  auto content = read_all(path);
  if (!content)
    return std::unexpected(content.error());
  path_ = path;
  return std::move(*content);
}

Result<void> File_session::save(std::string_view content) {
  if (path_.empty())
    return std::unexpected(make_error(Error_code::no_path, {}));
  return write_atomic(path_, content);
}

Result<void> File_session::save_as(const std::string &path,
                                   std::string_view content) {
  auto written = write_atomic(path, content);
  if (!written)
    return written;
  path_ = path; // adopted only after a successful write
  return {};
}

Result<std::string> File_session::save_streaming(
    const std::function<Result<void>(const Sink &)> &produce) {
  if (path_.empty())
    return std::unexpected(make_error(Error_code::no_path, {}));
  return write_atomic_stream(path_, produce);
}

Result<std::string> File_session::save_as_streaming(
    const std::string &path,
    const std::function<Result<void>(const Sink &)> &produce) {
  auto written = write_atomic_stream(path, produce);
  if (!written)
    return written;
  path_ = path; // adopted only after a successful write
  return written;
}

std::string File_session::display_name() const {
  if (path_.empty())
    return "Untitled";
  const auto pos = path_.find_last_of("/\\"); // both separators, portable
  return pos == std::string::npos ? path_ : path_.substr(pos + 1);
}

} // namespace otter::file

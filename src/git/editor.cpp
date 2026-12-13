#include "git/editor.h"

#include "platform/config.h"
#include "platform/path.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <ios>
#include <string>
#include <string_view>
#include <system_error>

namespace otter::git {

namespace {

// The helper script's only job is byte plumbing: copy git's file, publish
// the request, wait, then copy the answer back. `dirname "$0"` locates the
// session directory because the script lives inside it. No user text is
// ever interpolated into the shell.
constexpr char k_posix_script[] = R"SH(#!/bin/sh
# Otter's GIT_EDITOR bridge (phase 18 G-K10).
set -u
d=$(CDPATH= cd -- "$(dirname "$0")" && pwd) || exit 1
cp -- "$1" "$d/message.txt" || exit 1
rm -f -- "$d/done" "$d/exit"
: > "$d/request" || exit 1
i=0
while [ "$i" -lt 5900 ]; do
  # The runner deletes the session on timeout/shutdown: stop immediately
  # instead of polling a dead directory for the whole deadline (the helper
  # is a child of the killed git, so nothing else will end it).
  if [ ! -d "$d" ]; then
    exit 1
  fi
  if [ -e "$d/done" ]; then
    cp -- "$d/message.txt" "$1" || exit 1
    rm -f -- "$d/request" "$d/done" "$d/exit"
    exit 0
  fi
  if [ -e "$d/exit" ]; then
    code=$(cat "$d/exit" 2>/dev/null) || code=1
    case $code in
      ''|*[!0-9]*) code=1 ;;
    esac
    rm -f -- "$d/request" "$d/done" "$d/exit"
    exit "$code"
  fi
  i=$((i + 1))
  sleep 0.1
done
rm -f -- "$d/request" "$d/done" "$d/exit"
exit 1
)SH";

// The Windows twin. `%~dp0` ends with a backslash, so "%d%message.txt"
// names the file inside the session directory. git hands the editor a
// forward-slash path (C:/repo/.git/COMMIT_EDITMSG) and cmd's copy rejects
// one, so `%%~ff` resolves the argument to a native full path first.
// ping -n 2 -w 100 is the portable one-second sleep; 590 iterations sit
// just under the runner's ten-minute hard backstop, leaving room for a
// clean editor timeout. Lines are joined with CRLF below (no BOM).
constexpr const char *k_windows_script_lines[] = {
    "@echo off",
    "rem Otter's GIT_EDITOR bridge (phase 18 G-K10).",
    "setlocal",
    "set \"d=%~dp0\"",
    "for %%f in (\"%~1\") do set \"src=%%~ff\"",
    "copy /y \"%src%\" \"%d%message.txt\" >nul || exit /b 1",
    "del /q \"%d%done\" \"%d%exit\" 2>nul",
    "echo.>\"%d%request\" || exit /b 1",
    "set /a i=0",
    ":wait",
    "if not exist \"%d%\" exit /b 1",
    "if exist \"%d%done\" goto accepted",
    "if exist \"%d%exit\" goto rejected",
    "set /a i+=1",
    "if %i% geq 590 goto timedout",
    "ping -n 2 -w 100 127.0.0.1 >nul",
    "goto wait",
    ":accepted",
    "copy /y \"%d%message.txt\" \"%src%\" >nul",
    "if errorlevel 1 exit /b 1",
    "del /q \"%d%request\" \"%d%done\" \"%d%exit\" 2>nul",
    "exit /b 0",
    ":rejected",
    "set \"code=\"",
    "set /p code=<\"%d%exit\"",
    "del /q \"%d%request\" \"%d%done\" \"%d%exit\" 2>nul",
    "if not defined code exit /b 1",
    "exit /b %code%",
    ":timedout",
    "del /q \"%d%request\" \"%d%done\" \"%d%exit\" 2>nul",
    "exit /b 1",
};

std::string windows_script() {
  std::string body;
  for (const char *line : k_windows_script_lines) {
    body += line;
    body += "\r\n";
  }
  return body;
}

std::string posix_script() { return std::string(k_posix_script); }

bool write_bytes(const std::filesystem::path &path, std::string_view bytes) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out.good())
    return false;
  out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  if (!out.good())
    return false;
  out.close();
  return out.good();
}

} // namespace

namespace editor_detail {

std::filesystem::path make_editor_dir(const std::filesystem::path &cache) {
  if (cache.empty())
    return {};
  const std::filesystem::path root = cache / "git-editor";
  std::error_code ec;
  std::filesystem::create_directories(root, ec);
  if (ec)
    return {};

  static std::atomic<std::uint64_t> sequence{0};
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  std::string name = "git-edit-";
  name += std::to_string(stamp);
  name.push_back('-');
  name += std::to_string(sequence.fetch_add(1));

  // Retry on a collision: two editor processes could compute the same
  // stamp+sequence pair across processes.
  for (int attempt = 0; attempt < 8; ++attempt) {
    std::string candidate = name;
    if (attempt > 0) {
      candidate.push_back('-');
      candidate += std::to_string(sequence.fetch_add(1));
    }
    const std::filesystem::path dir = root / candidate;
    std::filesystem::create_directory(dir, ec);
    if (!ec)
      return dir;
  }
  return {};
}

std::filesystem::path script_path(const std::filesystem::path &dir) {
#ifdef _WIN32
  return dir / "editor.cmd";
#else
  return dir / "editor.sh";
#endif
}

bool write_script(const std::filesystem::path &dir) {
  if (dir.empty())
    return false;
  const std::filesystem::path path = script_path(dir);
#ifdef _WIN32
  if (!write_bytes(path, windows_script()))
    return false;
#else
  if (!write_bytes(path, posix_script()))
    return false;
  std::error_code ec;
  std::filesystem::permissions(path, std::filesystem::perms::owner_all,
                               std::filesystem::perm_options::replace, ec);
  if (ec)
    return false;
#endif
  return true;
}

std::string editor_env_value(const std::filesystem::path &script) {
  const std::string raw = platform::path_to_utf8(script);
#ifdef _WIN32
  // Git runs the editor through its shell: escape the double quote so a
  // cache path containing one cannot corrupt the command line.
  std::string quoted = "\"";
  for (const char c : raw) {
    if (c == '"')
      quoted += "\\\"";
    else
      quoted.push_back(c);
  }
  quoted.push_back('"');
  return quoted;
#else
  std::string out = "'";
  for (const char c : raw) {
    if (c == '\'')
      out += "'\\''";
    else
      out.push_back(c);
  }
  out.push_back('\'');
  return out;
#endif
}

void remove_dir_quiet(const std::filesystem::path &dir) {
  if (dir.empty())
    return;
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

} // namespace editor_detail

bool request_present(const std::filesystem::path &dir) {
  if (dir.empty())
    return false;
  std::error_code ec;
  return std::filesystem::exists(dir / "request", ec) && !ec;
}

bool request_present(const std::shared_ptr<Editor_slot> &slot) {
  if (!slot)
    return false;
  std::filesystem::path dir;
  {
    std::lock_guard lock(slot->mutex);
    dir = slot->dir;
  }
  return request_present(dir);
}

bool complete(const std::filesystem::path &dir, bool accept, std::string text) {
  if (dir.empty())
    return false;
  std::error_code ec;
  if (!std::filesystem::is_directory(dir, ec) || ec)
    return false;
  if (!accept)
    return write_bytes(dir / "exit", "1");
  // The full message must be visible before the helper may copy it back.
  if (!write_bytes(dir / "message.txt", text))
    return false;
  return write_bytes(dir / "done", "\n");
}

std::size_t sweep_stale_editor_dirs(std::chrono::milliseconds max_age) {
  const std::filesystem::path cache = platform::cache_dir();
  if (cache.empty())
    return 0;
  const std::filesystem::path root = cache / "git-editor";

  std::error_code ec;
  std::filesystem::directory_iterator it(root, ec);
  if (ec)
    return 0; // no session directory yet
  const std::filesystem::directory_iterator end;
  const auto now = std::filesystem::file_time_type::clock::now();

  std::size_t removed = 0;
  for (; it != end; it.increment(ec)) {
    if (ec)
      break;
    const std::filesystem::path path = it->path();
    std::error_code type_ec;
    if (!it->is_directory(type_ec) || type_ec)
      continue;
    if (platform::path_to_utf8(path.filename()).rfind("git-edit-", 0) != 0)
      continue;
    std::error_code time_ec;
    const auto mtime = std::filesystem::last_write_time(path, time_ec);
    if (time_ec)
      continue;
    const auto age =
        std::chrono::duration_cast<std::chrono::milliseconds>(now - mtime);
    if (age <= max_age)
      continue;
    std::error_code rm_ec;
    std::filesystem::remove_all(path, rm_ec);
    if (!rm_ec)
      ++removed;
  }
  return removed;
}

} // namespace otter::git

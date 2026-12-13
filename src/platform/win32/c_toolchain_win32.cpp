// Windows C toolchain: the probe walks PATH with the PATHEXT order cmd
// uses (the same resolution the process layer applies), and the compile
// runs the GNU-style driver unless the probe landed on clang-cl (MSVC
// option syntax). No cl.exe — ruling 12.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "platform/c_toolchain.h"
#include "platform/win32/win32_string.h"

#include <chrono>
#include <stop_token>
#include <string_view>
#include <thread>

#include "process/process.h"
#include "platform/path.h"

namespace otter::platform {

namespace {

// The longest captured compiler output kept for an error report.
constexpr std::size_t kOutputTail = 4000;

// The 60 s compile budget, as 10 ms polls.
constexpr int kWaitPolls = 6000;

bool executable_file(const std::wstring &candidate) {
  const DWORD attributes = ::GetFileAttributesW(candidate.c_str());
  return attributes != INVALID_FILE_ATTRIBUTES &&
         (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

// The probe chain (ruling 12): clang, gcc, clang-cl (no cc on Windows,
// no cl.exe).
std::vector<std::string> fallback_chain() {
  return {"clang", "gcc", "clang-cl"};
}

// Captures a child's output, waits up to the 60 s budget, kills on
// overrun, and turns a failed exit into the report text. stop() joins the
// reader thread, and the captured strings are only read after it. A
// signalled stop token kills the child and reports a cancellation instead
// of waiting out the budget (the loader's destructor must not block
// shutdown). The child runs with `cwd`: clang-cl drops its intermediate
// objects into the child's cwd, which the caller keeps inside the cache
// dir.
Result<void> run_and_wait(const C_compiler &cc,
                          const std::vector<std::string> &args,
                          const std::filesystem::path &cwd,
                          std::stop_token stop = {}) {
  std::string out;
  std::string err;
  auto child = process::spawn({cc.program, args, platform::path_to_utf8(cwd),
                               [&](std::string_view chunk) { out += chunk; },
                               [&](std::string_view chunk) { err += chunk; }});
  if (child == nullptr)
    return std::unexpected(Error{
        Error_code::toolchain, {}, 0, "cannot start '" + cc.program + "'"});
  int waited = 0;
  while (child->alive() && waited < kWaitPolls) {
    if (stop.stop_requested()) {
      child->stop(); // joins the reader thread; kills the tree on Windows
      return std::unexpected(
          Error{Error_code::toolchain, {}, 0, "compile cancelled"});
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    ++waited;
  }
  const bool timed_out = child->alive();
  child->stop(); // joins the reader thread; kills the tree on Windows
  if (timed_out)
    return std::unexpected(
        Error{Error_code::toolchain,
              {},
              0,
              "'" + cc.program + "' still running after 60 s; killed"});
  if (child->exit_code() != 0) {
    std::string tail = err.empty() ? out : err;
    if (tail.size() > kOutputTail)
      tail = tail.substr(tail.size() - kOutputTail);
    return std::unexpected(Error{Error_code::toolchain,
                                 {},
                                 0,
                                 cc.program + " exited " +
                                     std::to_string(child->exit_code()) + "\n" +
                                     tail});
  }
  return {};
}

// Moves the finished temp library onto the cache path. The rename is
// atomic within one directory, so an interrupted compile can never leave
// a dated partial file at the real path (which the mtime cache would
// accept forever). The remove-first fallback covers a replace failure —
// on Windows a library still mapped by a previous session blocks the
// replace.
Result<void> publish_library(const std::filesystem::path &temp,
                             const std::filesystem::path &out) {
  std::error_code ec;
  std::filesystem::rename(temp, out, ec);
  if (!ec)
    return {};
  std::filesystem::remove(out, ec);
  if (ec)
    return std::unexpected(
        Error{Error_code::toolchain,
              {},
              0,
              "cannot replace " + platform::path_to_utf8(out) + ": " +
              ec.message()});
  std::filesystem::rename(temp, out, ec);
  if (ec)
    return std::unexpected(
        Error{Error_code::toolchain,
              {},
              0,
              "cannot publish " + platform::path_to_utf8(out) + ": " +
              ec.message()});
  return {};
}

} // namespace

Result<C_compiler> find_c_compiler() {
  // $CC first (empty counts as unset). A set-but-not-found CC is the
  // user's explicit configuration and is reported as such.
  if (const std::optional<std::string> cc = env_var("CC"); cc && !cc->empty()) {
    if (auto found = find_on_path(*cc))
      return C_compiler{utf16_to_utf8(found->wstring()), false};
    return std::unexpected(
        Error{Error_code::toolchain,
              {},
              0,
              "CC is set to '" + *cc +
                  "' but no such program is on PATH; fix CC or unset it"});
  }
  for (const std::string &name : fallback_chain()) {
    if (auto found = find_on_path(name))
      return C_compiler{utf16_to_utf8(found->wstring()), name == "clang-cl"};
  }
  return std::unexpected(Error{Error_code::toolchain,
                               {},
                               0,
                               "no C compiler found — install clang (the "
                               "grammar loader needs one)"});
}

Result<void>
compile_shared_lib(const std::filesystem::path &out_path,
                   const std::vector<std::filesystem::path> &sources,
                   const std::vector<std::filesystem::path> &include_dirs,
                   std::stop_token stop) {
  const Result<C_compiler> probe = find_c_compiler();
  if (!probe)
    return std::unexpected(probe.error());
  const C_compiler &cc = *probe;

  std::vector<std::string> args;
  args.reserve(sources.size() + include_dirs.size() + 8);
  // Absolute inputs: the child runs with its cwd in the output directory
  // (clang-cl drops its objects there), so relative paths would break.
  const auto abs = [](const std::filesystem::path &path) {
    std::error_code ec;
    const std::filesystem::path full = std::filesystem::absolute(path, ec);
    return ec ? path : full;
  };
  const std::filesystem::path out = abs(out_path);
  // The child links a per-process temp sibling, published by rename after
  // a clean exit: an interrupted compile then leaves at most a stale temp
  // behind, never a dated partial library at the cache path. Per-process
  // because two concurrent instances must not interleave their writes
  // into one shared temp (the spec's two-instance contract is
  // last-writer-wins, which only a per-process temp preserves).
  std::filesystem::path temp = out;
  temp += ".tmp" + std::to_string(::GetCurrentProcessId());
  for (const auto &source : sources)
    args.push_back(platform::path_to_utf8(abs(source)));
  if (cc.clang_cl) {
    // clang-cl speaks MSVC: /LD builds a DLL. Objects land in the child's
    // cwd, which the caller keeps inside the cache dir.
    args.push_back("/nologo");
    args.push_back("/LD");
    for (const auto &dir : include_dirs)
      args.push_back("/I" + platform::path_to_utf8(dir));
    args.push_back("/Fe" + platform::path_to_utf8(temp));
  } else {
    for (const auto &dir : include_dirs)
      args.push_back("-I" + platform::path_to_utf8(abs(dir)));
    // clang targets *-windows-msvc here: -fPIC is a POSIX-only flag and
    // the driver rejects it. -shared alone produces the DLL.
    args.push_back("-shared");
    args.push_back("-o");
    args.push_back(platform::path_to_utf8(temp));
  }

  if (const auto built = run_and_wait(cc, args, out.parent_path(), stop);
      !built) {
    std::error_code ec;
    std::filesystem::remove(temp, ec); // no partial library lingers
    return built;
  }
  if (const auto published = publish_library(temp, out); !published) {
    std::error_code ec;
    std::filesystem::remove(temp, ec);
    return published;
  }
  return {};
}

std::string_view shared_lib_ext() { return ".dll"; }

std::optional<std::filesystem::path> find_on_path(std::string_view program) {
  // A program with a slash or backslash is a path: resolve as given.
  if (program.find('/') != std::string_view::npos ||
      program.find('\\') != std::string_view::npos) {
    const std::filesystem::path direct(program);
    return executable_file(direct.wstring()) ? std::optional(direct)
                                             : std::nullopt;
  }
  const wchar_t *path = ::_wgetenv(L"PATH");
  if (path == nullptr)
    return std::nullopt;
  // The PATHEXT order cmd uses; the empty entry first matches the name
  // exactly as given (an explicit "cc" file without extension).
  static constexpr const wchar_t *kExtensions[] = {L"", L".com", L".exe",
                                                   L".bat", L".cmd"};
  const std::wstring dirs(path);
  std::size_t start = 0;
  while (start <= dirs.size()) {
    std::size_t end = dirs.find(L';', start);
    if (end == std::wstring::npos)
      end = dirs.size();
    std::wstring dir = dirs.substr(start, end - start);
    if (!dir.empty()) {
      if (dir.back() != L'\\' && dir.back() != L'/')
        dir.push_back(L'\\');
      for (const wchar_t *extension : kExtensions) {
        const std::wstring candidate = dir + utf8_to_utf16(program) + extension;
        if (executable_file(candidate))
          return {std::filesystem::path(candidate)};
      }
    }
    if (end == dirs.size())
      break;
    start = end + 1;
  }
  return std::nullopt;
}

} // namespace otter::platform

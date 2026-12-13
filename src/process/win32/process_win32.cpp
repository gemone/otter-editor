#include "process/process.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <cwchar>
#include <cwctype>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "platform/win32/win32_string.h"

namespace otter::process {

namespace {

constexpr DWORD kPipeBuffer = 64 * 1024;
constexpr DWORD kWriteTimeoutMs = 2000;
constexpr DWORD kStopGraceMs = 500;
// One bounded wait per read in the stop drain. The child is dead by then, so
// a read completes at once with its bytes or EOF; the timeout only fires when
// a process outside the job still holds the pipe open.
constexpr DWORD kDrainMs = 500;

std::wstring make_pipe_name() {
  static std::atomic<unsigned long long> counter{0};
  return L"\\\\.\\pipe\\otter-" + std::to_wstring(::GetCurrentProcessId()) +
         L"-" + std::to_wstring(::GetTickCount64()) + L"-" +
         std::to_wstring(counter.fetch_add(1));
}

// Quote one argument using the rules the MSVC CRT uses to split the
// command line: backslashes are literal unless they precede a quote.
void append_quoted(std::wstring &out, const std::wstring &arg) {
  if (arg.empty()) {
    out += L"\"\"";
    return;
  }
  if (arg.find_first_of(L" \t\"") == std::wstring::npos) {
    out += arg;
    return;
  }
  out.push_back(L'"');
  std::size_t backslashes = 0;
  for (const wchar_t c : arg) {
    if (c == L'\\') {
      ++backslashes;
      continue;
    }
    if (c == L'"') {
      out.append(backslashes * 2 + 1, L'\\');
      out.push_back(L'"');
      backslashes = 0;
      continue;
    }
    out.append(backslashes, L'\\');
    backslashes = 0;
    out.push_back(c);
  }
  out.append(backslashes * 2, L'\\');
  out.push_back(L'"');
}

std::wstring build_command_line(const std::wstring &command,
                                const std::vector<std::string> &args) {
  std::wstring line;
  append_quoted(line, command);
  for (const std::string &arg : args) {
    line.push_back(L' ');
    append_quoted(line, platform::utf8_to_utf16(arg));
  }
  return line;
}

bool is_batch_file(const std::wstring &path) {
  std::wstring extension = std::filesystem::path(path).extension().wstring();
  std::transform(
      extension.begin(), extension.end(), extension.begin(),
      [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
  return extension == L".cmd" || extension == L".bat";
}

bool is_bare_name(const std::wstring &name) {
  return name.find_first_of(L"\\/:") == std::wstring::npos;
}

// CreateProcessW only appends .exe, so a bare name that is an npm-style
// shim would never be found. Search PATH with the PATHEXT order cmd uses.
// The block's own PATH override wins over the inherited one, matching the
// POSIX resolver.
std::wstring resolve_on_path(const std::wstring &name,
                             const std::wstring *path_override) {
  const wchar_t *path =
      path_override != nullptr ? path_override->c_str() : ::_wgetenv(L"PATH");
  if (path == nullptr)
    return {};
  static constexpr const wchar_t *kExtensions[] = {L".com", L".exe", L".bat",
                                                   L".cmd"};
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
        const std::wstring candidate = dir + name + extension;
        const DWORD attributes = ::GetFileAttributesW(candidate.c_str());
        if (attributes != INVALID_FILE_ATTRIBUTES &&
            (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
          return candidate;
      }
    }
    if (end == dirs.size())
      break;
    start = end + 1;
  }
  return {};
}

// cmd.exe /d /s /c "command args": /d skips AutoRun, /s makes cmd strip
// exactly the outer quotes. Arguments containing quotes or trailing
// backslashes still follow cmd's own parsing rules.
std::wstring build_batch_command_line(const std::wstring &command,
                                      const std::vector<std::string> &args) {
  std::wstring inner;
  append_quoted(inner, command);
  for (const std::string &arg : args) {
    inner.push_back(L' ');
    append_quoted(inner, platform::utf8_to_utf16(arg));
  }
  std::wstring shell = L"cmd.exe";
  wchar_t comspec[MAX_PATH] = {};
  const DWORD length = ::GetEnvironmentVariableW(L"ComSpec", comspec, MAX_PATH);
  if (length > 0 && length < MAX_PATH)
    shell.assign(comspec, length);
  std::wstring line;
  append_quoted(line, shell);
  line += L" /d /s /c \"";
  line += inner;
  line.push_back(L'"');
  return line;
}

// A named-pipe pair whose server end is overlapped (for the parent) and
// whose client end is an ordinary handle for the child's stdio. The
// connection is established by CreateFileW, so no ConnectNamedPipe call.
bool make_pipe(DWORD server_access, DWORD client_access, HANDLE &server,
               HANDLE &client) {
  const std::wstring name = make_pipe_name();
  SECURITY_ATTRIBUTES server_sa{sizeof(SECURITY_ATTRIBUTES), nullptr, FALSE};
  server =
      ::CreateNamedPipeW(name.c_str(), server_access | FILE_FLAG_OVERLAPPED,
                         PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT |
                             PIPE_REJECT_REMOTE_CLIENTS,
                         1, kPipeBuffer, kPipeBuffer, 0, &server_sa);
  if (server == INVALID_HANDLE_VALUE)
    return false;
  SECURITY_ATTRIBUTES client_sa{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
  client = ::CreateFileW(name.c_str(), client_access, 0, &client_sa,
                         OPEN_EXISTING, 0, nullptr);
  if (client == INVALID_HANDLE_VALUE) {
    ::CloseHandle(server);
    server = INVALID_HANDLE_VALUE;
    return false;
  }
  return true;
}

// Windows compares environment names case-insensitively; merging in a map
// with an ordinal-fold comparator gives both the override semantics and the
// sorted order CreateProcessW documents.
struct Case_insensitive_less {
  // CreateProcessW documents the block order as case-insensitive Unicode
  // ordinal, independent of locale; _wcsicmp follows setlocale, so the
  // ordinal comparator is the exact one.
  bool operator()(const std::wstring &left, const std::wstring &right) const {
    const int order =
        ::CompareStringOrdinal(left.c_str(), static_cast<int>(left.size()),
                               right.c_str(), static_cast<int>(right.size()),
                               TRUE);
    if (order == CSTR_LESS_THAN)
      return true;
    if (order == CSTR_GREATER_THAN)
      return false;
    return left < right; // folded-equal names keep a strict order
  }
};

// "=C:=C:\dir" (a drive-relative pseudo variable) has the name "=C:".
std::wstring environment_name(const std::wstring &entry) {
  const std::wstring::size_type begin =
      (!entry.empty() && entry[0] == L'=') ? 1 : 0;
  const std::wstring::size_type eq = entry.find(L'=', begin);
  return eq == std::wstring::npos ? entry : entry.substr(0, eq);
}

// Builds a sorted, double-NUL-terminated UTF-16 block: the inherited
// environment with the overrides applied. A child spawned with nullptr
// (empty overrides) inherits the parent verbatim, so the merge is skipped.
std::vector<wchar_t> build_environment_block(
    const std::vector<std::pair<std::string, std::string>> &overrides) {
  std::vector<wchar_t> block;
  if (overrides.empty())
    return block;

  std::map<std::wstring, std::wstring, Case_insensitive_less> merged;
  if (wchar_t *inherited = ::GetEnvironmentStringsW()) {
    for (const wchar_t *entry = inherited; *entry != L'\0';
         entry += std::wcslen(entry) + 1) {
      merged[environment_name(entry)] = entry;
    }
    ::FreeEnvironmentStringsW(inherited);
  }
  for (const auto &[name, value] : overrides) {
    std::wstring wide_name = platform::utf8_to_utf16(name);
    merged[wide_name] = wide_name + L"=" + platform::utf8_to_utf16(value);
  }

  for (const auto &variable : merged) {
    const std::wstring &entry = variable.second;
    block.insert(block.end(), entry.begin(), entry.end());
    block.push_back(L'\0');
  }
  block.push_back(L'\0'); // the block's second terminator
  return block;
}

} // namespace

class Child_win32 final : public Child {
public:
  explicit Child_win32(Spawn_options options) : options_(std::move(options)) {
    ok_ = start();
  }
  ~Child_win32() override { stop(); }

  Child_win32(const Child_win32 &) = delete;
  Child_win32 &operator=(const Child_win32 &) = delete;

  bool ok() const { return ok_; }

  bool write(std::string_view bytes) override {
    if (!alive_.load() || stdin_pipe_ == INVALID_HANDLE_VALUE)
      return false;
    std::lock_guard lock(write_mtx_);
    std::size_t offset = 0;
    while (offset < bytes.size()) {
      const DWORD chunk = static_cast<DWORD>(bytes.size() - offset < kPipeBuffer
                                                 ? bytes.size() - offset
                                                 : kPipeBuffer);
      OVERLAPPED ov{};
      ov.hEvent = write_event_;
      ::ResetEvent(write_event_);
      DWORD written = 0;
      const BOOL started =
          ::WriteFile(stdin_pipe_, bytes.data() + offset, chunk, &written, &ov);
      if (!started) {
        if (::GetLastError() != ERROR_IO_PENDING)
          return false;
        if (::WaitForSingleObject(write_event_, kWriteTimeoutMs) !=
            WAIT_OBJECT_0) {
          ::CancelIoEx(stdin_pipe_, &ov);
          (void)::GetOverlappedResult(stdin_pipe_, &ov, &written, TRUE);
          return false;
        }
        if (!::GetOverlappedResult(stdin_pipe_, &ov, &written, FALSE))
          return false;
      }
      if (written == 0)
        return false;
      offset += written;
    }
    return true;
  }

  bool alive() override {
    if (!alive_.load())
      return false;
    std::lock_guard lock(state_mtx_);
    if (process_ == nullptr)
      return false;
    if (::WaitForSingleObject(process_, 0) == WAIT_TIMEOUT)
      return true;
    DWORD code = 0;
    if (::GetExitCodeProcess(process_, &code))
      exit_code_ = code == STILL_ACTIVE ? -1 : static_cast<int>(code);
    alive_ = false;
    return false;
  }

  int exit_code() const override {
    std::lock_guard lock(state_mtx_);
    return exit_code_;
  }

  void stop() override {
    if (stopped_)
      return;
    stopped_ = true;
    alive_ = false;
    if (stdin_pipe_ != INVALID_HANDLE_VALUE) {
      ::CloseHandle(stdin_pipe_); // the child sees EOF on stdin
      stdin_pipe_ = INVALID_HANDLE_VALUE;
    }
    {
      std::lock_guard lock(state_mtx_);
      if (process_ != nullptr) {
        if (::WaitForSingleObject(process_, kStopGraceMs) == WAIT_TIMEOUT) {
          if (job_ != nullptr)
            ::TerminateJobObject(job_, 1);
          else
            ::TerminateProcess(process_, 1);
          (void)::WaitForSingleObject(process_, 2000);
        }
        DWORD code = 0;
        if (::GetExitCodeProcess(process_, &code))
          exit_code_ = code == STILL_ACTIVE ? -1 : static_cast<int>(code);
        ::CloseHandle(process_);
        process_ = nullptr;
      }
    }
    if (job_ != nullptr) {
      // KILL_ON_JOB_CLOSE reaps any surviving grandchildren.
      ::CloseHandle(job_);
      job_ = nullptr;
    }
    // The child and its job are closed, so every write end of the pipes is
    // gone: what it wrote before exiting is either delivered already or
    // waiting in a completed overlapped read. Only now may the pump stop —
    // stopping it first cancelled those reads and lost the bytes, which for
    // a fast git command read as "exit 0, empty path".
    stopping_ = true;
    if (stop_event_ != nullptr)
      ::SetEvent(stop_event_);
    if (io_.joinable())
      io_.join();
    close_stream(out_);
    close_stream(err_);
    if (stop_event_ != nullptr) {
      ::CloseHandle(stop_event_);
      stop_event_ = nullptr;
    }
    if (write_event_ != nullptr) {
      ::CloseHandle(write_event_);
      write_event_ = nullptr;
    }
  }

private:
  struct Stream {
    HANDLE pipe = INVALID_HANDLE_VALUE;
    HANDLE event = nullptr;
    OVERLAPPED ov{};
    std::array<char, 8192> buffer{};
    bool pending = false;
    bool eof = false;
  };

  static void close_stream(Stream &stream) {
    if (stream.pipe != INVALID_HANDLE_VALUE) {
      ::CloseHandle(stream.pipe);
      stream.pipe = INVALID_HANDLE_VALUE;
    }
    if (stream.event != nullptr) {
      ::CloseHandle(stream.event);
      stream.event = nullptr;
    }
  }

  bool start() {
    HANDLE child_stdin = INVALID_HANDLE_VALUE;
    HANDLE child_stdout = INVALID_HANDLE_VALUE;
    HANDLE child_stderr = INVALID_HANDLE_VALUE;
    if (!make_pipe(PIPE_ACCESS_OUTBOUND, GENERIC_READ, stdin_pipe_,
                   child_stdin))
      return false;
    if (!make_pipe(PIPE_ACCESS_INBOUND, GENERIC_WRITE, out_.pipe,
                   child_stdout)) {
      cleanup_start(child_stdin, child_stdout, child_stderr);
      return false;
    }
    if (!make_pipe(PIPE_ACCESS_INBOUND, GENERIC_WRITE, err_.pipe,
                   child_stderr)) {
      cleanup_start(child_stdin, child_stdout, child_stderr);
      return false;
    }
    out_.event = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    err_.event = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    stop_event_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    write_event_ = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (out_.event == nullptr || err_.event == nullptr ||
        stop_event_ == nullptr || write_event_ == nullptr) {
      cleanup_start(child_stdin, child_stdout, child_stderr);
      return false;
    }

    // A job object ties the whole tree to the editor: a .cmd shim starts a
    // real server as its child, and TerminateProcess alone would orphan it.
    job_ = ::CreateJobObjectW(nullptr, nullptr);
    if (job_ != nullptr) {
      JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
      limits.BasicLimitInformation.LimitFlags =
          JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
      if (!::SetInformationJobObject(job_, JobObjectExtendedLimitInformation,
                                     &limits, sizeof(limits))) {
        ::CloseHandle(job_);
        job_ = nullptr;
      }
    }

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = child_stdin;
    si.StartupInfo.hStdOutput = child_stdout;
    si.StartupInfo.hStdError = child_stderr;

    HANDLE inherited[3] = {child_stdin, child_stdout, child_stderr};
    SIZE_T attribute_size = 0;
    ::InitializeProcThreadAttributeList(nullptr, 1, 0, &attribute_size);
    std::vector<unsigned char> attribute_storage(attribute_size);
    auto *attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(
        attribute_storage.data());
    bool attributes_ready =
        ::InitializeProcThreadAttributeList(attributes, 1, 0, &attribute_size);
    if (attributes_ready) {
      si.lpAttributeList = attributes;
      attributes_ready =
          ::UpdateProcThreadAttribute(
              attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited,
              sizeof(inherited), nullptr, nullptr) != FALSE;
    }

    std::wstring command = platform::utf8_to_utf16(options_.command);
    bool batch = is_batch_file(command);
    // The environment block's PATH (if overridden) also decides bare-name
    // resolution, so resolution and the child's getenv agree.
    std::wstring path_storage;
    const std::wstring *path_override = nullptr;
    for (const auto &[name, value] : options_.env) {
      if (name == "PATH") {
        path_storage = platform::utf8_to_utf16(value);
        path_override = &path_storage;
      }
    }
    if (!batch && is_bare_name(command)) {
      const std::wstring resolved = resolve_on_path(command, path_override);
      if (!resolved.empty()) {
        command = resolved;
        batch = is_batch_file(command);
      }
    }
    std::wstring command_line =
        batch ? build_batch_command_line(command, options_.args)
              : build_command_line(command, options_.args);
    std::wstring cwd = platform::utf8_to_utf16(options_.cwd);
    // Outlives the CreateProcessW call below, which copies the block.
    std::vector<wchar_t> environment_block =
        build_environment_block(options_.env);
    LPVOID environment =
        environment_block.empty() ? nullptr : environment_block.data();
    PROCESS_INFORMATION pi{};
    // CREATE_SUSPENDED: the job must own the child before it can spawn
    // anything, or a .cmd shim's grandchild can escape the job in that window.
    const BOOL created =
        attributes_ready &&
        ::CreateProcessW(nullptr, command_line.data(), nullptr, nullptr, TRUE,
                         EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW |
                             CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED,
                         environment, cwd.empty() ? nullptr : cwd.c_str(),
                         &si.StartupInfo, &pi);
    if (attributes_ready)
      ::DeleteProcThreadAttributeList(attributes);

    // The child ends are only needed for inheritance; the parent keeps the
    // server ends.
    ::CloseHandle(child_stdin);
    ::CloseHandle(child_stdout);
    ::CloseHandle(child_stderr);

    if (!created) {
      stop();
      return false;
    }
    process_ = pi.hProcess;
    if (job_ != nullptr && !::AssignProcessToJobObject(job_, process_)) {
      // The editor itself may sit in a job that forbids nesting; fall back
      // to killing only the direct child.
      ::CloseHandle(job_);
      job_ = nullptr;
    }
    // Resume even when assignment failed: the child must run either way.
    (void)::ResumeThread(pi.hThread);
    ::CloseHandle(pi.hThread);
    alive_ = true;
    io_ = std::thread([this] { io_loop(); });
    return true;
  }

  void cleanup_start(HANDLE child_stdin, HANDLE child_stdout,
                     HANDLE child_stderr) {
    if (child_stdin != INVALID_HANDLE_VALUE)
      ::CloseHandle(child_stdin);
    if (child_stdout != INVALID_HANDLE_VALUE)
      ::CloseHandle(child_stdout);
    if (child_stderr != INVALID_HANDLE_VALUE)
      ::CloseHandle(child_stderr);
    close_stream(out_);
    close_stream(err_);
    if (stdin_pipe_ != INVALID_HANDLE_VALUE) {
      ::CloseHandle(stdin_pipe_);
      stdin_pipe_ = INVALID_HANDLE_VALUE;
    }
    if (stop_event_ != nullptr) {
      ::CloseHandle(stop_event_);
      stop_event_ = nullptr;
    }
    if (write_event_ != nullptr) {
      ::CloseHandle(write_event_);
      write_event_ = nullptr;
    }
    if (job_ != nullptr) {
      ::CloseHandle(job_);
      job_ = nullptr;
    }
  }

  // `draining` is the stop path's: it runs after the child is gone and must
  // keep reading until EOF, where the steady state stops issuing reads once
  // stop() is in flight.
  void begin_read(Stream &stream, bool draining = false) {
    // A synchronous completion must not stop the pump: keep reading while
    // data is already buffered, otherwise the child eventually blocks on a
    // full stdout pipe while it should be draining stdin.
    while ((draining || !stopping_) && !stream.eof && !stream.pending &&
           stream.pipe != INVALID_HANDLE_VALUE) {
      ::ResetEvent(stream.event);
      ZeroMemory(&stream.ov, sizeof(stream.ov));
      stream.ov.hEvent = stream.event;
      const BOOL started = ::ReadFile(stream.pipe, stream.buffer.data(),
                                      static_cast<DWORD>(stream.buffer.size()),
                                      nullptr, &stream.ov);
      if (!started) {
        const DWORD error = ::GetLastError();
        if (error == ERROR_IO_PENDING)
          stream.pending = true;
        else
          stream.eof = true; // broken pipe / not connected
        return;
      }
      finish_read(stream);
    }
  }

  void finish_read(Stream &stream) {
    DWORD got = 0;
    if (!::GetOverlappedResult(stream.pipe, &stream.ov, &got, FALSE)) {
      stream.pending = false;
      stream.eof = true;
      return;
    }
    stream.pending = false;
    if (got == 0) {
      stream.eof = true;
      return;
    }
    const std::string_view bytes(stream.buffer.data(), got);
    if (&stream == &out_) {
      if (options_.on_stdout)
        options_.on_stdout(bytes);
    } else if (options_.on_stderr) {
      options_.on_stderr(bytes);
    }
  }

  void cancel_read(Stream &stream) {
    if (!stream.pending)
      return;
    ::CancelIoEx(stream.pipe, &stream.ov);
    DWORD got = 0;
    (void)::GetOverlappedResult(stream.pipe, &stream.ov, &got, TRUE);
    stream.pending = false;
  }

  // Runs on the IO thread once stop() has closed the child and its job. Every
  // write end is gone, so a read can only return bytes the child wrote before
  // exiting, or EOF: waiting for it is what keeps the tail of the output.
  // kDrainMs bounds the wait for a process outside the job that still holds
  // the pipe open.
  void drain_on_stop() {
    Stream *streams[2] = {&out_, &err_};
    for (Stream *stream : streams) {
      begin_read(*stream, true);
      while (stream->pending) {
        if (::WaitForSingleObject(stream->event, kDrainMs) == WAIT_TIMEOUT) {
          cancel_read(*stream);
          stream->eof = true;
          break;
        }
        finish_read(*stream);
        if (stream->eof)
          break;
        begin_read(*stream, true);
      }
    }
  }

  void io_loop() {
    begin_read(out_);
    begin_read(err_);
    for (;;) {
      // stop() latches only after the child and its job are closed; the
      // drain takes what the child wrote, where breaking out at once used to
      // cancel the completed reads and drop it.
      if (stopping_.load()) {
        drain_on_stop();
        break;
      }
      HANDLE waits[3];
      DWORD count = 0;
      int out_index = -1;
      int err_index = -1;
      if (out_.pending) {
        out_index = static_cast<int>(count);
        waits[count++] = out_.event;
      }
      if (err_.pending) {
        err_index = static_cast<int>(count);
        waits[count++] = err_.event;
      }
      waits[count++] = stop_event_;
      const DWORD ready = ::WaitForMultipleObjects(count, waits, FALSE, 100);
      if (ready == WAIT_TIMEOUT) {
        if (out_.eof && err_.eof)
          break;
        continue;
      }
      if (ready == WAIT_FAILED)
        break;
      const int index = static_cast<int>(ready - WAIT_OBJECT_0);
      if (index == static_cast<int>(count) - 1) {
        drain_on_stop();
        break; // stop event
      }
      Stream &stream = index == out_index ? out_ : err_;
      finish_read(stream);
      begin_read(stream);
      if (out_.eof && err_.eof)
        break;
    }
    cancel_read(out_);
    cancel_read(err_);
  }

  Spawn_options options_;
  bool ok_ = false;
  bool stopped_ = false;
  HANDLE process_ = nullptr;
  HANDLE job_ = nullptr;
  HANDLE stdin_pipe_ = INVALID_HANDLE_VALUE;
  Stream out_;
  Stream err_;
  HANDLE stop_event_ = nullptr;
  HANDLE write_event_ = nullptr;
  std::thread io_;
  std::atomic<bool> alive_{false};
  std::atomic<bool> stopping_{false};
  mutable std::mutex state_mtx_;
  int exit_code_ = -1;
  std::mutex write_mtx_;
};

std::unique_ptr<Child> spawn(Spawn_options options) {
  auto child = std::make_unique<Child_win32>(std::move(options));
  if (!child->ok())
    return nullptr;
  return child;
}

} // namespace otter::process

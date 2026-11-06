// Manual large-file editing benchmark (not part of `xmake test`):
//   xmake run bench_edit generate <path> <bytes>
//   xmake run bench_edit run <path>
//
// `generate` writes a deterministic 64-byte-per-line text file of exactly
// <bytes>; `run` opens it (mmap at the app's 1 MiB threshold), performs a
// sweep of single-action edits (backspace, delete, enter, replace, paste,
// two cursors), a structured head / middle / tail insert, an erase, four
// undos and four redos, saves it, reopens the saved file and verifies the
// content by streaming BLAKE3. It prints one CSV line with wall time,
// process CPU (user+sys) and RSS per phase. GPU work lives in the GUI, not
// here.

#include "document/document.h"
#include "editor/editor.h"
#include "file/file.h"
#include "history/blake3.h"
#include "platform/mmap.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX // std::min below must not expand to the windows.h macro
#endif
#include <windows.h>

#include <psapi.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#include <sys/resource.h>
#else
#include <sys/resource.h>
#endif

namespace {

using Clock = std::chrono::steady_clock;
using otter::document::Document;
using otter::editor::Editor;

constexpr std::size_t kLine = 64;
constexpr std::size_t kMmapThreshold = 1ull * 1024 * 1024;
constexpr std::size_t kHeadAt = kLine; // start of line 2

double ms_since(Clock::time_point start) {
  return std::chrono::duration<double, std::milli>(Clock::now() - start)
      .count();
}

struct Cpu {
  double user_ms = 0;
  double sys_ms = 0;
};

Cpu cpu_now() {
  Cpu out;
#ifdef _WIN32
  FILETIME created{}, exited{}, kernel{}, user{};
  if (::GetProcessTimes(::GetCurrentProcess(), &created, &exited, &kernel,
                        &user)) {
    const auto ticks = [](const FILETIME &ft) {
      return (static_cast<std::uint64_t>(ft.dwHighDateTime) << 32) |
             ft.dwLowDateTime;
    };
    out.user_ms = static_cast<double>(ticks(user)) / 10000.0;
    out.sys_ms = static_cast<double>(ticks(kernel)) / 10000.0;
  }
#else
  struct rusage usage{};
  if (::getrusage(RUSAGE_SELF, &usage) == 0) {
    out.user_ms =
        usage.ru_utime.tv_sec * 1000.0 + usage.ru_utime.tv_usec / 1000.0;
    out.sys_ms =
        usage.ru_stime.tv_sec * 1000.0 + usage.ru_stime.tv_usec / 1000.0;
  }
#endif
  return out;
}

std::size_t rss_kb() {
#ifdef __linux__
  std::ifstream in("/proc/self/status");
  std::string line;
  while (std::getline(in, line))
    if (line.rfind("VmRSS:", 0) == 0)
      return static_cast<std::size_t>(
          std::strtoull(line.c_str() + 6, nullptr, 10));
#elif defined(_WIN32)
  PROCESS_MEMORY_COUNTERS info{};
  if (::GetProcessMemoryInfo(::GetCurrentProcess(), &info, sizeof info))
    return static_cast<std::size_t>(info.WorkingSetSize / 1024);
#elif defined(__APPLE__)
  task_vm_info_data_t info{};
  mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
  if (::task_info(mach_task_self(), TASK_VM_INFO,
                  reinterpret_cast<task_info_t>(&info), &count) == KERN_SUCCESS)
    return static_cast<std::size_t>(info.phys_footprint / 1024);
#endif
  return 0;
}

std::string hash_document(const Document &doc) {
  otter::history::Blake3 hasher;
  doc.for_each_span(0, doc.byte_length(),
                    [&](std::size_t, std::string_view chunk) {
                      hasher.update(chunk);
                      return true;
                    });
  return hasher.hex();
}

bool generate_file(const std::string &path, std::uint64_t bytes) {
  std::FILE *out = std::fopen(path.c_str(), "wb");
  if (out == nullptr)
    return false;
  constexpr std::size_t kChunk = 1u << 20;
  std::string buffer(kChunk, '\0');
  std::uint64_t written = 0;
  std::uint64_t line = 0;
  while (written < bytes) {
    std::size_t used = 0;
    while (used + kLine <= buffer.size() && written + used < bytes) {
      char text[kLine];
      std::snprintf(text, sizeof text, "%08llu ",
                    static_cast<unsigned long long>(line++));
      std::memset(text + 9, 'a' + static_cast<int>(line % 26), 54);
      text[63] = '\n';
      std::memcpy(buffer.data() + used, text, kLine);
      used += kLine;
    }
    if (used == 0)
      break;
    // exact-size fixture: the caller passes a multiple of 64
    if (written + used > bytes)
      used = static_cast<std::size_t>(bytes - written);
    if (std::fwrite(buffer.data(), 1, used, out) != used) {
      std::fclose(out);
      return false;
    }
    written += used;
  }
  std::fclose(out);
  return written == bytes;
}

// Open with the same threshold the App uses.
bool open_document(
    const std::string &path, Document &doc,
    std::shared_ptr<const otter::platform::Mapped_file> &mapped) {
  std::error_code ec;
  const auto size = std::filesystem::file_size(path, ec);
  if (ec)
    return false;
  if (size >= kMmapThreshold) {
    auto opened = otter::platform::Mapped_file::open(path);
    if (!opened)
      return false;
    mapped = std::make_shared<const otter::platform::Mapped_file>(
        std::move(*opened));
    doc.open_mapped(mapped);
    return true;
  }
  auto content = otter::file::read_all(path);
  if (!content)
    return false;
  doc.set_text(*content);
  return true;
}

bool save_document(const Document &doc, const std::string &path) {
  auto saved = otter::file::write_atomic_stream(
      path, [&](const otter::file::Sink &sink) -> otter::file::Result<void> {
        otter::file::Result<void> result;
        doc.for_each_span(0, doc.byte_length(),
                          [&](std::size_t offset, std::string_view chunk) {
                            auto written = sink(chunk);
                            if (!written) {
                              result = written;
                              return false;
                            }
                            doc.drop_cache(offset, chunk.size());
                            return true;
                          });
        return result;
      });
  return saved.has_value();
}

struct Phase {
  double wall = 0;
  Cpu cpu;
};

Phase measure(Clock::time_point &start, Cpu &cpu_start) {
  const Cpu cpu_end = cpu_now();
  Phase phase;
  phase.wall = ms_since(start);
  phase.cpu.user_ms = cpu_end.user_ms - cpu_start.user_ms;
  phase.cpu.sys_ms = cpu_end.sys_ms - cpu_start.sys_ms;
  cpu_start = cpu_end; // the next phase starts from here
  return phase;
}

int run(const std::string &path) {
  std::error_code size_ec;
  const auto file_size = std::filesystem::file_size(path, size_ec);
  if (size_ec) {
    std::fprintf(stderr, "cannot stat %s\n", path.c_str());
    return 1;
  }
  const std::size_t original_size = static_cast<std::size_t>(file_size);

  Cpu cpu = cpu_now();
  const Cpu total_start = cpu;
  auto t = Clock::now();
  Document doc;
  std::shared_ptr<const otter::platform::Mapped_file> mapped;
  if (!open_document(path, doc, mapped)) {
    std::fprintf(stderr, "open failed\n");
    return 1;
  }
  const Phase open = measure(t, cpu);

  t = Clock::now();
  const std::string original_hash = hash_document(doc);
  const Phase hash = measure(t, cpu);

  Editor editor(doc);
  t = Clock::now();
  const std::size_t lines = doc.line_count();
  const Phase scan = measure(t, cpu);

  // Wider edit-action sweep: backspace, delete, enter, replace a selection,
  // paste and a two-cursor edit. Each is reversed immediately, so the
  // structured edits below start from the original bytes.
  struct Op_result {
    double wall = 0;
    bool ok = false;
  };
  const auto do_op = [&](auto &&fn) {
    const std::size_t before = doc.byte_length();
    const auto start = Clock::now();
    const bool applied = fn();
    const double wall = ms_since(start);
    const bool undone = applied && editor.undo() && doc.byte_length() == before;
    return Op_result{wall, undone};
  };
  const auto backspace = do_op([&] {
    editor.on_click(128);
    return editor.on_key_action(otter::editor::Key_action::backspace);
  });
  const auto del = do_op([&] {
    editor.on_click(256);
    return editor.on_key_action(otter::editor::Key_action::del);
  });
  const auto enter = do_op([&] {
    editor.on_click(320);
    return editor.on_key_action(otter::editor::Key_action::enter);
  });
  const auto replace = do_op([&] {
    editor.on_click(512);
    editor.on_click(576, /*extend=*/true);
    return editor.on_text_input("REPL000\n");
  });
  const auto paste = do_op([&] {
    editor.on_click(640);
    return editor.paste("PASTE00\n");
  });
  const auto multicursor = do_op([&] {
    editor.on_click(768);
    editor.add_cursor_at(1024);
    return editor.on_text_input("M");
  });
  const bool sweep_exact = hash_document(doc) == original_hash;

  const std::string head_text = "HEAD000\n";
  const std::string mid_text = "MID0000\n";
  const std::string tail_text = "TAIL000\n";

  // head: start of line 2
  t = Clock::now();
  editor.on_click(std::min(kHeadAt, doc.byte_length()));
  editor.on_text_input(head_text);
  const Phase head = measure(t, cpu);

  // middle: a line boundary at half the original file, shifted by the head
  const std::size_t mid_original = (original_size / 2 / kLine) * kLine;
  const std::size_t mid = mid_original + head_text.size();
  t = Clock::now();
  editor.on_click(mid);
  editor.on_text_input(mid_text);
  const Phase middle = measure(t, cpu);

  // tail: append at the end
  t = Clock::now();
  editor.on_click(doc.byte_length());
  editor.on_text_input(tail_text);
  const Phase tail = measure(t, cpu);

  // erase one full original line, after the middle insert
  const std::size_t erase_at =
      mid_original + 100 * kLine + head_text.size() + mid_text.size();
  // The line after the erased one must move up into its place (using the
  // next line, not the cut bytes: periodic fixtures repeat the same line).
  const std::string following =
      doc.text_in_range(erase_at + kLine, erase_at + 2 * kLine);
  t = Clock::now();
  editor.on_click(erase_at);
  editor.on_click(erase_at + kLine, /*extend=*/true);
  const auto cut = editor.cut_selection();
  const Phase erase = measure(t, cpu);
  if (!cut || cut->size() != kLine) {
    std::fprintf(stderr, "erase failed\n");
    return 1;
  }

  t = Clock::now();
  bool undone = true;
  for (int i = 0; i < 4; ++i)
    undone = editor.undo() && undone;
  const Phase undo = measure(t, cpu);
  const bool undo_exact = undone && doc.byte_length() == original_size &&
                          hash_document(doc) == original_hash;

  t = Clock::now();
  bool redone = true;
  for (int i = 0; i < 4; ++i)
    redone = editor.redo() && redone;
  const Phase redo = measure(t, cpu);
  const std::size_t edited_size = doc.byte_length();
  const bool size_ok = edited_size == original_size + head_text.size() +
                                          mid_text.size() + tail_text.size() -
                                          kLine;

  const std::string out = path + ".edited";
  t = Clock::now();
  const bool saved_ok = save_document(doc, out);
  const Phase save = measure(t, cpu);

  // reopen the saved bytes and compare their hash with the edited document
  Cpu reopen_cpu = cpu_now();
  auto rt = Clock::now();
  Document reopened;
  std::shared_ptr<const otter::platform::Mapped_file> reopened_mapped;
  bool verify = false;
  if (saved_ok && open_document(out, reopened, reopened_mapped)) {
    const std::string saved_hash = hash_document(reopened);
    const std::string edited_hash = hash_document(doc);
    const bool same_hash = saved_hash == edited_hash;
    const bool same_size = reopened.byte_length() == edited_size;
    const bool head_ok = reopened.text_in_range(
                             kHeadAt, kHeadAt + head_text.size()) == head_text;
    const bool mid_ok =
        reopened.text_in_range(mid, mid + mid_text.size()) == mid_text;
    const bool tail_ok = reopened.text_in_range(edited_size - tail_text.size(),
                                                edited_size) == tail_text;
    const bool erase_ok =
        reopened.text_in_range(erase_at, erase_at + kLine) == following;
    verify = same_hash && same_size && head_ok && mid_ok && tail_ok && erase_ok;
    if (!verify) {
      const std::string got =
          reopened.text_in_range(erase_at, erase_at + kLine);
      std::fprintf(stderr,
                   "verify: hash=%d size=%d head=%d mid=%d tail=%d erase=%d\n"
                   "  following=%s\n  got=%s\n",
                   same_hash, same_size, head_ok, mid_ok, tail_ok, erase_ok,
                   following.c_str(), got.c_str());
    }
  } else {
    std::fprintf(stderr, "verify: saved=%d reopen failed\n", saved_ok);
  }
  const Phase reopen = measure(rt, reopen_cpu);

  const Cpu total_end = cpu_now();
  const double cpu_total = (total_end.user_ms + total_end.sys_ms) -
                           (total_start.user_ms + total_start.sys_ms);
  const auto phase_cpu = [](const Phase &p) {
    return p.cpu.user_ms + p.cpu.sys_ms;
  };
  std::printf(
      "size=%zu open_ms=%.3f hash_ms=%.3f scan_ms=%.3f lines=%zu "
      "head_ms=%.3f mid_ms=%.3f tail_ms=%.3f erase_ms=%.3f undo_ms=%.3f "
      "redo_ms=%.3f save_ms=%.3f reopen_ms=%.3f cpu_open=%.1f "
      "cpu_hash=%.1f cpu_scan=%.1f cpu_edit=%.1f cpu_save=%.1f "
      "cpu_total=%.1f rss_kb=%zu bs_ms=%.3f bs_ok=%d del_ms=%.3f "
      "del_ok=%d enter_ms=%.3f enter_ok=%d replace_ms=%.3f replace_ok=%d "
      "paste_ms=%.3f paste_ok=%d multicursor_ms=%.3f multicursor_ok=%d "
      "sweep_exact=%d undo_exact=%d size_ok=%d verify=%d\n",
      original_size, open.wall, hash.wall, scan.wall, lines, head.wall,
      middle.wall, tail.wall, erase.wall, undo.wall, redo.wall, save.wall,
      reopen.wall, phase_cpu(open), phase_cpu(hash), phase_cpu(scan),
      phase_cpu(head) + phase_cpu(middle) + phase_cpu(tail) + phase_cpu(erase) +
          phase_cpu(undo) + phase_cpu(redo),
      phase_cpu(save), cpu_total, rss_kb(), backspace.wall,
      backspace.ok ? 1 : 0, del.wall, del.ok ? 1 : 0, enter.wall,
      enter.ok ? 1 : 0, replace.wall, replace.ok ? 1 : 0, paste.wall,
      paste.ok ? 1 : 0, multicursor.wall, multicursor.ok ? 1 : 0,
      sweep_exact ? 1 : 0, undo_exact ? 1 : 0, size_ok ? 1 : 0, verify ? 1 : 0);

  const bool ops_ok = backspace.ok && del.ok && enter.ok && replace.ok &&
                      paste.ok && multicursor.ok;
  std::error_code ec;
  std::filesystem::remove(out, ec);
  return (saved_ok && verify && undo_exact && size_ok && ops_ok && sweep_exact)
             ? 0
             : 2;
}

} // namespace

int main(int argc, char **argv) {
  if (argc < 3) {
    std::fprintf(stderr, "usage: bench_edit generate <path> <bytes>\n"
                         "       bench_edit run <path>\n");
    return 2;
  }
  const std::string mode = argv[1];
  const std::string path = argv[2];
  if (mode == "generate") {
    if (argc < 4)
      return 2;
    const std::uint64_t bytes = std::strtoull(argv[3], nullptr, 10);
    auto t = Clock::now();
    const bool ok = generate_file(path, bytes);
    std::printf("generated=%s bytes=%llu ms=%.3f\n", ok ? "ok" : "failed",
                static_cast<unsigned long long>(bytes), ms_since(t));
    return ok ? 0 : 1;
  }
  if (mode == "run")
    return run(path);
  std::fprintf(stderr, "unknown mode %s\n", mode.c_str());
  return 2;
}

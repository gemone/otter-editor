// Interactive GIT_EDITOR bridge (phase 18, G-K10/D17).
//
// git runs an editor as an external process, so an interactive operation
// (commit, rebase -i, tag -a) cannot be driven by the argv runner alone. One
// editor call owns a session directory:
//
//   <cache>/git-editor/git-edit-<stamp>-<seq>/
//     message.txt  the text the kernel presents to the user
//     request      written by the helper once message.txt is ready
//     done         written by the kernel to accept message.txt
//     exit         written by the kernel with the rejection exit code
//
// The helper script (editor.sh, or editor.cmd on Windows) copies git's file
// into message.txt, writes request, and polls done/exit for up to ten
// minutes. On done it copies message.txt back and exits 0; on exit it exits
// with the recorded code. User text only ever travels through files — no
// user value reaches a shell.
//
// THREAD CONTRACT. request_present()/complete()/sweep_stale_editor_dirs()
// are safe on any thread; a slot's fields are written by the git worker and
// read under the slot mutex. The Client API that creates sessions is
// main-thread only, like the rest of the kernel.

#pragma once

#include "git/command.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>

namespace otter::git {

// Written by the editor worker, read by the caller on the main thread.
// `done` plus `cancelled`/`failed`/`timed_out` are the mutually exclusive
// outcomes; `out`/`err`/`exit_code` carry git's report verbatim. `dir` is
// published before git starts (so the caller can watch for `request`) and
// the directory is removed before `done` is set.
struct Editor_slot {
  std::mutex mutex;
  std::filesystem::path dir;
  bool done = false;
  bool cancelled = false;
  bool timed_out = false;
  bool failed = false;
  std::string error;
  std::string out;
  std::string err;
  int exit_code = -1;
};

struct Editor_request {
  std::uint64_t id = 0;
  std::shared_ptr<Editor_slot> slot;
};

// True once the helper has copied git's file and is waiting for an answer.
// The slot overload reads the published directory under the slot mutex and
// is false while the worker is still setting the session up.
bool request_present(const std::filesystem::path &dir);
bool request_present(const std::shared_ptr<Editor_slot> &slot);

// Answers a pending request. `accept` writes `text` into message.txt and
// then the done marker (message bytes are complete before the helper can
// see them); otherwise an exit marker with code 1 is written. False when the
// session directory is gone or a write failed; never throws.
bool complete(const std::filesystem::path &dir, bool accept,
              std::string text = {});

// Removes session directories under <cache>/git-editor/ older than
// `max_age` (default: one editor deadline plus a minute). Returns how many
// directories were removed; a missing cache or an unreadable directory is
// simply nothing to do. Best-effort — the Client constructor calls it to
// clean up after a crash.
std::size_t sweep_stale_editor_dirs(
    std::chrono::milliseconds max_age =
        k_editor_timeout + std::chrono::minutes(1));

// Kernel-internal session helpers, used by the git client. Nothing outside
// the kernel should build a session by hand.
namespace editor_detail {

// Creates <cache>/git-editor/git-edit-<stamp>-<seq> and returns it, or the
// empty path on failure. The stamp is a steady-clock tick and the sequence
// an in-process counter, so concurrent jobs never share a directory.
std::filesystem::path make_editor_dir(const std::filesystem::path &cache);

// The helper's path inside a session directory (editor.sh on POSIX,
// editor.cmd on Windows).
std::filesystem::path script_path(const std::filesystem::path &dir);

// Writes the platform helper script (0700 on POSIX; CRLF without a BOM on
// Windows). False on a write or chmod failure.
bool write_script(const std::filesystem::path &dir);

// The value for GIT_EDITOR/GIT_SEQUENCE_EDITOR: the script path quoted for
// the platform shell (single quotes on POSIX, double on Windows).
std::string editor_env_value(const std::filesystem::path &script);

// remove_all without throwing; an empty path is a no-op.
void remove_dir_quiet(const std::filesystem::path &dir);

} // namespace editor_detail

} // namespace otter::git

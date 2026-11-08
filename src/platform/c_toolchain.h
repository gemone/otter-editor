// The C toolchain probe + shared-library build (spec §2 / ruling 12):
// runtime grammar loading compiles a grammar checkout into
// cache_dir()/grammars/<name><ext> by running the host C compiler as a
// child process (the src/process spawn). cl.exe is deliberately absent —
// ruling 12 removes MSVC from the grammar path (MSVC environment setup is
// a phase-13 concern).
//
// One implementation per platform (posix/ and win32/), chosen at build
// time.

#pragma once

#include "platform/config.h"

#include <filesystem>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace otter::platform {

// The probe outcome: the resolved program to invoke and which option
// dialect it speaks. clang_cl = true means MSVC-style options
// (/LD /Fe /I); anything else takes the GNU driver style (-shared -fPIC).
struct C_compiler {
  std::string program; // absolute (PATH-resolved) or a caller-supplied path
  bool clang_cl = false;

  bool found() const { return !program.empty(); }
};

// Probes for a C compiler (ruling 12): $CC first — a set-but-unresolvable
// $CC is a configuration error and is reported, not skipped. With CC
// unset (or empty), the fallback chain is cc (POSIX only) → clang → gcc
// → clang-cl. Nothing found is an error naming the remedy (install
// clang).
[[nodiscard]] Result<C_compiler> find_c_compiler();

// Compiles `sources` into the shared library `out_path`. Output and error
// text is captured; a child still running after 60 s is killed and
// reported as a timeout. include_dirs feed -I (GNU) / /I (clang-cl).
//
// The library is published by renaming a per-process temp file: an
// interrupted compile never leaves a dated partial library at `out_path`
// (an mtime cache would then accept it forever). A signalled `stop` kills
// the child and returns a cancelled error, so a shutdown cannot wait out
// the whole 60 s budget.
[[nodiscard]] Result<void>
compile_shared_lib(const std::filesystem::path &out_path,
                   const std::vector<std::filesystem::path> &sources,
                   const std::vector<std::filesystem::path> &include_dirs,
                   std::stop_token stop = {});

// ".so" (Linux), ".dylib" (macOS), ".dll" (Windows) — the cache file name
// suffix under cache_dir()/grammars/.
std::string_view shared_lib_ext();

// which/where semantics: the first PATH directory carrying an executable
// file of that name. A program containing a slash is taken as a path
// (resolved as given, cwd-relative for relative ones). nullopt when not
// found.
std::optional<std::filesystem::path> find_on_path(std::string_view program);

} // namespace otter::platform

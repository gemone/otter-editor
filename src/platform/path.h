// Path helpers that must not pretend the platforms are the same.
//
// long_path: Windows refuses paths past MAX_PATH unless they carry the
// \\?\ prefix (or the process is long-path aware); every DIRECT Win32 call
// site runs its path through this first. std::filesystem's own functions
// already handle long paths, so they do not. POSIX is the identity.
//
// normalize_for_comparison: the key form for deduplication (recent files,
// workspace lists). It resolves symlinks and, on Windows, folds case —
// there the same file has many spellings. It costs system calls, so it
// belongs on open/record paths, never in a per-frame cache lookup (that one
// uses lexically_normal plus case folding only).

#pragma once

#include <filesystem>

namespace otter::platform {

std::filesystem::path long_path(const std::filesystem::path &path);
std::filesystem::path normalize_for_comparison(const std::filesystem::path &path);

} // namespace otter::platform

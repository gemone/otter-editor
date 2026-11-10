// File operations behind the tree panel's commands: create, rename, remove
// and copy. Same contract as file.h — std::expected results, OS errors in
// Error.system_error, nothing thrown across the boundary. The UI prints
// file::message(error) on the status bar, so no caller needs a dialog.
//
// Deliberate limits (phase 13): remove_directory never recurses and
// copy_file copies FILES only — a directory source is rejected rather than
// walked, so an accidental copy of a huge tree cannot freeze the UI.

#pragma once

#include <string>

#include "file/file.h"

namespace otter::file {

// Create an empty file. Refuses to overwrite (already_exists).
[[nodiscard]] Result<void> create_file(const std::string &path);

// Create ONE directory; the parent must already exist (create_failed
// otherwise). already_exists when the name is taken.
[[nodiscard]] Result<void> create_directory(const std::string &path);

// Rename or move a file/directory. Refuses to overwrite an existing
// destination (already_exists); not_found when the source is missing.
[[nodiscard]] Result<void> rename(const std::string &old_path,
                                  const std::string &new_path);

// Remove a regular file (or a symlink). A directory is rejected with
// not_a_file so the caller can pick remove_directory instead.
[[nodiscard]] Result<void> remove_file(const std::string &path);

// Remove an EMPTY directory only. A non-empty directory is not_empty —
// there is no recursive delete in this phase.
[[nodiscard]] Result<void> remove_directory(const std::string &path);

// Copy one file, refusing to overwrite. A directory source is rejected with
// not_a_file and the detail "directories cannot be copied".
[[nodiscard]] Result<void> copy_file(const std::string &source,
                                     const std::string &destination);

} // namespace otter::file

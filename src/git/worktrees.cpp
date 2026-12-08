#include "git/worktrees.h"

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX // windows.h's min/max macros break std::min/std::max call sites
#endif
#include <windows.h>
#endif

namespace otter::git {

namespace {

using sv = std::string_view;

// Git reports paths as UTF-8 bytes. On Windows the narrow path constructor
// would decode them through the ANSI code page, so build from bytes instead.
std::filesystem::path path_from_git(sv raw) {
  std::u8string bytes;
  bytes.assign(reinterpret_cast<const char8_t *>(raw.data()), raw.size());
  return std::filesystem::path(bytes);
}

// One record under construction. Porcelain emits the fields in a fixed
// order, but the parser reads them independently so an unknown or a future
// label can never shift the record.
struct Record {
  std::filesystem::path path;
  std::string branch;
  std::string commit_hash;
  std::string lock_reason;
  bool has_fields = false;
  bool has_head = false;
  bool locked = false;
  bool prunable = false;
  bool bare = false;
};

void consume_field(Record &record, sv label, sv value) {
  record.has_fields = true;
  if (label == "worktree") {
    record.path = path_from_git(value);
  } else if (label == "HEAD") {
    record.commit_hash.assign(value.data(), value.size());
    record.has_head = true;
  } else if (label == "branch") {
    constexpr sv prefix = "refs/heads/";
    if (value.starts_with(prefix)) {
      record.branch.assign(value.data() + prefix.size(),
                           value.size() - prefix.size());
    }
  } else if (label == "locked") {
    record.locked = true;
    record.lock_reason.assign(value.data(), value.size());
  } else if (label == "prunable") {
    record.prunable = true;
  } else if (label == "bare") {
    record.bare = true;
  }
  // `detached` and unknown labels need no state: an absent branch is
  // already the detached shape.
}

bool commit_record(Record &record, std::vector<Worktree_info> &entries,
                   bool &main_assigned) {
  if (!record.has_fields)
    return true; // the empty tail after the final record terminator
  if (record.bare) {
    // A bare repository has no checkout to manage; skip it before the HEAD
    // requirement would reject an otherwise valid listing.
    record = Record{};
    return true;
  }
  if (!record.has_head)
    return false;

  Worktree_info info;
  info.path = std::move(record.path);
  info.branch = std::move(record.branch);
  info.commit_hash = std::move(record.commit_hash);
  info.is_locked = record.locked;
  info.is_prunable = record.prunable;
  info.lock_reason = std::move(record.lock_reason);
  if (!main_assigned) {
    info.is_main = true;
    main_assigned = true;
  }
  entries.push_back(std::move(info));
  record = Record{};
  return true;
}

// One field token in either framing: split the label at the FIRST space, so
// a path or a lock reason may itself contain spaces.
void consume_token(Record &record, std::vector<Worktree_info> &entries,
                   bool &main_assigned, sv token, bool &ok) {
  if (token.empty()) {
    ok = commit_record(record, entries, main_assigned);
    return;
  }
  sv label = token;
  sv value;
  const std::size_t space = token.find(' ');
  if (space != sv::npos) {
    label = token.substr(0, space);
    value = token.substr(space + 1);
  }
  consume_field(record, label, value);
}

} // namespace

Worktrees_result parse_worktrees(sv raw) {
  std::vector<Worktree_info> entries;
  bool main_assigned = false;
  bool ok = true;

  if (raw.find('\0') != sv::npos) {
    // -z framing: fields are NUL-terminated tokens and an empty token ends
    // a record. A missing final terminator still yields the last field.
    Record record;
    std::size_t pos = 0;
    while (ok && pos < raw.size()) {
      const std::size_t nul = raw.find('\0', pos);
      const sv token =
          nul == sv::npos ? raw.substr(pos) : raw.substr(pos, nul - pos);
      consume_token(record, entries, main_assigned, token, ok);
      if (nul == sv::npos)
        break;
      pos = nul + 1;
    }
    if (ok)
      ok = commit_record(record, entries, main_assigned);
  } else {
    // Line framing: fields are lines and a blank line ends a record. CRLF
    // is stripped; a missing final newline still yields the last field.
    Record record;
    std::size_t pos = 0;
    while (ok && pos < raw.size()) {
      const std::size_t newline = raw.find('\n', pos);
      sv token =
          newline == sv::npos ? raw.substr(pos) : raw.substr(pos, newline - pos);
      if (!token.empty() && token.back() == '\r')
        token.remove_suffix(1);
      consume_token(record, entries, main_assigned, token, ok);
      if (newline == sv::npos)
        break;
      pos = newline + 1;
    }
    if (ok)
      ok = commit_record(record, entries, main_assigned);
  }

  if (!ok)
    return Worktrees_result{std::nullopt, "worktree: record without HEAD"};
  return Worktrees_result{std::move(entries), {}};
}

namespace {

#ifdef _WIN32

// GetLongPathNameW only answers for a path that exists. Expand the longest
// existing prefix and keep the rest verbatim: a worktree path may name a
// directory that `worktree add` will create.
std::filesystem::path expand_existing_prefix(std::filesystem::path path) {
  std::filesystem::path tail;
  std::error_code ec;
  std::filesystem::path existing = std::move(path);
  while (!existing.empty() && !std::filesystem::exists(existing, ec)) {
    const std::filesystem::path name = existing.filename();
    tail = tail.empty() ? name : name / tail;
    existing = existing.parent_path();
  }
  if (existing.empty())
    return std::move(tail);

  std::vector<wchar_t> buffer(32768);
  const DWORD length =
      ::GetLongPathNameW(existing.wstring().c_str(), buffer.data(),
                         static_cast<DWORD>(buffer.size()));
  if (length != 0 && length < buffer.size())
    existing = std::filesystem::path(std::wstring(buffer.data(), length));
  return tail.empty() ? existing : existing / tail;
}

#endif

} // namespace

std::filesystem::path canonical_worktree_path(
    const std::filesystem::path &path) {
  std::error_code ec;
  std::filesystem::path canonical =
      std::filesystem::weakly_canonical(path, ec);
  if (ec)
    canonical = path.lexically_normal();
#ifdef _WIN32
  canonical = expand_existing_prefix(std::move(canonical));
  std::wstring text = canonical.wstring();
  for (wchar_t &ch : text) {
    if (ch >= L'A' && ch <= L'Z')
      ch = static_cast<wchar_t>(ch - L'A' + L'a');
  }
  return std::filesystem::path(std::move(text));
#else
  return canonical;
#endif
}

bool path_is_within(const std::filesystem::path &child,
                    const std::filesystem::path &parent) {
  if (parent.empty())
    return false;
  auto parent_part = parent.begin();
  auto child_part = child.begin();
  for (; parent_part != parent.end(); ++parent_part, ++child_part) {
    if (child_part == child.end())
      return false;
    if (child_part->generic_string() != parent_part->generic_string())
      return false;
  }
  return true; // equality counts: a root is within itself
}

} // namespace otter::git

#include "git/log.h"

#include <charconv>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace otter::git {

namespace {

using sv = std::string_view;

void assign(std::string &target, sv source) {
  if (source.empty()) {
    target.clear();
    return;
  }
  target.assign(source.data(), source.size());
}

// Splits on NUL the way `-z` frames its output: a single trailing NUL
// terminates the last field and does NOT add an empty chunk, while an empty
// field between two separators (an empty subject, say) survives as an empty
// chunk. This is the exact framing recorded by the fixtures below.
std::vector<sv> split_nul(sv raw) {
  std::vector<sv> chunks;
  std::size_t pos = 0;
  while (pos < raw.size()) {
    const std::size_t nul = raw.find('\0', pos);
    const std::size_t end = nul == sv::npos ? raw.size() : nul;
    chunks.push_back(raw.substr(pos, end - pos));
    pos = nul == sv::npos ? raw.size() : nul + 1;
  }
  return chunks;
}

// %at is unix seconds: digits only, full consumption, no formatted date.
bool parse_author_time(sv text, std::int64_t &out) {
  if (text.empty())
    return false;
  const auto [end, error] =
      std::from_chars(text.data(), text.data() + text.size(), out);
  return error == std::errc() && end == text.data() + text.size();
}

// Reads one six-field summary starting at `base` (caller checked the size).
// Returns an empty string on success, otherwise a short reason without the
// caller's prefix. Author, email and subject may be empty; the object ids
// and the commit time may not.
std::string read_entry(const std::vector<sv> &chunks, std::size_t base,
                       Log_entry &entry) {
  const sv oid = chunks[base];
  const sv short_oid = chunks[base + 1];
  if (oid.empty() || short_oid.empty())
    return "empty object id";
  std::int64_t author_time = 0;
  if (!parse_author_time(chunks[base + 4], author_time))
    return "malformed commit time";

  assign(entry.oid, oid);
  assign(entry.short_oid, short_oid);
  assign(entry.author, chunks[base + 2]);
  assign(entry.email, chunks[base + 3]);
  entry.author_time = author_time;
  assign(entry.subject, chunks[base + 5]);
  return {};
}

Show_result show_failure(sv what) {
  return Show_result{std::nullopt, "show: " + std::string(what)};
}

} // namespace

Log_result parse_log(sv raw) {
  const std::vector<sv> chunks = split_nul(raw);
  if (chunks.size() % 6 != 0) {
    return Log_result{std::nullopt, "log: incomplete record (" +
                                        std::to_string(chunks.size()) +
                                        " fields)"};
  }

  std::vector<Log_entry> entries;
  entries.reserve(chunks.size() / 6);
  for (std::size_t i = 0; i < chunks.size(); i += 6) {
    Log_entry entry;
    std::string reason = read_entry(chunks, i, entry);
    if (!reason.empty()) {
      return Log_result{std::nullopt,
                        "log: record " + std::to_string(i / 6) + ": " + reason};
    }
    entries.push_back(std::move(entry));
  }
  return Log_result{std::move(entries), {}};
}

Show_result parse_show(sv header_and_files, sv patch) {
  std::vector<sv> chunks = split_nul(header_and_files);
  if (chunks.size() < 6)
    return show_failure("incomplete header");

  Commit_detail detail;
  std::string reason = read_entry(chunks, 0, detail.entry);
  if (!reason.empty())
    return show_failure(reason);

  // The diff section begins with one '\n' attached to the first status
  // token; git never emits it as its own NUL chunk, but tolerate that shape
  // too. An empty diff normally ends after the sixth field; a merge commit
  // (which shows no combined diff by default) emits one empty chunk as the
  // empty diff's -z terminator, so accept that trailing chunk as no files.
  std::size_t i = 6;
  if (i < chunks.size()) {
    if (chunks[i].empty()) {
      if (i + 1 == chunks.size())
        i = chunks.size();
      // An empty chunk followed by more data is a malformed status token;
      // the loop below rejects it rather than skipping it silently.
    } else if (chunks[i].front() == '\n') {
      sv first = chunks[i];
      first.remove_prefix(1);
      if (first.empty())
        ++i; // standalone separator chunk
      else
        chunks[i] = first;
    }
  }

  for (; i < chunks.size(); ++i) {
    const sv token = chunks[i];
    if (token.empty())
      return show_failure("empty change token");

    Change change = Change::none;
    switch (token[0]) {
    case 'A':
      change = Change::added;
      break;
    case 'M':
      change = Change::modified;
      break;
    case 'D':
      change = Change::deleted;
      break;
    case 'R':
      change = Change::renamed;
      break;
    case 'C':
      change = Change::copied;
      break;
    case 'T':
      change = Change::type_changed;
      break;
    case 'U':
      change = Change::unmerged;
      break;
    default:
      return show_failure("unknown change letter");
    }

    Changed_file file;
    file.change = change;
    if (token[0] == 'R' || token[0] == 'C') {
      // The score suffix is ignored; a record without both paths is a
      // truncated triple, not a one-path change.
      if (i + 2 >= chunks.size())
        return show_failure("truncated rename/copy record");
      const sv orig = chunks[++i];
      const sv path = chunks[++i];
      if (orig.empty() || path.empty())
        return show_failure("empty rename/copy path");
      assign(file.orig_path, orig);
      assign(file.path, path);
    } else {
      if (i + 1 >= chunks.size())
        return show_failure("missing path");
      const sv path = chunks[++i];
      if (path.empty())
        return show_failure("empty path");
      assign(file.path, path);
    }
    detail.files.push_back(std::move(file));
  }

  detail.patch.assign(patch);
  return Show_result{std::move(detail), {}};
}

} // namespace otter::git

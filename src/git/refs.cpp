#include "git/refs.h"

#include <cstddef>
#include <string>
#include <string_view>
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

// Splits one newline-framed record on NUL, keeping a trailing empty field.
// The branch format puts a NUL between every pair of fields, so an empty
// upstream is an empty chunk between two NULs and must still count as its
// fourth field.
std::vector<sv> split_fields(sv line) {
  std::vector<sv> fields;
  std::size_t pos = 0;
  for (;;) {
    const std::size_t nul = line.find('\0', pos);
    if (nul == sv::npos) {
      fields.push_back(line.substr(pos));
      return fields;
    }
    fields.push_back(line.substr(pos, nul - pos));
    pos = nul + 1;
    if (pos == line.size()) {
      fields.push_back(sv{});
      return fields;
    }
  }
}

// Splits on NUL the way `-z` frames its output: a single trailing NUL
// terminates the last field and does NOT add an empty chunk, while an empty
// field between two separators survives (an empty stash message).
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

// One newline-framed line: drop the terminator and a CRLF's carriage return.
sv strip_line(sv line) {
  if (!line.empty() && line.back() == '\r')
    line.remove_suffix(1);
  return line;
}

bool is_branch_ref(sv refname) {
  return refname.starts_with("refs/heads/") ||
         refname.starts_with("refs/remotes/");
}

} // namespace

Branches_result parse_branches(sv raw) {
  std::vector<Branch_entry> entries;
  std::size_t index = 0;
  std::size_t pos = 0;
  while (pos < raw.size()) {
    const std::size_t newline = raw.find('\n', pos);
    const std::size_t end = newline == sv::npos ? raw.size() : newline;
    const sv line = strip_line(raw.substr(pos, end - pos));
    pos = newline == sv::npos ? raw.size() : newline + 1;
    if (line.empty())
      continue; // the final newline's empty tail, never a record

    const std::vector<sv> fields = split_fields(line);
    if (fields.size() != 5) {
      return Branches_result{
          std::nullopt,
          "branch: record " + std::to_string(index) + ": expected 5 fields (" +
              std::to_string(fields.size()) + ")"};
    }
    const sv refname = fields[0];
    const bool is_remote = refname.starts_with("refs/remotes/");
    // A detached HEAD's pseudo row ("(HEAD detached at <oid>)") and the
    // remote HEAD symref are listings, not branches the caller can act on.
    if (!is_branch_ref(refname) || (is_remote && refname.ends_with("/HEAD"))) {
      ++index;
      continue;
    }

    Branch_entry entry;
    assign(entry.name, refname);
    assign(entry.short_name, fields[1]);
    entry.is_head = fields[2] == "*";
    assign(entry.upstream, fields[3]);
    assign(entry.oid, fields[4]);
    entry.is_remote = is_remote;
    entries.push_back(std::move(entry));
    ++index;
  }
  return Branches_result{std::move(entries), {}};
}

Remotes_result parse_remotes(sv raw) {
  struct Tracked {
    Remote_entry entry;
    bool fetched = false;
  };
  std::vector<Tracked> tracked;
  std::size_t index = 0;
  std::size_t pos = 0;
  while (pos < raw.size()) {
    const std::size_t newline = raw.find('\n', pos);
    const std::size_t end = newline == sv::npos ? raw.size() : newline;
    const sv line = strip_line(raw.substr(pos, end - pos));
    pos = newline == sv::npos ? raw.size() : newline + 1;
    if (line.empty())
      continue;

    const std::size_t tab = line.find('\t');
    if (tab == sv::npos) {
      return Remotes_result{std::nullopt, "remote: record " +
                                               std::to_string(index) +
                                               ": missing tab"};
    }
    const sv name = line.substr(0, tab);
    if (name.empty()) {
      return Remotes_result{std::nullopt, "remote: record " +
                                               std::to_string(index) +
                                               ": empty name"};
    }
    sv rest = line.substr(tab + 1);

    bool fetch = false;
    if (rest.ends_with(" (fetch)")) {
      fetch = true;
      rest.remove_suffix(8);
    } else if (rest.ends_with(" (push)")) {
      rest.remove_suffix(7);
    } else {
      return Remotes_result{std::nullopt, "remote: record " +
                                               std::to_string(index) +
                                               ": missing role suffix"};
    }

    // Dedup by name in first-seen order; the fetch URL always wins and the
    // push URL is only the fallback.
    bool merged = false;
    for (Tracked &candidate : tracked) {
      if (sv(candidate.entry.name) != name)
        continue;
      if (fetch) {
        assign(candidate.entry.fetch_url, rest);
        candidate.fetched = true;
      } else if (!candidate.fetched) {
        assign(candidate.entry.fetch_url, rest);
      }
      merged = true;
      break;
    }
    if (!merged) {
      Tracked item;
      assign(item.entry.name, name);
      assign(item.entry.fetch_url, rest);
      item.fetched = fetch;
      tracked.push_back(std::move(item));
    }
    ++index;
  }

  std::vector<Remote_entry> entries;
  entries.reserve(tracked.size());
  for (Tracked &item : tracked)
    entries.push_back(std::move(item.entry));
  return Remotes_result{std::move(entries), {}};
}

Stashes_result parse_stashes(sv raw) {
  const std::vector<sv> chunks = split_nul(raw);
  if (chunks.size() % 3 != 0) {
    return Stashes_result{std::nullopt,
                          "stash: incomplete record (" +
                              std::to_string(chunks.size()) + " fields)"};
  }

  std::vector<Stash_entry> entries;
  entries.reserve(chunks.size() / 3);
  for (std::size_t i = 0; i < chunks.size(); i += 3) {
    const sv ref = chunks[i];
    if (!ref.starts_with("stash@{")) {
      return Stashes_result{std::nullopt, "stash: record " +
                                              std::to_string(i / 3) +
                                              ": invalid ref"};
    }
    Stash_entry entry;
    assign(entry.ref, ref);
    assign(entry.message, chunks[i + 1]);
    assign(entry.date, chunks[i + 2]);
    entries.push_back(std::move(entry));
  }
  return Stashes_result{std::move(entries), {}};
}

Tags_result parse_tags(sv raw) {
  std::vector<Tag_entry> entries;
  std::size_t index = 0;
  std::size_t pos = 0;
  while (pos < raw.size()) {
    const std::size_t newline = raw.find('\n', pos);
    const std::size_t end = newline == sv::npos ? raw.size() : newline;
    const sv line = strip_line(raw.substr(pos, end - pos));
    pos = newline == sv::npos ? raw.size() : newline + 1;
    if (line.empty())
      continue;

    const std::vector<sv> fields = split_fields(line);
    if (fields.size() != 2) {
      return Tags_result{std::nullopt, "tag: record " + std::to_string(index) +
                                           ": expected 2 fields (" +
                                           std::to_string(fields.size()) +
                                           ")"};
    }
    Tag_entry entry;
    assign(entry.name, fields[0]);
    assign(entry.short_oid, fields[1]);
    entries.push_back(std::move(entry));
    ++index;
  }
  return Tags_result{std::move(entries), {}};
}

} // namespace otter::git

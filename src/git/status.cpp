#include "git/status.h"

#include <charconv>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace otter::git {

namespace {

using sv = std::string_view;

Status_result failure(std::size_t record, sv what) {
  return Status_result{std::nullopt, "status: record " + std::to_string(record) +
                                          ": " + std::string(what)};
}

// The XY letters. '.' and ' ' are the same "unchanged" side; U appears only
// in unmerged records and also raises the flag. Unknown letters are errors.
std::optional<Change> map_letter(char letter) {
  switch (letter) {
  case '.':
  case ' ':
    return Change::none;
  case 'M':
    return Change::modified;
  case 'A':
    return Change::added;
  case 'D':
    return Change::deleted;
  case 'R':
    return Change::renamed;
  case 'C':
    return Change::copied;
  case 'T':
    return Change::type_changed;
  case 'U':
    return Change::unmerged;
  }
  return std::nullopt;
}

// Takes the next space-delimited fixed field. The separator must be present:
// a record whose remaining fields are missing is malformed, not a path.
bool take_token(sv &rest, sv &token) {
  const std::size_t space = rest.find(' ');
  if (space == sv::npos)
    return false;
  token = rest.substr(0, space);
  rest.remove_prefix(space + 1);
  return true;
}

bool take_tokens(sv &rest, int count) {
  for (int i = 0; i < count; ++i) {
    sv token;
    if (!take_token(rest, token))
      return false;
  }
  return true;
}

// A strict non-negative decimal: digits only, full consumption, no overflow.
bool parse_digits(sv text, int &out) {
  if (text.empty())
    return false;
  for (const char c : text) {
    if (c < '0' || c > '9')
      return false;
  }
  const auto [end, error] =
      std::from_chars(text.data(), text.data() + text.size(), out);
  return error == std::errc() && end == text.data() + text.size();
}

// `branch.ab` is exactly `+<ahead> -<behind>`; anything else is malformed.
bool parse_ahead_behind(sv value, int &ahead, int &behind) {
  if (value.size() < 5 || value[0] != '+') // shortest: "+0 -0"
    return false;
  const std::size_t space = value.find(' ');
  if (space == sv::npos || space < 2)
    return false;
  if (!parse_digits(value.substr(1, space - 1), ahead))
    return false;
  const sv rest = value.substr(space + 1);
  if (rest.size() < 2 || rest[0] != '-')
    return false;
  return parse_digits(rest.substr(1), behind);
}

bool all_zeros(sv value) {
  if (value.size() != 40 && value.size() != 64)
    return false;
  return value.find_first_not_of('0') == sv::npos;
}

void assign(std::string &target, sv source) {
  if (source.empty()) {
    target.clear();
    return;
  }
  target.assign(source.data(), source.size());
}

// XY is always exactly two letters. The remaining fixed-field counts per
// record type (consumed after this):
//   1: 6 more  (7 tokens before the path)
//   2: 7 more  (8 tokens before the path, last is <X><score>)
//   u: 8 more  (9 tokens before the path)
bool take_xy(sv &rest, sv &xy) {
  return take_token(rest, xy) && xy.size() == 2;
}

} // namespace

Status_result parse_status(sv porcelain) {
  // -z terminates every record with NUL; a final record may lack one. Empty
  // chunks are skipped as records, but a type-2 source path is consumed from
  // the raw next chunk so an empty source is caught rather than skipped.
  std::vector<sv> chunks;
  std::size_t pos = 0;
  while (pos < porcelain.size()) {
    const std::size_t nul = porcelain.find('\0', pos);
    const std::size_t end = nul == sv::npos ? porcelain.size() : nul;
    chunks.push_back(porcelain.substr(pos, end - pos));
    pos = nul == sv::npos ? porcelain.size() : nul + 1;
  }

  Repo_status status;
  std::size_t record = 0;
  for (std::size_t i = 0; i < chunks.size(); ++i) {
    const sv chunk = chunks[i];
    if (chunk.empty())
      continue;
    ++record;

    const char type = chunk[0];
    if (type == '#') {
      if (chunk.size() < 2 || chunk[1] != ' ')
        return failure(record, "malformed header");
      const sv body = chunk.substr(2);
      const std::size_t space = body.find(' ');
      const sv key = space == sv::npos ? body : body.substr(0, space);
      const sv value = space == sv::npos ? sv{} : body.substr(space + 1);

      // A known branch header without a value is truncated/crafted output,
      // not an empty state: an empty oid would misreport a committed repo
      // as unborn, and a missing head is self-contradictory.
      if (space == sv::npos &&
          (key == "branch.oid" || key == "branch.head" ||
           key == "branch.upstream" || key == "branch.ab"))
        return failure(record, "malformed header value");

      if (key == "branch.oid") {
        // An unborn branch has no commit oid: "(initial)" or an all-zero oid.
        if (value == "(initial)" || all_zeros(value))
          status.branch.oid.clear();
        else
          assign(status.branch.oid, value);
      } else if (key == "branch.head") {
        if (value == "(detached)") {
          status.branch.detached = true;
          status.branch.head.clear();
          // A detached head has no upstream and no divergence: a crafted
          // ordering must not leave the model contradicting itself.
          status.branch.upstream.clear();
          status.branch.ahead = 0;
          status.branch.behind = 0;
        } else {
          status.branch.detached = false;
          assign(status.branch.head, value);
        }
      } else if (key == "branch.upstream") {
        assign(status.branch.upstream, value);
      } else if (key == "branch.ab") {
        int ahead = 0;
        int behind = 0;
        if (!parse_ahead_behind(value, ahead, behind))
          return failure(record, "malformed branch.ab");
        status.branch.ahead = ahead;
        status.branch.behind = behind;
      }
      // Unknown keys are ignored; repeated keys are last-wins.
      continue;
    }

    if (type != '1' && type != '2' && type != 'u' && type != '?' &&
        type != '!')
      return failure(record, "unknown record type");
    if (chunk.size() < 2 || chunk[1] != ' ')
      return failure(record, "malformed record");

    sv rest = chunk.substr(2);
    if (type == '1') {
      sv xy;
      if (!take_xy(rest, xy))
        return failure(record, "malformed XY field");
      if (!take_tokens(rest, 6))
        return failure(record, "missing ordinary fields");
      if (rest.empty())
        return failure(record, "empty path");
      const std::optional<Change> index = map_letter(xy[0]);
      const std::optional<Change> worktree = map_letter(xy[1]);
      if (!index || !worktree)
        return failure(record, "unknown change letter");

      File_status file;
      file.index = *index;
      file.worktree = *worktree;
      file.unmerged =
          file.index == Change::unmerged || file.worktree == Change::unmerged;
      file.raw_x = xy[0];
      file.raw_y = xy[1];
      assign(file.path, rest);
      status.files.push_back(std::move(file));
      continue;
    }

    if (type == '2') {
      sv xy;
      if (!take_xy(rest, xy))
        return failure(record, "malformed XY field");
      if (xy[0] != 'R' && xy[0] != 'C')
        return failure(record, "rename/copy record without R or C");
      if (!take_tokens(rest, 7))
        return failure(record, "missing rename fields");
      if (rest.empty())
        return failure(record, "empty path");
      // The source path is the next raw chunk, never a field of this one; it
      // is consumed here so a leading '#'/'1' in a file name is not dispatched.
      if (i + 1 >= chunks.size() || chunks[i + 1].empty())
        return failure(record, "missing rename source");
      const sv orig = chunks[++i];

      const std::optional<Change> index = map_letter(xy[0]);
      const std::optional<Change> worktree = map_letter(xy[1]);
      if (!index || !worktree)
        return failure(record, "unknown change letter");

      File_status file;
      file.index = *index;
      file.worktree = *worktree;
      file.unmerged =
          file.index == Change::unmerged || file.worktree == Change::unmerged;
      file.raw_x = xy[0];
      file.raw_y = xy[1];
      assign(file.path, rest);
      assign(file.orig_path, orig);
      status.files.push_back(std::move(file));
      continue;
    }

    if (type == 'u') {
      sv xy;
      if (!take_xy(rest, xy))
        return failure(record, "malformed XY field");
      if (!take_tokens(rest, 8))
        return failure(record, "missing unmerged fields");
      if (rest.empty())
        return failure(record, "empty path");
      const std::optional<Change> index = map_letter(xy[0]);
      const std::optional<Change> worktree = map_letter(xy[1]);
      if (!index || !worktree)
        return failure(record, "unknown change letter");

      File_status file;
      file.index = *index;
      file.worktree = *worktree;
      file.unmerged = true; // u records are unmerged unconditionally
      file.raw_x = xy[0];
      file.raw_y = xy[1];
      assign(file.path, rest);
      status.files.push_back(std::move(file));
      continue;
    }

    if (type == '?' || type == '!') {
      // The path is the rest of the chunk; a trailing '/' from -unormal is
      // data and is preserved.
      if (rest.empty())
        return failure(record, "empty path");
      File_status file;
      if (type == '?') {
        file.index = Change::none;
        file.worktree = Change::untracked;
        file.raw_x = ' ';
        file.raw_y = '?';
      } else {
        file.index = Change::none;
        file.worktree = Change::ignored;
        file.raw_x = ' ';
        file.raw_y = '!';
      }
      assign(file.path, rest);
      status.files.push_back(std::move(file));
      continue;
    }
  }

  if (record == 0)
    return Status_result{std::nullopt, "status: empty input"};
  return Status_result{std::move(status), {}};
}

} // namespace otter::git

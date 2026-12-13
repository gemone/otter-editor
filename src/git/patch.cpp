#include "git/patch.h"

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace otter::git {

namespace {

using sv = std::string_view;

Diff_result failure(std::string_view why) {
  return Diff_result{std::nullopt, "diff: " + std::string(why)};
}

// Splits on '\n' only: '\r' stays line data so a CRLF body keeps its bytes.
// A trailing '\n' terminates the last line and never adds an empty one.
std::vector<sv> split_lines(sv raw) {
  std::vector<sv> lines;
  std::size_t pos = 0;
  while (pos < raw.size()) {
    const std::size_t nl = raw.find('\n', pos);
    const std::size_t end = nl == sv::npos ? raw.size() : nl;
    lines.push_back(raw.substr(pos, end - pos));
    pos = nl == sv::npos ? raw.size() : nl + 1;
  }
  return lines;
}

bool parse_number(sv text, std::size_t &pos, std::int64_t &out) {
  const std::size_t start = pos;
  while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9')
    ++pos;
  if (pos == start)
    return false;
  const auto [end, error] =
      std::from_chars(text.data() + start, text.data() + pos, out);
  return error == std::errc() && end == text.data() + pos;
}

// `@@ -old[,count] +new[,count] @@[ <section heading>]`; an omitted count is
// one. The heading is layout sugar and ignored.
bool parse_hunk_header(sv line, Hunk &hunk) {
  if (!line.starts_with("@@ -"))
    return false;
  std::size_t pos = 4;
  if (!parse_number(line, pos, hunk.old_start))
    return false;
  if (pos < line.size() && line[pos] == ',') {
    ++pos;
    if (!parse_number(line, pos, hunk.old_lines))
      return false;
  } else {
    hunk.old_lines = 1;
  }
  if (pos >= line.size() || line[pos] != ' ')
    return false;
  ++pos;
  if (pos >= line.size() || line[pos] != '+')
    return false;
  ++pos;
  if (!parse_number(line, pos, hunk.new_start))
    return false;
  if (pos < line.size() && line[pos] == ',') {
    ++pos;
    if (!parse_number(line, pos, hunk.new_lines))
      return false;
  } else {
    hunk.new_lines = 1;
  }
  if (pos + 2 >= line.size() || line[pos] != ' ' || line[pos + 1] != '@' ||
      line[pos + 2] != '@')
    return false;
  pos += 3;
  return pos == line.size() || line[pos] == ' ';
}

// git C-quotes a path that holds a quote, a backslash or a control byte
// (and, while core.quotePath is on, non-ASCII bytes): "a/C:\\dir\\x". Undo
// that so a Windows snapshot path or an awkward POSIX name parses like any
// other path.
bool unquote_git_path(sv text, std::string &out) {
  out.clear();
  if (text.size() < 2 || text.front() != '"' || text.back() != '"')
    return false;
  const std::size_t last = text.size() - 1;
  for (std::size_t i = 1; i < last; ++i) {
    const char c = text[i];
    if (c != '\\') {
      out.push_back(c);
      continue;
    }
    if (++i >= last)
      return false;
    switch (text[i]) {
    case 'a': out.push_back('\a'); break;
    case 'b': out.push_back('\b'); break;
    case 'f': out.push_back('\f'); break;
    case 'n': out.push_back('\n'); break;
    case 'r': out.push_back('\r'); break;
    case 't': out.push_back('\t'); break;
    case 'v': out.push_back('\v'); break;
    case '"': out.push_back('"'); break;
    case '\\': out.push_back('\\'); break;
    default: {
      if (text[i] < '0' || text[i] > '7')
        return false;
      int value = 0;
      int digits = 0;
      for (; digits < 3 && i < last && text[i] >= '0' && text[i] <= '7';
           ++digits, ++i)
        value = value * 8 + (text[i] - '0');
      --i; // the loop's ++i moves past the last digit consumed here
      out.push_back(static_cast<char>(value));
      break;
    }
    }
  }
  return true;
}

// One path as git spelled it: a bare token or a C-quoted one.
void assign_path(sv text, std::string &out) {
  std::string decoded;
  if (!text.empty() && text.front() == '"' && unquote_git_path(text, decoded))
    out.assign(decoded);
  else
    out.assign(text);
}

// `diff --git a/<old> b/<new>`; the last " b/" separates the two paths so a
// space inside a file name survives. Either side may instead be C-quoted.
bool parse_git_header(sv line, std::string &old_path, std::string &new_path) {
  sv rest = line.substr(11); // length of "diff --git "
  std::string old_side;
  sv new_text;
  if (!rest.empty() && rest.front() == '"') {
    // A quoted old side ends at its closing quote; the new side follows.
    std::size_t close = 1;
    while (close < rest.size()) {
      if (rest[close] == '\\')
        close += 2;
      else if (rest[close] == '"')
        break;
      else
        ++close;
    }
    if (close + 1 >= rest.size() || rest[close + 1] != ' ')
      return false;
    if (!unquote_git_path(rest.substr(0, close + 1), old_side))
      return false;
    new_text = rest.substr(close + 2);
  } else {
    const std::size_t sep = rest.rfind(" b/");
    const std::size_t quoted = rest.rfind(" \"b/");
    if (quoted != sv::npos && (sep == sv::npos || quoted > sep)) {
      old_side.assign(rest.substr(0, quoted));
      new_text = rest.substr(quoted + 1);
    } else {
      if (sep == sv::npos || sep < 3)
        return false;
      old_side.assign(rest.substr(0, sep));
      new_text = rest.substr(sep + 1);
    }
  }
  std::string new_side;
  assign_path(new_text, new_side);
  if (!old_side.starts_with("a/") || !new_side.starts_with("b/"))
    return false;
  old_path.assign(old_side.substr(2));
  new_path.assign(new_side.substr(2));
  return true;
}

// The path after "--- " / "+++ ": /dev/null means the side does not exist;
// the a/ or b/ prefix is not part of the path.
std::string diff_path(sv text) {
  if (text == "/dev/null")
    return {};
  std::string decoded;
  if (!text.empty() && text.front() == '"' && unquote_git_path(text, decoded))
    text = decoded;
  if (text.starts_with("a/") || text.starts_with("b/"))
    text.remove_prefix(2);
  // Git appends one TAB to an unquoted ---/+++ operand to disambiguate the
  // path from the following timestamp column; it is not part of the name.
  if (!text.empty() && text.back() == '\t')
    text.remove_suffix(1);
  return std::string(text);
}

// Metadata between `diff --git` and the first hunk that carries no model
// state. Rename/copy and binary lines are handled before this check.
bool is_metadata(sv line) {
  static constexpr sv keys[] = {
      "index ",      "old mode ",     "new mode ",
      "deleted file mode ", "new file mode ", "similarity index ",
      "dissimilarity index ",
  };
  for (const sv key : keys) {
    if (line.starts_with(key))
      return true;
  }
  return false;
}

void append_count(std::string &out, std::int64_t count) {
  out.push_back(',');
  out += std::to_string(count);
}

} // namespace

Diff_result parse_unified_diff(sv raw) {
  const std::vector<sv> lines = split_lines(raw);

  File_diff file;
  bool have_header = false;
  std::optional<Hunk> hunk;
  std::int64_t old_used = 0;
  std::int64_t new_used = 0;
  bool hunk_body_seen = false;

  const auto hunk_complete = [&] {
    return old_used == hunk->old_lines && new_used == hunk->new_lines;
  };
  const auto finish_hunk = [&]() -> std::optional<Diff_result> {
    if (!hunk)
      return std::nullopt;
    if (!hunk_complete())
      return failure("truncated hunk body");
    file.hunks.push_back(std::move(*hunk));
    hunk.reset();
    return std::nullopt;
  };

  for (const sv line : lines) {
    if (line.starts_with("diff --git ")) {
      if (auto error = finish_hunk())
        return std::move(*error);
      if (have_header)
        return failure("multiple file diffs");
      if (!parse_git_header(line, file.old_path, file.new_path))
        return failure("malformed diff header");
      have_header = true;
      continue;
    }
    if (!have_header)
      return failure("content before the first diff header");
    if (file.binary)
      continue; // GIT binary patch payload: opaque until the next header

    if (line.starts_with("Binary files ")) {
      if (hunk)
        return failure("binary marker inside a hunk");
      file.binary = true;
      continue;
    }
    if (line == "GIT binary patch") {
      if (hunk)
        return failure("binary marker inside a hunk");
      file.binary = true;
      continue;
    }
    if (line.starts_with("rename from ")) {
      assign_path(line.substr(12), file.old_path);
      continue;
    }
    if (line.starts_with("rename to ")) {
      assign_path(line.substr(10), file.new_path);
      continue;
    }
    if (line.starts_with("copy from ")) {
      assign_path(line.substr(10), file.old_path);
      continue;
    }
    if (line.starts_with("copy to ")) {
      assign_path(line.substr(8), file.new_path);
      continue;
    }
    if (line.starts_with("--- ")) {
      if (hunk)
        return failure("second file header inside a hunk");
      file.old_path = diff_path(line.substr(4));
      continue;
    }
    if (line.starts_with("+++ ")) {
      if (hunk)
        return failure("second file header inside a hunk");
      file.new_path = diff_path(line.substr(4));
      continue;
    }
    if (line.starts_with("@@")) {
      if (auto error = finish_hunk())
        return std::move(*error);
      Hunk parsed;
      if (!parse_hunk_header(line, parsed))
        return failure("malformed hunk header");
      hunk = std::move(parsed);
      old_used = 0;
      new_used = 0;
      hunk_body_seen = false;
      continue;
    }
    if (!hunk) {
      if (is_metadata(line))
        continue;
      return failure("unexpected line before a hunk");
    }

    // A no-newline marker is legal even after the counts completed: git
    // emits it after the affected '-' and/or '+' line.
    if (!line.empty() && line.front() == '\\') {
      if (!hunk_body_seen)
        return failure("no-newline marker without a body line");
      hunk->lines.push_back(Diff_line{'\\', std::string(line.substr(1))});
      continue;
    }
    if (hunk_complete())
      return failure("body line after the hunk completed");
    if (line.empty())
      return failure("empty body line");
    const char kind = line.front();
    if (kind != ' ' && kind != '+' && kind != '-')
      return failure("unexpected line inside a hunk");
    if (kind == ' ' || kind == '-')
      ++old_used;
    if (kind == ' ' || kind == '+')
      ++new_used;
    if (old_used > hunk->old_lines || new_used > hunk->new_lines)
      return failure("hunk body exceeds its header counts");
    hunk->lines.push_back(Diff_line{kind, std::string(line.substr(1))});
    hunk_body_seen = true;
  }

  if (!have_header)
    return failure("empty input (no diff headers)");
  if (auto error = finish_hunk())
    return std::move(*error);
  return Diff_result{std::move(file), {}};
}

std::string build_stage_patch(const File_diff &diff, std::size_t hunk_index,
                              std::span<const std::size_t> selected_change_lines,
                              bool reverse) {
  if (diff.binary || hunk_index >= diff.hunks.size())
    return {};
  const Hunk &hunk = diff.hunks[hunk_index];

  std::vector<bool> selected(hunk.lines.size(), false);
  bool any_selected = false;
  for (const std::size_t index : selected_change_lines) {
    if (index >= hunk.lines.size())
      continue;
    const char kind = hunk.lines[index].kind;
    if (kind != '+' && kind != '-')
      continue;
    selected[index] = true;
    any_selected = true;
  }
  if (!any_selected)
    return {};

  // Pass 1: keep the emitted body lines with their SOURCE index, so a
  // following "\ No newline at end of file" marker can be attributed.
  struct Emitted {
    char kind;          // after a reverse flip
    std::size_t source; // index in hunk.lines
    bool rewritten;     // an unselected '-' kept as context
  };
  std::vector<Emitted> emitted;
  std::int64_t old_lines = 0;
  std::int64_t new_lines = 0;
  for (std::size_t i = 0; i < hunk.lines.size(); ++i) {
    const Diff_line &line = hunk.lines[i];
    if (line.kind == '\\')
      continue; // markers are attached in pass 2
    if (line.kind != ' ' && line.kind != '+' && line.kind != '-')
      return {};
    char kind = line.kind;
    if (kind == '+' && !selected[i])
      continue; // an unstaged addition does not exist in the index yet
    bool rewritten = false;
    if (kind == '-' && !selected[i]) {
      kind = ' '; // an unstaged deletion stays in the index as context
      rewritten = true;
    }
    char out = kind;
    if (reverse && out == '+')
      out = '-';
    else if (reverse && out == '-')
      out = '+';
    emitted.push_back(Emitted{out, i, rewritten});
    if (out == ' ' || out == '-')
      ++old_lines;
    if (out == ' ' || out == '+')
      ++new_lines;
  }

  // Pass 2: write the body, attaching a no-newline marker only when it can
  // stay truthful. A marker after an unselected '-' (now a context line)
  // would claim BOTH sides end there, so it is dropped whenever a new-side
  // line follows — a silent index corruption otherwise (the line would be
  // concatenated with the next one).
  std::string body;
  std::size_t emitted_at = 0;
  std::size_t previous_source = 0;
  bool have_previous = false;
  for (std::size_t i = 0; i < hunk.lines.size(); ++i) {
    const Diff_line &line = hunk.lines[i];
    if (line.kind == '\\') {
      if (!have_previous || emitted_at == 0 ||
          emitted[emitted_at - 1].source != previous_source)
        continue; // the line it belongs to was dropped
      const Emitted &previous = emitted[emitted_at - 1];
      const bool one_sided = previous.kind == '+' || previous.kind == '-';
      const bool real_context = previous.kind == ' ' && !previous.rewritten;
      const bool last_body_line = emitted_at == emitted.size();
      if (!one_sided && !real_context && !last_body_line)
        continue;
      body.push_back('\\');
      body += line.text;
      body.push_back('\n');
      continue;
    }
    if (line.kind != ' ' && line.kind != '+' && line.kind != '-')
      return {};
    have_previous = true;
    previous_source = i;
    if (emitted_at < emitted.size() && emitted[emitted_at].source == i) {
      const Emitted &entry = emitted[emitted_at++];
      body.push_back(entry.kind);
      body += line.text;
      body.push_back('\n');
    }
  }

  // A side is /dev/null only when its source path is empty AND the emitted
  // patch has no lines on that side: a partial deletion keeps the file (its
  // new side carries context), while a full deletion is null. Reverse mode
  // swaps the sides first, so an unstage of a new file ends in /dev/null.
  const std::string &source_old = reverse ? diff.new_path : diff.old_path;
  const std::string &source_new = reverse ? diff.old_path : diff.new_path;
  const bool old_null = source_old.empty() && old_lines == 0;
  const bool new_null = source_new.empty() && new_lines == 0;
  const std::string &old_side = source_old.empty() ? source_new : source_old;
  const std::string &new_side = source_new.empty() ? source_old : source_new;

  std::string patch;
  patch += "diff --git a/";
  patch += old_side;
  patch += " b/";
  patch += new_side;
  patch.push_back('\n');
  patch += "--- ";
  patch += old_null ? std::string("/dev/null") : "a/" + old_side;
  patch.push_back('\n');
  patch += "+++ ";
  patch += new_null ? std::string("/dev/null") : "b/" + new_side;
  patch.push_back('\n');
  patch += "@@ -";
  patch += std::to_string(hunk.old_start);
  append_count(patch, old_lines);
  patch += " +";
  patch += std::to_string(hunk.old_start);
  append_count(patch, new_lines);
  patch += " @@\n";
  patch += body;
  return patch;
}

} // namespace otter::git

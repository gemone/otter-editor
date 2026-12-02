#include "render/markdown.h"

#include <cctype>
#include <cstddef>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace otter::render {

namespace {

bool starts_with(std::string_view text, std::string_view prefix) {
  return text.size() >= prefix.size() &&
         text.substr(0, prefix.size()) == prefix;
}

std::string_view trim_left(std::string_view text) {
  std::size_t at = 0;
  while (at < text.size() && (text[at] == ' ' || text[at] == '\t'))
    ++at;
  return text.substr(at);
}

std::string_view trim_right(std::string_view text) {
  std::size_t end = text.size();
  while (end > 0 && (text[end - 1] == ' ' || text[end - 1] == '\t'))
    --end;
  return text.substr(0, end);
}

void append_run(Markdown_line &line, std::string_view text,
                std::string_view style, bool bold, bool italic, bool underline,
                bool strike = false) {
  if (text.empty())
    return;
  if (!line.runs.empty()) {
    Markdown_run &last = line.runs.back();
    if (last.style == style && last.bold == bold && last.italic == italic &&
        last.underline == underline && last.strike == strike) {
      last.text.append(text);
      return;
    }
  }
  Markdown_run run;
  run.text = std::string(text);
  run.style = std::string(style);
  run.bold = bold;
  run.italic = italic;
  run.underline = underline;
  run.strike = strike;
  line.runs.push_back(std::move(run));
}

// The closing delimiter for an inline pair. A nullopt means "leave the
// opening delimiter literal"; the caller then emits it as plain text.
std::size_t find_close(std::string_view text, std::string_view delimiter,
                       std::size_t from) {
  const std::size_t at = text.find(delimiter, from);
  return at == std::string_view::npos ? std::string_view::npos : at;
}

bool is_known_html_tag(std::string_view body) {
  if (!body.empty() && body.front() == '/')
    body.remove_prefix(1);
  while (!body.empty() && (body.front() == ' ' || body.front() == '\t'))
    body.remove_prefix(1);
  while (!body.empty() &&
         (body.back() == ' ' || body.back() == '\t' || body.back() == '/'))
    body.remove_suffix(1);
  std::string name;
  name.reserve(body.size());
  for (const char c : body) {
    if (std::isalnum(static_cast<unsigned char>(c)) == 0 && c != '-')
      return false; // attributes / malformed: keep literal
    name.push_back(
        static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  static constexpr std::string_view kTags[] = {
      "a",     "b",     "blockquote", "br", "code",  "div",  "em",
      "h1",    "h2",    "h3",         "h4", "h5",    "h6",   "hr",
      "i",     "li",    "ol",         "p",  "pre",   "span", "strong",
      "table", "tbody", "td",         "th", "thead", "tr",   "ul",
  };
  for (const std::string_view tag : kTags)
    if (name == tag)
      return true;
  return false;
}

bool is_word_byte(char c) {
  const unsigned char uc = static_cast<unsigned char>(c);
  return std::isalnum(uc) != 0 || c == '_';
}

void parse_inline(std::string_view text, bool bold, bool italic,
                  Markdown_line &line, bool strike = false);

// A single `*` / `_` emphasis span. Underscore inside a word (snake_case)
// is not emphasis: open/close must sit on word boundaries.
void parse_emphasis(char marker, std::string_view text, std::size_t begin,
                    bool bold, bool italic, bool strike, Markdown_line &line,
                    std::string &plain, std::size_t &index) {
  const std::size_t open = index;
  if (marker == '_' && open > 0 && is_word_byte(text[open - 1]))
    return; // not a delimiter: the caller appends it literally
  if (open + 1 >= text.size())
    return;
  if (text[open + 1] == ' ' || text[open + 1] == '\t')
    return;
  std::size_t at = open + 1;
  while (true) {
    at = text.find(marker, at);
    if (at == std::string_view::npos)
      return; // unmatched: leave the delimiter literal
    if (at > open + 1 && text[at - 1] != ' ' && text[at - 1] != '\t' &&
        (marker != '_' || at + 1 >= text.size() || !is_word_byte(text[at + 1])))
      break;
    ++at;
  }
  const std::string_view inner = text.substr(open + 1, at - open - 1);
  if (!plain.empty()) {
    append_run(line, plain, "", bold, italic, false, strike);
    plain.clear();
  }
  parse_inline(inner, bold, true, line, strike);
  index = at + 1;
}

void parse_inline(std::string_view text, bool bold, bool italic,
                  Markdown_line &line, bool strike) {
  std::string plain;
  const auto flush = [&] {
    if (!plain.empty()) {
      append_run(line, plain, "", bold, italic, false, strike);
      plain.clear();
    }
  };
  std::size_t i = 0;
  while (i < text.size()) {
    const char c = text[i];
    if (c == '\\' && i + 1 < text.size()) {
      // Only Markdown punctuation is escaped; a Windows path keeps its
      // backslashes (C:\new must not become C:new).
      constexpr std::string_view kEscapable = "`*_[]#~\\";
      if (kEscapable.find(text[i + 1]) != std::string_view::npos) {
        plain.push_back(text[i + 1]);
        i += 2;
        continue;
      }
      plain.push_back(c);
      ++i;
      continue;
    }
    if (c == '`') {
      const std::size_t close = text.find('`', i + 1);
      if (close != std::string_view::npos) {
        flush();
        append_run(line, text.substr(i + 1, close - i - 1), "markup.code", bold,
                   italic, false);
        i = close + 1;
        continue;
      }
      plain.push_back(c);
      ++i;
      continue;
    }
    if (starts_with(text.substr(i), "**") ||
        starts_with(text.substr(i), "__")) {
      const std::string_view delimiter = text.substr(i, 2);
      const std::size_t close = find_close(text, delimiter, i + 2);
      if (close != std::string_view::npos && close > i + 2) {
        flush();
        parse_inline(text.substr(i + 2, close - i - 2), true, italic, line,
                     strike);
        i = close + 2;
        continue;
      }
      plain.append(delimiter);
      i += 2;
      continue;
    }
    if (starts_with(text.substr(i), "~~")) {
      const std::size_t close = text.find("~~", i + 2);
      if (close != std::string_view::npos && close > i + 2) {
        flush();
        parse_inline(text.substr(i + 2, close - i - 2), bold, italic, line,
                     /*strike=*/true);
        i = close + 2;
        continue;
      }
      plain.append("~~");
      i += 2;
      continue;
    }
    if (c == '*') {
      const std::size_t before = i;
      parse_emphasis(c, text, i, bold, italic, strike, line, plain, i);
      if (i == before) {
        plain.push_back(c);
        ++i;
      }
      continue;
    }
    if (c == '_') {
      const std::size_t before = i;
      parse_emphasis(c, text, i, bold, italic, strike, line, plain, i);
      if (i == before) {
        plain.push_back(c);
        ++i;
      }
      continue;
    }
    if (c == '[') {
      const std::size_t text_close = text.find(']', i + 1);
      if (text_close != std::string_view::npos &&
          text_close + 1 < text.size() && text[text_close + 1] == '(') {
        const std::size_t url_close = text.find(')', text_close + 2);
        if (url_close != std::string_view::npos) {
          flush();
          append_run(line, text.substr(i + 1, text_close - i - 1),
                     "markup.link", bold, italic, true, strike);
          i = url_close + 1;
          continue;
        }
      }
      plain.push_back(c);
      ++i;
      continue;
    }
    if (c == '<') {
      const std::size_t close = text.find('>', i + 1);
      if (close != std::string_view::npos &&
          is_known_html_tag(text.substr(i + 1, close - i - 1))) {
        i = close + 1; // drop the small whitelist hover markup uses
        continue;
      }
    }
    plain.push_back(c);
    ++i;
  }
  flush();
}

std::vector<std::string_view> split_lines(std::string_view text) {
  std::vector<std::string_view> lines;
  std::size_t start = 0;
  // A trailing newline terminates the last line; it does not open a blank
  // one (CommonMark and every tooltip source rely on that).
  while (start < text.size()) {
    const std::size_t end = text.find('\n', start);
    std::string_view line = text.substr(start, end == std::string_view::npos
                                                   ? std::string_view::npos
                                                   : end - start);
    if (!line.empty() && line.back() == '\r')
      line.remove_suffix(1);
    lines.push_back(line);
    if (end == std::string_view::npos)
      break;
    start = end + 1;
  }
  if (lines.empty())
    lines.push_back(std::string_view{});
  return lines;
}

bool is_rule(std::string_view line) {
  const std::string_view trimmed = trim_right(trim_left(line));
  if (trimmed.size() < 3)
    return false;
  const char c = trimmed.front();
  if (c != '-' && c != '*' && c != '_')
    return false;
  for (const char byte : trimmed)
    if (byte != c && byte != ' ')
      return false;
  return true;
}

// Returns {prefix_width_chars, content} for a list item, or nullopt.
struct List_item {
  std::string marker;
  std::string_view content;
};

std::optional<List_item> list_item(std::string_view line) {
  const std::string_view trimmed = trim_left(line);
  if (trimmed.size() >= 2 &&
      (trimmed[0] == '-' || trimmed[0] == '*' || trimmed[0] == '+') &&
      (trimmed[1] == ' ' || trimmed[1] == '\t'))
    return List_item{"• ", trimmed.substr(2)};
  std::size_t digits = 0;
  while (digits < trimmed.size() &&
         std::isdigit(static_cast<unsigned char>(trimmed[digits])))
    ++digits;
  if (digits > 0 && digits < trimmed.size() &&
      (trimmed[digits] == '.' || trimmed[digits] == ')') &&
      digits + 1 < trimmed.size() &&
      (trimmed[digits + 1] == ' ' || trimmed[digits + 1] == '\t')) {
    return List_item{std::string(trimmed.substr(0, digits)) + ". ",
                     trimmed.substr(digits + 2)};
  }
  return std::nullopt;
}

} // namespace

std::vector<Markdown_line> parse_markdown(std::string_view text) {
  std::vector<Markdown_line> out;
  const std::vector<std::string_view> lines = split_lines(text);
  bool in_fence = false;
  std::string fence;
  for (std::size_t i = 0; i < lines.size(); ++i) {
    const std::string_view line = lines[i];
    const std::string_view left = trim_left(line);
    // Fenced code: the fence lines vanish, the body keeps its indentation
    // and renders in the code style (no per-language highlighting here).
    if (!in_fence && (starts_with(left, "```") || starts_with(left, "~~~"))) {
      in_fence = true;
      fence = std::string(left.substr(0, 3));
      continue;
    }
    if (in_fence) {
      if (starts_with(left, fence)) {
        in_fence = false;
        continue;
      }
      Markdown_line code_line;
      append_run(code_line, line, "markup.code", false, false, false);
      out.push_back(std::move(code_line));
      continue;
    }
    if (line.empty()) {
      out.push_back(Markdown_line{});
      continue;
    }
    // ATX heading: 1-6 '#' followed by a space.
    std::size_t hashes = 0;
    while (hashes < line.size() && line[hashes] == '#' && hashes < 6)
      ++hashes;
    if (hashes > 0 && hashes <= 6 && hashes < line.size() &&
        line[hashes] == ' ') {
      Markdown_line heading;
      parse_inline(left.substr(hashes + 1), true, false, heading);
      for (Markdown_run &run : heading.runs) {
        run.bold = true;
        if (run.style.empty())
          run.style = "markup.heading";
      }
      if (heading.runs.empty())
        heading.runs.push_back(Markdown_run{" ", "markup.heading", true});
      out.push_back(std::move(heading));
      continue;
    }
    if (is_rule(line)) {
      Markdown_line rule;
      append_run(rule, "────────", "markup.rule", false, false, false);
      out.push_back(std::move(rule));
      continue;
    }
    // Blockquote: strip the leading '>' and its optional space.
    if (starts_with(left, ">")) {
      Markdown_line quote;
      append_run(quote, "│ ", "markup.quote", false, false, false);
      std::string_view content = left.substr(1);
      if (!content.empty() && content.front() == ' ')
        content.remove_prefix(1);
      parse_inline(content, false, false, quote);
      for (Markdown_run &run : quote.runs) {
        if (run.style.empty())
          run.style = "markup.quote";
      }
      out.push_back(std::move(quote));
      continue;
    }
    if (const auto item = list_item(line)) {
      Markdown_line row;
      append_run(row, item->marker, "markup.list", false, false, false);
      parse_inline(item->content, false, false, row);
      out.push_back(std::move(row));
      continue;
    }
    Markdown_line row;
    parse_inline(line, false, false, row);
    out.push_back(std::move(row));
  }
  return out;
}

} // namespace otter::render

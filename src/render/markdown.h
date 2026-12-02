// A small Markdown-to-runs parser for non-editor surfaces (LSP hover,
// diagnostics, message cards). It is deliberately not a full CommonMark
// implementation: the inputs are documentation snippets, and the renderer
// below it draws colour + synthetic bold/italic/underline, not a document
// layout engine.
//
// The output is line-oriented runs with a theme STYLE NAME per run, so a
// theme can recolour code, links, headings and quotes without the parser
// knowing any colours.

#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace otter::render {

struct Markdown_run {
  std::string text;
  std::string style; // theme style name (markup.*); empty = body text
  bool bold = false;
  bool italic = false;
  bool underline = false;
  bool strike = false;
};

struct Markdown_line {
  std::vector<Markdown_run> runs;
};

// Block forms: ATX headings, fenced code (``` / ~~~), blockquotes, bullet and
// numbered lists, horizontal rules, blank lines. Inline forms: `code`,
// **bold**, __bold__, *italic*, _italic_, ~~strike~~, [text](url), and
// backslash escapes. Unmatched delimiters stay literal.
std::vector<Markdown_line> parse_markdown(std::string_view text);

} // namespace otter::render

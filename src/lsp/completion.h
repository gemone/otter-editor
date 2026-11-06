// One completion item, normalized for plain-text insertion (stage 11 does
// not support snippet tab stops).

#pragma once

#include <string>
#include <string_view>

namespace otter::lsp {

struct CompletionItem {
  std::string label;
  std::string detail;
  std::string documentation;
  std::string insert_text;
  int kind = 0;
  int insert_text_format = 1; // 1 = PlainText, 2 = Snippet
};

// Remove snippet syntax: $1/$0 dropped, ${1:default} keeps the default,
// ${1|a,b|} keeps the first choice, \$ becomes $.
std::string snippet_to_plain(std::string_view text);

} // namespace otter::lsp

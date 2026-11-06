#include "lsp/completion.h"

#include <cctype>

namespace otter::lsp {

std::string snippet_to_plain(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  std::size_t i = 0;
  while (i < text.size()) {
    const char c = text[i];
    if (c == '\\' && i + 1 < text.size() &&
        (text[i + 1] == '$' || text[i + 1] == '}' || text[i + 1] == '\\')) {
      out += text[i + 1];
      i += 2;
      continue;
    }
    if (c != '$') {
      out += c;
      ++i;
      continue;
    }
    // $1, $12, ... -> nothing
    if (i + 1 < text.size() &&
        std::isdigit(static_cast<unsigned char>(text[i + 1])) != 0) {
      i += 2;
      while (i < text.size() &&
             std::isdigit(static_cast<unsigned char>(text[i])) != 0)
        ++i;
      continue;
    }
    if (i + 1 < text.size() && text[i + 1] == '{') {
      std::size_t j = i + 2;
      while (j < text.size() &&
             std::isdigit(static_cast<unsigned char>(text[j])) != 0)
        ++j;
      if (j < text.size() && text[j] == ':') {
        // ${1:default}: keep the default text (which may nest).
        const std::size_t start = j + 1;
        int depth = 1;
        std::size_t k = start;
        while (k < text.size() && depth > 0) {
          if (text[k] == '{')
            ++depth;
          else if (text[k] == '}') {
            --depth;
            if (depth == 0)
              break;
          }
          ++k;
        }
        out += snippet_to_plain(text.substr(start, k - start));
        i = k < text.size() ? k + 1 : k;
        continue;
      }
      if (j < text.size() && text[j] == '|') {
        // ${1|a,b|}: keep the first choice.
        const std::size_t end = text.find("|}", j + 1);
        if (end != std::string_view::npos) {
          const std::size_t comma = text.find(',', j + 1);
          const std::size_t stop =
              comma != std::string_view::npos && comma < end ? comma : end;
          out += text.substr(j + 1, stop - (j + 1));
          i = end + 2;
          continue;
        }
      }
      if (j < text.size() && text[j] == '}') {
        i = j + 1; // ${1}
        continue;
      }
    }
    // A lone $ is literal.
    out += c;
    ++i;
  }
  return out;
}

} // namespace otter::lsp

#pragma once

#include <cstdio>
#include <string_view>

namespace otter::lsp {

// LSP is SDL-free; diagnostics about the plumbing go to stderr.
inline void log_line(std::string_view text) {
  std::fprintf(stderr, "lsp: %.*s\n", static_cast<int>(text.size()),
               text.data());
}

} // namespace otter::lsp

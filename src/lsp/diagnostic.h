// A diagnostic in document coordinates (bytes, not LSP positions).

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace otter::lsp {

enum class DiagnosticSeverity : std::uint8_t {
  error = 1,
  warning = 2,
  information = 3,
  hint = 4,
};

struct RelatedInfo {
  std::string uri;
  std::size_t start_byte = 0;
  std::size_t end_byte = 0;
  std::string message;
};

struct Diagnostic {
  std::size_t start_byte = 0;
  std::size_t end_byte = 0;
  DiagnosticSeverity severity = DiagnosticSeverity::error;
  std::string code;
  std::string source;
  std::string message;
  bool message_is_markup = false;
  std::uint8_t tags = 0; // 1 = Unnecessary, 2 = Deprecated
  std::vector<RelatedInfo> related;
};

} // namespace otter::lsp

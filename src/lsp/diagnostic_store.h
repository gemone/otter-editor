// Diagnostics keyed by document URI. publishDiagnostics is a full
// replacement for one URI, never a delta.

#pragma once

#include "lsp/diagnostic.h"

#include <cstddef>
#include <string>
#include <unordered_map>
#include <vector>

namespace otter::lsp {

class DiagnosticStore {
public:
  void set(const std::string &uri, std::vector<Diagnostic> diagnostics);
  void clear(const std::string &uri);
  void clear_all();

  std::vector<const Diagnostic *>
  query(const std::string &uri, std::size_t start, std::size_t end) const;

  std::size_t error_count(const std::string &uri) const;
  std::size_t warning_count(const std::string &uri) const;

private:
  std::unordered_map<std::string, std::vector<Diagnostic>> by_uri_;
};

} // namespace otter::lsp

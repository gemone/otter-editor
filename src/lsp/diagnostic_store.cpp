#include "lsp/diagnostic_store.h"

#include <algorithm>

namespace otter::lsp {

void DiagnosticStore::set(const std::string &uri,
                          std::vector<Diagnostic> diagnostics) {
  by_uri_[uri] = std::move(diagnostics);
}

void DiagnosticStore::clear(const std::string &uri) { by_uri_.erase(uri); }

void DiagnosticStore::clear_all() { by_uri_.clear(); }

std::vector<const Diagnostic *> DiagnosticStore::query(const std::string &uri,
                                                       std::size_t start,
                                                       std::size_t end) const {
  std::vector<const Diagnostic *> out;
  const auto it = by_uri_.find(uri);
  if (it == by_uri_.end())
    return out;
  for (const Diagnostic &diagnostic : it->second) {
    if (diagnostic.start_byte < end && diagnostic.end_byte > start)
      out.push_back(&diagnostic);
    else if (diagnostic.start_byte == diagnostic.end_byte &&
             diagnostic.start_byte >= start && diagnostic.start_byte <= end)
      out.push_back(&diagnostic); // zero-width diagnosis (e.g. "expected ;")
  }
  return out;
}

std::size_t DiagnosticStore::error_count(const std::string &uri) const {
  const auto it = by_uri_.find(uri);
  if (it == by_uri_.end())
    return 0;
  return static_cast<std::size_t>(std::count_if(
      it->second.begin(), it->second.end(), [](const Diagnostic &d) {
        return d.severity == DiagnosticSeverity::error;
      }));
}

std::size_t DiagnosticStore::warning_count(const std::string &uri) const {
  const auto it = by_uri_.find(uri);
  if (it == by_uri_.end())
    return 0;
  return static_cast<std::size_t>(std::count_if(
      it->second.begin(), it->second.end(), [](const Diagnostic &d) {
        return d.severity == DiagnosticSeverity::warning;
      }));
}

} // namespace otter::lsp

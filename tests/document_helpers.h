// Shared test helper: a document's whole text (the small documents every
// suite uses). Kept in one header so the suites cannot drift.

#pragma once

#include <string>

#include "document/document.h"

namespace otter::test {

inline std::string text_of(const document::Document &doc) {
  return doc.text_in_range(0, doc.byte_length());
}

} // namespace otter::test

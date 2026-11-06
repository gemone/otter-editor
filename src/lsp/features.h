// Parsing of LSP feature responses (completion, definition, hover). Kept
// out of App so the protocol shapes are unit-testable.

#pragma once

#include "lsp/completion.h"
#include "lsp/position.h"

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace otter::lsp {

// Handles both a bare CompletionItem[] and a CompletionList {items: [...]}.
// Items are normalized for plain insertion (snippet syntax stripped).
std::vector<CompletionItem>
parse_completion_items(const nlohmann::json &result);

// First Location or LocationLink in a definition response; prefers
// targetSelectionRange (LocationLink) over range (Location).
bool first_location(const nlohmann::json &result, std::string &uri,
                    Position &start, Position &end);

// Hover contents: string, MarkupContent, or MarkedString[].
std::string hover_text(const nlohmann::json &contents);

} // namespace otter::lsp

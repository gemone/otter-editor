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

// One textDocument/references hit (Location). The uri stays as the server
// sent it; the App maps it to a path at jump time.
struct Ref_location {
  std::string uri;
  Position start;
  Position end;
};

// A Location[] response (null / non-array results are empty).
std::vector<Ref_location> parse_references(const nlohmann::json &result);

// One file's slice of a WorkspaceEdit.
struct File_edits {
  struct Edit {
    Position start;
    Position end;
    std::string new_text;
  };
  std::string uri;
  std::vector<Edit> edits;
};

// WorkspaceEdit in both shapes: `changes` ({uri: TextEdit[]}) and
// `documentChanges` (TextDocumentEdit[]; Create/Rename/Delete entries are
// skipped). Per-uri order is the server's array order — LSP requires
// same-file edits applied in the order given when ranges overlap.
std::vector<File_edits> parse_workspace_edit(const nlohmann::json &result);

// A bare TextEdit[] response (textDocument/formatting and
// rangeFormatting). Null / non-array results are empty.
std::vector<File_edits::Edit> parse_text_edits(const nlohmann::json &result);

// One row of the code-action picker. Both response shapes are normalized: a
// CodeAction keeps its title/kind/edit and may also carry a server command;
// a bare Command (servers that ignore literal support) becomes a row with
// only `command`. `arguments` is serialized JSON so the payload stays
// nlohmann-free where it is stored (Tab::Lsp_latch).
struct Code_action {
  std::string title;
  std::string kind;
  std::vector<File_edits> edit; // empty when the action only runs a command
  std::string command;          // workspace/executeCommand id
  std::string arguments;        // JSON array text; empty when none
};

std::vector<Code_action> parse_code_actions(const nlohmann::json &result);

// The signature-help tooltip as plain text: the active signature's label,
// then its parameters with the active one bracketed. Empty when there is
// nothing to show.
std::string signature_help_text(const nlohmann::json &result);

} // namespace otter::lsp

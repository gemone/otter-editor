// file:// URI <-> filesystem path, as LSP's textDocument.uri requires.

#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace otter::lsp {

std::string path_to_uri(const std::filesystem::path &path);
std::filesystem::path uri_to_path(std::string_view uri);

} // namespace otter::lsp

// file:// URI <-> filesystem path: platform path spelling (drive letters,
// UTF-8 paths) on one side, LSP's textDocument.uri on the other.

#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace otter::platform {

std::string path_to_uri(const std::filesystem::path &path);
std::filesystem::path uri_to_path(std::string_view uri);

} // namespace otter::platform

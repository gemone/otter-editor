// SHA-256 for the undo directory key (a path hash, not a security
// boundary): keeps file names readable regardless of how long or
// non-ASCII the file path is.

#pragma once

#include <array>
#include <cstddef>
#include <span>
#include <string>
#include <string_view>

namespace otter::history {

std::array<std::byte, 32> sha256(std::span<const std::byte> data);
std::string sha256_hex(std::string_view data);

} // namespace otter::history

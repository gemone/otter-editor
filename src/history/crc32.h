// CRC-32 (IEEE 802.3) for journal record integrity: a torn WAL tail is
// detected by the checksum and truncated instead of replayed.

#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace otter::history {

std::uint32_t crc32(std::span<const std::byte> data);

} // namespace otter::history

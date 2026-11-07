// The WAL/segment record: one self-delimiting, checksummed entry.
// Hot-path writes are append-only sequences of these; checkpoints copy
// the same bytes into cold segment files.
//
//   [magic 4][version u16][seq u64][parent u64][type u16][len u32][crc u32]
//   [payload len bytes]
//
// A changeset payload carries the self-contained Transaction (forward
// del_text + inverse ins_text per change, plus cursor/tag/time); a
// HEAD_MOVE payload carries from_seq/to_seq only.

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "history/error.h"
#include "history/transaction.h"

namespace otter::history {

enum class Record_type : std::uint16_t {
  changeset = 1,
  head_move = 2,
};

struct Record {
  Record_type type = Record_type::changeset;
  std::uint64_t seq = 0;
  std::uint64_t parent_seq = 0;
  Transaction txn;             // changeset payload
  std::uint64_t move_from = 0; // head_move payload
  std::uint64_t move_to = 0;
};

constexpr std::size_t kRecordHeaderSize = 32;

// Reader and writers share one payload cap. decode_record treats a larger
// payload as corrupt, so a writer that casts a larger size into the u32
// length field would produce a record that stops WAL replay (truncating
// everything after it) or fails a whole segment on load.
inline constexpr std::size_t kMax_record_payload = 256u * 1024u * 1024u;

// True when an encoded payload of `bytes` is accepted by decode_record.
constexpr bool payload_fits(std::size_t bytes) {
  return bytes <= kMax_record_payload;
}

// Encoded payload size of `record`, header excluded, without encoding it.
std::size_t encoded_payload_size(const Record &record);

std::string encode_record(const Record &record);

struct Decoded_record {
  Record record;
  std::size_t used = 0; // header + payload bytes consumed
};
// Nullopt on a bad magic/version/type/length or a CRC mismatch. Callers
// trim a WAL to the last complete record whose decode succeeded.
std::optional<Decoded_record> decode_record(std::span<const std::byte> buf);

// Segment file: a 32-byte header plus records, written atomically.
[[nodiscard]] Result<void> write_segment(const std::string &path,
                                         const std::vector<Record> &records);
[[nodiscard]] Result<std::vector<Record>> read_segment(const std::string &path);

} // namespace otter::history

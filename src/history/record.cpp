#include "history/record.h"

#include <cstring>

#include "file/file.h"
#include "history/crc32.h"

namespace otter::history {

namespace {

constexpr char kRecordMagic[4] = {'O', 'T', 'U', 'R'};
// Change sides carry inline bytes or a payloads.bin reference (a flags
// byte picks per side). The version stayed 1: the format changed in
// place and nothing was ever released against the old layout, so there
// is no migration — a foreign reader simply fails the CRC and starts
// over.
constexpr std::uint16_t kRecordVersion = 1;
constexpr char kSegmentMagic[4] = {'O', 'T', 'U', 'S'};
constexpr std::uint16_t kSegmentVersion = 1;
constexpr std::size_t kSegmentHeaderSize = 32;

void put_u16(std::string &out, std::uint16_t v) {
  out.append(reinterpret_cast<const char *>(&v), sizeof(v));
}
void put_u32(std::string &out, std::uint32_t v) {
  out.append(reinterpret_cast<const char *>(&v), sizeof(v));
}
void put_u64(std::string &out, std::uint64_t v) {
  out.append(reinterpret_cast<const char *>(&v), sizeof(v));
}

bool take_u16(std::span<const std::byte> buf, std::size_t &pos,
              std::uint16_t &out) {
  if (buf.size() - pos < sizeof(out))
    return false;
  std::memcpy(&out, buf.data() + pos, sizeof(out));
  pos += sizeof(out);
  return true;
}
bool take_u32(std::span<const std::byte> buf, std::size_t &pos,
              std::uint32_t &out) {
  if (buf.size() - pos < sizeof(out))
    return false;
  std::memcpy(&out, buf.data() + pos, sizeof(out));
  pos += sizeof(out);
  return true;
}
bool take_u64(std::span<const std::byte> buf, std::size_t &pos,
              std::uint64_t &out) {
  if (buf.size() - pos < sizeof(out))
    return false;
  std::memcpy(&out, buf.data() + pos, sizeof(out));
  pos += sizeof(out);
  return true;
}
bool take_u8(std::span<const std::byte> buf, std::size_t &pos,
             std::uint8_t &out) {
  if (buf.size() - pos < sizeof(out))
    return false;
  out = static_cast<std::uint8_t>(buf[pos]);
  pos += sizeof(out);
  return true;
}
bool take_string(std::span<const std::byte> buf, std::size_t &pos,
                 std::uint32_t len, std::string &out) {
  if (len > buf.size() - pos)
    return false;
  out.assign(reinterpret_cast<const char *>(buf.data() + pos), len);
  pos += len;
  return true;
}

// One change side: inline = (length + bytes); a reference = (offset +
// length). Empty sides always encode inline (a zero-length reference is
// a decode error).
void encode_side(std::string &out, const Text_slot &slot) {
  if (const std::string *text = inline_text(slot)) {
    put_u32(out, static_cast<std::uint32_t>(text->size()));
    out.append(*text);
    return;
  }
  const Payload_ref &ref = *payload_of(slot);
  put_u64(out, ref.offset);
  put_u32(out, ref.length);
}

bool decode_side(std::span<const std::byte> buf, std::size_t &pos,
                 bool inline_side, Text_slot &slot) {
  if (inline_side) {
    std::uint32_t len = 0;
    std::string text;
    if (!take_u32(buf, pos, len) || !take_string(buf, pos, len, text))
      return false;
    slot = std::move(text);
    return true;
  }
  std::uint64_t offset = 0;
  std::uint32_t length = 0;
  if (!take_u64(buf, pos, offset) || !take_u32(buf, pos, length) || length == 0)
    return false;
  slot = Payload_ref{offset, length};
  return true;
}

namespace {

// The encoded size of one change side, exactly as encode_side writes it:
// inline text costs its bytes, a payload REFERENCE costs 12 bytes. Charging
// slot_length() here charged the bytes a reference points at, so a record
// citing a 2 GiB cut counted as 2 GiB and was rejected by the 256 MiB cap
// even though its encoding is tiny (the "history attach failed" bug).
std::size_t encoded_side_size(const Text_slot &slot) {
  if (const std::string *text = inline_text(slot))
    return sizeof(std::uint32_t) + text->size();
  return sizeof(std::uint64_t) + sizeof(std::uint32_t);
}

} // namespace

std::string encode_payload(const Transaction &txn) {
  std::string out;
  std::size_t hint =
      3 * sizeof(std::uint64_t) + 2 * sizeof(std::uint32_t) + txn.tag.size();
  for (const Change &c : txn.changes)
    hint += sizeof(std::uint64_t) + 1 + 2 * sizeof(std::uint32_t) +
            encoded_side_size(c.del_text) + encoded_side_size(c.ins_text);
  out.reserve(hint);
  put_u64(out, static_cast<std::uint64_t>(txn.cursor_before));
  put_u64(out, static_cast<std::uint64_t>(txn.cursor_after));
  put_u64(out, txn.timestamp);
  put_u32(out, static_cast<std::uint32_t>(txn.tag.size()));
  out.append(txn.tag);
  put_u32(out, static_cast<std::uint32_t>(txn.changes.size()));
  for (const Change &c : txn.changes) {
    put_u64(out, static_cast<std::uint64_t>(c.offset));
    std::uint8_t flags = 0;
    if (inline_text(c.del_text) != nullptr)
      flags |= 1;
    if (inline_text(c.ins_text) != nullptr)
      flags |= 2;
    out.push_back(static_cast<char>(flags));
    encode_side(out, c.del_text);
    encode_side(out, c.ins_text);
  }
  return out;
}

std::optional<Transaction> decode_payload(std::span<const std::byte> buf) {
  std::size_t pos = 0;
  std::uint64_t cursor_before = 0;
  std::uint64_t cursor_after = 0;
  std::uint64_t timestamp = 0;
  std::uint32_t tag_len = 0;
  std::uint32_t change_count = 0;
  Transaction txn;
  if (!take_u64(buf, pos, cursor_before) || !take_u64(buf, pos, cursor_after) ||
      !take_u64(buf, pos, timestamp) || !take_u32(buf, pos, tag_len) ||
      !take_string(buf, pos, tag_len, txn.tag) ||
      !take_u32(buf, pos, change_count))
    return std::nullopt;
  txn.cursor_before = static_cast<std::size_t>(cursor_before);
  txn.cursor_after = static_cast<std::size_t>(cursor_after);
  txn.timestamp = timestamp;

  // each change needs at least its fixed fields; reject a bogus count
  if (change_count >
      (buf.size() - pos) / (sizeof(std::uint64_t) + 2 * sizeof(std::uint32_t)))
    return std::nullopt;
  txn.changes.reserve(change_count);
  for (std::uint32_t i = 0; i < change_count; ++i) {
    std::uint64_t offset = 0;
    std::uint8_t flags = 0;
    Change c;
    if (!take_u64(buf, pos, offset) || !take_u8(buf, pos, flags) ||
        !decode_side(buf, pos, (flags & 1) != 0, c.del_text) ||
        !decode_side(buf, pos, (flags & 2) != 0, c.ins_text))
      return std::nullopt;
    c.offset = static_cast<std::size_t>(offset);
    txn.changes.push_back(std::move(c));
  }
  return txn;
}

} // namespace

std::size_t encoded_payload_size(const Record &record) {
  if (record.type == Record_type::head_move)
    return 2 * sizeof(std::uint64_t);
  // keeps in step with encode_payload: tag/count fields plus per-change
  // offset and both sides
  std::size_t size = 3 * sizeof(std::uint64_t) + 2 * sizeof(std::uint32_t) +
                     record.txn.tag.size();
  for (const Change &c : record.txn.changes)
    size += sizeof(std::uint64_t) + 1 + encoded_side_size(c.del_text) +
            encoded_side_size(c.ins_text);
  return size;
}

std::string encode_record(const Record &record) {
  const bool is_move = record.type == Record_type::head_move;
  std::string payload;
  if (is_move) {
    put_u64(payload, record.move_from);
    put_u64(payload, record.move_to);
  } else {
    payload = encode_payload(record.txn);
  }

  std::string out;
  out.reserve(kRecordHeaderSize + payload.size());
  out.append(kRecordMagic, 4);
  put_u16(out, kRecordVersion);
  put_u64(out, record.seq);
  put_u64(out, record.parent_seq);
  put_u16(out, static_cast<std::uint16_t>(record.type));
  put_u32(out, static_cast<std::uint32_t>(payload.size()));
  put_u32(out, crc32(std::as_bytes(std::span(payload.data(), payload.size()))));
  out.append(payload);
  return out;
}

std::optional<Decoded_record> decode_record(std::span<const std::byte> buf) {
  if (buf.size() < kRecordHeaderSize)
    return std::nullopt;
  std::size_t pos = 0;
  if (std::memcmp(buf.data(), kRecordMagic, 4) != 0)
    return std::nullopt;
  pos = 4;
  std::uint16_t version = 0;
  std::uint64_t seq = 0;
  std::uint64_t parent = 0;
  std::uint16_t type = 0;
  std::uint32_t len = 0;
  std::uint32_t crc = 0;
  if (!take_u16(buf, pos, version) || !take_u64(buf, pos, seq) ||
      !take_u64(buf, pos, parent) || !take_u16(buf, pos, type) ||
      !take_u32(buf, pos, len) || !take_u32(buf, pos, crc))
    return std::nullopt;
  if (version != kRecordVersion || !payload_fits(len) || len > buf.size() - pos)
    return std::nullopt;
  const auto payload = buf.subspan(pos, len);
  if (crc32(payload) != crc)
    return std::nullopt;

  Record record;
  record.seq = seq;
  record.parent_seq = parent;
  if (type == static_cast<std::uint16_t>(Record_type::head_move)) {
    if (len != 2 * sizeof(std::uint64_t))
      return std::nullopt;
    std::size_t p = 0;
    if (!take_u64(payload, p, record.move_from) ||
        !take_u64(payload, p, record.move_to))
      return std::nullopt;
  } else if (type == static_cast<std::uint16_t>(Record_type::changeset)) {
    auto txn = decode_payload(payload);
    if (!txn)
      return std::nullopt;
    record.txn = std::move(*txn);
  } else {
    return std::nullopt;
  }
  record.type = static_cast<Record_type>(type);
  return Decoded_record{std::move(record), kRecordHeaderSize + len};
}

Result<void> write_segment(const std::string &path,
                           const std::vector<Record> &records) {
  // Never write a record the reader would reject: one oversized record
  // makes read_segment fail, which discards the whole journal on open.
  for (const Record &record : records) {
    if (!payload_fits(encoded_payload_size(record)))
      return std::unexpected(Error{Error_code::io, path,
                                   "record payload exceeds the " +
                                       std::to_string(kMax_record_payload) +
                                       "-byte cap"});
  }
  std::uint64_t first = 0;
  std::uint64_t last = 0;
  if (!records.empty()) {
    first = records.front().seq;
    last = records.back().seq;
  }
  std::string out;
  out.append(kSegmentMagic, 4);
  put_u16(out, kSegmentVersion);
  put_u16(out, 0);
  put_u64(out, first);
  put_u64(out, last);
  put_u32(out, static_cast<std::uint32_t>(records.size()));
  put_u32(out, 0);
  static_assert(kSegmentHeaderSize == 32);
  for (const Record &record : records)
    out.append(encode_record(record));
  auto saved = file::write_atomic(path, out);
  if (!saved)
    return std::unexpected(
        Error{Error_code::io, path, file::message(saved.error())});
  return {};
}

Result<std::vector<Record>> read_segment(const std::string &path) {
  auto bytes = file::read_all(path);
  if (!bytes)
    return std::unexpected(
        Error{Error_code::io, path, file::message(bytes.error())});
  const auto corrupt = [&](std::string detail) {
    return std::unexpected(Error{Error_code::corrupt, path, std::move(detail)});
  };
  if (bytes->size() < kSegmentHeaderSize)
    return corrupt("short header");
  const auto buf = std::as_bytes(std::span(bytes->data(), bytes->size()));
  if (std::memcmp(buf.data(), kSegmentMagic, 4) != 0)
    return corrupt("bad magic");

  std::size_t pos = 4;
  std::uint16_t version = 0;
  std::uint16_t reserved16 = 0;
  std::uint64_t first = 0;
  std::uint64_t last = 0;
  std::uint32_t count = 0;
  std::uint32_t reserved32 = 0;
  if (!take_u16(buf, pos, version) || !take_u16(buf, pos, reserved16) ||
      !take_u64(buf, pos, first) || !take_u64(buf, pos, last) ||
      !take_u32(buf, pos, count) || !take_u32(buf, pos, reserved32))
    return corrupt("truncated header");
  if (version != kSegmentVersion)
    return corrupt("unsupported version");
  if ((count == 0 && (first != 0 || last != 0)) ||
      (count > 0 && (first == 0 || last < first)))
    return corrupt("inconsistent sequence range");
  if (count > (bytes->size() - kSegmentHeaderSize) / kRecordHeaderSize)
    return corrupt("record count exceeds file size");

  std::vector<Record> records;
  records.reserve(count);
  for (std::uint32_t i = 0; i < count; ++i) {
    auto decoded = decode_record(buf.subspan(pos));
    if (!decoded)
      return corrupt("bad record");
    pos += decoded->used;
    records.push_back(std::move(decoded->record));
  }
  if (pos != bytes->size())
    return corrupt("trailing bytes"); // header does not describe the file
  return records;
}

} // namespace otter::history

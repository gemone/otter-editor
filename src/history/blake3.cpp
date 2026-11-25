#include "history/blake3.h"

#include <blake3.h>

#include <algorithm>

namespace otter::history {

namespace {

std::string to_hex(std::span<const std::byte> bytes) {
  static constexpr char kDigits[] = "0123456789abcdef";
  std::string out(bytes.size() * 2, '\0');
  for (std::size_t i = 0; i < bytes.size(); ++i) {
    const auto value = static_cast<unsigned char>(bytes[i]);
    out[2 * i] = kDigits[value >> 4];
    out[2 * i + 1] = kDigits[value & 0x0f];
  }
  return out;
}

} // namespace

struct Blake3::Impl {
  blake3_hasher hasher;
};

Blake3::Blake3() : impl_(std::make_unique<Impl>()) {
  blake3_hasher_init(&impl_->hasher);
}

Blake3::~Blake3() = default;
Blake3::Blake3(Blake3 &&) noexcept = default;
Blake3 &Blake3::operator=(Blake3 &&) noexcept = default;

void Blake3::reset() { blake3_hasher_init(&impl_->hasher); }

void Blake3::update(std::string_view data) {
  blake3_hasher_update(&impl_->hasher, data.data(), data.size());
}

void Blake3::update(std::span<const std::byte> data) {
  blake3_hasher_update(&impl_->hasher, data.data(), data.size());
}

std::array<std::byte, 32> Blake3::digest() const {
  std::array<std::byte, 32> out{};
  blake3_hasher_finalize(
      &impl_->hasher, reinterpret_cast<std::uint8_t *>(out.data()), out.size());
  return out;
}

std::string Blake3::hex() const { return to_hex(digest()); }

std::array<std::byte, 32> blake3(std::span<const std::byte> data) {
  Blake3 hasher;
  hasher.update(data);
  return hasher.digest();
}

std::string blake3_hex(std::string_view data) {
  Blake3 hasher;
  hasher.update(data);
  return hasher.hex();
}

void Block_hash_builder::update(std::string_view chunk) {
  if (finished_)
    return; // finish() is terminal; later input would be silently dropped
  while (!chunk.empty()) {
    const std::uint64_t room = hash_block_size - block_fed_;
    const std::size_t take =
        static_cast<std::size_t>(std::min<std::uint64_t>(room, chunk.size()));
    hasher_.update(chunk.substr(0, take));
    block_fed_ += take;
    chunk.remove_prefix(take);
    if (block_fed_ == hash_block_size) {
      blocks_.push_back(hasher_.digest());
      hasher_.reset();
      block_fed_ = 0;
    }
  }
}

const std::vector<std::array<std::byte, 32>> &Block_hash_builder::finish() {
  if (!finished_) {
    if (block_fed_ > 0) // a trailing short block still counts
      blocks_.push_back(hasher_.digest());
    finished_ = true;
  }
  return blocks_;
}

} // namespace otter::history

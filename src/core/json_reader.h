// The shared nlohmann field readers for the small persisted-state files
// (linear histories, session file): a field with an absent key or a wrong
// type keeps its default instead of failing the file — the file may be
// hand-edited or written by an older version. The parse-site convention
// follows the JSON-RPC precedent: parse with allow_exceptions=false and
// treat is_discarded() as corrupt.

#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <type_traits>

#include <nlohmann/json.hpp>

namespace otter::core {

// A malformed value keeps the field's default: the file may be hand-edited
// or written by an older version.
inline std::optional<std::uint64_t> read_u64(const nlohmann::json &parent,
                                             const char *key) {
  const auto it = parent.find(key);
  if (it == parent.end() || !it->is_number_unsigned())
    return std::nullopt;
  return it->get<std::uint64_t>();
}

// Negative or float values are corrupt-for-this-field, not "zero".
inline std::optional<std::uint32_t> read_u32(const nlohmann::json &parent,
                                             const char *key) {
  const auto it = parent.find(key);
  if (it == parent.end() || !it->is_number_integer())
    return std::nullopt;
  const long long number = it->get<long long>();
  if (number < 0)
    return std::nullopt;
  return static_cast<std::uint32_t>(std::min<long long>(number, UINT32_MAX));
}

inline std::optional<std::int64_t> read_i64(const nlohmann::json &parent,
                                            const char *key) {
  const auto it = parent.find(key);
  if (it == parent.end() || !it->is_number_integer())
    return std::nullopt;
  return it->get<std::int64_t>();
}

inline std::optional<bool> read_bool(const nlohmann::json &parent,
                                     const char *key) {
  const auto it = parent.find(key);
  if (it == parent.end() || !it->is_boolean())
    return std::nullopt;
  return it->get<bool>();
}

inline std::optional<std::string> read_string(const nlohmann::json &parent,
                                              const char *key) {
  const auto it = parent.find(key);
  if (it == parent.end() || !it->is_string())
    return std::nullopt;
  return it->get<std::string>();
}

// Fractional fields (layout weights). An integral JSON number still reads
// (a hand-edited "weight": 4 is a fine 4.0).
inline std::optional<double> read_f64(const nlohmann::json &parent,
                                      const char *key) {
  const auto it = parent.find(key);
  if (it == parent.end() || !it->is_number())
    return std::nullopt;
  return it->get<double>();
}

// The parent+key form of the readers above, assigned straight into the
// target field (nothing to default-check when every field HAS a default).
// Type dispatch: std::string moves, bool reads through read_bool, unsigned
// integers clamp through read_u64's type check, signed through read_i64.
template <typename Target>
void read_into(const nlohmann::json &parent, const char *key, Target &target) {
  if constexpr (std::is_same_v<Target, std::string>) {
    if (auto value = read_string(parent, key))
      target = std::move(*value);
  } else if constexpr (std::is_same_v<Target, bool>) {
    if (auto value = read_bool(parent, key))
      target = *value;
  } else if constexpr (std::is_unsigned_v<Target>) {
    if (auto value = read_u64(parent, key))
      target = static_cast<Target>(*value);
  } else if constexpr (std::is_floating_point_v<Target>) {
    // BEFORE the signed branch: is_signed_v<float> is true (floating-point
    // counts as signed), so a later signed branch would shadow this one and
    // read_i64's is_number_integer() gate would silently drop every
    // fractional value (the layout weights flattened to 1.0 on restore).
    if (auto value = read_f64(parent, key))
      target = static_cast<Target>(*value);
  } else if constexpr (std::is_signed_v<Target>) {
    if (auto value = read_i64(parent, key))
      target = static_cast<Target>(*value);
  }
}

} // namespace otter::core

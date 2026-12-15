// The application version and the manifest compatibility gate (phase 20).
//
// xmake passes the project version as OTTER_VERSION_STRING (xmake.lua's
// otter_version()), so the binary, the Lua API and the manifest check all
// read one string. The fallback keeps one-off tool builds (a stray compiler
// invocation) working; it deliberately mirrors the current release version.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#ifndef OTTER_VERSION_STRING
#define OTTER_VERSION_STRING "0.20.0-dev"
#endif

namespace otter {

inline constexpr std::string_view kOtterVersion = OTTER_VERSION_STRING;

// A strict MAJOR.MINOR.PATCH triple. `min_otter_version` accepts exactly
// this form: no pre-release/build suffix, no missing component, no leading
// zero (except "0").
struct Semver {
  std::uint32_t major = 0;
  std::uint32_t minor = 0;
  std::uint32_t patch = 0;

  friend bool operator==(const Semver &, const Semver &) = default;
};

// Strict parse: "1.2.3" -> Semver, anything else -> nullopt.
inline std::optional<Semver> parse_semver(std::string_view text) {
  Semver out;
  std::uint32_t *parts[3] = {&out.major, &out.minor, &out.patch};
  for (int i = 0; i < 3; ++i) {
    if (text.empty() || text.front() < '0' || text.front() > '9')
      return std::nullopt;
    const bool leading_zero = text.front() == '0';
    std::uint64_t value = 0;
    std::size_t digits = 0;
    while (!text.empty() && text.front() >= '0' && text.front() <= '9') {
      if (digits == 10)
        return std::nullopt; // already wider than uint32 can represent
      value = value * 10 + static_cast<unsigned>(text.front() - '0');
      if (value > 0xFFFFFFFFull)
        return std::nullopt;
      ++digits;
      text.remove_prefix(1);
    }
    if (leading_zero && digits != 1)
      return std::nullopt;
    *parts[i] = static_cast<std::uint32_t>(value);
    if (i < 2) {
      if (text.empty() || text.front() != '.')
        return std::nullopt;
      text.remove_prefix(1);
    }
  }
  if (!text.empty())
    return std::nullopt;
  return out;
}

// The build's own version may carry a suffix ("0.20.0-dev"); only the
// numeric triple participates in comparisons.
inline std::optional<Semver> parse_build_semver(std::string_view text) {
  const std::size_t suffix = text.find_first_of("-+");
  if (suffix != std::string_view::npos)
    text = text.substr(0, suffix);
  return parse_semver(text);
}

// Negative when lhs < rhs, zero when equal, positive when lhs > rhs.
inline int compare_semver(const Semver &lhs, const Semver &rhs) {
  if (lhs.major != rhs.major)
    return lhs.major < rhs.major ? -1 : 1;
  if (lhs.minor != rhs.minor)
    return lhs.minor < rhs.minor ? -1 : 1;
  if (lhs.patch != rhs.patch)
    return lhs.patch < rhs.patch ? -1 : 1;
  return 0;
}

// True when a plugin's `min_otter_version` is malformed or newer than this
// build; `error` receives a user-facing reason. A build with an unparsable
// version fails closed (the plugin is rejected rather than silently loaded).
inline bool version_too_new(std::string_view required, std::string &error) {
  const std::optional<Semver> want = parse_semver(required);
  if (!want) {
    error = "min_otter_version must be MAJOR.MINOR.PATCH";
    return true;
  }
  const std::optional<Semver> have = parse_build_semver(kOtterVersion);
  if (!have) {
    error = "this build's version is not comparable: " +
            std::string(kOtterVersion);
    return true;
  }
  if (compare_semver(*want, *have) > 0) {
    error = "min_otter_version " + std::string(required) +
            " is newer than this build (" + std::string(kOtterVersion) + ")";
    return true;
  }
  return false;
}

} // namespace otter

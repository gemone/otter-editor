#include "lsp/uri.h"

#include <cctype>

namespace otter::lsp {

namespace {

bool is_unreserved(unsigned char c) {
  return std::isalnum(c) != 0 || c == '-' || c == '.' || c == '_' || c == '~';
}

int hex_value(char c) {
  if (c >= '0' && c <= '9')
    return c - '0';
  if (c >= 'a' && c <= 'f')
    return c - 'a' + 10;
  if (c >= 'A' && c <= 'F')
    return c - 'A' + 10;
  return -1;
}

} // namespace

std::string path_to_uri(const std::filesystem::path &path) {
  std::error_code ec;
  std::filesystem::path absolute = std::filesystem::weakly_canonical(path, ec);
  if (ec || absolute.empty())
    absolute = std::filesystem::absolute(path, ec);
  const std::string generic = absolute.generic_string();

  std::string out = "file://";
#ifdef _WIN32
  out += '/'; // C:/dir -> file:///C:/dir
#endif
  static constexpr char kHex[] = "0123456789ABCDEF";
  for (const unsigned char c : generic) {
    if (is_unreserved(c) || c == '/') {
      out += static_cast<char>(c);
    } else {
      out += '%';
      out += kHex[c >> 4];
      out += kHex[c & 0x0F];
    }
  }
  return out;
}

std::filesystem::path uri_to_path(std::string_view uri) {
  constexpr std::string_view kPrefix = "file://";
  if (!uri.starts_with(kPrefix))
    return {};
  uri.remove_prefix(kPrefix.size());

  std::string decoded;
  decoded.reserve(uri.size());
  for (std::size_t i = 0; i < uri.size(); ++i) {
    if (uri[i] == '%' && i + 2 < uri.size()) {
      const int hi = hex_value(uri[i + 1]);
      const int lo = hex_value(uri[i + 2]);
      if (hi >= 0 && lo >= 0) {
        decoded += static_cast<char>((hi << 4) | lo);
        i += 2;
        continue;
      }
    }
    decoded += uri[i];
  }
#ifdef _WIN32
  // file:///C:/dir decodes to /C:/dir; the drive letter owns the path.
  if (decoded.size() > 2 && decoded[0] == '/' &&
      std::isalpha(static_cast<unsigned char>(decoded[1])) != 0 &&
      decoded[2] == ':')
    decoded.erase(0, 1);
#endif
  return std::filesystem::path(decoded);
}

} // namespace otter::lsp

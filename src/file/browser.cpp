#include "file/browser.h"

#include <algorithm>
#include <system_error>

namespace otter::file {

namespace {

// Names are UTF-8: path::string() throws on Windows for a code page the name
// cannot use, and the listing only needs a byte string for display/matching.
std::string utf8_name(const std::filesystem::path &path) {
  try {
    const std::u8string u8 = path.filename().u8string();
    return std::string(reinterpret_cast<const char *>(u8.data()), u8.size());
  } catch (const std::system_error &) {
    return {};
  }
}

bool name_less(const Browser_entry &a, const Browser_entry &b) {
  const std::size_t n = std::min(a.name.size(), b.name.size());
  for (std::size_t i = 0; i < n; ++i) {
    const unsigned char ca = static_cast<unsigned char>(a.name[i]);
    const unsigned char cb = static_cast<unsigned char>(b.name[i]);
    const unsigned char la = ca >= 'A' && ca <= 'Z' ? ca + 32 : ca;
    const unsigned char lb = cb >= 'A' && cb <= 'Z' ? cb + 32 : cb;
    if (la != lb)
      return la < lb;
  }
  return a.name.size() < b.name.size();
}

} // namespace

bool Browser::set_dir(const std::filesystem::path &dir) {
  std::error_code ec;
  const std::filesystem::path absolute = std::filesystem::absolute(dir, ec);
  const std::filesystem::path target = ec ? dir : absolute;
  if (!std::filesystem::is_directory(target, ec) || ec)
    return false;
  dir_ = target.lexically_normal();
  load();
  return true;
}

bool Browser::up() {
  if (dir_.empty())
    return false;
  const std::filesystem::path parent = dir_.parent_path();
  if (parent.empty() || parent == dir_)
    return false;
  return set_dir(parent);
}

void Browser::load() {
  entries_.clear();
  std::error_code ec;
  if (std::filesystem::is_directory(dir_, ec) && !ec) {
    // ".." is a synthetic entry: the parent itself, when there is one.
    const std::filesystem::path parent = dir_.parent_path();
    if (!parent.empty() && parent != dir_) {
      entries_.push_back({parent, "..", true});
    }
    std::vector<Browser_entry> rest;
    for (const std::filesystem::directory_entry &entry :
         std::filesystem::directory_iterator(
             dir_, std::filesystem::directory_options::skip_permission_denied,
             ec)) {
      std::error_code type_ec;
      const bool is_dir = entry.is_directory(type_ec) && !type_ec;
      std::string name = utf8_name(entry.path());
      if (name.empty())
        continue;
      rest.push_back({entry.path(), std::move(name), is_dir});
    }
    std::sort(rest.begin(), rest.end(),
              [](const Browser_entry &a, const Browser_entry &b) {
                if (a.is_dir != b.is_dir)
                  return a.is_dir;
                return name_less(a, b);
              });
    for (file::Browser_entry &entry : rest)
      entries_.push_back(std::move(entry));
  }
  // A failed iteration leaves only the parent hop (or nothing), which is the
  // same "unreadable directory" contract the tree uses.
}

} // namespace otter::file

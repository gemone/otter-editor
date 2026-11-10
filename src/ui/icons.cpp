#include "ui/icons.h"

#include <cctype>
#include <utility>

namespace otter::ui {

namespace {

// The single case-folding primitive: the lowercase helper, the equality probe
// and the map comparator all fold through this. Returning unsigned char keeps
// tolower defined for bytes >= 0x80 and preserves the 0-255 ordering the
// comparator had when it compared tolower ints directly.
unsigned char fold_char(char c) {
  return static_cast<unsigned char>(
      std::tolower(static_cast<unsigned char>(c)));
}

std::string lower(std::string_view text) {
  std::string out(text);
  for (char &c : out)
    c = static_cast<char>(fold_char(c));
  return out;
}

bool ci_equal(std::string_view a, std::string_view b) {
  if (a.size() != b.size())
    return false;
  for (std::size_t i = 0; i < a.size(); ++i)
    if (fold_char(a[i]) != fold_char(b[i]))
      return false;
  return true;
}

// The final suffix of `name`, dot included, without allocating: the same
// boundary rule as normalise_extension (a dotfile or a trailing dot has no
// extension) but as a view into the caller's buffer. lookup() uses this to
// probe the extension tier without building a lowercased key per row.
std::string_view extension_view(std::string_view name) {
  const std::size_t dot = name.rfind('.');
  if (dot == std::string_view::npos || dot == 0 || dot + 1 >= name.size())
    return {};
  return name.substr(dot);
}

// The single source of extension -> category. Every extension is lowercase
// and dot-prefixed; the table is scanned linearly (a few dozen entries, at
// most a viewport of rows per frame).
struct Category_entry {
  std::string_view extension;
  File_category category;
};

constexpr Category_entry kCategories[] = {
    // Source code and scripts.
    {".c", File_category::source},
    {".cc", File_category::source},
    {".cpp", File_category::source},
    {".cxx", File_category::source},
    {".h", File_category::source},
    {".hh", File_category::source},
    {".hpp", File_category::source},
    {".hxx", File_category::source},
    {".lua", File_category::source},
    {".py", File_category::source},
    {".rs", File_category::source},
    {".go", File_category::source},
    {".js", File_category::source},
    {".ts", File_category::source},
    {".tsx", File_category::source},
    {".jsx", File_category::source},
    {".java", File_category::source},
    {".kt", File_category::source},
    {".sh", File_category::source},
    {".bash", File_category::source},
    {".zsh", File_category::source},
    // Prose and documentation.
    {".md", File_category::doc},
    {".markdown", File_category::doc},
    {".org", File_category::doc},
    {".txt", File_category::doc},
    {".rst", File_category::doc},
    {".adoc", File_category::doc},
    // Build and tool configuration.
    {".json", File_category::config},
    {".yaml", File_category::config},
    {".yml", File_category::config},
    {".toml", File_category::config},
    {".ini", File_category::config},
    {".cfg", File_category::config},
    {".conf", File_category::config},
    {".cmake", File_category::config},
    // Dotfiles reach here through lookup()'s whole-name fallback; the dot is
    // what makes them look like extensions in the first place.
    {".gitignore", File_category::config},
    {".editorconfig", File_category::config},
    // Raster and vector images.
    {".png", File_category::image},
    {".jpg", File_category::image},
    {".jpeg", File_category::image},
    {".gif", File_category::image},
    {".bmp", File_category::image},
    {".svg", File_category::image},
    {".webp", File_category::image},
    {".ico", File_category::image},
    // Objects, libraries, executables and archives.
    {".o", File_category::binary},
    {".obj", File_category::binary},
    {".a", File_category::binary},
    {".lib", File_category::binary},
    {".so", File_category::binary},
    {".dll", File_category::binary},
    {".dylib", File_category::binary},
    {".exe", File_category::binary},
    {".bin", File_category::binary},
    {".wasm", File_category::binary},
    {".zip", File_category::binary},
    {".gz", File_category::binary},
    {".tar", File_category::binary},
    {".xz", File_category::binary},
    {".7z", File_category::binary},
};

// Classification of an already dot-prefixed key. Folding case in the compare
// (instead of lowering a copy) keeps lookup() allocation-free per row; the
// linear scan is bounded by kCategories.
File_category classify_key(std::string_view key) {
  if (key.empty())
    return File_category::unknown;
  for (const Category_entry &entry : kCategories)
    if (ci_equal(entry.extension, key))
      return entry.category;
  return File_category::unknown;
}

// Normalise a set_extension key to the shape lookup() queries: a bare token
// ("cpp") gains a dot, a single suffix (".cpp") or dotfile (".profile") is
// kept whole, and a multi-dot key ("tar.gz", ".tar.gz") reduces to its final
// suffix (".gz"). The reduction routes through normalise_extension(), so the
// override key, classify() and lookup() all share one final-suffix rule.
std::string normalise_override_key(std::string_view key) {
  if (key.empty())
    return {};
  if (key.front() == '.') {
    // ".cpp" or ".profile" has no second dot: the whole key is the suffix.
    if (key.find('.', 1) == std::string_view::npos)
      return std::string(key);
    return Icon_map::normalise_extension(key); // ".tar.gz" -> ".gz"
  }
  if (key.find('.') == std::string_view::npos) {
    std::string text(key);
    text.insert(text.begin(), '.');
    return text; // "cpp" -> ".cpp"
  }
  return Icon_map::normalise_extension(key); // "tar.gz" -> ".gz"
}

} // namespace

Icon_map::Icon_map() {
  // BMP geometry glyphs that the bundled Unifont covers, so the tree stays
  // readable without the optional icon font.
  dir_[0] = Icon{"\xE2\x96\xB8", "icon.dir"}; // U+25B8 ▸
  dir_[1] = Icon{"\xE2\x96\xBE", "icon.dir"}; // U+25BE ▾

  category_[index_of(File_category::source)] =
      Icon{"\xE2\x97\x8F", "icon.source"}; // U+25CF ●
  category_[index_of(File_category::doc)] =
      Icon{"\xE2\x97\x86", "icon.doc"}; // U+25C6 ◆
  category_[index_of(File_category::config)] =
      Icon{"\xE2\x97\x87", "icon.config"}; // U+25C7 ◇
  category_[index_of(File_category::image)] =
      Icon{"\xE2\x96\xA3", "icon.image"}; // U+25A3 ▣
  category_[index_of(File_category::binary)] =
      Icon{"\xE2\xAC\x9A", "icon.binary"}; // U+2B1A ⬚
  category_[index_of(File_category::unknown)] =
      Icon{"\xC2\xB7", "icon.unknown"}; // U+00B7 ·

  // Build files are the classic "no extension, still recognisable" case.
  by_name_ = {
      {"Makefile", Icon{"\xE2\x9A\x99", "icon.config"}}, // U+2699 ⚙
      {"CMakeLists.txt", Icon{"\xE2\x9A\x99", "icon.config"}},
  };
}

const Icon &Icon_map::dir_icon(bool expanded) const {
  return dir_[expanded ? 1 : 0];
}

const Icon &Icon_map::category_icon(File_category category) const {
  return category_[index_of(category)];
}

std::string Icon_map::normalise_extension(std::string_view name) {
  // The boundary rule lives in extension_view(); lowercasing here keeps the
  // public contract (".CPP" -> ".cpp") while lookup() uses the view directly.
  return lower(extension_view(name));
}

File_category Icon_map::classify(std::string_view extension) {
  // Same final-suffix reduction as lookup()'s override keys, so
  // classify("tar.gz") agrees with lookup("a.tar.gz") instead of treating the
  // whole string as one token.
  return classify_key(normalise_override_key(extension));
}

const Icon &Icon_map::lookup(std::string_view name) const {
  if (name.empty())
    return category_icon(File_category::unknown);
  // Exact names win and are case-sensitive: "Makefile" is not "makefile".
  if (const auto it = by_name_.find(name); it != by_name_.end())
    return it->second;
  // A dotfile has no extension, but its whole name is still a useful key
  // (".gitignore"), so the override table and the category table see it.
  std::string_view extension = extension_view(name);
  if (extension.empty() && name.size() > 1 && name.front() == '.')
    extension = name;
  // The comparator folds case, so the raw suffix (not a lowered copy) probes
  // the map: no allocation in the per-row path.
  if (const auto it = by_extension_.find(extension); it != by_extension_.end())
    return it->second;
  return category_icon(classify_key(extension));
}

void Icon_map::set_dir_icon(bool expanded, Icon icon) {
  dir_[expanded ? 1 : 0] = std::move(icon);
}

void Icon_map::set_name(std::string_view name, Icon icon) {
  if (name.empty())
    return;
  by_name_.insert_or_assign(std::string(name), std::move(icon));
}

void Icon_map::set_extension(std::string_view extension, Icon icon) {
  if (extension.empty())
    return;
  // Reduce to the same key lookup() derives, so "tar.gz" registers ".gz"
  // (case is folded by Extension_less, not baked into the stored key).
  by_extension_.insert_or_assign(normalise_override_key(extension),
                                 std::move(icon));
}

bool Icon_map::Extension_less::operator()(std::string_view a,
                                          std::string_view b) const {
  const std::size_t common = a.size() < b.size() ? a.size() : b.size();
  for (std::size_t i = 0; i < common; ++i) {
    const unsigned char ca = fold_char(a[i]);
    const unsigned char cb = fold_char(b[i]);
    if (ca != cb)
      return ca < cb;
  }
  return a.size() < b.size();
}

void Icon_map::set_category(File_category category, Icon icon) {
  category_[index_of(category)] = std::move(icon);
}

} // namespace otter::ui

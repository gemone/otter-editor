// Shared test fixture: a temp file plus its read-only mapping. Declare it
// BEFORE the Document/Rope so the content holder dies first; the destructor
// then drops the mapping and removes the file (Windows cannot unlink a
// mapped file).

#pragma once

#include <doctest/doctest.h>

#include "platform/mmap.h"

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>

namespace otter::test {

struct Mapped_blob {
  std::filesystem::path path;
  std::shared_ptr<const otter::platform::Mapped_file> file;

  Mapped_blob() = default;
  Mapped_blob(Mapped_blob &&other) noexcept
      : path(std::move(other.path)), file(std::move(other.file)) {
    other.path.clear();
  }
  Mapped_blob &operator=(Mapped_blob &&other) noexcept {
    if (this != &other) {
      cleanup();
      path = std::move(other.path);
      file = std::move(other.file);
      other.path.clear();
    }
    return *this;
  }
  Mapped_blob(const Mapped_blob &) = delete;
  Mapped_blob &operator=(const Mapped_blob &) = delete;
  ~Mapped_blob() { cleanup(); }

private:
  void cleanup() {
    file.reset();
    if (!path.empty()) {
      std::error_code ec;
      std::filesystem::remove(path, ec);
      path.clear();
    }
  }
};

inline Mapped_blob make_blob(const std::string &name, std::string_view text) {
  Mapped_blob blob;
  blob.path = std::filesystem::temp_directory_path() / name;
  {
    std::ofstream out(blob.path, std::ios::binary | std::ios::trunc);
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
  }
  auto opened = otter::platform::Mapped_file::open(blob.path.string());
  REQUIRE(opened.has_value());
  blob.file =
      std::make_shared<const otter::platform::Mapped_file>(std::move(*opened));
  return blob;
}

} // namespace otter::test

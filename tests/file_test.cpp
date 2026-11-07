// FileSession: verbatim load, atomic save / save_as, display names.
// No Document, no SDL — plain disk round trips under /tmp.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "env_helper.h"
#include "file/file.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>

#ifndef _WIN32
#include <sys/stat.h>
#endif

using otter::file::File_session;

namespace {

std::string read_back(const std::string &path) {
  std::ifstream in(path, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(in)), {});
}

bool exists(const std::string &path) { return std::ifstream(path).good(); }

} // namespace

TEST_CASE("load reads bytes verbatim and tracks the path") {
  const std::string path = otter::test::temp_path("otter_fs_load.txt");
  {
    std::ofstream out(path, std::ios::binary);
    out << "alpha\r\n第二行\n"; // CRLF kept as-is: no newline translation
  }

  File_session s;
  const auto loaded = s.load(path);
  REQUIRE(loaded);
  CHECK(*loaded == "alpha\r\n第二行\n");
  CHECK(s.path() == path);
  CHECK(s.has_path());
  CHECK(s.display_name() == "otter_fs_load.txt");

  // a failed load keeps the previous session state
  const auto missing =
      s.load(otter::test::temp_path("otter_fs_no_such_file.txt"));
  REQUIRE_FALSE(missing);
  CHECK(missing.error().code == otter::file::Error_code::open_failed);
  CHECK(s.path() == path);
}

TEST_CASE("save and save_as write atomically and leave no temp behind") {
  const std::string path = otter::test::temp_path("otter_fs_save.txt");
  std::remove(path.c_str());

  File_session s;
  REQUIRE(s.save_as(path, "one\n"));
  CHECK(read_back(path) == "one\n");
  CHECK(s.path() == path);

  REQUIRE(s.save("two\n")); // overwrite through tmp + rename
  CHECK(read_back(path) == "two\n");
  CHECK_FALSE(exists(otter::file::temp_path_for(path)));

  File_session fresh;
  const auto no_path = fresh.save("x"); // no path yet: save_as required
  REQUIRE_FALSE(no_path);
  CHECK(no_path.error().code == otter::file::Error_code::no_path);
}

#ifndef _WIN32
TEST_CASE("save preserves the target file's permissions") {
  const std::string path = otter::test::temp_path("otter_fs_mode.txt");
  std::remove(path.c_str());

  File_session s;
  REQUIRE(s.save_as(path, "one\n"));
  REQUIRE(::chmod(path.c_str(), 0600) == 0);

  REQUIRE(s.save("two\n")); // tmp + rename must keep the original mode
  struct stat st{};
  REQUIRE(::stat(path.c_str(), &st) == 0);
  CHECK((st.st_mode & 0777) == 0600);
  std::remove(path.c_str());
}
#endif

TEST_CASE("display_name: untitled and both separators") {
  File_session s;
  CHECK(s.display_name() == "Untitled");

  // '/' is a separator on every platform
  std::filesystem::create_directories(otter::test::temp_path("otter_fs_slash"));
  const std::string slashy =
      otter::test::temp_path("otter_fs_slash") + "/name.txt";
  REQUIRE(s.save_as(slashy, "x"));
  CHECK(s.display_name() == "name.txt");

#ifndef _WIN32
  // a backslash is a legal (if odd) posix filename character — enough to
  // exercise the windows-separator branch without a windows filesystem
  const std::string odd = otter::test::temp_path("otter_fs_bw\\name.txt");
#else
  // on windows '\' is the native separator: use a real subdirectory
  std::filesystem::create_directories(otter::test::temp_path("otter_fs_bw"));
  const std::string odd = otter::test::temp_path("otter_fs_bw") + "\\name.txt";
#endif
  std::remove(odd.c_str());
  REQUIRE(s.save_as(odd, "x"));
  CHECK(s.display_name() == "name.txt");
  std::remove(odd.c_str());
}

TEST_CASE("write_atomic_stream writes chunks atomically") {
  const std::string path = otter::test::temp_path("otter_fs_stream.txt");
  std::remove(path.c_str());

  auto written = otter::file::write_atomic_stream(
      path, [](const otter::file::Sink &sink) -> otter::file::Result<void> {
        for (const std::string_view piece : {"alpha\n", "第二行\n", "omega"}) {
          if (auto w = sink(piece); !w)
            return w;
        }
        return {};
      });
  REQUIRE(written);
  CHECK(written->empty()); // no aside for an unmapped target
  CHECK(read_back(path) == "alpha\n第二行\nomega");
  CHECK_FALSE(exists(otter::file::temp_path_for(path)));

  // A producer failure leaves the previous content untouched, no temp file,
  // and propagates the producer's own error.
  auto failed = otter::file::write_atomic_stream(
      path, [&](const otter::file::Sink &sink) -> otter::file::Result<void> {
        if (auto w = sink("junk"); !w)
          return w;
        return std::unexpected(otter::file::Error{
            otter::file::Error_code::write_failed, path, 0, "boom"});
      });
  REQUIRE_FALSE(failed);
  CHECK(failed.error().detail == "boom");
  CHECK(read_back(path) == "alpha\n第二行\nomega");
  CHECK_FALSE(exists(otter::file::temp_path_for(path)));
  std::remove(path.c_str());
}

TEST_CASE("streaming session saves adopt the path") {
  const std::string path =
      otter::test::temp_path("otter_fs_stream_session.txt");
  std::remove(path.c_str());
  File_session s;
  const auto produce = [](std::string_view text) {
    return [text](const otter::file::Sink &sink) -> otter::file::Result<void> {
      return sink(text);
    };
  };

  auto written = s.save_as_streaming(path, produce("one\n"));
  REQUIRE(written);
  CHECK(s.path() == path);
  CHECK(read_back(path) == "one\n");

  auto again = s.save_streaming(produce("two\n"));
  REQUIRE(again);
  CHECK(read_back(path) == "two\n");

  File_session fresh;
  auto no_path = fresh.save_streaming(produce("x"));
  REQUIRE_FALSE(no_path);
  CHECK(no_path.error().code == otter::file::Error_code::no_path);
  std::remove(path.c_str());
}

TEST_CASE("concurrent write_atomic calls never mix two writers' bytes") {
  const std::string dir = otter::test::fresh_temp_dir("otter_fs_concurrent");
  std::filesystem::create_directories(dir);
  const std::string path = dir + "/shared.txt";
  const std::string a(1024 * 1024, 'A');
  const std::string b(1024 * 1024, 'B');

  bool failed_a = false;
  bool failed_b = false;
  std::thread thread_a([&] {
    for (int i = 0; i < 10; ++i)
      failed_a = failed_a || !otter::file::write_atomic(path, a);
  });
  std::thread thread_b([&] {
    for (int i = 0; i < 10; ++i)
      failed_b = failed_b || !otter::file::write_atomic(path, b);
  });
  thread_a.join();
  thread_b.join();
  CHECK_FALSE(failed_a);
  CHECK_FALSE(failed_b);

  // Whatever the interleaving, the published file is one whole writer's
  // buffer — never a mixture of the two temp streams.
  const std::string content = read_back(path);
  REQUIRE(content.size() == a.size());
  CHECK((content == a || content == b));

  for (const auto &entry : std::filesystem::directory_iterator(dir))
    CHECK(entry.path().filename().string().find(".otter-tmp-") ==
          std::string::npos);
  std::filesystem::remove_all(dir);
}

TEST_CASE("recover_interrupted_save sweeps stale save temps") {
  const std::string dir = otter::test::fresh_temp_dir("otter_fs_sweep");
  std::filesystem::create_directories(dir);
  const std::string path = dir + "/doc.txt";
  {
    std::ofstream out(path, std::ios::binary);
    out << "x";
  }
  // A crashed writer's temp (old) must go; a live writer's fresh temp stays.
  const std::string stale = otter::file::temp_path_for(path);
  const std::string live =
      path + std::string(otter::file::kTemp_infix) + "live";
  {
    std::ofstream out(stale, std::ios::binary);
    out << "stale";
  }
  {
    std::ofstream out(live, std::ios::binary);
    out << "live";
  }
  std::error_code ec;
  std::filesystem::last_write_time(
      stale,
      std::filesystem::file_time_type::clock::now() - std::chrono::hours(2),
      ec);
  REQUIRE_FALSE(ec);

  otter::file::recover_interrupted_save(path);
  CHECK_FALSE(std::filesystem::exists(stale));
  CHECK(std::filesystem::exists(live));
  std::filesystem::remove_all(dir);
}

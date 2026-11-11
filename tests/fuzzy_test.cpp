// Fuzzy file finder: background indexing, the generation guard, and the
// deterministic ranking. SDL-free — plain disk round trips under fresh temp
// directories, no window and no Document.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "env_helper.h"
#include "file/fuzzy.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

namespace {

namespace fs = std::filesystem;

// One disposable directory per case, removed on scope exit.
struct Temp_tree {
  explicit Temp_tree(const std::string &name)
      : root(otter::test::fresh_temp_dir(name)) {
    std::error_code ec;
    fs::create_directories(root, ec);
  }
  ~Temp_tree() {
    std::error_code ec;
    fs::remove_all(root, ec);
  }
  Temp_tree(const Temp_tree &) = delete;
  Temp_tree &operator=(const Temp_tree &) = delete;

  // Names in this suite are UTF-8. A plain fs::path(std::string) would decode
  // them with the ANSI code page on Windows, creating a mojibake file while
  // the index stores the real UTF-8 bytes.
  static fs::path utf8_path(const std::string &text) {
    return fs::path(std::u8string(
        reinterpret_cast<const char8_t *>(text.data()), text.size()));
  }

  // Create a file, creating any missing parent directories (so a nested
  // relative name like "src/main.cpp" needs no separate dir() call).
  void file(const std::string &name, const std::string &text = "") const {
    const fs::path path = root / utf8_path(name);
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::binary);
    out << text;
  }
  void dir(const std::string &name) const {
    std::error_code ec;
    fs::create_directories(root / utf8_path(name), ec);
  }

  fs::path root;
};

// Poll the published generation with an explicit bounded deadline: the
// worker runs on another thread, so tests never assert on timing alone.
bool wait_ready(const otter::file::Fuzzy_finder &finder,
                std::uint64_t generation,
                std::chrono::milliseconds timeout = std::chrono::seconds(5)) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (finder.index_ready() < generation &&
         std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  return finder.index_ready() >= generation;
}

} // namespace

TEST_CASE("fuzzy ranks an exact/prefix match above a scattered one") {
  Temp_tree tree("otter_fuzzy_rank");
  tree.file("src/main.cpp");
  tree.file("src/m_a_i_n.cpp");

  otter::file::Fuzzy_finder finder;
  finder.rebuild_index(tree.root);
  REQUIRE(wait_ready(finder, 1));

  const auto hits = finder.search("main");
  REQUIRE(hits.size() == 2);
  CHECK(hits[0].path == "src/main.cpp");
  CHECK(hits[1].path == "src/m_a_i_n.cpp");
  CHECK(hits[0].score > hits[1].score);
}

TEST_CASE("fuzzy rewards a word/path boundary start") {
  Temp_tree tree("otter_fuzzy_boundary");
  tree.file("src/cp.cpp");
  tree.file("src/acp_x.cpp");

  otter::file::Fuzzy_finder finder;
  finder.rebuild_index(tree.root);
  REQUIRE(wait_ready(finder, 1));

  const auto hits = finder.search("cp");
  REQUIRE(hits.size() == 2);
  CHECK(hits[0].path == "src/cp.cpp"); // matched right after '/'
  CHECK(hits[1].path == "src/acp_x.cpp");
}

TEST_CASE("fuzzy rewards case-exact matches") {
  Temp_tree tree("otter_fuzzy_case");
  tree.file("Readme.md");
  tree.file("readme_old.md");

  otter::file::Fuzzy_finder finder;
  finder.rebuild_index(tree.root);
  REQUIRE(wait_ready(finder, 1));

  const auto hits = finder.search("Readme");
  REQUIRE(hits.size() == 2);
  CHECK(hits[0].path == "Readme.md");
  CHECK(hits[1].path == "readme_old.md");
}

TEST_CASE("fuzzy caps max_results and is deterministic") {
  Temp_tree tree("otter_fuzzy_cap");
  for (int i = 0; i < 100; ++i)
    tree.file("f" + std::to_string(100 + i) + ".txt");

  otter::file::Fuzzy_finder finder;
  finder.rebuild_index(tree.root);
  REQUIRE(wait_ready(finder, 1));

  const auto first = finder.search("f", 5);
  const auto second = finder.search("f", 5);
  REQUIRE(first.size() == 5);
  REQUIRE(second.size() == 5);
  for (std::size_t i = 0; i < first.size(); ++i) {
    CHECK(first[i].path == second[i].path);
    CHECK(first[i].score == second[i].score);
  }
}

TEST_CASE("fuzzy empty query returns the first paths in index order") {
  Temp_tree tree("otter_fuzzy_empty");
  tree.file("b.txt");
  tree.file("a.txt");
  tree.file("c.txt");

  otter::file::Fuzzy_finder finder;
  finder.rebuild_index(tree.root);
  REQUIRE(wait_ready(finder, 1));

  const auto hits = finder.search("", 10);
  REQUIRE(hits.size() == 3);
  CHECK(hits[0].path == "a.txt");
  CHECK(hits[1].path == "b.txt");
  CHECK(hits[2].path == "c.txt");
  for (const auto &hit : hits) {
    CHECK(hit.score == 0);
    CHECK(hit.positions.empty());
  }
  // The limit still applies to the empty query.
  CHECK(finder.search("", 2).size() == 2);
}

TEST_CASE("fuzzy excludes hidden and ignored entries and their subtrees") {
  Temp_tree tree("otter_fuzzy_ignore");
  tree.file(".hidden.txt");
  tree.file(".git/config");
  tree.file("node_modules/x.js");
  tree.file("target/out");
  tree.file("build/obj");
  tree.file("visible.txt");

  otter::file::Fuzzy_finder finder;
  finder.rebuild_index(tree.root);
  REQUIRE(wait_ready(finder, 1));

  CHECK(finder.index_size() == 1);
  const auto hits = finder.search("visible");
  REQUIRE(hits.size() == 1);
  CHECK(hits[0].path == "visible.txt");
  CHECK(finder.search("config").empty());
  CHECK(finder.search("x.js").empty());
}

TEST_CASE("fuzzy generation guard drops a stale scan") {
  Temp_tree first("otter_fuzzy_gen_first");
  first.file("only_first.txt");
  Temp_tree second("otter_fuzzy_gen_second");
  second.file("only_second.txt");

  otter::file::Fuzzy_finder finder;
  // Two rebuilds back to back: the first scan must not publish over the
  // second (its generation is already stale when it reaches the mutex).
  finder.rebuild_index(first.root);
  finder.rebuild_index(second.root);
  REQUIRE(wait_ready(finder, 2));
  CHECK(finder.index_ready() == 2);

  CHECK(finder.search("only_first").empty());
  const auto hits = finder.search("only_second");
  REQUIRE(hits.size() == 1);
  CHECK(hits[0].path == "only_second.txt");
  CHECK(finder.root() == second.root);
}

TEST_CASE("fuzzy joins its worker on destruction and stop is idempotent") {
  Temp_tree tree("otter_fuzzy_join");
  for (int d = 0; d < 4; ++d)
    for (int i = 0; i < 300; ++i)
      tree.file("d" + std::to_string(d) + "/f" + std::to_string(i) + ".txt");

  {
    otter::file::Fuzzy_finder finder;
    finder.rebuild_index(tree.root);
    // Destroying mid-scan must request_stop + join and never hang/crash.
  }
  {
    otter::file::Fuzzy_finder finder;
    finder.stop(); // safe before any rebuild
    finder.rebuild_index(tree.root);
    finder.stop();
    finder.stop(); // idempotent
  }
}

TEST_CASE("fuzzy matches UTF-8 names and reports byte positions") {
  Temp_tree tree("otter_fuzzy_utf8");
  tree.file("日本語.txt");

  otter::file::Fuzzy_finder finder;
  finder.rebuild_index(tree.root);
  REQUIRE(wait_ready(finder, 1));

  const auto hits = finder.search("日本語");
  REQUIRE(hits.size() == 1);
  CHECK(hits[0].path == "日本語.txt");
  // The three query characters are 9 UTF-8 bytes and match the same bytes
  // at the front of the name: positions are byte offsets 0..8.
  REQUIRE(hits[0].positions.size() == 9);
  for (std::size_t i = 0; i < hits[0].positions.size(); ++i)
    CHECK(hits[0].positions[i] == i);
}

#ifndef _WIN32
TEST_CASE("fuzzy skips an unreadable directory but keeps its siblings") {
  Temp_tree tree("otter_fuzzy_perm");
  tree.file("visible.txt");
  tree.file("locked/secret.txt");

  const fs::path locked = tree.root / "locked";
  std::error_code ec;
  fs::permissions(locked, fs::perms::none, ec);
  if (ec)
    return; // the platform refused to change permissions: nothing to test
  {
    // Running as root ignores the mode bits; skip when still readable.
    std::error_code probe_ec;
    fs::directory_iterator probe(locked, probe_ec);
    const bool readable = !probe_ec;
    if (readable) {
      fs::permissions(locked, fs::perms::owner_all, ec);
      return;
    }
  }

  otter::file::Fuzzy_finder finder;
  finder.rebuild_index(tree.root);
  REQUIRE(wait_ready(finder, 1));
  fs::permissions(locked, fs::perms::owner_all, ec);

  const auto visible = finder.search("visible");
  REQUIRE(visible.size() == 1);
  CHECK(visible[0].path == "visible.txt");
  CHECK(finder.search("secret").empty());
}
#endif

TEST_CASE("score_name matches a subsequence with positions") {
  std::vector<std::size_t> positions;
  int score = 0;
  CHECK(otter::file::score_name("alpha.txt", "atx", &positions, &score));
  REQUIRE(positions.size() == 3);
  CHECK(positions[0] == 0); // 'a'
  CHECK(positions[1] == 6); // 't'
  CHECK(positions[2] == 7); // 'x'
  CHECK(score > 0);

  // ASCII case folding: the query may differ in case, the name keeps its own.
  CHECK(otter::file::score_name("Alpha.TXT", "atx", nullptr, nullptr));
  CHECK_FALSE(otter::file::score_name("beta.txt", "zz", nullptr, nullptr));
  // An empty query matches everything with score 0 (the caller keeps order).
  CHECK(otter::file::score_name("beta.txt", "", nullptr, &score));
  CHECK(score == 0);
}

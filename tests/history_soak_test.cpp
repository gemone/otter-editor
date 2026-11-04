// Million-action soak: a linear 1M-record history whose every state is
// checked, before and after a crash reopen. Manual target (not part of
// `xmake test`, which must stay fast):
//
//   OTTER_SOAK_ACTIONS=1000000 xmake run test_history_soak
//
// Syscall profile (Linux):
//   OTTER_SOAK_ACTIONS=100000 strace -c -f -o /tmp/strace.txt \
//     build/linux/x86_64/release/test_history_soak
//
// The document stays near 1 KiB so the cost is the history depth itself:
// one WAL append and one state hash per action, the checkpoint/compaction
// path at ~500 checkpoints, then the full undo and redo walks.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "document/document.h"
#include "env_helper.h"
#include "history/sha256.h"
#include "history/transaction.h"
#include "history/undo_journal.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace otter::history;
using otter::document::Document;

namespace {

std::size_t soak_actions() {
  const char *env = std::getenv("OTTER_SOAK_ACTIONS");
  if (env == nullptr || *env == '\0')
    return 1'000'000;
  return static_cast<std::size_t>(std::strtoull(env, nullptr, 10));
}

std::string text_of(const Document &doc) {
  return doc.text_in_range(0, doc.byte_length());
}

std::string make_base(std::size_t bytes) {
  std::mt19937_64 rng(20261106);
  std::string text(bytes, 'a');
  for (char &c : text)
    c = static_cast<char>('a' + rng() % 26);
  for (std::size_t i = 31; i < text.size(); i += 32)
    text[i] = '\n';
  return text;
}

void copy_journal(const std::string &from, const std::string &to) {
  std::error_code ec;
  std::filesystem::remove_all(to, ec);
  std::filesystem::create_directories(to, ec);
  REQUIRE_FALSE(ec);
  for (const auto &entry : std::filesystem::directory_iterator(from, ec))
    if (entry.is_regular_file())
      std::filesystem::copy_file(
          entry.path(), std::filesystem::path(to) / entry.path().filename(),
          std::filesystem::copy_options::overwrite_existing, ec);
  REQUIRE_FALSE(ec);
}

std::uint64_t insert_at(UndoJournal &journal, Document &doc, std::size_t at,
                        std::string_view text) {
  Transaction txn;
  Change change;
  change.offset = at;
  change.ins_text = std::string(text);
  txn.changes.push_back(std::move(change));
  txn.cursor_before = at;
  txn.cursor_after = at + text.size();
  const std::uint64_t seq = journal.record(std::move(txn));
  doc.insert(at, text);
  return seq;
}

std::uint64_t erase_at(UndoJournal &journal, Document &doc, std::size_t at,
                       std::size_t len) {
  Transaction txn;
  Change change;
  change.offset = at;
  change.del_text = doc.text_in_range(at, at + len);
  txn.changes.push_back(std::move(change));
  txn.cursor_before = at;
  txn.cursor_after = at;
  const std::uint64_t seq = journal.record(std::move(txn));
  doc.erase(at, len);
  return seq;
}

// Length-balanced edits keep every offset inside a 1 KiB document.
std::uint64_t edit(UndoJournal &journal, Document &doc, std::string &shadow,
                   std::mt19937_64 &rng) {
  const std::size_t len = shadow.size();
  const std::size_t n = 1 + static_cast<std::size_t>(rng() % 4);
  const bool erase = len > 2048 || (len > 512 && rng() % 2 == 0);
  if (!erase) {
    const std::size_t at = static_cast<std::size_t>(rng() % (len + 1));
    std::string text(n, 'x');
    for (char &c : text)
      c = static_cast<char>('a' + rng() % 26);
    const std::uint64_t seq = insert_at(journal, doc, at, text);
    shadow.insert(at, text);
    return seq;
  }
  const std::size_t count = std::min(n, len);
  const std::size_t at = static_cast<std::size_t>(rng() % (len - count + 1));
  const std::uint64_t seq = erase_at(journal, doc, at, count);
  shadow.erase(at, count);
  return seq;
}

class Progress {
public:
  Progress() : start_(std::chrono::steady_clock::now()) {}
  void operator()(const char *what, std::size_t done, std::size_t total) {
    const double seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start_)
            .count();
    std::fprintf(stderr, "[soak] %s %zu/%zu (%.1fs)\n", what, done, total,
                 seconds);
    std::fflush(stderr);
  }

private:
  std::chrono::steady_clock::time_point start_;
};

} // namespace

TEST_CASE("soak: a million-action history keeps every state") {
  const std::size_t actions = soak_actions();
  REQUIRE(actions >= 1);
  Progress progress;

  const std::string dir = otter::test::fresh_temp_dir("otter_soak");
  const std::string snaps = otter::test::fresh_temp_dir("otter_soak_snaps");
  std::filesystem::create_directories(snaps);

  const std::string base = make_base(1024);
  std::string shadow = base;
  std::mt19937_64 rng(55);
  std::vector<std::string> state(actions + 1);
  state[0] = sha256_hex(base);

  auto journal = UndoJournal::open(dir, sha256_hex(base));
  REQUIRE(journal);
  Document doc;
  doc.insert(0, base);

  // -- the million actions (one WAL record and one state hash each) --------
  for (std::size_t i = 1; i <= actions; ++i) {
    const std::uint64_t seq = edit(*journal, doc, shadow, rng);
    REQUIRE(seq == i); // linear history: seqs are dense
    state[i] = sha256_hex(shadow);
    if (i % 1000 == 0)
      CHECK(text_of(doc) == shadow);
    if (i % 100000 == 0)
      progress("record", i, actions);
  }
  CHECK(journal->head_seq() == actions);
  CHECK(journal->entry_count() == actions);
  CHECK(text_of(doc) == shadow);

  const std::string final_text = shadow;
  journal->flush();
  progress("snapshot", actions, actions);
  copy_journal(dir, (std::filesystem::path(snaps) / "crash").string());
  journal.reset();

  // -- crash reopen: the whole linear timeline comes back ------------------
  auto recovered = UndoJournal::open(
      (std::filesystem::path(snaps) / "crash").string(), sha256_hex(base));
  REQUIRE(recovered);
  CHECK(recovered->base_seq() == 0);
  CHECK(recovered->head_seq() == actions);
  CHECK(recovered->entry_count() == actions);

  Document restored;
  restored.insert(0, base);
  REQUIRE(recovered->restore_to_head(restored));
  progress("restore", actions, actions);
  CHECK(sha256_hex(text_of(restored)) == state.back());

  // -- full undo: every one of the million states is checked ---------------
  std::size_t undone = 0;
  while (recovered->can_undo()) {
    REQUIRE(recovered->undo(restored));
    CHECK(recovered->head_seq() == actions - undone - 1);
    CHECK(sha256_hex(text_of(restored)) == state[recovered->head_seq()]);
    ++undone;
    if (undone % 100000 == 0)
      progress("undo", undone, actions);
  }
  CHECK(undone == actions);
  CHECK(text_of(restored) == base);
  progress("undo", undone, actions);

  // -- and forward again, all the way back to the crash head ---------------
  std::size_t redone = 0;
  while (recovered->head_seq() != actions) {
    REQUIRE(recovered->can_redo());
    REQUIRE(recovered->redo(restored));
    ++redone;
    CHECK(recovered->head_seq() == redone);
    CHECK(sha256_hex(text_of(restored)) == state[redone]);
    if (redone % 100000 == 0)
      progress("redo", redone, actions);
  }
  CHECK(redone == actions);
  CHECK(text_of(restored) == final_text);
  progress("redo", redone, actions);

  recovered.reset();
  std::filesystem::remove_all(dir);
  std::filesystem::remove_all(snaps);
}

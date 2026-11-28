// Power-loss recovery: what survives a cut between the journal's fsync
// points and inside a record. The model is the standard one: a power loss
// keeps a prefix of the durable bytes and may tear the last write. The
// journal must recover the last complete record prefix, never replay
// offsets against bytes they were not written for.
//
// Three failure shapes:
//   1. the durable prefix (last flush) is exactly what a reopen sees, and
//      every state behind it replays;
//   2. an arbitrary byte cut in the WAL trims to a complete-record prefix;
//   3. a broken checkpoint image (torn segment, manifest, WAL tail) starts
//      fresh instead of applying a half-image.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "document/document.h"
#include "editor/editor.h"
#include "env_helper.h"
#include "file/file.h"
#include "history/sha256.h"
#include "history/transaction.h"
#include "history/undo_journal.h"
#include "history_helpers.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

using namespace otter::history;
using namespace otter::test;
using otter::document::Document;
using otter::editor::Editor;

namespace {

// One small action on both the document and the shadow; keeps the length
// near the base so the offsets stay in the middle.
std::uint64_t edit(UndoJournal &journal, Document &doc, std::string &shadow,
                   std::mt19937_64 &rng, std::size_t base_bytes) {
  const std::size_t len = shadow.size();
  const std::size_t n = 1 + static_cast<std::size_t>(rng() % 6);
  const bool erase =
      (len > base_bytes + 256) || (len > base_bytes / 2 && rng() % 2 != 0);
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

// Walk the whole ancestor chain, checking every state's 1 KiB hash.
void check_timeline(UndoJournal &journal, Document &doc, std::uint64_t head,
                    const std::unordered_map<std::uint64_t, std::string> &state,
                    const std::string &base) {
  while (journal.can_undo()) {
    REQUIRE(journal.undo(doc));
    const auto it = state.find(journal.head_seq());
    REQUIRE(it != state.end());
    CHECK(sha256_hex(text_of(doc)) == it->second);
  }
  CHECK(text_of(doc) == base);
  while (journal.head_seq() != head) {
    REQUIRE(journal.can_redo());
    REQUIRE(journal.redo(doc));
    const auto it = state.find(journal.head_seq());
    REQUIRE(it != state.end());
    CHECK(sha256_hex(text_of(doc)) == it->second);
  }
}

} // namespace

TEST_CASE("power loss: the last fsync defines the durable prefix") {
  const std::string dir = otter::test::fresh_temp_dir("otter_pl_durable");
  const std::string snaps =
      otter::test::fresh_temp_dir("otter_pl_durable_snaps");
  std::filesystem::create_directories(snaps);

  const std::string base = make_base(2048, 20261105);
  std::string shadow = base;
  std::mt19937_64 rng(11);
  std::unordered_map<std::uint64_t, std::string> state;
  state[0] = sha256_hex(base);

  struct Durable {
    std::size_t actions = 0;
    std::uint64_t head = 0;
    std::size_t entries = 0;
    std::string hash;
  };
  std::vector<Durable> durable;

  auto journal = otter::test::open_journal(dir, sha256_hex(base));
  REQUIRE(journal);
  Document doc;
  doc.insert(0, base);

  for (std::size_t i = 1; i <= 3000; ++i) {
    const std::uint64_t seq = edit(*journal, doc, shadow, rng, base.size());
    state[seq] = sha256_hex(shadow);
    if (i % 1000 == 0) {
      // everything appended so far is on stable storage: this exact byte
      // image is what a power cut would leave behind
      (void)journal->flush();
      durable.push_back(
          {i, journal->head_seq(), journal->entry_count(), sha256_hex(shadow)});
      copy_journal(
          dir, (std::filesystem::path(snaps) / ("durable-" + std::to_string(i)))
                   .string());
    }
  }

  // 500 more actions reach the OS but never an fsync: a power cut loses
  // them, and the last durable image must be exactly the state at 3000.
  for (std::size_t i = 0; i < 500; ++i)
    edit(*journal, doc, shadow, rng, base.size());
  (void)
      journal->flush(); // the live journal is consistent, but not what we open

  for (const Durable &d : durable) {
    CAPTURE(d.actions);
    const std::string image = (std::filesystem::path(snaps) /
                               ("durable-" + std::to_string(d.actions)))
                                  .string();
    auto recovered = otter::test::open_journal(image, sha256_hex(base));
    REQUIRE(recovered);
    CHECK(recovered->head_seq() == d.head);
    CHECK(recovered->entry_count() == d.entries);
    Document restored;
    restored.insert(0, base);
    REQUIRE(recovered->restore_to_head(restored));
    CHECK(sha256_hex(text_of(restored)) == d.hash);
    // every state behind the durable head is intact
    check_timeline(*recovered, restored, d.head, state, base);
    CHECK(sha256_hex(text_of(restored)) == d.hash);
    recovered.reset();
  }

  journal.reset();
  std::filesystem::remove_all(dir);
  std::filesystem::remove_all(snaps);
}

TEST_CASE("power loss: any WAL cut trims to a complete-record prefix") {
  const std::string dir = otter::test::fresh_temp_dir("otter_pl_cut");
  const std::string snaps = otter::test::fresh_temp_dir("otter_pl_cut_snaps");
  std::filesystem::create_directories(snaps);

  const std::string base = make_base(1024, 20261105);
  std::string shadow = base;
  std::mt19937_64 rng(22);
  std::unordered_map<std::uint64_t, std::string> state;
  state[0] = sha256_hex(base);

  {
    auto journal = otter::test::open_journal(dir, sha256_hex(base));
    REQUIRE(journal);
    journal->set_checkpoint_threshold(1'000'000); // one WAL, no segments
    Document doc;
    doc.insert(0, base);
    constexpr std::size_t kActions = 1500;
    for (std::size_t i = 0; i < kActions; ++i) {
      const std::uint64_t seq = edit(*journal, doc, shadow, rng, base.size());
      state[seq] = sha256_hex(shadow);
    }
    CHECK(journal->head_seq() == kActions);
    (void)journal->flush();
    journal.reset();
  }

  // the pristine image: a power cut may keep any prefix of its WAL bytes
  copy_journal(dir, (std::filesystem::path(snaps) / "full").string());
  const std::string full = (std::filesystem::path(snaps) / "full").string();
  const std::string wal = file_named(full, "wal-");
  REQUIRE_FALSE(wal.empty());
  const std::uintmax_t size = std::filesystem::file_size(wal);

  std::vector<std::uintmax_t> cuts = {
      0, 1, 7, 31, 32, size / 4, size / 2, (size * 3) / 4, size - 1, size};
  std::mt19937_64 cut_rng(33);
  for (int i = 0; i < 54; ++i)
    cuts.push_back(cut_rng() % (size + 1));
  std::sort(cuts.begin(), cuts.end());
  cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());

  std::uint64_t last_head = 0;
  for (const std::uintmax_t cut : cuts) {
    CAPTURE(cut);
    const std::string image =
        (std::filesystem::path(snaps) / ("cut-" + std::to_string(cut)))
            .string();
    copy_journal(full, image);
    std::filesystem::resize_file(file_named(image, "wal-"), cut);

    auto recovered = otter::test::open_journal(image, sha256_hex(base));
    REQUIRE(recovered);
    CHECK(recovered->base_seq() == 0);
    // a linear history: a prefix cut leaves exactly records 1..head
    CHECK(recovered->entry_count() == recovered->head_seq());
    CHECK(recovered->head_seq() <= 1500);
    CHECK(recovered->head_seq() >= last_head); // more bytes, never less
    last_head = recovered->head_seq();

    const auto it = state.find(recovered->head_seq());
    REQUIRE(it != state.end());
    Document restored;
    restored.insert(0, base);
    REQUIRE(recovered->restore_to_head(restored));
    CHECK(sha256_hex(text_of(restored)) == it->second);
    // the recovered tail still undoes/redoes cleanly
    for (int i = 0; i < 3 && recovered->can_undo(); ++i) {
      REQUIRE(recovered->undo(restored));
      const auto prior = state.find(recovered->head_seq());
      REQUIRE(prior != state.end());
      CHECK(sha256_hex(text_of(restored)) == prior->second);
    }
    recovered.reset();
  }

  std::filesystem::remove_all(dir);
  std::filesystem::remove_all(snaps);
}

TEST_CASE("power loss: a broken checkpoint image never replays wrong bytes") {
  const std::string dir = otter::test::fresh_temp_dir("otter_pl_broken");
  const std::string snaps =
      otter::test::fresh_temp_dir("otter_pl_broken_snaps");
  std::filesystem::create_directories(snaps);

  const std::string base = make_base(1024, 20261105);
  std::string shadow = base;
  std::mt19937_64 rng(44);
  std::unordered_map<std::uint64_t, std::string> state;
  state[0] = sha256_hex(base);

  {
    auto journal = otter::test::open_journal(dir, sha256_hex(base));
    REQUIRE(journal);
    journal->set_checkpoint_threshold(200);
    Document doc;
    doc.insert(0, base);
    for (std::size_t i = 0; i < 500; ++i) {
      const std::uint64_t seq = edit(*journal, doc, shadow, rng, base.size());
      state[seq] = sha256_hex(shadow);
    }
    REQUIRE(journal->head_seq() == 500);
    (void)journal->flush();
  }

  const std::string manifest = dir + "/manifest.json";
  const auto expect_fresh = [&](const std::string &image) {
    auto journal = otter::test::open_journal(image, sha256_hex(base));
    REQUIRE(journal);
    CHECK(journal->head_seq() == 0);
    CHECK(journal->entry_count() == 0);
    Document doc;
    doc.insert(0, base);
    REQUIRE(journal->restore_to_head(doc));
    CHECK(text_of(doc) == base);
  };

  { // a torn cold segment: the manifest's history is not optional
    const std::string image =
        (std::filesystem::path(snaps) / "torn-segment").string();
    copy_journal(dir, image);
    const std::string segment = file_named(image, "seg-");
    REQUIRE_FALSE(segment.empty());
    std::filesystem::resize_file(segment,
                                 std::filesystem::file_size(segment) - 9);
    expect_fresh(image);
  }
  { // a garbage manifest
    const std::string image =
        (std::filesystem::path(snaps) / "bad-manifest").string();
    copy_journal(dir, image);
    std::ofstream out(image + "/manifest.json", std::ios::binary);
    out << "{\"version\":2,\"segments\":[";
    out.close();
    expect_fresh(image);
  }
  { // a missing manifest
    const std::string image =
        (std::filesystem::path(snaps) / "no-manifest").string();
    copy_journal(dir, image);
    std::filesystem::remove(image + "/manifest.json");
    expect_fresh(image);
  }
  { // a torn WAL tail after the last checkpoint: the last complete record
    const std::string image =
        (std::filesystem::path(snaps) / "torn-wal").string();
    copy_journal(dir, image);
    const std::string wal = file_named(image, "wal-");
    REQUIRE_FALSE(wal.empty());
    std::filesystem::resize_file(wal, std::filesystem::file_size(wal) - 5);
    auto journal = otter::test::open_journal(image, sha256_hex(base));
    REQUIRE(journal);
    CHECK(journal->head_seq() == 499);
    CHECK(journal->entry_count() == 499);
    Document doc;
    doc.insert(0, base);
    REQUIRE(journal->restore_to_head(doc));
    CHECK(sha256_hex(text_of(doc)) == state.at(499));
    journal.reset();
  }
  { // temp leftovers from an interrupted atomic write must not disturb it
    const std::string image =
        (std::filesystem::path(snaps) / "temp-leftovers").string();
    copy_journal(dir, image);
    // The real names a crash mid-write leaves behind (file::temp_path_for)
    // for every journal file kind: manifest, blocks and segment.
    const std::string manifest_tmp =
        otter::file::temp_path_for(image + "/manifest.json");
    const std::string blocks_tmp =
        otter::file::temp_path_for(image + "/blocks-999999.bin");
    const std::string segment_tmp =
        otter::file::temp_path_for(image + "/seg-999999.undo");
    for (const std::string &tmp : {manifest_tmp, blocks_tmp, segment_tmp}) {
      std::ofstream out(tmp, std::ios::binary);
      out << "garbage";
    }
    auto journal = otter::test::open_journal(image, sha256_hex(base));
    REQUIRE(journal);
    CHECK(journal->head_seq() == 500);
    CHECK(journal->entry_count() == 500);
    Document doc;
    doc.insert(0, base);
    REQUIRE(journal->restore_to_head(doc));
    CHECK(sha256_hex(text_of(doc)) == state.at(500));
    CHECK_FALSE(std::filesystem::exists(manifest_tmp));
    CHECK_FALSE(std::filesystem::exists(blocks_tmp));
    CHECK_FALSE(std::filesystem::exists(segment_tmp));
    journal.reset();
  }

  std::filesystem::remove_all(dir);
  std::filesystem::remove_all(snaps);
}

TEST_CASE("power loss: a suspended edit job never reaches the WAL") {
  const std::string dir = otter::test::fresh_temp_dir("otter_pl_suspended");
  const std::string snaps =
      otter::test::fresh_temp_dir("otter_pl_suspended_snaps");
  std::filesystem::create_directories(snaps);
  const std::string image =
      (std::filesystem::path(snaps) / "suspended").string();

  const std::string base = make_base(8192, 20261124);
  const std::string pre_cut = "Z" + base; // typed before the big cut
  Document doc;
  doc.insert(0, base);

  {
    Editor editor(doc);
    REQUIRE(editor.open_history(dir, sha256_hex(base)));
    // Type the pre-cut edit and seal it with a click: one durable record.
    REQUIRE(editor.on_text_input("Z"));
    editor.on_click(doc.byte_length());
    CHECK(text_of(doc) == pre_cut);

    // Whole-buffer delete: > 4 KiB streams into the payload store behind a
    // worker; the record waits in the deferred transaction (nothing is
    // recorded until service_pending_edits assembles it).
    editor.on_click(0);
    editor.select_range(0, pre_cut.size());
    REQUIRE(editor.delete_selection());
    REQUIRE(editor.has_pending_edit_job());

    // Deterministic process-exit model: join the worker and drop the
    // deferred transaction. The cut never reached the WAL, so the copied
    // image is exactly what a power loss at this point leaves behind.
    editor.stop_pending_edits();
    CHECK_FALSE(editor.has_pending_edit_job());
    copy_journal(dir, image);
  }

  auto recovered = otter::test::open_journal(image, sha256_hex(base));
  REQUIRE(recovered);
  CHECK(recovered->head_seq() == 1);
  CHECK(recovered->entry_count() == 1);

  Document restored;
  restored.insert(0, base);
  REQUIRE(recovered->restore_to_head(restored));
  CHECK(text_of(restored) == pre_cut); // the unrecorded cut never replays

  // The durable record still walks both ways; the orphaned payload blocks
  // are unreferenced but valid (the deferred txn was never recorded).
  REQUIRE(recovered->undo(restored));
  CHECK(text_of(restored) == base);
  REQUIRE(recovered->redo(restored));
  CHECK(text_of(restored) == pre_cut);

  // Windows cannot delete files a journal still holds open; close before
  // the fixture cleanup (the neighbouring cases follow the same rule).
  recovered.reset();
  std::filesystem::remove_all(dir);
  std::filesystem::remove_all(snaps);
}

TEST_CASE(
    "power loss: typing during the async save never replays wrong bytes") {
  const std::string dir = otter::test::fresh_temp_dir("otter_pl_async_window");
  const std::string snaps =
      otter::test::fresh_temp_dir("otter_pl_async_window_snaps");
  std::filesystem::create_directories(snaps);
  const std::string image =
      (std::filesystem::path(snaps) / "quiescent").string();

  const std::string base = make_base(8192, 20261126);
  std::string shadow = base;
  std::mt19937_64 rng(77);
  std::unordered_map<std::uint64_t, std::string> state;
  state[0] = sha256_hex(base);

  {
    auto journal = otter::test::open_journal(dir, sha256_hex(base));
    REQUIRE(journal);
    Document doc;
    doc.insert(0, base);
    (void)journal->mark_saved(
        sha256_hex(base)); // the save job queues; the user keeps typing
    // One spilled record (> 4 KiB) makes the worker's fsync exercise the
    // store-before-WAL ordering; the rest keep the WAL growing while the
    // job may be in flight.
    const std::string big(5u * 1024, 'p');
    const auto spill_seq = insert_at(*journal, doc, doc.byte_length(), big);
    shadow += big;
    state[spill_seq] = sha256_hex(shadow);
    for (int i = 0; i < 24; ++i) {
      const auto seq = edit(*journal, doc, shadow, rng, base.size());
      state[seq] = sha256_hex(shadow);
    }
    (void)journal->flush();
    journal->drain_writes();  // a quiescent image, exactly what a later
    copy_journal(dir, image); // crash point would leave behind
  }

  // reopen: the whole timeline returns, the spilled record included
  auto recovered = otter::test::open_journal(image, sha256_hex(base));
  REQUIRE(recovered);
  CHECK(recovered->base_seq() == 0);
  CHECK(recovered->head_seq() == 25);
  Document restored;
  restored.insert(0, base);
  REQUIRE(recovered->restore_to_head(restored));
  CHECK(sha256_hex(text_of(restored)) == state.at(25));
  // every state behind the durable head replays exactly
  while (recovered->can_undo()) {
    REQUIRE(recovered->undo(restored));
    const auto it = state.find(recovered->head_seq());
    REQUIRE(it != state.end());
    CHECK(sha256_hex(text_of(restored)) == it->second);
  }
  while (recovered->can_redo()) {
    REQUIRE(recovered->redo(restored));
    const auto it = state.find(recovered->head_seq());
    REQUIRE(it != state.end());
    CHECK(sha256_hex(text_of(restored)) == it->second);
  }
  recovered.reset();
  std::filesystem::remove_all(dir);
  std::filesystem::remove_all(snaps);
}

TEST_CASE("power loss: a degraded worker job keeps appends durable") {
  const std::string dir =
      otter::test::fresh_temp_dir("otter_pl_async_degraded");
  const std::string snaps =
      otter::test::fresh_temp_dir("otter_pl_async_degraded_snaps");
  std::filesystem::create_directories(snaps);
  const std::string image =
      (std::filesystem::path(snaps) / "degraded").string();

  const std::string base = make_base(2048, 20261128);
  std::string shadow = base;
  std::mt19937_64 rng(88);
  std::unordered_map<std::uint64_t, std::string> state;
  state[0] = sha256_hex(base);

  {
    auto journal = otter::test::open_journal(dir, sha256_hex(base));
    REQUIRE(journal);
    Document doc;
    doc.insert(0, base);
    // The first save folds into a segment whose name a write obstacle
    // blocks (see plant_write_obstacle); the worker's job fails and
    // latches degraded_ (the App's poll sees it). Appends continue; the
    // WAL stays the records' only home until a later checkpoint succeeds.
    plant_write_obstacle(
        (std::filesystem::path(dir) / "seg-000002.undo").string());
    for (int i = 0; 8 * i < (int)base.size(); ++i) {
      const auto seq = edit(*journal, doc, shadow, rng, base.size());
      state[seq] = sha256_hex(shadow);
    }
    (void)journal->mark_saved(sha256_hex(shadow)); // fails: degraded latch
    journal->drain_writes();
    CHECK(journal->degraded());
    CHECK_FALSE(journal->write_failed()); // the WAL is intact

    // appends keep landing while degraded
    for (int i = 0; i < 60; ++i) {
      const auto seq = edit(*journal, doc, shadow, rng, base.size());
      state[seq] = sha256_hex(shadow);
    }
    CHECK(journal->head_seq() == 316);
    CHECK(journal->write_failed() == false);
    (void)journal->flush();
    journal->drain_writes();
    copy_journal(dir, image);
  }

  // the crash image replays everything: the degraded checkpoint never
  // cost a record, and the fold attempt left no half segment
  auto recovered = otter::test::open_journal(image, sha256_hex(base));
  REQUIRE(recovered);
  CHECK(recovered->degraded() == false);
  CHECK(recovered->head_seq() == 316);
  CHECK(recovered->entry_count() == 316);
  Document restored;
  restored.insert(0, base);
  REQUIRE(recovered->restore_to_head(restored));
  CHECK(sha256_hex(text_of(restored)) == state.at(316));
  while (recovered->can_undo()) {
    REQUIRE(recovered->undo(restored));
    const auto it = state.find(recovered->head_seq());
    REQUIRE(it != state.end());
    CHECK(sha256_hex(text_of(restored)) == it->second);
  }
  recovered.reset();
  std::filesystem::remove_all(dir);
  std::filesystem::remove_all(snaps);
}

TEST_CASE("power loss: a fold commits, the manifest does not, and the kept "
          "WAL holds the late appends") {
  const std::string dir =
      otter::test::fresh_temp_dir("otter_pl_async_midflight");
  const std::string snaps =
      otter::test::fresh_temp_dir("otter_pl_async_midflight_snaps");
  std::filesystem::create_directories(snaps);
  const std::string image =
      (std::filesystem::path(snaps) / "midflight").string();

  const std::string base = make_base(2048, 20261127);
  std::string shadow = base;
  std::mt19937_64 rng(99);
  std::unordered_map<std::uint64_t, std::string> state;
  state[0] = sha256_hex(base);

  {
    auto journal = otter::test::open_journal(dir, sha256_hex(base));
    REQUIRE(journal);
    Document doc;
    doc.insert(0, base);
    // Build the base history; the default threshold keeps auto jobs away.
    for (int i = 0; i < 40; ++i) {
      const auto seq = edit(*journal, doc, shadow, rng, base.size());
      state[seq] = sha256_hex(shadow);
    }
    // The save's fold lands (seg-000002.undo) and the ROTATION fails: a
    // directory sits at the next generation's WAL name. Exactly the
    // mid-flight shape: a segment the manifest never listed, and a WAL
    // that keeps appends the manifest never saw.
    std::error_code ec;
    REQUIRE(std::filesystem::create_directory(
        (std::filesystem::path(dir) / "wal-000002.log").string(), ec));
    REQUIRE_FALSE(ec);
    (void)journal->mark_saved(sha256_hex(shadow));
    journal->drain_writes();
    CHECK(journal->degraded());
    CHECK(journal->base_seq() == 0);      // restored: the disk kept base 0
    CHECK_FALSE(journal->write_failed()); // the WAL is intact

    // Late appends keep landing in the kept WAL while the orphan fold
    // sits on disk and the manifest never committed any of it.
    for (int i = 0; i < 30; ++i) {
      const auto seq = edit(*journal, doc, shadow, rng, base.size());
      state[seq] = sha256_hex(shadow);
    }
    (void)journal->flush();
    journal->drain_writes();
    copy_journal(dir, image);
  }

  // Reopen the image: the orphan fold is swept, the kept WAL replays
  // everything, base stays 0, every state behind the durable head replays.
  auto recovered = otter::test::open_journal(image, sha256_hex(base));
  REQUIRE(recovered);
  CHECK(recovered->degraded() == false);
  CHECK(recovered->base_seq() == 0);
  CHECK(recovered->head_seq() == 70);
  CHECK_FALSE(std::filesystem::exists(
      (std::filesystem::path(image) / "seg-000002.undo").string()));
  Document restored;
  restored.insert(0, base);
  REQUIRE(recovered->restore_to_head(restored));
  CHECK(sha256_hex(text_of(restored)) == state.at(70));
  while (recovered->can_undo()) {
    REQUIRE(recovered->undo(restored));
    const auto it = state.find(recovered->head_seq());
    REQUIRE(it != state.end());
    CHECK(sha256_hex(text_of(restored)) == it->second);
  }
  recovered.reset();
  std::filesystem::remove_all(dir);
  std::filesystem::remove_all(snaps);
}

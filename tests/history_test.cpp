// History layer: record codec + CRC, manifest, containers, and the undo
// journal (in memory, on disk, WAL replay, torn-tail truncation,
// checkpoint/compaction, base-hash anchoring).

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "document/document.h"
#include "env_helper.h"
#include "history/crc32.h"
#include "history/manifest.h"
#include "history/record.h"
#include "history/sha256.h"
#include "history/transaction.h"
#include "history/undo_journal.h"
#include "history_helpers.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <random>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

using namespace otter::history;
using namespace otter::test;
using otter::document::Document;

namespace {

std::vector<std::string> list_files(const std::string &dir) {
  std::vector<std::string> names;
  std::error_code ec;
  for (const auto &entry : std::filesystem::directory_iterator(dir, ec))
    names.push_back(entry.path().filename().string());
  return names;
}

std::uint64_t file_size(const std::string &path) {
  std::error_code ec;
  return std::filesystem::file_size(path, ec);
}

} // namespace

TEST_CASE("crc32 and sha256: known vectors") {
  const std::string check = "123456789";
  CHECK(crc32(std::as_bytes(std::span(check.data(), check.size()))) ==
        0xCBF43926u);
  CHECK(sha256_hex("") == "e3b0c44298fc1c149afbf4c8996fb924"
                          "27ae41e4649b934ca495991b7852b855");
  CHECK(sha256_hex("abc") == "ba7816bf8f01cfea414140de5dae2223"
                             "b00361a396177a9cb410ff61f20015ad");
}

TEST_CASE("record codec: round trip, CRC rejection, head moves") {
  Transaction txn;
  txn.changes = {{1, "old", "new"}, {7, "", "x"}};
  txn.cursor_before = 1;
  txn.cursor_after = 8;
  txn.tag = "paste";
  txn.timestamp = 42;

  Record record;
  record.type = Record_type::changeset;
  record.seq = 5;
  record.parent_seq = 2;
  record.txn = txn;
  const std::string bytes = encode_record(record);
  const auto buf = std::as_bytes(std::span(bytes.data(), bytes.size()));
  const auto decoded = decode_record(buf);
  REQUIRE(decoded.has_value());
  CHECK(decoded->used == bytes.size());
  CHECK(decoded->record.type == Record_type::changeset);
  CHECK(decoded->record.seq == 5);
  CHECK(decoded->record.parent_seq == 2);
  REQUIRE(decoded->record.txn.changes.size() == 2);
  CHECK(decoded->record.txn.changes[0].del_text == "old");
  CHECK(decoded->record.txn.changes[0].ins_text == "new");
  CHECK(decoded->record.txn.tag == "paste");
  CHECK(decoded->record.txn.timestamp == 42);

  // a flipped payload byte fails the checksum
  std::string bad = bytes;
  bad.back() ^= 0x01;
  CHECK_FALSE(decode_record(std::as_bytes(std::span(bad.data(), bad.size())))
                  .has_value());
  // truncation never reads past the buffer
  CHECK_FALSE(
      decode_record(std::as_bytes(std::span(bytes.data(), bytes.size() - 1)))
          .has_value());

  Record move;
  move.type = Record_type::head_move;
  move.move_from = 5;
  move.move_to = 2;
  const std::string move_bytes = encode_record(move);
  const auto move_decoded = decode_record(
      std::as_bytes(std::span(move_bytes.data(), move_bytes.size())));
  REQUIRE(move_decoded.has_value());
  CHECK(move_decoded->record.type == Record_type::head_move);
  CHECK(move_decoded->record.move_from == 5);
  CHECK(move_decoded->record.move_to == 2);
}

TEST_CASE("manifest: JSON round trip and version rejection") {
  Manifest m;
  m.doc_id = "doc";
  m.base_doc_hash = "hash";
  m.generation = 3;
  m.base_seq = 4;
  m.head_seq = 6;
  m.durable_seq = 6;
  m.segments = {"seg-000002.undo", "seg-000003.undo"};
  m.wals = {"wal-000003.log"};

  const auto parsed = parse_manifest(serialize_manifest(m));
  REQUIRE(parsed.has_value());
  CHECK(parsed->doc_id == "doc");
  CHECK(parsed->base_doc_hash == "hash");
  CHECK(parsed->generation == 3);
  CHECK(parsed->base_seq == 4);
  CHECK(parsed->head_seq == 6);
  CHECK(parsed->segments.size() == 2);
  CHECK(parsed->segments[1] == "seg-000003.undo");
  REQUIRE(parsed->wals.size() == 1);
  CHECK(parsed->wals[0] == "wal-000003.log");

  CHECK_FALSE(parse_manifest("{}").has_value());
  CHECK_FALSE(parse_manifest(R"({"version":1})").has_value());
  CHECK_FALSE(parse_manifest("not json").has_value());
}

TEST_CASE("journal: memory-mode undo/redo, branches, jump") {
  Document doc;
  auto journal = otter::test::open_journal("", "");
  REQUIRE(journal);
  CHECK_FALSE(journal->can_undo());
  CHECK_FALSE(journal->can_redo());

  const auto a = insert_at(*journal, doc, 0, "abc");
  const auto b = insert_at(*journal, doc, 3, "def");
  CHECK(a == 1);
  CHECK(b == 2);
  CHECK(text_of(doc) == "abcdef");
  REQUIRE(journal->entry(a).has_value());
  CHECK(journal->entry(a)->cursor_after == 3);

  CHECK(journal->undo(doc));
  CHECK(text_of(doc) == "abc");
  CHECK(journal->undo(doc));
  CHECK(text_of(doc) == "");
  CHECK(journal->redo(doc));
  CHECK(text_of(doc) == "abc");
  CHECK(journal->redo(doc));
  CHECK(text_of(doc) == "abcdef");
  CHECK_FALSE(journal->redo(doc));

  // undo, then branch: the redo path dies, old states stay reachable
  CHECK(journal->undo(doc));
  CHECK(journal->undo(doc));
  const auto c = insert_at(*journal, doc, 0, "x");
  CHECK(text_of(doc) == "x");
  CHECK_FALSE(journal->redo(doc));
  CHECK(journal->jump_to(b, doc));
  CHECK(text_of(doc) == "abcdef");
  CHECK(journal->jump_to(c, doc));
  CHECK(text_of(doc) == "x");
  CHECK(journal->jump_to(0, doc));
  CHECK(text_of(doc) == "");
  CHECK_FALSE(journal->jump_to(9999, doc));
}

TEST_CASE("journal: delete transactions replay in both directions") {
  Document doc;
  auto journal = otter::test::open_journal("", "");
  REQUIRE(journal);
  insert_at(*journal, doc, 0, "hello world");
  REQUIRE(text_of(doc) == "hello world");

  // replace "world" with "there" as one action (erase + insert)
  Transaction txn;
  txn.changes = {{6, "world", ""}, {6, "", "there"}};
  txn.cursor_before = 6;
  txn.cursor_after = 11;
  txn.tag = "paste";
  journal->record(std::move(txn));
  doc.erase(6, 5);
  doc.insert(6, "there");
  REQUIRE(text_of(doc) == "hello there");

  CHECK(journal->undo(doc));
  CHECK(text_of(doc) == "hello world");
  CHECK(journal->redo(doc));
  CHECK(text_of(doc) == "hello there");
  CHECK(journal->undo(doc));
  CHECK(journal->undo(doc));
  CHECK(text_of(doc) == "");
  CHECK_FALSE(journal->undo(doc));
}

TEST_CASE("journal: disk save anchors the content, reopen undoes") {
  const auto dir = fresh_temp_dir("otter_journal_disk");
  Document doc;
  doc.insert(0, "hello");
  const std::string h0 = sha256_hex("hello");

  {
    auto journal = otter::test::open_journal(dir, h0);
    REQUIRE(journal);
    CHECK(journal->persistent());
    insert_at(*journal, doc, 5, "!");
    REQUIRE(text_of(doc) == "hello!");
    (void)journal->mark_saved(sha256_hex(text_of(doc)));
    CHECK(journal->base_seq() == 1);
    CHECK(journal->head_seq() == 1);
    CHECK(std::filesystem::exists(dir + "/manifest.json"));
    CHECK(std::filesystem::exists(dir + "/seg-000002.undo"));
    CHECK(std::filesystem::exists(dir + "/wal-000002.log"));
    (void)journal->flush();
  }

  Document reopened;
  reopened.insert(0, "hello!");
  {
    auto journal = otter::test::open_journal(dir, sha256_hex("hello!"));
    REQUIRE(journal);
    CHECK(journal->head_seq() == 1);
    CHECK(journal->base_seq() == 1);
    CHECK(journal->entry_count() == 1);
    CHECK(journal->can_undo());
    CHECK_FALSE(journal->can_redo());
    CHECK(journal->undo(reopened));
    CHECK(text_of(reopened) == "hello");
    CHECK_FALSE(journal->can_undo());
  }
  std::filesystem::remove_all(dir);
}

TEST_CASE("journal: unsaved edits replay on reopen") {
  const auto dir = fresh_temp_dir("otter_journal_unsaved");
  {
    auto journal = otter::test::open_journal(dir, sha256_hex(""));
    REQUIRE(journal);
    Document doc;
    insert_at(*journal, doc, 0, "abc");
    insert_at(*journal, doc, 3, "def");
    // no mark_saved: the WAL is the only home of these edits
  }

  {
    Document doc;
    auto journal = otter::test::open_journal(dir, sha256_hex(""));
    REQUIRE(journal);
    CHECK(journal->base_seq() == 0);
    CHECK(journal->head_seq() == 2);
    CHECK(journal->restore_to_head(doc));
    CHECK(text_of(doc) == "abcdef");
    CHECK(journal->undo(doc));
    CHECK(text_of(doc) == "abc");
  }
  std::filesystem::remove_all(dir);
}

TEST_CASE("journal: a different content hash starts the directory over") {
  const auto dir = fresh_temp_dir("otter_journal_mismatch");
  {
    auto journal = otter::test::open_journal(dir, sha256_hex(""));
    REQUIRE(journal);
    Document doc;
    insert_at(*journal, doc, 0, "a");
    (void)journal->flush();
  }
  {
    auto journal = otter::test::open_journal(dir, sha256_hex("other"));
    REQUIRE(journal);
    CHECK(journal->entry_count() == 0);
    CHECK_FALSE(journal->can_undo());
    auto manifest = read_manifest(dir + "/manifest.json");
    REQUIRE(manifest);
    CHECK(manifest->base_doc_hash == sha256_hex("other"));
  }
  std::filesystem::remove_all(dir);
}

TEST_CASE("journal: a torn WAL tail is truncated, the prefix survives") {
  const auto dir = fresh_temp_dir("otter_journal_torn");
  std::uint64_t valid_size = 0;
  {
    auto journal = otter::test::open_journal(dir, sha256_hex(""));
    REQUIRE(journal);
    Document doc;
    insert_at(*journal, doc, 0, "a");
    insert_at(*journal, doc, 1, "b");
    (void)journal->flush();
    valid_size = file_size(dir + "/wal-000001.log");
    REQUIRE(valid_size > 0);
  }
  {
    std::ofstream out(dir + "/wal-000001.log",
                      std::ios::binary | std::ios::app);
    out << "torn-tail";
  }
  {
    Document doc;
    auto journal = otter::test::open_journal(dir, sha256_hex(""));
    REQUIRE(journal);
    CHECK(journal->entry_count() == 2);
    CHECK(journal->restore_to_head(doc));
    CHECK(text_of(doc) == "ab");
  }
  CHECK(file_size(dir + "/wal-000001.log") == valid_size);
  std::filesystem::remove_all(dir);
}

TEST_CASE("journal: HEAD_MOVE restores the undo position") {
  const auto dir = fresh_temp_dir("otter_journal_headmove");
  {
    auto journal = otter::test::open_journal(dir, sha256_hex(""));
    REQUIRE(journal);
    Document doc;
    insert_at(*journal, doc, 0, "a");
    insert_at(*journal, doc, 1, "b");
    CHECK(journal->undo(doc)); // head 2 -> 1, logged as HEAD_MOVE
    CHECK(text_of(doc) == "a");
    (void)journal->flush();
  }
  {
    Document doc;
    auto journal = otter::test::open_journal(dir, sha256_hex(""));
    REQUIRE(journal);
    CHECK(journal->head_seq() == 1);
    CHECK(journal->restore_to_head(doc));
    CHECK(text_of(doc) == "a"); // the branch at seq 2 stays in the tree
    CHECK(journal->entry_count() == 2);
  }
  std::filesystem::remove_all(dir);
}

TEST_CASE("journal: discard_unsaved returns head to the save anchor") {
  const auto dir = fresh_temp_dir("otter_journal_discard");
  {
    auto journal = otter::test::open_journal(dir, sha256_hex(""));
    REQUIRE(journal);
    Document doc;
    insert_at(*journal, doc, 0, "a");           // seq 1
    (void)journal->mark_saved(sha256_hex("a")); // base = 1, the file holds "a"
    insert_at(*journal, doc, 1, "b");           // seq 2, unsaved
    CHECK(journal->head_seq() == 2);
    REQUIRE(journal->discard_unsaved());
    CHECK(journal->head_seq() == 1);
    CHECK(journal->base_seq() == 1);
    CHECK_FALSE(journal->can_redo());
    CHECK(journal->entry_count() == 2); // the branch stays, unreachable
    (void)journal->flush();
  }
  {
    Document doc; // the file on disk still holds the saved bytes
    doc.insert(0, "a");
    auto journal = otter::test::open_journal(dir, sha256_hex("a"));
    REQUIRE(journal);
    CHECK(journal->base_seq() == 1);
    CHECK(journal->head_seq() == 1);
    CHECK(journal->restore_to_head(doc));
    CHECK(text_of(doc) == "a"); // "b" does not replay
    CHECK(journal->can_undo()); // the pre-save history is still there
    CHECK(journal->undo(doc));
    CHECK(text_of(doc).empty());
    CHECK(journal->redo(doc));
    CHECK(text_of(doc) == "a");
    CHECK_FALSE(journal->redo(doc));
  }

  // base 0: a never-saved buffer, discard returns to the loaded bytes
  const auto dir0 = fresh_temp_dir("otter_journal_discard_base0");
  {
    auto journal = otter::test::open_journal(dir0, sha256_hex(""));
    REQUIRE(journal);
    Document doc;
    insert_at(*journal, doc, 0, "x");
    REQUIRE(journal->discard_unsaved());
    CHECK(journal->head_seq() == 0);
    CHECK(journal->base_seq() == 0);
    (void)journal->flush();
  }
  {
    Document doc;
    auto journal = otter::test::open_journal(dir0, sha256_hex(""));
    REQUIRE(journal);
    CHECK(journal->head_seq() == 0);
    CHECK(journal->entry_count() == 1);
    CHECK_FALSE(journal->can_undo());
    CHECK(journal->restore_to_head(doc));
    CHECK(text_of(doc).empty());
  }

  std::filesystem::remove_all(dir);
  std::filesystem::remove_all(dir0);
}

TEST_CASE("journal: undoing past the save point survives a reopen") {
  const auto dir = fresh_temp_dir("otter_journal_undo_past_save");
  {
    auto journal = otter::test::open_journal(dir, sha256_hex(""));
    REQUIRE(journal);
    Document doc;
    insert_at(*journal, doc, 0, "a");
    insert_at(*journal, doc, 1, "b");
    (void)journal->mark_saved(
        sha256_hex(text_of(doc))); // base = 2, file content "ab"
    CHECK(journal->undo(doc));     // head = 1, a HEAD_MOVE on disk
    (void)journal->flush();
  }
  {
    Document doc; // the saved file content is the base state
    doc.insert(0, "ab");
    auto journal = otter::test::open_journal(dir, sha256_hex("ab"));
    REQUIRE(journal);
    CHECK(journal->base_seq() == 2);
    CHECK(journal->head_seq() == 1);
    CHECK(journal->restore_to_head(doc));
    CHECK(text_of(doc) == "a"); // inverse of entry 2 applied
  }
  std::filesystem::remove_all(dir);
}

TEST_CASE("journal: saving after undo moves the base backwards") {
  const auto dir = fresh_temp_dir("otter_journal_save_after_undo");
  {
    auto journal = otter::test::open_journal(dir, sha256_hex(""));
    REQUIRE(journal);
    Document doc;
    insert_at(*journal, doc, 0, "a");
    insert_at(*journal, doc, 1, "b");
    (void)journal->mark_saved(sha256_hex(text_of(doc))); // base = 2
    CHECK(journal->undo(doc));
    REQUIRE(text_of(doc) == "a");
    (void)journal->mark_saved(
        sha256_hex(text_of(doc))); // save the earlier state: base = 1
    CHECK(journal->base_seq() == 1);
    (void)journal->flush();
  }
  {
    Document doc;
    doc.insert(0, "a");
    auto journal = otter::test::open_journal(dir, sha256_hex("a"));
    REQUIRE(journal);
    CHECK(journal->base_seq() == 1);
    CHECK(journal->head_seq() == 1);
    CHECK(journal->entry_count() == 2); // the abandoned branch is retained
    CHECK(journal->undo(doc));
    CHECK(text_of(doc) == "");
  }
  std::filesystem::remove_all(dir);
}

TEST_CASE("journal: frequent checkpoints compact cold segments") {
  const auto dir = fresh_temp_dir("otter_journal_compact");
  const std::string h0 = sha256_hex("");
  {
    auto journal = otter::test::open_journal(dir, h0);
    REQUIRE(journal);
    journal->set_checkpoint_threshold(1);
    Document doc;
    for (int i = 0; i < 10; ++i)
      insert_at(*journal, doc, doc.byte_length(), "x");
    REQUIRE(text_of(doc) == "xxxxxxxxxx");
    (void)journal->mark_saved(sha256_hex(text_of(doc)));
    CHECK(journal->base_seq() == 10);

    std::size_t segments = 0;
    for (const auto &name : list_files(dir))
      if (name.starts_with("seg-") && name.ends_with(".undo"))
        ++segments;
    CHECK(segments <= 8);
    (void)journal->flush();
  }

  {
    Document doc;
    doc.insert(0, "xxxxxxxxxx");
    auto journal = otter::test::open_journal(dir, sha256_hex("xxxxxxxxxx"));
    REQUIRE(journal);
    CHECK(journal->base_seq() == 10);
    CHECK(journal->head_seq() == 10);
    CHECK(journal->entry_count() == 10);
    CHECK(journal->undo(doc));
    CHECK(text_of(doc) == "xxxxxxxxx");
  }
  std::filesystem::remove_all(dir);
}

TEST_CASE("journal: randomized navigation always lands on the recorded state") {
  std::mt19937 rng(12345);
  Document doc;
  auto journal = otter::test::open_journal("", "");
  REQUIRE(journal);

  // seq -> document text after that seq; seq 0 is the empty base
  std::unordered_map<std::uint64_t, std::string> states;
  states[0] = "";
  std::vector<std::uint64_t> seqs{0};
  std::string text;

  for (int step = 0; step < 800; ++step) {
    const int op = static_cast<int>(rng() % 10);
    if (op < 6) {
      Transaction txn;
      Change change;
      if (text.empty() || rng() % 2 == 0) {
        const std::size_t at = text.empty() ? 0 : rng() % (text.size() + 1);
        const std::string add(1, static_cast<char>('a' + rng() % 26));
        change.offset = at;
        change.ins_text = add;
        txn.changes.push_back(change);
        const auto seq = journal->record(std::move(txn));
        doc.insert(at, add);
        text.insert(at, add);
        seqs.push_back(seq);
        states[seq] = text;
      } else {
        const std::size_t at = rng() % text.size();
        change.offset = at;
        change.del_text = text.substr(at, 1);
        txn.changes.push_back(change);
        const auto seq = journal->record(std::move(txn));
        doc.erase(at, 1);
        text.erase(at, 1);
        seqs.push_back(seq);
        states[seq] = text;
      }
    } else if (op < 8) {
      if (journal->can_undo())
        REQUIRE(journal->undo(doc));
    } else if (op < 9) {
      if (journal->can_redo())
        REQUIRE(journal->redo(doc));
    } else {
      const auto target = seqs[rng() % seqs.size()];
      REQUIRE(journal->jump_to(target, doc));
    }
    INFO("step ", step, " op ", op, " head ", journal->head_seq(), " doc [",
         text_of(doc), "] want [", states.at(journal->head_seq()), "]");
    REQUIRE(text_of(doc) == states.at(journal->head_seq()));
    // the next edit composes on the buffer as navigation left it
    text = text_of(doc);
  }
}

TEST_CASE("journal: an untitled buffer migrates its history to disk") {
  const auto dir = fresh_temp_dir("otter_journal_migrate");
  Document doc;
  {
    auto journal = otter::test::open_journal("", "");
    REQUIRE(journal);
    CHECK_FALSE(journal->persistent());
    insert_at(*journal, doc, 0, "hi");
    REQUIRE(journal->move_to(dir, sha256_hex("hi")));
    CHECK(journal->persistent());
    CHECK(journal->head_seq() == 1);
    CHECK(journal->base_seq() == 1);
    (void)journal->flush();
  }
  {
    Document reopened;
    reopened.insert(0, "hi");
    auto journal = otter::test::open_journal(dir, sha256_hex("hi"));
    REQUIRE(journal);
    CHECK(journal->head_seq() == 1);
    CHECK(journal->can_undo());
    CHECK(journal->undo(reopened));
    CHECK(text_of(reopened) == "");
  }
  std::filesystem::remove_all(dir);
}

TEST_CASE("journal: one process owns a directory at a time") {
  const auto dir = fresh_temp_dir("otter_journal_lock");
  Document doc;
  {
    auto first = otter::test::open_journal(dir, sha256_hex(""));
    REQUIRE(first);
    insert_at(*first, doc, 0, "a");
    (void)first->flush();
    // the live journal holds the lock: a second instance gets no journal
    // (the Editor falls back to its in-memory one) instead of sharing WAL
    const auto second = UndoJournal::open(dir, sha256_hex(""));
    REQUIRE_FALSE(second);
    CHECK(second.error().code == Error_code::locked);
  }
  auto reopened = otter::test::open_journal(dir, sha256_hex(""));
  REQUIRE(reopened);
  CHECK(reopened->head_seq() == 1);
  CHECK(reopened->can_undo()); // the lock file did not break recovery
  reopened.reset();
  std::filesystem::remove_all(dir);
}

TEST_CASE("journal: save-as replaces a stale target journal") {
  const auto from = fresh_temp_dir("otter_journal_move_from");
  const auto to = fresh_temp_dir("otter_journal_move_to");
  Document doc;
  {
    // the target path already has a journal for the content save-as
    // overwrites: after the save it can never match the file again
    auto stale = otter::test::open_journal(to, sha256_hex("old"));
    REQUIRE(stale);
    insert_at(*stale, doc, 0, "old");
    (void)stale->flush();
  }
  {
    auto journal = otter::test::open_journal(from, sha256_hex(""));
    REQUIRE(journal);
    insert_at(*journal, doc, 0, "hi");
    REQUIRE(journal->move_to(to, sha256_hex("hi")));
    CHECK(journal->dir() == to);
    CHECK(journal->head_seq() == 1);
    CHECK(journal->base_seq() == 1);
  }
  {
    Document reopened;
    reopened.insert(0, "hi");
    auto journal = otter::test::open_journal(to, sha256_hex("hi"));
    REQUIRE(journal);
    CHECK(journal->base_seq() == 1);
    CHECK(journal->entry_count() == 1); // the stale "old" record is gone
    REQUIRE(journal->undo(reopened));
    CHECK(text_of(reopened) == "");
  }
  std::filesystem::remove_all(from);
  std::filesystem::remove_all(to);
}

TEST_CASE("journal: a refused save-as move leaves the anchor untouched") {
  const auto from = fresh_temp_dir("otter_journal_move_refused");
  const auto to = fresh_temp_dir("otter_journal_move_held");
  auto held = otter::test::open_journal(to, sha256_hex(""));
  REQUIRE(held);
  Document doc;
  {
    auto journal = otter::test::open_journal(from, sha256_hex(""));
    REQUIRE(journal);
    insert_at(*journal, doc, 0, "a");
    const auto base_before = journal->base_seq();
    // a live instance owns the target: refuse without marking the old
    // journal saved (the old path's history must stay usable)
    CHECK_FALSE(journal->move_to(to, sha256_hex("a")));
    CHECK(journal->dir() == from);
    CHECK(journal->base_seq() == base_before);
    CHECK(journal->can_undo());
    CHECK(held->head_seq() == 0); // and the target was not touched
    held.reset();
    REQUIRE(journal->move_to(to, sha256_hex("a"))); // free now: succeeds
    CHECK(journal->base_seq() == 1);
  }
  std::filesystem::remove_all(from);
  std::filesystem::remove_all(to);
}

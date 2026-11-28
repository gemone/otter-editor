// History layer: record codec + CRC, manifest, containers, and the undo
// journal (in memory, on disk, WAL replay, torn-tail truncation,
// checkpoint/compaction, base-hash anchoring).

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "document/document.h"
#include "env_helper.h"
#include "file/file.h"
#include "history/blake3.h"
#include "history/crc32.h"
#include "history/manifest.h"
#include "history/payload_store.h"
#include "history/record.h"
#include "history/sha256.h"
#include "history/transaction.h"
#include "history/undo_journal.h"
#include "history_helpers.h"
#include "platform/config.h"
#include "platform/process.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <random>
#include <set>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

using namespace otter::history;
using namespace otter::test;
using otter::document::Document;
using otter::platform::File_metadata;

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

// The pid this test process runs under — the value the sweep's own-pid
// skip compares against. getpid on POSIX, GetCurrentProcessId on Windows.
#ifdef _WIN32
std::uint64_t test_pid() { return ::GetCurrentProcessId(); }
#else
std::uint64_t test_pid() { return static_cast<std::uint64_t>(::getpid()); }
#endif

// Drop a file into the system temp directory (the sweep's scan root) and
// return its path. Fresh-start idiom: a stale leftover with the same name
// from an earlier crashed run is removed first, so a passing assertion is
// never vacuous.
std::string craft_temp_file(const std::string &name, const std::string &bytes) {
  const std::string path = fresh_temp_dir(name);
  std::ofstream out(path, std::ios::binary);
  out << bytes;
  return path;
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

TEST_CASE("blake3: known vectors and incremental equality") {
  CHECK(blake3_hex("") == "af1349b9f5f9a1a6a0404dea36dcc949"
                          "9bcb25c9adc112b7cc9a93cae41f3262");
  CHECK(blake3_hex("abc") == "6437b3ac38465133ffb63b75273a8db5"
                             "48c558465d79db03fd359c6cd5bd9d85");

  // the official 1024-byte vector: input[i] = i % 251
  std::string pattern(1024, '\0');
  for (std::size_t i = 0; i < pattern.size(); ++i)
    pattern[i] = static_cast<char>(i % 251);
  CHECK(blake3_hex(pattern) == "42214739f095a406f3fc83deb889744a"
                               "c00df831c10daa55189b5d121c855af7");

  Blake3 incremental;
  for (std::size_t i = 0; i < pattern.size(); i += 7)
    incremental.update(std::string_view(pattern).substr(i, 7));
  CHECK(incremental.hex() == blake3_hex(pattern));
  // digest() is non-mutating: taking it twice, or updating after it, works
  CHECK(incremental.digest() == incremental.digest());
}

TEST_CASE("block hashes: 4 MiB boundaries and chunk-size independence") {
  {
    Block_hash_builder empty;
    CHECK(empty.finish().empty());
  }

  const auto block = static_cast<std::size_t>(hash_block_size);
  std::string big(block + 1, 'a');
  big[block] = 'z';

  Block_hash_builder whole;
  whole.update(big);
  const auto &blocks = whole.finish();
  REQUIRE(blocks.size() == 2);
  CHECK(blocks[0] == blake3(std::as_bytes(std::span(big.data(), block))));
  CHECK(blocks[1] == blake3(std::as_bytes(std::span(big.data() + block, 1))));

  // exactly two blocks: no trailing empty block
  std::string even(2 * block, 'q');
  Block_hash_builder exact;
  exact.update(even);
  CHECK(exact.finish().size() == 2);

  // the same bytes fed in different chunk sizes produce the same blocks
  Block_hash_builder one_mib;
  for (std::size_t i = 0; i < big.size(); i += 1024 * 1024)
    one_mib.update(std::string_view(big).substr(i, 1024 * 1024));
  Block_hash_builder three_mib;
  for (std::size_t i = 0; i < big.size(); i += 3 * 1024 * 1024)
    three_mib.update(std::string_view(big).substr(i, 3 * 1024 * 1024));
  CHECK(one_mib.finish() == three_mib.finish());
}

namespace {

std::vector<Block_digest> content_blocks(const Document &doc) {
  Block_hash_builder builder;
  doc.for_each_span(0, doc.byte_length(),
                    [&](std::size_t, std::string_view chunk) {
                      builder.update(chunk);
                      return true;
                    });
  return builder.finish();
}

// `wrong` flips the digest of one block (simulating an external edit).
Anchor_witness make_witness(const File_metadata &meta,
                            const std::vector<Block_digest> &blocks,
                            std::size_t *calls = nullptr,
                            std::size_t wrong = static_cast<std::size_t>(-1)) {
  Anchor_witness witness;
  witness.meta = meta;
  witness.block_hash = [&blocks, calls, wrong](std::uint64_t index,
                                               Block_digest &out) {
    if (calls)
      ++*calls;
    if (index >= blocks.size())
      return false;
    out = blocks[index];
    if (index == wrong)
      out[0] ^= std::byte{0xff};
    return true;
  };
  return witness;
}

} // namespace

TEST_CASE("anchor: metadata match restores without hashing") {
  const std::string dir = fresh_temp_dir("otter_anchor_meta");
  const std::string text = "hello anchor";
  Document doc;
  doc.insert(0, text);
  const File_metadata meta{text.size(), 111, "dev:42"};
  const auto blocks = content_blocks(doc);

  {
    auto opened = UndoJournal::open(dir, make_witness(meta, blocks));
    REQUIRE(opened);
    Transaction txn;
    txn.changes = {{0, "", "x"}};
    (void)(*opened)->record(std::move(txn));
    Save_anchor anchor;
    anchor.meta = meta;
    anchor.blocks = blocks;
    REQUIRE((*opened)->mark_saved(anchor).has_value());
  }

  std::size_t calls = 0;
  {
    auto reopened = UndoJournal::open(dir, make_witness(meta, blocks, &calls));
    REQUIRE(reopened);
    CHECK((*reopened)->entry_count() == 1);
    CHECK(calls == 0); // Layer 1 hit: the block callback never ran
    CHECK_FALSE((*reopened)->weak_base());
    CHECK_FALSE((*reopened)->anchor_discarded());
  }
  std::filesystem::remove_all(dir);
}

TEST_CASE("anchor: a fresh never-saved journal matches the file identity") {
  const std::string dir = fresh_temp_dir("otter_anchor_fresh");
  const File_metadata meta{12, 444, "dev:11"};
  {
    auto opened = UndoJournal::open(dir, make_witness(meta, {}));
    REQUIRE(opened);
    CHECK((*opened)->entry_count() == 0);
    // no edits and no mark_saved: the journal carries the file identity only
  }
  {
    auto reopened = UndoJournal::open(dir, make_witness(meta, {}));
    REQUIRE(reopened);
    CHECK_FALSE((*reopened)->anchor_discarded());
    CHECK((*reopened)->entry_count() == 0);
  }
  std::filesystem::remove_all(dir);
}

TEST_CASE("anchor: a touched but never-saved journal keeps its identity") {
  const std::string dir = fresh_temp_dir("otter_anchor_fresh_touched");
  const File_metadata meta{12, 444, "dev:11"};
  {
    auto opened = UndoJournal::open(dir, make_witness(meta, {}));
    REQUIRE(opened);
    CHECK((*opened)->entry_count() == 0);
  }
  // An external touch changes the metadata but not the content: with no
  // history and no save anchor there is nothing to protect or verify, so
  // the reopen must not claim the disk file changed.
  File_metadata touched = meta;
  touched.mtime_ns += 7;
  {
    auto reopened = UndoJournal::open(dir, make_witness(touched, {}));
    REQUIRE(reopened);
    CHECK_FALSE((*reopened)->anchor_discarded());
    CHECK((*reopened)->entry_count() == 0);
  }
  std::filesystem::remove_all(dir);
}

TEST_CASE("anchor: history without a save anchor is refused on a touch") {
  const std::string dir = fresh_temp_dir("otter_anchor_history_touch");
  const File_metadata meta{12, 444, "dev:11"};
  {
    auto opened = UndoJournal::open(dir, make_witness(meta, {}));
    REQUIRE(opened);
    Transaction txn;
    txn.changes = {{0, "", "x"}};
    (void)(*opened)->record(std::move(txn));
  }
  // Recorded history with no whole-document hash to check: the touched
  // file cannot be proven identical, so the journal resets (conservative).
  File_metadata touched = meta;
  touched.mtime_ns += 7;
  {
    auto refused = UndoJournal::open(dir, make_witness(touched, {}));
    REQUIRE(refused);
    CHECK((*refused)->anchor_discarded());
    CHECK((*refused)->entry_count() == 0);
  }
  std::filesystem::remove_all(dir);
}

TEST_CASE("anchor: a tail appended past the last block is refused") {
  const std::string dir = fresh_temp_dir("otter_anchor_tail");
  const auto block = static_cast<std::size_t>(hash_block_size);
  const std::string text(block, 'a'); // exactly one block
  Document doc;
  doc.insert(0, text);
  const File_metadata meta{text.size(), 555, "dev:12"};
  const auto blocks = content_blocks(doc);
  {
    auto opened = UndoJournal::open(dir, make_witness(meta, blocks));
    REQUIRE(opened);
    Save_anchor anchor;
    anchor.meta = meta;
    anchor.blocks = blocks;
    REQUIRE((*opened)->mark_saved(anchor).has_value());
  }

  File_metadata appended = meta;
  appended.size += 1; // a tail no block hash covers
  appended.mtime_ns += 1;
  {
    auto refused = UndoJournal::open(dir, make_witness(appended, blocks));
    REQUIRE(refused);
    CHECK((*refused)->anchor_discarded());
    CHECK((*refused)->entry_count() == 0);
  }
  std::filesystem::remove_all(dir);
}

TEST_CASE(
    "anchor: a failed blocks write restores the anchor and republishes it") {
  const std::string dir = fresh_temp_dir("otter_anchor_apply_fail");
  const std::string text = "apply anchor failure";
  Document doc;
  doc.insert(0, text);
  const File_metadata meta{text.size(), 666, "dev:13"};
  const auto blocks = content_blocks(doc);
  {
    auto opened = UndoJournal::open(dir, make_witness(meta, blocks));
    REQUIRE(opened);
    Save_anchor anchor;
    anchor.meta = meta;
    anchor.blocks = blocks;
    REQUIRE((*opened)->mark_saved(anchor, 1).has_value());
    (*opened)->drain_writes();
    REQUIRE((*opened)->base_seq() == 1);

    // A write obstacle at the blocks file's final path fails the worker's
    // blocks write on both platforms (see plant_write_obstacle).
    plant_write_obstacle(
        (std::filesystem::path(dir) / "blocks-000002.bin").string());

    // Async save: the enqueue succeeds, the worker's blocks write fails,
    // the failure latches degraded_ (the poll the App reads), and the
    // in-memory anchor rolls back to the prior one - the on-disk manifest
    // never left it, so the next manifest must not name a file that was
    // never written (a dangling base_blocks_file_ fails the next Layer-2
    // open and wipes the history).
    CHECK((*opened)->mark_saved(anchor, 2).has_value());
    (*opened)->drain_writes();
    CHECK((*opened)->degraded());
    CHECK((*opened)->base_seq() == 1); // rolled back, not left moved
    auto manifest = read_manifest(dir + "/manifest.json");
    REQUIRE(manifest);
    CHECK(manifest->base_seq == 1); // the on-disk anchor did not move

    // A later checkpoint must publish a CONSISTENT manifest (never the
    // failed save's uncommitted anchor): the named blocks file exists and
    // the anchor still verifies on Layer 2.
    (*opened)->set_checkpoint_threshold(2);
    insert_at(**opened, doc, text.size(), "!");
    insert_at(**opened, doc, text.size() + 1, "?");
    (*opened)->drain_writes();
    auto published = read_manifest(dir + "/manifest.json");
    REQUIRE(published);
    CHECK(published->base_seq == 1);
    CHECK(published->base_blocks_file == "blocks-000001.bin");
    CHECK(std::filesystem::exists(
        (std::filesystem::path(dir) / "blocks-000001.bin").string()));
  }
  // Reopen: Layer 2 verifies the published anchor and the timeline after
  // the failed save replays in full.
  {
    auto reopened = UndoJournal::open(dir, make_witness(meta, blocks));
    REQUIRE(reopened);
    CHECK((*reopened)->base_seq() == 1);
    CHECK((*reopened)->head_seq() == 2);
  }
  std::filesystem::remove_all(dir);
}

TEST_CASE("anchor: two queued saves, the first fails — memory converges") {
  // The pre-fix rollback restored the in-memory anchor to job.prior_view:
  // for the second of two QUEUED saves that was the first save's
  // never-published anchor. The first job failing then left memory on a
  // never-published anchor (or — both failing — on an anchor whose blocks
  // file the failure sweep had removed) while later manifests carried it
  // forward; reopening as the saved file wiped the history (30/30 in the
  // reviewer's repro). Now: a failure rolls back to published_view_ (the
  // anchor the manifest actually carries) and the newest save's success
  // re-applies its own view — memory converges to the manifest.
  const auto dir = fresh_temp_dir("otter_anchor_chain_fail");
  {
    auto journal = open_journal(dir, sha256_hex(""));
    REQUIRE(journal);
    Document doc;
    doc.insert(0, "seed");
    insert_at(*journal, doc, doc.byte_length(), "a"); // seq 1
    insert_at(*journal, doc, doc.byte_length(), "b"); // seq 2

    // A write obstacle at the first save's blocks file final path fails
    // the worker's blocks write on both platforms (see
    // plant_write_obstacle); a second save (a plain string anchor at the
    // head) queues right behind it.
    plant_write_obstacle(
        (std::filesystem::path(dir) / "blocks-000001.bin").string());

    Save_anchor anchor;
    anchor.blocks.push_back(Block_digest{});
    anchor.strong_hash = sha256_hex("saved-a");
    CHECK(journal->mark_saved(anchor, 1).has_value()); // job A — will fail
    CHECK(journal->mark_saved(sha256_hex("saved-b"))
              .has_value()); // job B, queued behind A

    journal->drain_writes();
    CHECK(journal->degraded()); // A's failure surfaced through the poll
    CHECK_FALSE(journal->write_failed());
    // Memory converged to B's published view: base 2 with B's hash — not
    // A's never-published anchor (base 1) and not the V0 rollback.
    CHECK(journal->base_seq() == 2);
    auto manifest = read_manifest(dir + "/manifest.json");
    REQUIRE(manifest);
    CHECK(manifest->base_seq == 2);
    CHECK(manifest->base_doc_hash == sha256_hex("saved-b"));

    // No stale republish: a threshold checkpoint publishes the live view
    // (B's anchor + the moved head), never the failed A's.
    journal->set_checkpoint_threshold(2);
    insert_at(*journal, doc, doc.byte_length(), "c"); // seq 3
    insert_at(*journal, doc, doc.byte_length(), "d"); // seq 4
    journal->drain_writes();
    auto published = read_manifest(dir + "/manifest.json");
    REQUIRE(published);
    CHECK(published->base_seq == 2);
    CHECK(published->base_doc_hash == sha256_hex("saved-b"));
    CHECK(published->head_seq == 4);
  }
  // Reopen as the saved file: the full timeline returns (the pre-fix
  // stale republish re-anchored V0 into the manifest, so this reopen
  // wiped the history).
  {
    Document doc;
    doc.insert(0, "seedab");
    auto recovered = open_journal(dir, sha256_hex("saved-b"));
    REQUIRE(recovered);
    CHECK(recovered->base_seq() == 2);
    CHECK(recovered->head_seq() == 4);
    CHECK(recovered->entry_count() == 4);
    recovered->restore_to_head(doc);
    CHECK(text_of(doc) == "seedabcd");
    recovered.reset();
  }
  std::filesystem::remove_all(dir);
}

TEST_CASE("anchor: a failed checkpoint keeps a reused blocks file") {
  const std::string dir = fresh_temp_dir("otter_anchor_ckpt_fail");
  const std::string text = "checkpoint failure";
  Document doc;
  doc.insert(0, text);
  const File_metadata meta{text.size(), 777, "dev:14"};
  const auto blocks = content_blocks(doc);
  {
    auto opened = UndoJournal::open(dir, make_witness(meta, blocks));
    REQUIRE(opened);
    Save_anchor anchor;
    anchor.meta = meta;
    anchor.blocks = blocks;
    REQUIRE((*opened)->mark_saved(anchor, 1).has_value());
    (*opened)->drain_writes();
    const std::string blocks_file =
        (std::filesystem::path(dir) / "blocks-000001.bin").string();
    REQUIRE(std::filesystem::exists(blocks_file));

    // One more edit: the re-save now has a record to fold, so its job
    // takes the rotation path (which is where the failure gets injected).
    insert_at(**opened, doc, text.size(), "!");
    REQUIRE((*opened)->head_seq() == 1);

    // The checkpoint cannot rotate to the next generation (a directory
    // sits at the new WAL's name), so the worker's job fails before the
    // commit point.
    std::error_code ec;
    REQUIRE(std::filesystem::create_directory(
        (std::filesystem::path(dir) / "wal-000002.log").string(), ec));
    REQUIRE_FALSE(ec);

    // Re-saving at the same base seq reuses the blocks file name. The
    // worker's failed job must not delete it (the on-disk manifest still
    // points at it), and the failure surfaces through degraded_.
    CHECK((*opened)->mark_saved(anchor, 1).has_value());
    (*opened)->drain_writes();
    CHECK((*opened)->degraded());
    CHECK((*opened)->base_seq() == 1);
    CHECK(std::filesystem::exists(blocks_file));
    auto manifest = read_manifest(dir + "/manifest.json");
    REQUIRE(manifest);
    CHECK(manifest->base_seq == 1); // the on-disk anchor did not move
  }
  std::filesystem::remove_all(dir);
}

TEST_CASE("anchor: a failed string save restores the base and republishes it") {
  const std::string dir = fresh_temp_dir("otter_anchor_string_fail");
  auto journal = open_journal(dir, sha256_hex("base"));
  Transaction first;
  first.changes = {{0, "", "x"}};
  const std::uint64_t seq = journal->record(std::move(first));
  REQUIRE(journal->mark_saved(sha256_hex("base")).has_value());
  REQUIRE(journal->base_seq() == seq);
  Transaction second;
  second.changes = {{0, "", "y"}};
  (void)journal->record(std::move(second)); // head moves past the save point

  std::error_code ec;
  REQUIRE(std::filesystem::create_directory(
      (std::filesystem::path(dir) / "wal-000003.log").string(), ec));
  REQUIRE_FALSE(ec);

  // Async save: the enqueue succeeds; the worker's rotation open fails and
  // latches degraded_ (the poll the App reads). The in-memory base rolls
  // back to the last published anchor - the disk kept the old one - and
  // nothing durable is lost (the fsync'd WAL replays past the failed
  // anchor).
  CHECK(journal->mark_saved(sha256_hex("next")).has_value());
  journal->drain_writes();
  CHECK(journal->degraded());
  CHECK(journal->base_seq() == 1); // rolled back, not left moved
  auto failed_manifest = read_manifest(dir + "/manifest.json");
  REQUIRE(failed_manifest);
  CHECK(failed_manifest->base_doc_hash == sha256_hex("base"));

  // A later checkpoint publishes the restored anchor again - never a
  // half-rolled state.
  std::error_code r_ec;
  std::filesystem::remove(dir + "/wal-000003.log", r_ec);
  REQUIRE_FALSE(r_ec);
  journal->set_checkpoint_threshold(4);
  for (int i = 0; i < 4; ++i) {
    Transaction extra;
    extra.changes = {{0, "", "z"}};
    (void)journal->record(std::move(extra));
  }
  journal->drain_writes();
  auto published = read_manifest(dir + "/manifest.json");
  REQUIRE(published);
  CHECK(published->base_doc_hash == sha256_hex("base"));
  CHECK(published->base_seq == 1);

  journal.reset(); // Windows cannot delete the journal's open files
  std::filesystem::remove_all(dir);
}

TEST_CASE("anchor: layer 2 accepts a touched file and rejects changed blocks") {
  const std::string dir = fresh_temp_dir("otter_anchor_layer2");
  const auto block = static_cast<std::size_t>(hash_block_size);
  const std::string text(2 * block + 1, 'a'); // three blocks
  Document doc;
  doc.insert(0, text);
  const File_metadata meta{text.size(), 222, "dev:7"};
  const auto blocks = content_blocks(doc);
  {
    auto opened = UndoJournal::open(dir, make_witness(meta, blocks));
    REQUIRE(opened);
    Transaction txn;
    txn.changes = {{block + 1, "a", "b"}}; // touches block 1
    (void)(*opened)->record(std::move(txn));
    Save_anchor anchor;
    anchor.meta = meta;
    anchor.blocks = blocks;
    REQUIRE((*opened)->mark_saved(anchor).has_value());
  }

  File_metadata touched = meta;
  touched.mtime_ns += 1;
  {
    // identity differs (touch), every checked block matches: weak restore
    auto reopened = UndoJournal::open(dir, make_witness(touched, blocks));
    REQUIRE(reopened);
    CHECK((*reopened)->weak_base());
    CHECK((*reopened)->entry_count() == 1);
    CHECK_FALSE((*reopened)->anchor_discarded());
  }
  {
    // the WAL-touched block changed externally: refuse and reset
    auto refused =
        UndoJournal::open(dir, make_witness(touched, blocks, nullptr, 1));
    REQUIRE(refused);
    CHECK((*refused)->anchor_discarded());
    CHECK((*refused)->entry_count() == 0);
  }
  std::filesystem::remove_all(dir);
}

TEST_CASE("anchor: a corrupt or missing block list is refused") {
  const auto build = [](const std::string &dir, const std::string &text,
                        const File_metadata &meta) {
    Document doc;
    doc.insert(0, text);
    const auto blocks = content_blocks(doc);
    auto opened = UndoJournal::open(dir, make_witness(meta, blocks));
    REQUIRE(opened);
    Save_anchor anchor;
    anchor.meta = meta;
    anchor.blocks = blocks;
    REQUIRE((*opened)->mark_saved(anchor).has_value());
    return blocks;
  };

  const std::string text = "block list integrity";
  const File_metadata meta{text.size(), 333, "dev:9"};

  {
    const std::string dir = fresh_temp_dir("otter_anchor_corrupt");
    const auto blocks = build(dir, text, meta);
    const std::string path = file_named(dir, "blocks-");
    REQUIRE_FALSE(path.empty());
    auto raw = otter::file::read_all(path);
    REQUIRE(raw.has_value());
    (*raw)[0] = static_cast<char>((*raw)[0] ^ 0x7f);
    {
      std::ofstream out(path, std::ios::binary | std::ios::trunc);
      out.write(raw->data(), static_cast<std::streamsize>(raw->size()));
    }
    File_metadata touched = meta;
    touched.mtime_ns += 1;
    {
      auto refused = UndoJournal::open(dir, make_witness(touched, blocks));
      REQUIRE(refused);
      CHECK((*refused)->anchor_discarded());
      CHECK((*refused)->entry_count() == 0);
    }
    std::filesystem::remove_all(dir);
  }

  {
    const std::string dir = fresh_temp_dir("otter_anchor_missing");
    const auto blocks = build(dir, text, meta);
    const std::string path = file_named(dir, "blocks-");
    REQUIRE_FALSE(path.empty());
    std::filesystem::remove(path);
    File_metadata touched = meta;
    touched.mtime_ns += 1;
    {
      auto refused = UndoJournal::open(dir, make_witness(touched, blocks));
      REQUIRE(refused);
      CHECK((*refused)->anchor_discarded());
      CHECK((*refused)->entry_count() == 0);
    }
    std::filesystem::remove_all(dir);
  }
}

TEST_CASE("anchor: an old manifest version is discarded") {
  const std::string dir = fresh_temp_dir("otter_anchor_v2");
  {
    std::ofstream out(std::filesystem::path(dir) / "manifest.json",
                      std::ios::binary | std::ios::trunc);
    out << R"({"version":2,"doc_id":"x","base_doc_hash":"h","generation":1,)"
           R"("base_seq":0,"head_seq":0,"durable_seq":0,"segments":[],"wals":[]})";
  }
  const File_metadata meta{5, 1, "dev:1"};
  const std::vector<Block_digest> no_blocks;
  {
    auto opened = UndoJournal::open(dir, make_witness(meta, no_blocks));
    REQUIRE(opened);
    CHECK((*opened)->entry_count() == 0);
  }
  std::filesystem::remove_all(dir);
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
  REQUIRE(inline_text(decoded->record.txn.changes[0].del_text) != nullptr);
  REQUIRE(inline_text(decoded->record.txn.changes[0].ins_text) != nullptr);
  CHECK(*inline_text(decoded->record.txn.changes[0].del_text) == "old");
  CHECK(*inline_text(decoded->record.txn.changes[0].ins_text) == "new");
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

TEST_CASE("record: the payload cap matches the reader's limit") {
  // the pure predicate, without allocating a cap-sized payload
  CHECK(payload_fits(0));
  CHECK(payload_fits(kMax_record_payload));
  CHECK_FALSE(payload_fits(kMax_record_payload + 1));

  // a normal transaction fits, and the cheap size matches the real encoding
  Transaction txn;
  txn.changes = {{1, "old", "new"}, {7, "", "x"}};
  txn.tag = "paste";
  Record record;
  record.type = Record_type::changeset;
  record.txn = txn;
  CHECK(encoded_payload_size(record) ==
        encode_record(record).size() - kRecordHeaderSize);
  CHECK(payload_fits(encoded_payload_size(record)));

  Record move;
  move.type = Record_type::head_move;
  move.move_from = 5;
  move.move_to = 2;
  CHECK(encoded_payload_size(move) == 2 * sizeof(std::uint64_t));
  CHECK(encoded_payload_size(move) ==
        encode_record(move).size() - kRecordHeaderSize);
}

TEST_CASE("record: a payload REFERENCE does not eat the payload cap") {
  // A 2 GiB cut cites its bytes by reference; the encoded record is tiny,
  // so it must fit the cap. Charging the bytes a reference points at (the
  // old encoded_payload_size) rejected the user's history attach with
  // "record payload exceeds the 268435456-byte cap".
  Transaction txn;
  Change cut;
  cut.offset = 0;
  cut.del_text = Text_slot{Payload_ref{0, 2u << 30}};
  txn.changes.push_back(cut);
  txn.tag = "cut";
  Record record;
  record.txn = txn;
  CHECK(encoded_payload_size(record) < 1024);
  CHECK(encoded_payload_size(record) ==
        encode_record(record).size() - kRecordHeaderSize);
  CHECK(payload_fits(encoded_payload_size(record)));
  // ...and the reader accepts + decodes it with the reference intact.
  const std::string bytes = encode_record(record);
  const auto decoded = decode_record(std::span<const std::byte>(
      reinterpret_cast<const std::byte *>(bytes.data()), bytes.size()));
  REQUIRE(decoded.has_value());
  REQUIRE(decoded->record.txn.changes.size() == 1);
  const Text_slot &side = decoded->record.txn.changes[0].del_text;
  REQUIRE(payload_of(side) != nullptr);
  CHECK(payload_of(side)->length == (2u << 30));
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
    journal->drain_writes(); // the anchor + checkpoint run on the worker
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
    journal->drain_writes(); // the on-disk shape needs the worker settled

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

TEST_CASE("journal: memory undo/redo keeps the timeline in memory cleanly") {
  Document doc;
  auto journal = otter::test::open_journal("", "");
  REQUIRE(journal);
  REQUIRE_FALSE(journal->persistent());
  insert_at(*journal, doc, 0, "ab");
  REQUIRE(journal->can_undo());
  CHECK(journal->undo(doc));
  CHECK(journal->can_redo());
  CHECK(journal->redo(doc));
  CHECK_FALSE(journal->write_failed());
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

TEST_CASE(
    "journal: a failed checkpoint segment write degrades but keeps the WAL") {
  const auto dir = fresh_temp_dir("otter_journal_ckpt_segment_fail");
  auto journal = otter::test::open_journal(dir, sha256_hex(""));
  REQUIRE(journal);
  CHECK_FALSE(journal->write_failed());
  Document doc;
  insert_at(*journal, doc, 0, "a");

  // the save folds seq 1 into seg-000002.undo; a write obstacle at that
  // name fails the atomic write on both platforms (see
  // plant_write_obstacle), and no half segment is left behind
  plant_write_obstacle(
      (std::filesystem::path(dir) / "seg-000002.undo").string());

  journal->mark_saved(sha256_hex("a")); // failure surfaces via the poll
  journal->drain_writes();
  CHECK(journal->degraded());
  CHECK_FALSE(journal->write_failed()); // the WAL is intact and appendable
  CHECK_FALSE(std::filesystem::is_regular_file(
      dir + "/seg-000002.undo")); // no half segment
  CHECK(journal->can_undo());     // the in-memory tree still works

  // A checkpoint failure must not stop later edits from reaching the WAL.
  const auto next = insert_at(*journal, doc, 1, "b");
  CHECK(next == 2);
  CHECK(journal->head_seq() == 2);
  CHECK_FALSE(journal->write_failed());
  journal.reset(); // Windows cannot delete the journal's open files
  std::filesystem::remove_all(dir);
}

TEST_CASE("journal: a failed new WAL open degrades but keeps the old WAL") {
  const auto dir = fresh_temp_dir("otter_journal_ckpt_wal_fail");
  auto journal = otter::test::open_journal(dir, sha256_hex(""));
  REQUIRE(journal);
  Document doc;
  insert_at(*journal, doc, 0, "a");

  // the save writes seg-000002.undo, then opens wal-000002.log; a directory
  // at that name makes the open fail
  std::error_code ec;
  REQUIRE(std::filesystem::create_directory(
      (std::filesystem::path(dir) / "wal-000002.log").string(), ec));
  REQUIRE_FALSE(ec);

  journal->mark_saved(sha256_hex("a")); // failure surfaces via the poll
  journal->drain_writes();
  CHECK(journal->degraded());
  CHECK_FALSE(journal->write_failed()); // the old WAL is still appendable
  auto manifest = read_manifest(dir + "/manifest.json");
  REQUIRE(manifest);
  CHECK(manifest->base_seq == 0); // the on-disk journal was not rewritten
  CHECK(manifest->segments.empty());
  const auto next = insert_at(*journal, doc, 1, "b");
  CHECK(next == 2);
  CHECK(journal->head_seq() == 2);
  journal.reset();
  std::filesystem::remove_all(dir);
}

TEST_CASE("incremental sha256 matches the one-shot digest") {
  std::string data;
  for (int i = 0; i < 1000; ++i)
    data += static_cast<char>('a' + i % 26);

  const std::string expect = otter::history::sha256_hex(data);
  for (const std::size_t chunk :
       {std::size_t{1}, std::size_t{7}, std::size_t{63}, std::size_t{64},
        std::size_t{65}, std::size_t{100}, std::size_t{1000}}) {
    otter::history::Sha256 hasher;
    for (std::size_t pos = 0; pos < data.size(); pos += chunk)
      hasher.update(std::string_view(data).substr(pos, chunk));
    CHECK(hasher.hex() == expect);
    CHECK(hasher.hex() == expect); // digest/hex are non-destructive
  }

  // empty input has the well-known SHA-256 of ""
  otter::history::Sha256 empty;
  CHECK(empty.hex() ==
        "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
}

TEST_CASE("payload store: append, read back and stream large payloads") {
  const std::string dir = fresh_temp_dir("otter_payload_basic");
  auto store = Payload_store::open(dir);
  REQUIRE(store.has_value());

  const std::string small = "hello payloads";
  auto ref = store->append(small);
  REQUIRE(ref.has_value());
  store->flush_buffers();

  std::string got;
  auto read = store->read(*ref, [&](std::string_view chunk) {
    got += chunk;
    return true;
  });
  REQUIRE(read.has_value());
  CHECK(*read);
  CHECK(got == small);
  CHECK(store->size() == small.size());

  // A large payload streams in chunks and reads back whole (twice: the
  // second read exercises the non-cached path).
  const std::string big(3u << 20, 'x');
  auto big_ref = store->append(big);
  REQUIRE(big_ref.has_value());
  store->flush_buffers();
  for (int round = 0; round < 2; ++round) {
    std::uint64_t total = 0;
    auto big_read = store->read(*big_ref, [&](std::string_view chunk) {
      total += chunk.size();
      for (char c : chunk)
        CHECK(c == 'x');
      return true;
    });
    REQUIRE(big_read.has_value());
    CHECK(total == big.size());
  }
}

TEST_CASE("payload store: torn tail truncates the valid length") {
  const std::string dir = fresh_temp_dir("otter_payload_torn");
  auto store = Payload_store::open(dir);
  REQUIRE(store.has_value());
  auto ref = store->append("first");
  REQUIRE(ref.has_value());
  store->flush_buffers();
  const std::uint64_t complete = store->size();

  // bytes beyond the flushed end are not durable: drop them externally
  auto unflushed = store->append("tail-without-flush");
  REQUIRE(unflushed.has_value());
  store->close();
  std::error_code resize_ec;
  std::filesystem::resize_file(dir + "/payloads.bin", complete, resize_ec);
  REQUIRE_FALSE(resize_ec);

  auto reopened = Payload_store::open(dir);
  REQUIRE(reopened.has_value());
  CHECK(reopened->size() == complete);
  std::string got;
  auto read = reopened->read(*ref, [&](std::string_view chunk) {
    got += chunk;
    return true;
  });
  REQUIRE(read.has_value());
  CHECK(got == "first");
  const Payload_ref beyond{complete, 4};
  CHECK(reopened->read(beyond, [](std::string_view) { return true; })
            .error()
            .code == Error_code::corrupt);
  // appends continue at the truncated end
  auto again = reopened->append("next");
  REQUIRE(again.has_value());
  CHECK(again->offset == complete);
}

TEST_CASE("payload cache: a shrink evicts down to the new bound") {
  const std::string dir = fresh_temp_dir("otter_cache_shrink");
  auto store = Payload_store::open(dir);
  REQUIRE(store.has_value());

  // three 64 KiB payloads, read once each: all land in the LRU (the
  // default 32 MiB bound holds all three)
  const std::string bytes(64 * 1024, 'x');
  std::vector<Payload_ref> refs;
  for (int i = 0; i < 3; ++i) {
    auto ref = store->append(bytes);
    REQUIRE(ref.has_value());
    store->flush_buffers();
    auto read = store->read(*ref, [](std::string_view) { return true; });
    REQUIRE(read.has_value());
    refs.push_back(*ref);
  }
  CHECK(store->cache_used() == 3 * 64 * 1024);

  // Shrink to two entries' worth: the LRU head leaves, the two hot
  // entries stay.
  store->set_cache_bytes(2 * 64 * 1024);
  CHECK(store->cache_used() == 2 * 64 * 1024);

  // A zero bound keeps the single hot entry (the eviction guard stops at
  // one entry), and reads keep working off the file.
  store->set_cache_bytes(0);
  CHECK(store->cache_used() == 64 * 1024);
  std::string got;
  auto read = store->read(refs.front(), [&](std::string_view chunk) {
    got += chunk;
    return true;
  });
  REQUIRE(read.has_value());
  CHECK(got == bytes);
  // The re-read's insert re-evicted down to the guard's one entry, and it
  // is the freshly read one.
  CHECK(store->cache_used() == 64 * 1024);
}

TEST_CASE("payload cache: a grow stops a workload that used to evict") {
  const std::string dir = fresh_temp_dir("otter_cache_grow");
  auto store = Payload_store::open(dir, 64 * 1024);
  REQUIRE(store.has_value());

  const std::string first(64 * 1024, 'a');
  const std::string second(64 * 1024, 'b');
  auto r1 = store->append(first);
  REQUIRE(r1.has_value());
  store->flush_buffers();
  auto r2 = store->append(second);
  REQUIRE(r2.has_value());
  store->flush_buffers();

  // Under the 64 KiB open-time bound each read evicts the other: the
  // cache never holds both.
  auto read1 = store->read(*r1, [](std::string_view) { return true; });
  REQUIRE(read1.has_value());
  CHECK(store->cache_used() == 64 * 1024);
  auto read2 = store->read(*r2, [](std::string_view) { return true; });
  REQUIRE(read2.has_value());
  // the insert evicted the first payload: one entry left
  CHECK(store->cache_used() == 64 * 1024);

  // Lift the cap on the live store: the same workload now holds both,
  // and repeated reads stay hits.
  store->set_cache_bytes(2 * 64 * 1024);
  auto read1_again = store->read(*r1, [](std::string_view) { return true; });
  REQUIRE(read1_again.has_value());
  auto read2_again = store->read(*r2, [](std::string_view) { return true; });
  REQUIRE(read2_again.has_value());
  CHECK(store->cache_used() == 2 * 64 * 1024);
  for (int i = 0; i < 4; ++i) {
    CHECK(store->read(*r1, [](std::string_view) { return true; }).has_value());
    CHECK(store->read(*r2, [](std::string_view) { return true; }).has_value());
  }
  CHECK(store->cache_used() == 2 * 64 * 1024);
}

TEST_CASE("journal payload cache: set_payload_cache_bytes re-bounds a "
          "running journal") {
  const std::string dir = fresh_temp_dir("otter_cache_journal");
  // Open-time bound: 64 KiB, one payload's worth.
  auto opened = UndoJournal::open(dir, "cache-bound", 64 * 1024);
  REQUIRE(opened);
  UndoJournal &journal = **opened;

  // Two 64 KiB spilled texts against the 64 KiB bound: each read evicts
  // the other.
  auto ref1 = journal.append_payload(std::string(64 * 1024, 'a'));
  REQUIRE(ref1.has_value());
  auto ref2 = journal.append_payload(std::string(64 * 1024, 'b'));
  REQUIRE(ref2.has_value());
  auto read1 =
      journal.read_payload(*ref1, [](std::string_view) { return true; });
  REQUIRE(read1.has_value());
  CHECK(journal.payload_cache_used() == 64 * 1024);
  auto read2 =
      journal.read_payload(*ref2, [](std::string_view) { return true; });
  REQUIRE(read2.has_value());
  CHECK(journal.payload_cache_used() == 64 * 1024);

  // The setter re-bounds the already-open store: the same workload holds
  // both, and a live shrink squeezes it back down.
  journal.set_payload_cache_bytes(2 * 64 * 1024);
  auto read1_again =
      journal.read_payload(*ref1, [](std::string_view) { return true; });
  REQUIRE(read1_again.has_value());
  auto read2_again =
      journal.read_payload(*ref2, [](std::string_view) { return true; });
  REQUIRE(read2_again.has_value());
  CHECK(journal.payload_cache_used() == 2 * 64 * 1024);
  journal.set_payload_cache_bytes(64 * 1024);
  CHECK(journal.payload_cache_used() == 64 * 1024);
}

TEST_CASE("payload refs: large deletes spill to payloads.bin and survive") {
  const std::string dir = fresh_temp_dir("otter_payload_journal");
  const std::string text(64 * 1024, 'z'); // way past the 4 KiB inline cap
  {
    auto opened = UndoJournal::open(dir, "hash-v2");
    REQUIRE(opened);
    Transaction txn;
    txn.changes.push_back(Change{5, text, ""});
    (void)(*opened)->record(std::move(txn));
    (*opened)->flush_buffers();
  }
  // reopen at the base state (base\n + text): replaying forward to head
  // re-applies the delete, undo restores the spilled text, redo re-erases
  Document doc;
  doc.insert(0, "base\n" + text);
  auto opened = UndoJournal::open(dir, "hash-v2");
  REQUIRE(opened);
  REQUIRE((*opened)->restore_to_head(doc));
  CHECK(text_of(doc) == "base\n");
  REQUIRE((*opened)->undo(doc));
  CHECK(text_of(doc) == "base\n" + text);
  REQUIRE((*opened)->redo(doc));
  CHECK(text_of(doc) == "base\n");
}

TEST_CASE("payload refs: a checkpoint keeps replaying spilled texts") {
  const std::string dir = fresh_temp_dir("otter_payload_segment");
  const std::string text(64 * 1024, 'q');
  {
    auto opened = UndoJournal::open(dir, "hash-seg");
    REQUIRE(opened);
    Transaction txn;
    txn.changes.push_back(Change{5, text, ""});
    (void)(*opened)->record(std::move(txn));
    (*opened)->flush_buffers();
    REQUIRE((*opened)->mark_saved("hash-seg")); // the record becomes a segment
  }
  // after the checkpoint the anchor IS the head: the base content is the
  // deleted state, so undo restores the spilled text, redo re-erases
  Document doc;
  doc.insert(0, "base\n");
  auto opened = UndoJournal::open(dir, "hash-seg");
  REQUIRE(opened);
  REQUIRE((*opened)->restore_to_head(doc)); // no-op: head == base
  CHECK(text_of(doc) == "base\n");
  REQUIRE((*opened)->undo(doc));
  CHECK(text_of(doc) == "base\n" + text);
  REQUIRE((*opened)->redo(doc));
  CHECK(text_of(doc) == "base\n");
}

TEST_CASE("payload refs: WAL replay drops records with lost store bytes") {
  const std::string dir = fresh_temp_dir("otter_payload_tornwal");
  const std::string text(64 * 1024, 'w');
  {
    auto opened = UndoJournal::open(dir, "hash-torn");
    REQUIRE(opened);
    Transaction txn;
    txn.changes.push_back(Change{5, text, ""});
    (void)(*opened)->record(std::move(txn));
    (*opened)->flush_buffers();
    // crash simulation: payloads.bin loses its bytes after the WAL record
    std::error_code ec;
    std::filesystem::resize_file(dir + "/payloads.bin", 0, ec);
    REQUIRE_FALSE(ec);
  }
  Document doc;
  doc.insert(0, "keep\n");
  auto opened = UndoJournal::open(dir, "hash-torn");
  REQUIRE(opened);
  // the delete's bytes are gone: replay stops before it, head stays at
  // the base and the history starts over from the base state
  CHECK((*opened)->head_seq() == 0);
}

TEST_CASE("payload refs: segment citing lost store bytes starts fresh") {
  const std::string dir = fresh_temp_dir("otter_payload_badseg");
  const std::string text(64 * 1024, 's');
  {
    auto opened = UndoJournal::open(dir, "hash-badseg");
    REQUIRE(opened);
    Transaction txn;
    txn.changes.push_back(Change{5, text, ""});
    (void)(*opened)->record(std::move(txn));
    (*opened)->flush_buffers();
    REQUIRE((*opened)->mark_saved("hash-badseg")); // the record -> segment
    std::error_code ec;
    std::filesystem::resize_file(dir + "/payloads.bin", 0, ec);
    REQUIRE_FALSE(ec);
  }
  // The history cannot be restored without the bytes: open() keeps its
  // unloadable-history contract and starts the journal over instead of
  // replaying a partial tree (the document text itself is unaffected).
  auto opened = UndoJournal::open(dir, "hash-badseg");
  REQUIRE(opened);
  CHECK((*opened)->head_seq() == 0);
  CHECK((*opened)->entry_count() == 0);
}

TEST_CASE("payload sweep: a live temp store survives the sweep") {
  // Round-trip guard: a REAL store opened in temp mode must survive a
  // sweep run in the same process — the own-pid skip is what protects it
  // (the file's name carries this test's pid). A read-back alone would
  // pass even with the file deleted (POSIX keeps a deleted file readable
  // through the open stream), so existence is checked by scanning the
  // temp dir for own-pid payload names.
  auto store = Payload_store::open("");
  REQUIRE(store.has_value());
  REQUIRE(store->temp_mode());
  auto ref = store->append("alive while swept");
  REQUIRE(ref.has_value());
  store->flush_buffers();

  sweep_orphan_payloads();

  std::error_code ec;
  const std::string prefix =
      "otter-payloads-" + std::to_string(test_pid()) + "-";
  bool found = false;
  for (const auto &entry : std::filesystem::directory_iterator(
           std::filesystem::temp_directory_path(), ec)) {
    if (entry.path().filename().string().starts_with(prefix))
      found = true;
  }
  CHECK(found);
}

TEST_CASE("payload sweep: a live pid's payload file survives") {
  // A pid that answers alive keeps its file. The own pid is the only
  // portably knowable live pid; it is also doubly protected (the
  // own-pid skip answers first).
  const std::string path =
      craft_temp_file("otter-payloads-" + std::to_string(test_pid()) + "-7-3",
                      "live pid filler");
  sweep_orphan_payloads();
  CHECK(std::filesystem::exists(path));
  std::error_code ec;
  std::filesystem::remove(path, ec);
}

TEST_CASE("payload sweep: a dead pid's payload file is removed") {
  // INT_MAX sits past every platform's pid range (ESRCH on POSIX,
  // ERROR_INVALID_PARAMETER on Windows), so the sweep can prove the file
  // an orphan and remove it.
  REQUIRE_FALSE(otter::platform::process_alive(2147483647));
  const std::string path =
      craft_temp_file("otter-payloads-2147483647-1-0", "orphan filler");
  sweep_orphan_payloads();
  CHECK_FALSE(std::filesystem::exists(path));
}

TEST_CASE("payload sweep: malformed names survive") {
  const std::string garbage =
      craft_temp_file("otter-payloads-garbage", "malformed filler");
  sweep_orphan_payloads();
  CHECK(std::filesystem::exists(garbage));
  std::error_code ec;
  std::filesystem::remove(garbage, ec);
}

TEST_CASE("payload sweep: trailing junk after a stamped name survives") {
  // `otter-payloads-1-2-3x` carries the prefix and the three digit fields
  // but a trailing `x`: the exact-match rule calls that "not a name we
  // stamped", so the sweep leaves it alone without ever consulting the
  // pid — the boundary between the fully-malformed case above and the
  // files the sweep may remove.
  const std::string path =
      craft_temp_file("otter-payloads-1-2-3x", "junk filler");
  sweep_orphan_payloads();
  CHECK(std::filesystem::exists(path));
  std::error_code ec;
  std::filesystem::remove(path, ec);
}

TEST_CASE("payload sweep: unrelated files survive") {
  const std::string unrelated =
      craft_temp_file("unrelated.txt", "unrelated filler");
  sweep_orphan_payloads();
  CHECK(std::filesystem::exists(unrelated));
  std::error_code ec;
  std::filesystem::remove(unrelated, ec);
}

TEST_CASE("records from a newer version are rejected") {
  // encode a record, then rewrite its version field to a future number
  Record record;
  record.seq = 1;
  record.txn.changes.push_back(Change{0, "a", "b"});
  std::string bytes = encode_record(record);
  bytes[4] = static_cast<char>(2); // the version u16 sits after the magic
  bytes[5] = 0;
  auto decoded =
      decode_record(std::as_bytes(std::span(bytes.data(), bytes.size())));
  CHECK_FALSE(decoded.has_value());
}

// -- async journal writer ----------------------------------------------------
// The save anchor + checkpoint run on the journal's serial worker; these
// pin the ordering contract and the teardown contract.

TEST_CASE("journal: two queued saves land FIFO, the last anchor wins") {
  const auto dir = fresh_temp_dir("otter_journal_async_fifo");
  {
    auto journal = otter::test::open_journal(dir, sha256_hex(""));
    REQUIRE(journal);
    Document doc;
    insert_at(*journal, doc, 0, "a");
    (void)journal->mark_saved(sha256_hex("a"));
    insert_at(*journal, doc, 1, "b");
    (void)journal->mark_saved(sha256_hex("ab"));
    // One drain waits out the whole FIFO: both saves committed in order.
    journal->drain_writes();
    CHECK(journal->base_seq() == 2);
    auto manifest = read_manifest(dir + "/manifest.json");
    REQUIRE(manifest);
    CHECK(manifest->base_doc_hash == sha256_hex("ab"));
    CHECK(manifest->base_seq == 2);
    CHECK_FALSE(journal->degraded());
    CHECK_FALSE(journal->write_failed());
  }
  std::filesystem::remove_all(dir);
}

TEST_CASE("journal: typing during the save window is never lost") {
  const auto dir = fresh_temp_dir("otter_journal_async_window");
  {
    auto journal = otter::test::open_journal(dir, sha256_hex(""));
    REQUIRE(journal);
    Document doc;
    insert_at(*journal, doc, 0, "a");
    (void)journal->mark_saved(sha256_hex("a"));
    // Records appended while the save job runs (or sits queued) share the
    // live WAL: the job keeps it when it cannot rotate, and appends after
    // the commit land in the new WAL. Either way the reopen walks the
    // whole timeline.
    for (int i = 0; i < 16; ++i) {
      insert_at(*journal, doc, doc.byte_length(), "x");
      (void)journal->flush_buffers(), journal->drain_writes();
    }
    CHECK(journal->head_seq() == 17);
    CHECK(journal->entry_count() == 17);
  }
  // the destructor drained and joined; the reopen sees everything
  {
    Document doc;
    doc.insert(0, "a");
    auto recovered = otter::test::open_journal(dir, sha256_hex("a"));
    REQUIRE(recovered);
    CHECK(recovered->base_seq() == 1);
    CHECK(recovered->head_seq() == 17);
    CHECK(recovered->entry_count() == 17);
    recovered->restore_to_head(doc);
    CHECK(text_of(doc) == std::string("a") + std::string(16, 'x'));
    recovered.reset();
  }
  std::filesystem::remove_all(dir);
}

TEST_CASE("journal: the destructor drains an in-flight save") {
  const auto dir = fresh_temp_dir("otter_journal_async_dtor");
  {
    auto journal = otter::test::open_journal(dir, sha256_hex(""));
    REQUIRE(journal);
    Document doc;
    for (int i = 0; i < 512; ++i)
      insert_at(*journal, doc, doc.byte_length(), "y");
    // enqueue and immediately tear down: the destructor drains the queue
    // (and any running job) before it closes the WAL
    (void)journal->mark_saved(sha256_hex(text_of(doc)));
  }
  {
    Document doc;
    doc.insert(0, std::string(512, 'y'));
    auto recovered =
        otter::test::open_journal(dir, sha256_hex(std::string(512, 'y')));
    REQUIRE(recovered);
    CHECK(recovered->base_seq() == 512);
    CHECK(recovered->head_seq() == 512);
    recovered->restore_to_head(doc);
    CHECK(text_of(doc) == std::string(512, 'y'));
    recovered.reset();
  }
  std::filesystem::remove_all(dir);
}

TEST_CASE("journal: one journal's save never blocks another's writes") {
  const auto dir_a = fresh_temp_dir("otter_journal_async_tab_a");
  const auto dir_b = fresh_temp_dir("otter_journal_async_tab_b");
  {
    auto a = otter::test::open_journal(dir_a, sha256_hex(""));
    auto b = otter::test::open_journal(dir_b, sha256_hex(""));
    REQUIRE(a);
    REQUIRE(b);
    Document doc_a, doc_b;
    for (int i = 0; i < 512; ++i)
      insert_at(*a, doc_a, doc_a.byte_length(), "y");
    (void)a->mark_saved(sha256_hex(text_of(doc_a))); // A's job starts
    // B types and saves while A's job may still be in flight: B has its
    // own worker and its own mutex. B's drain waits out its QUEUED save
    // (no in-flight window involved).
    insert_at(*b, doc_b, 0, "z");
    (void)b->mark_saved(sha256_hex("z"));
    b->drain_writes();
    CHECK(b->head_seq() == 1);
    CHECK_FALSE(b->write_failed());
    a.reset(); // A drains + joins while B keeps its open journal
    CHECK(b->head_seq() == 1);
    CHECK_FALSE(b->write_failed());
  }
  std::filesystem::remove_all(dir_a);
  std::filesystem::remove_all(dir_b);
}

TEST_CASE("journal: sustained recording folds deltas, never re-folds") {
  // The reviewer's bench finding: a fold that runs with appends already
  // landed behind it (the kept-WAL branch) once left segment_seq_max_ in
  // place — the WAL never rotated, and every crossing re-folded the whole
  // unrotated range under the mutex. The branch only triggers when the
  // worker lags behind the appender, so the lag is now forced with the
  // TEST-ONLY first-job gate: the first checkpoint job is held before it
  // runs while the test appends behind its enqueue-time WAL capture; the
  // gate unblocks on its own once those appends land, so the kept-WAL
  // branch runs deterministically. Pin the structural invariants:
  // disjoint folds (each seq exactly once), rotation, and full replay.
  const auto dir = fresh_temp_dir("otter_journal_async_crossings");
  {
    auto journal = open_journal(dir, sha256_hex(""));
    REQUIRE(journal);
    // The gate is self-releasing: it unblocks once the 8 late appends
    // have landed behind the job's enqueue-time wal_pos capture — a
    // condition the main thread establishes BEFORE it drains, so the
    // worker can never park in the gate waiting on a signal the draining
    // main thread owes it (the semaphore shape let the macOS scheduler
    // park the worker in acquire while main entered drain_writes; each
    // waited on the other).
    std::atomic<unsigned> late_appends{0};
    journal->set_first_job_gate([&] {
      while (late_appends.load() < 8)
        std::this_thread::yield();
    });

    Document doc;
    insert_at(*journal, doc, 0, "seed"); // seq 1
    journal->set_checkpoint_threshold(32);
    for (int i = 0; i < 32; ++i) // the crossing enqueues job 1 (gated)
      insert_at(*journal, doc, doc.byte_length(), "x");
    // The worker parks in the gate until these appends land behind the
    // job's enqueue-time wal_pos capture — the lag the old bench bug
    // needed, on demand instead of whenever the scheduler obliged. Main
    // bumps the count AFTER each record is in the WAL; the gate unblocks
    // on the count alone — never on a signal drain_writes would owe it.
    for (int i = 0; i < 8; ++i) {
      insert_at(*journal, doc, doc.byte_length(), "x");
      ++late_appends;
    }
    (void)journal->flush();
    journal->drain_writes(); // job 1: kept-WAL fold, rotation skipped

    // The deterministic kept-WAL branch: the fold landed (the first 33
    // seqs are in a segment) while the WAL stayed (the 8 late appends).
    auto manifest = read_manifest(dir + "/manifest.json");
    REQUIRE(manifest);
    CHECK(manifest->segments.size() == 1);
    CHECK(manifest->wals == std::vector<std::string>{"wal-000001.log"});
    CHECK_FALSE(journal->write_failed());
    CHECK_FALSE(journal->degraded());

    // Un-gated recording: the later crossings rotate the WAL, and the
    // mid-storm save advances fold coverage even when rotation is
    // skipped.
    for (int i = 0; i < 96; ++i)
      insert_at(*journal, doc, doc.byte_length(), "x");
    (void)journal->mark_saved(sha256_hex(text_of(doc))); // mid-storm
    for (int i = 0; i < 32; ++i)
      insert_at(*journal, doc, doc.byte_length(), "x");
    (void)journal->mark_saved(sha256_hex(text_of(doc))); // quiescent
    (void)journal->flush();
    journal->drain_writes();
    CHECK_FALSE(journal->write_failed());
    CHECK_FALSE(journal->degraded());
    CHECK(journal->base_seq() == journal->head_seq());
    CHECK(journal->head_seq() == 169);

    manifest = read_manifest(dir + "/manifest.json");
    REQUIRE(manifest);
    CHECK(manifest->wals.size() == 1);
    CHECK(manifest->wals[0] != "wal-000001.log");
    CHECK(manifest->segments.size() <= 8);
    // Disjoint folds: every seq folded exactly once (a re-fold duplicates
    // seq 1 across segments).
    std::set<std::uint64_t> seqs;
    for (const std::string &name : manifest->segments) {
      auto records = read_segment(dir + "/" + name);
      REQUIRE(records);
      for (const auto &record : *records)
        CHECK(seqs.insert(record.seq).second); // no duplicates
    }
    CHECK(seqs.size() == 169);
  }
  // Reopen: a save anchored past the segments' reach (the stale
  // segment_seq_max_ bug) fails this open outright and would have wiped
  // the history.
  {
    Document doc;
    doc.insert(0, "seed" + std::string(168, 'x'));
    auto recovered = open_journal(dir, sha256_hex(text_of(doc)));
    REQUIRE(recovered);
    CHECK(recovered->base_seq() == 169);
    CHECK(recovered->head_seq() == 169);
    recovered->restore_to_head(doc);
    CHECK(text_of(doc) == "seed" + std::string(168, 'x'));
    recovered.reset();
  }
  std::filesystem::remove_all(dir);
}

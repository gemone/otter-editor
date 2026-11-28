// Shared helpers for the history test suites: journal crash images,
// deterministic documents, and the primitive edit actions
// (record one transaction, then mutate the document the same way).

#pragma once

#include <doctest/doctest.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <random>
#include <string>
#include <string_view>

#include "document/document.h"
#include "document_helpers.h"
#include "history/transaction.h"
#include "history/undo_journal.h"

namespace otter::test {

// Open a journal the test expects to succeed; failure fails the case with
// the history error attached by REQUIRE.
inline std::unique_ptr<history::UndoJournal>
open_journal(const std::string &dir, std::string_view doc_hash) {
  auto opened = history::UndoJournal::open(dir, doc_hash);
  REQUIRE(opened);
  return std::move(*opened);
}

// Copy the journal's files only: a crash image as it sits on disk, with
// no destructor, checkpoint or manifest refresh behind it.
inline void copy_journal(const std::string &from, const std::string &to) {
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

// Plant an obstacle that makes file::write_atomic fail on every platform:
// a directory at the final path fails the POSIX rename (a file cannot
// replace a directory) and the first two Windows replace steps, and a
// second directory at write_atomic's .otter-old aside name fails the
// last-resort fallback (MoveFileEx REPLACE reports an error on a
// directory destination) that would otherwise move the first directory
// aside and publish anyway. A direct final-path write — the new WAL's
// open — needs only the first directory. Plain directories keep cleanup
// (remove_all) and copy_journal working on Windows.
inline void plant_write_obstacle(const std::string &path) {
  std::error_code ec;
  REQUIRE(std::filesystem::create_directory(path, ec));
  REQUIRE_FALSE(ec);
  REQUIRE(std::filesystem::create_directory(path + ".otter-old", ec));
  REQUIRE_FALSE(ec);
}

inline std::string file_named(const std::string &dir, std::string_view prefix) {
  for (const auto &entry : std::filesystem::directory_iterator(dir)) {
    const std::string name = entry.path().filename().string();
    if (name.starts_with(prefix))
      return entry.path().string();
  }
  return {};
}

// One small deterministic text: random letters with a newline every 32
// bytes. The seed picks the content.
inline std::string make_base(std::size_t bytes, std::uint64_t seed) {
  std::mt19937_64 rng(seed);
  std::string text(bytes, 'a');
  for (char &c : text)
    c = static_cast<char>('a' + rng() % 26);
  for (std::size_t i = 31; i < text.size(); i += 32)
    text[i] = '\n';
  return text;
}

inline std::uint64_t insert_at(history::UndoJournal &journal,
                               document::Document &doc, std::size_t at,
                               std::string_view text,
                               std::string_view tag = "typing") {
  history::Transaction txn;
  history::Change change;
  change.offset = at;
  change.ins_text = std::string(text);
  txn.changes.push_back(std::move(change));
  txn.cursor_before = at;
  txn.cursor_after = at + text.size();
  txn.tag = std::string(tag);
  const std::uint64_t seq = journal.record(std::move(txn));
  doc.insert(at, text);
  return seq;
}

inline std::uint64_t erase_at(history::UndoJournal &journal,
                              document::Document &doc, std::size_t at,
                              std::size_t len,
                              std::string_view tag = "delete") {
  history::Transaction txn;
  history::Change change;
  change.offset = at;
  change.del_text = doc.text_in_range(at, at + len);
  txn.changes.push_back(std::move(change));
  txn.cursor_before = at;
  txn.cursor_after = at;
  txn.tag = std::string(tag);
  const std::uint64_t seq = journal.record(std::move(txn));
  doc.erase(at, len);
  return seq;
}

// One action, two changes: the editor's selection-replacement shape.
inline std::uint64_t replace_at(history::UndoJournal &journal,
                                document::Document &doc, std::size_t at,
                                std::size_t len, std::string_view text) {
  history::Transaction txn;
  history::Change removed;
  removed.offset = at;
  removed.del_text = doc.text_in_range(at, at + len);
  txn.changes.push_back(std::move(removed));
  history::Change added;
  added.offset = at;
  added.ins_text = std::string(text);
  txn.changes.push_back(std::move(added));
  txn.cursor_before = at;
  txn.cursor_after = at + text.size();
  txn.tag = "typing";
  const std::uint64_t seq = journal.record(std::move(txn));
  doc.erase(at, len);
  doc.insert(at, text);
  return seq;
}

} // namespace otter::test

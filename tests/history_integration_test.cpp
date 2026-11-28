// End-to-end history integration: one document's whole life across
// insert/erase/replace, undo/redo/jump, saves, checkpoints, simulated
// crashes (a journal directory copied while the writer is still open),
// torn WAL tails, save-as moves and cross-session reopen. Every step
// asserts the exact document bytes and the journal's timeline.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "document/document.h"
#include "editor/editor.h"
#include "env_helper.h"
#include "history/sha256.h"
#include "history/transaction.h"
#include "history/undo_journal.h"
#include "history_helpers.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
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
using otter::editor::Key_action;

namespace {

// Exactly 1 MiB of 64-byte lines: varied ASCII plus multi-byte words, so
// the rope and the offsets meet UTF-8 at scale.
std::string long_document() {
  constexpr std::size_t kTarget = std::size_t{1} << 20;
  constexpr std::size_t kLine = 63; // + the trailing '\n'
  const std::string_view words[] = {"otter", "history", "中文",
                                    "编辑",  "undo",    "journal"};
  std::mt19937_64 rng(20261104);
  std::string out;
  out.reserve(kTarget);
  while (out.size() < kTarget) {
    std::string line;
    while (line.size() < kLine) {
      const std::string_view word = words[rng() % 6];
      if (line.size() + word.size() > kLine)
        break;
      line += word;
      if (line.size() < kLine && rng() % 5 == 0)
        line.push_back(' ');
    }
    line.resize(kLine, 'x'); // ASCII padding; never cuts a UTF-8 run
    line.push_back('\n');
    out += line;
  }
  return out;
}

std::string random_text(std::mt19937_64 &rng) {
  std::string text(1 + rng() % 48, 'a');
  for (char &c : text)
    c = static_cast<char>('a' + rng() % 26);
  if (rng() % 8 == 0)
    text += "中文";
  return text;
}

// Remember the bytes behind every seq; the same seq must always mean the
// same bytes, whichever path undo/redo takes to it.
void remember(UndoJournal &journal, const Document &doc,
              std::unordered_map<std::uint64_t, std::string> &state) {
  const std::string text = text_of(doc);
  const auto [it, inserted] = state.emplace(journal.head_seq(), text);
  const bool consistent = inserted || it->second == text;
  CHECK_MESSAGE(consistent, "seq ", journal.head_seq(), " got=[", text,
                "] want=[", it->second, "]");
}

} // namespace

TEST_CASE("integration: insert/erase/replace timeline is exact both ways") {
  const std::string base = "one two three\n";
  const std::string dir = otter::test::fresh_temp_dir("otter_histint_ops");
  auto journal = otter::test::open_journal(dir, sha256_hex(base));
  REQUIRE(journal);

  Document doc;
  doc.insert(0, base);
  std::unordered_map<std::uint64_t, std::string> state;
  state[0] = base;

  CHECK(insert_at(*journal, doc, 0, "X") == 1);
  CHECK(text_of(doc) == "Xone two three\n");
  remember(*journal, doc, state);
  CHECK(erase_at(*journal, doc, 1, 1) == 2); // the 'o' of "one"
  CHECK(text_of(doc) == "Xne two three\n");
  remember(*journal, doc, state);
  CHECK(replace_at(*journal, doc, 4, 3, "2") == 3); // "two" -> "2"
  CHECK(text_of(doc) == "Xne 2 three\n");
  remember(*journal, doc, state);
  CHECK(insert_at(*journal, doc, doc.byte_length(), "second\n") == 4);
  CHECK(text_of(doc) == "Xne 2 three\nsecond\n");
  remember(*journal, doc, state);
  CHECK(journal->entry_count() == 4);

  // cursor bookkeeping travels with the entry
  const auto first = journal->entry(1);
  REQUIRE(first);
  CHECK(first->cursor_before == 0);
  CHECK(first->cursor_after == 1);
  const auto replaced = journal->entry(3);
  REQUIRE(replaced);
  CHECK(replaced->cursor_before == 4);
  CHECK(replaced->cursor_after == 5);

  // backward through the exact states, then forward again
  for (std::uint64_t seq = 3; seq > 0; --seq) {
    REQUIRE(journal->undo(doc));
    CHECK(journal->head_seq() == seq);
    CHECK(text_of(doc) == state.at(seq));
  }
  REQUIRE(journal->undo(doc)); // past the first action, back to the load state
  CHECK(text_of(doc) == base);
  for (std::uint64_t seq = 1; seq <= 4; ++seq) {
    REQUIRE(journal->redo(doc));
    CHECK(journal->head_seq() == seq);
    CHECK(text_of(doc) == state.at(seq));
  }

  // jumping is the same path, not a second implementation
  REQUIRE(journal->jump_to(2, doc));
  CHECK(text_of(doc) == state.at(2));
  REQUIRE(journal->jump_to(0, doc));
  CHECK(text_of(doc) == base);
  REQUIRE(journal->jump_to(4, doc));
  CHECK(text_of(doc) == state.at(4));

  // the same timeline after a clean reopen (manifest + WAL)
  journal.reset();
  auto reopened = otter::test::open_journal(dir, sha256_hex(base));
  REQUIRE(reopened);
  CHECK(reopened->head_seq() == 4);
  CHECK(reopened->base_seq() == 0);
  CHECK(reopened->entry_count() == 4);

  Document fresh;
  fresh.insert(0, base);
  REQUIRE(reopened->restore_to_head(fresh));
  CHECK(text_of(fresh) == state.at(4));
  REQUIRE(reopened->undo(fresh));
  REQUIRE(reopened->undo(fresh));
  CHECK(text_of(fresh) == state.at(2));
  REQUIRE(reopened->redo(fresh));
  REQUIRE(reopened->redo(fresh));
  CHECK(text_of(fresh) == state.at(4));

  reopened.reset(); // Windows cannot unlink a WAL that is still open
  std::filesystem::remove_all(dir);
}

TEST_CASE("integration: every WAL prefix restores its exact timeline") {
  const std::string dir = otter::test::fresh_temp_dir("otter_histint_prefix");
  const std::string snaps =
      otter::test::fresh_temp_dir("otter_histint_prefix_snaps");
  std::filesystem::create_directories(snaps);

  auto journal = otter::test::open_journal(dir, sha256_hex(""));
  REQUIRE(journal);
  Document doc;

  struct Point {
    std::uint64_t head = 0;
    std::size_t entries = 0;
    std::string text;
  };
  std::vector<Point> points;
  std::unordered_map<std::uint64_t, std::string> state;

  // Snapshot after every action, undo/redo moves and jumps included: the
  // file set on disk is the whole crash-recovery input.
  const auto advance = [&] {
    journal->flush_buffers(); // the crash image holds what reached the OS
    remember(*journal, doc, state);
    points.push_back(
        {journal->head_seq(), journal->entry_count(), text_of(doc)});
    copy_journal(
        dir, (std::filesystem::path(snaps) / std::to_string(points.size() - 1))
                 .string());
  };

  advance();                          // 0: empty base
  insert_at(*journal, doc, 0, "abc"); // 1
  advance();
  replace_at(*journal, doc, 1, 2, "XY"); // 2
  advance();
  erase_at(*journal, doc, 0, 2); // 3: "Y"
  advance();
  REQUIRE(journal->undo(doc)); // head 2
  advance();
  insert_at(*journal, doc, 3, "zz"); // 4: "aXYzz", parent 2
  advance();
  REQUIRE(journal->undo(doc)); // head 2
  advance();
  REQUIRE(journal->undo(doc)); // head 1
  advance();
  REQUIRE(journal->redo(doc)); // head 2
  advance();
  REQUIRE(journal->jump_to(4, doc)); // head 4, via HEAD_MOVE
  advance();
  REQUIRE(journal->undo(doc)); // head 2
  advance();
  erase_at(*journal, doc, 1, 1); // 5: "aY", parent 2
  advance();
  REQUIRE(journal->undo(doc)); // head 2
  advance();

  for (std::size_t i = 0; i < points.size(); ++i) {
    CAPTURE(i);
    const std::string snap =
        (std::filesystem::path(snaps) / std::to_string(i)).string();
    auto recovered = otter::test::open_journal(snap, sha256_hex(""));
    REQUIRE(recovered);
    CHECK(recovered->head_seq() == points[i].head);
    CHECK(recovered->entry_count() == points[i].entries);

    Document restored;
    REQUIRE(recovered->restore_to_head(restored));
    CHECK(text_of(restored) == points[i].text);

    // every node on the path behind the recovered head is intact
    while (recovered->can_undo()) {
      REQUIRE(recovered->undo(restored));
      const auto it = state.find(recovered->head_seq());
      REQUIRE(it != state.end());
      CHECK(text_of(restored) == it->second);
    }
    CHECK(recovered->head_seq() == recovered->base_seq());
    CHECK(text_of(restored).empty());

    // and the branch the snapshot was on can be walked forward again
    while (recovered->head_seq() != points[i].head) {
      REQUIRE(recovered->can_redo());
      REQUIRE(recovered->redo(restored));
      const auto it = state.find(recovered->head_seq());
      REQUIRE(it != state.end());
      CHECK(text_of(restored) == it->second);
    }
    CHECK(text_of(restored) == points[i].text);
  }

  journal.reset();
  std::filesystem::remove_all(dir);
  std::filesystem::remove_all(snaps);
}

TEST_CASE("integration: saves anchor, unsaved edits replay after a crash") {
  const std::string dir = otter::test::fresh_temp_dir("otter_histint_save");
  const std::string snaps =
      otter::test::fresh_temp_dir("otter_histint_save_snaps");
  std::filesystem::create_directories(snaps);

  const std::string base = "base\n";
  const std::string saved = "base\n1";
  const std::string at_crash = "base\ntwo";

  auto journal = otter::test::open_journal(dir, sha256_hex(base));
  REQUIRE(journal);
  Document doc;
  doc.insert(0, base);
  std::unordered_map<std::uint64_t, std::string> state;
  state[0] = base;

  insert_at(*journal, doc, 5, "one");
  remember(*journal, doc, state);
  replace_at(*journal, doc, 5, 3, "1");
  remember(*journal, doc, state);
  REQUIRE(text_of(doc) == saved);
  (void)journal->mark_saved(
      sha256_hex(saved)); // the file now holds the saved bytes
  CHECK(journal->base_seq() == 2);
  CHECK(journal->base_seq() == journal->head_seq());

  erase_at(*journal, doc, 5, 1); // unsaved: "base\n"
  remember(*journal, doc, state);
  insert_at(*journal, doc, 5, "two"); // unsaved: "base\ntwo"
  remember(*journal, doc, state);
  CHECK(text_of(doc) == at_crash);
  REQUIRE(journal->head_seq() == 4);

  (void)journal->flush();  // the crash image holds every fflushed record
  journal->drain_writes(); // and the worker's committed save, too
  copy_journal(dir, (std::filesystem::path(snaps) / "crash").string());
  journal.reset();

  // the process died; the file on disk is still the last saved bytes
  auto recovered = otter::test::open_journal(
      (std::filesystem::path(snaps) / "crash").string(), sha256_hex(saved));
  REQUIRE(recovered);
  CHECK(recovered->base_seq() == 2);
  CHECK(recovered->head_seq() == 4);
  Document restored;
  restored.insert(0, saved);
  REQUIRE(recovered->restore_to_head(restored));
  CHECK(text_of(restored) == at_crash);

  // undo crosses the save point down to the original load state
  REQUIRE(recovered->undo(restored));
  CHECK(text_of(restored) == "base\n");
  REQUIRE(recovered->undo(restored));
  CHECK(recovered->head_seq() == recovered->base_seq());
  CHECK(text_of(restored) == saved);
  REQUIRE(recovered->undo(restored));
  CHECK(text_of(restored) == "base\none");
  REQUIRE(recovered->undo(restored));
  CHECK(text_of(restored) == base);
  CHECK_FALSE(recovered->undo(restored));
  for (std::uint64_t seq = 1; seq <= 4; ++seq) {
    REQUIRE(recovered->redo(restored));
    CHECK(recovered->head_seq() == seq);
    CHECK(text_of(restored) == state.at(seq));
  }

  // a hash mismatch is another document: the history is dropped, never
  // applied to bytes it was not written for
  copy_journal((std::filesystem::path(snaps) / "crash").string(),
               (std::filesystem::path(snaps) / "other").string());
  auto foreign = otter::test::open_journal(
      (std::filesystem::path(snaps) / "other").string(),
      sha256_hex("something else"));
  REQUIRE(foreign);
  CHECK(foreign->head_seq() == 0);
  CHECK(foreign->entry_count() == 0);
  Document untouched;
  untouched.insert(0, "something else");
  REQUIRE(foreign->restore_to_head(untouched));
  CHECK(text_of(untouched) == "something else");

  recovered.reset();
  foreign.reset();
  std::filesystem::remove_all(dir);
  std::filesystem::remove_all(snaps);
}

TEST_CASE("integration: many checkpoints and compaction keep every record") {
  const std::string dir = otter::test::fresh_temp_dir("otter_histint_many");
  auto journal = otter::test::open_journal(dir, sha256_hex(""));
  REQUIRE(journal);
  journal->set_checkpoint_threshold(2); // a checkpoint every other record

  Document doc;
  std::string text;
  std::vector<std::string> states{""};
  const std::string alphabet = "0123456789abcdefghij";
  for (const char c : alphabet) {
    text.push_back(c);
    insert_at(*journal, doc, doc.byte_length(), std::string_view(&c, 1));
    states.push_back(text);
    CHECK(text_of(doc) == text);
  }
  const std::uint64_t head = journal->head_seq();
  CHECK(head == alphabet.size());
  CHECK(journal->entry_count() == alphabet.size());
  journal.reset();

  auto recovered = otter::test::open_journal(dir, sha256_hex(""));
  REQUIRE(recovered);
  CHECK(recovered->head_seq() == head);
  CHECK(recovered->entry_count() == alphabet.size());
  Document restored;
  REQUIRE(recovered->restore_to_head(restored));
  CHECK(text_of(restored) == states.back());

  for (std::size_t i = alphabet.size(); i-- > 0;) {
    REQUIRE(recovered->undo(restored));
    CHECK(recovered->head_seq() == i);
    CHECK(text_of(restored) == states.at(i));
  }
  for (std::size_t i = 1; i <= alphabet.size(); ++i) {
    REQUIRE(recovered->redo(restored));
    CHECK(recovered->head_seq() == i);
    CHECK(text_of(restored) == states.at(i));
  }

  recovered.reset();
  std::filesystem::remove_all(dir);
}

TEST_CASE("integration: editor timeline survives save, crash and reopen") {
  const std::string dir = otter::test::fresh_temp_dir("otter_histint_editor");
  const std::string snaps =
      otter::test::fresh_temp_dir("otter_histint_editor_snaps");
  std::filesystem::create_directories(snaps);

  const std::string s0 = "alpha\nbeta\ngamma\n";
  const std::string s1 = "alpha\nbeta\ngamma\ndelta"; // typing burst
  const std::string s2 = "alpha\nB\ngamma\ndelta";    // word replace, saved
  const std::string s3 = "alpha\nB\ngamma\ndelta\n";  // enter
  const std::string s4 = "B\ngamma\ndelta\n";         // line cut

  Document doc;
  doc.insert(0, s0);
  {
    Editor editor(doc);
    REQUIRE(editor.open_history(dir, sha256_hex(s0)));

    editor.on_click(doc.byte_length());
    REQUIRE(editor.on_text_input("delta"));
    CHECK(text_of(doc) == s1);

    editor.on_click(0);        // motion closes the typing burst
    editor.on_double_click(7); // selects "beta"
    REQUIRE(editor.on_text_input("B"));
    CHECK(text_of(doc) == s2);
    // explicit anchor: the journal treats hashes as opaque, so this test
    // keeps SHA-256 as an independent oracle
    editor.mark_saved(sha256_hex(s2)); // closes the burst, anchors the bytes
    CHECK(editor.at_saved_position());

    editor.on_click(doc.byte_length());
    REQUIRE(editor.on_key_action(Key_action::enter));
    CHECK(text_of(doc) == s3);

    editor.on_triple_click(0); // selects "alpha\n"
    const auto cut = editor.cut_selection();
    REQUIRE(cut);
    CHECK(*cut == "alpha\n");
    CHECK(text_of(doc) == s4);

    REQUIRE(editor.undo());
    CHECK(text_of(doc) == s3);
    REQUIRE(editor.undo());
    CHECK(text_of(doc) == s2);
    CHECK(editor.at_saved_position());
    REQUIRE(editor.redo());
    CHECK(text_of(doc) == s3);
    REQUIRE(editor.redo());
    CHECK(text_of(doc) == s4);

    // Crash image: the worker's committed jobs land first (a quiescent
    // image; no destructor flush behind it).
    editor.journal_->drain_writes();
    copy_journal(dir, (std::filesystem::path(snaps) / "crash").string());
  }

  {
    // the saved file on disk holds s2; the WAL tail holds the rest
    Document reopened;
    reopened.insert(0, s2);
    Editor editor(reopened);
    REQUIRE(editor.open_history(
        (std::filesystem::path(snaps) / "crash").string(), sha256_hex(s2)));
    CHECK(text_of(reopened) == s4);

    REQUIRE(editor.undo());
    CHECK(text_of(reopened) == s3);
    REQUIRE(editor.undo());
    CHECK(text_of(reopened) == s2);
    CHECK(editor.at_saved_position());
    REQUIRE(editor.undo());
    CHECK(text_of(reopened) == s1);
    REQUIRE(editor.undo());
    CHECK(text_of(reopened) == s0);
    CHECK_FALSE(editor.undo());

    for (const std::string *want : {&s1, &s2, &s3, &s4}) {
      REQUIRE(editor.redo());
      CHECK(text_of(reopened) == *want);
    }
    CHECK_FALSE(editor.redo());

    // a different file content is not this history
    copy_journal((std::filesystem::path(snaps) / "crash").string(),
                 (std::filesystem::path(snaps) / "other").string());
    Document other;
    other.insert(0, "not this document");
    Editor other_editor(other);
    CHECK(other_editor.open_history(
        (std::filesystem::path(snaps) / "other").string(),
        sha256_hex("not this document")));
    CHECK(text_of(other) == "not this document");
    CHECK_FALSE(other_editor.undo());
  }

  std::filesystem::remove_all(dir);
  std::filesystem::remove_all(snaps);
}

TEST_CASE("integration: async save anchors the snapshot, not later edits") {
  const std::string dir = otter::test::fresh_temp_dir("otter_histint_async");
  const std::string snaps =
      otter::test::fresh_temp_dir("otter_histint_async_snaps");
  std::filesystem::create_directories(snaps);

  const std::string s0 = "alpha\nbeta\n";
  const std::string s1 = "alpha\nbeta\ngamma\n";      // saved snapshot
  const std::string s2 = "alpha\nbeta\ngamma\ndelta"; // typed while saving

  Document doc;
  doc.insert(0, s0);
  {
    Editor editor(doc);
    REQUIRE(editor.open_history(dir, sha256_hex(s0)));

    editor.on_click(doc.byte_length());
    REQUIRE(editor.on_text_input("gamma\n"));
    CHECK(text_of(doc) == s1);

    // Save starts: the typing burst is sealed, then the snapshot is taken.
    editor.end_typing_run();
    const std::optional<std::uint64_t> token = editor.save_point();
    REQUIRE(token);
    const std::uint64_t snapshot_seq = *token;

    // The worker is still writing; the user keeps typing. (The open burst
    // only reaches the journal when it is sealed, at save completion.)
    REQUIRE(editor.on_text_input("delta"));
    CHECK(text_of(doc) == s2);

    // The write finished: anchor the bytes at the snapshot sequence.
    Save_anchor anchor;
    anchor.strong_hash = sha256_hex(s1);
    editor.mark_saved(anchor, token);
    CHECK_FALSE(editor.at_saved_position()); // s2 != the saved bytes

    REQUIRE(editor.undo());
    CHECK(text_of(doc) == s1);
    CHECK(editor.at_saved_position()); // back at the snapshot: clean

    REQUIRE(editor.redo());
    CHECK(text_of(doc) == s2);
    CHECK_FALSE(editor.at_saved_position());

    // Crash image after the save: reopening the saved bytes (s1) replays
    // the edits recorded after the snapshot sequence.
    editor.journal_->drain_writes();
    copy_journal(dir, (std::filesystem::path(snaps) / "crash").string());
    CHECK(snapshot_seq < editor.save_point().value_or(0));
  }

  {
    Document reopened;
    reopened.insert(0, s1);
    Editor editor(reopened);
    REQUIRE(editor.open_history(
        (std::filesystem::path(snaps) / "crash").string(), sha256_hex(s1)));
    CHECK(text_of(reopened) == s2);
    REQUIRE(editor.undo());
    CHECK(text_of(reopened) == s1);
    CHECK(editor.at_saved_position());
  }

  std::filesystem::remove_all(dir);
  std::filesystem::remove_all(snaps);
}

TEST_CASE("integration: save-as move keeps the timeline across a crash") {
  const std::string dir = otter::test::fresh_temp_dir("otter_histint_saveas");
  const std::string snaps =
      otter::test::fresh_temp_dir("otter_histint_saveas_snaps");
  std::filesystem::create_directories(snaps);

  Document doc;
  doc.insert(0, "hello");
  {
    Editor editor(doc); // untitled buffer: in-memory history
    editor.on_click(doc.byte_length());
    REQUIRE(editor.on_text_input("!"));
    // the first save-as moves the RAM history to disk, anchored at "hello!"
    REQUIRE(editor.relocate_history(dir, sha256_hex("hello!")));
    CHECK(editor.at_saved_position());

    editor.on_click(0);
    REQUIRE(editor.on_text_input(">"));
    CHECK(text_of(doc) == ">hello!");
    editor.mark_saved(sha256_hex(">hello!")); // close the burst, checkpoint
    editor.journal_->drain_writes();
    copy_journal(dir, (std::filesystem::path(snaps) / "crash").string());
  }

  {
    Document reopened;
    reopened.insert(0, ">hello!");
    Editor editor(reopened);
    REQUIRE(
        editor.open_history((std::filesystem::path(snaps) / "crash").string(),
                            sha256_hex(">hello!")));
    CHECK(text_of(reopened) == ">hello!");

    REQUIRE(editor.undo()); // the pre-move keystroke is still there
    CHECK(text_of(reopened) == "hello!");
    REQUIRE(
        editor.undo()); // ...and so is the last one: the original load state
    CHECK(text_of(reopened) == "hello");
    CHECK_FALSE(editor.undo());

    REQUIRE(editor.redo());
    CHECK(text_of(reopened) == "hello!");
    REQUIRE(editor.redo());
    CHECK(text_of(reopened) == ">hello!");
    CHECK_FALSE(editor.redo());
  }

  std::filesystem::remove_all(dir);
  std::filesystem::remove_all(snaps);
}

TEST_CASE("integration: a torn WAL tail loses only the torn record") {
  const std::string dir = otter::test::fresh_temp_dir("otter_histint_torn");
  const std::string snaps =
      otter::test::fresh_temp_dir("otter_histint_torn_snaps");
  std::filesystem::create_directories(snaps);

  auto journal = otter::test::open_journal(dir, sha256_hex(""));
  REQUIRE(journal);
  Document doc;
  insert_at(*journal, doc, 0, "abc");
  (void)journal->mark_saved(
      sha256_hex("abc")); // checkpoint; new WAL after this
  insert_at(*journal, doc, 3, "def");
  insert_at(*journal, doc, 6, "ghi");
  insert_at(*journal, doc, 9, "jkl");
  REQUIRE(text_of(doc) == "abcdefghijkl");
  (void)journal->flush();
  journal->drain_writes(); // the worker's save commits before the image

  copy_journal(dir, (std::filesystem::path(snaps) / "torn").string());
  journal.reset();

  const std::string torn = (std::filesystem::path(snaps) / "torn").string();
  const std::string wal = file_named(torn, "wal-");
  REQUIRE_FALSE(wal.empty());
  const auto size = std::filesystem::file_size(wal);
  REQUIRE(size > 3);
  std::filesystem::resize_file(wal, size - 3); // the last record is cut short

  auto recovered = otter::test::open_journal(torn, sha256_hex("abc"));
  REQUIRE(recovered);
  CHECK(recovered->base_seq() == 1);
  CHECK(recovered->head_seq() == 3); // "jkl" never made it; the rest is intact
  Document restored;
  restored.insert(0, "abc");
  REQUIRE(recovered->restore_to_head(restored));
  CHECK(text_of(restored) == "abcdefghi");

  REQUIRE(recovered->undo(restored));
  CHECK(text_of(restored) == "abcdef");
  REQUIRE(recovered->undo(restored));
  CHECK(recovered->head_seq() == recovered->base_seq());
  CHECK(text_of(restored) == "abc");
  REQUIRE(recovered->undo(restored)); // undo still crosses the save point
  CHECK(text_of(restored).empty());
  CHECK_FALSE(recovered->undo(restored));

  recovered.reset();
  std::filesystem::remove_all(dir);
  std::filesystem::remove_all(snaps);
}

TEST_CASE("integration: 1 MiB document keeps every history state") {
  const std::string dir = otter::test::fresh_temp_dir("otter_histint_1m");
  const std::string snaps =
      otter::test::fresh_temp_dir("otter_histint_1m_snaps");
  std::filesystem::create_directories(snaps);

  const std::string base = long_document();
  REQUIRE(base.size() == (std::size_t{1} << 20));
  std::string shadow = base;
  std::unordered_map<std::uint64_t, std::string> state;
  state[0] = sha256_hex(base);
  std::mt19937_64 rng(424242);

  auto journal = otter::test::open_journal(dir, sha256_hex(base));
  REQUIRE(journal);
  Document doc;
  doc.insert(0, base);

  const auto position = [&rng](std::size_t len) -> std::size_t {
    if (len == 0)
      return 0;
    if (rng() % 5 != 0) // mostly the middle half
      return len / 4 + static_cast<std::size_t>(rng() % (len / 2 + 1));
    return static_cast<std::size_t>(rng() % (len + 1));
  };
  const auto range = [&rng, &position](std::size_t len) {
    const std::size_t n = 1 + rng() % 32;
    if (len <= n)
      return std::pair<std::size_t, std::size_t>{0, len};
    return std::pair<std::size_t, std::size_t>{position(len - n), n};
  };
  const auto remember_head = [&] {
    const auto it = state.find(journal->head_seq());
    REQUIRE(it != state.end());
    CHECK(sha256_hex(text_of(doc)) == it->second);
  };

  for (int step = 0; step < 300; ++step) {
    CAPTURE(step);
    // interleaved navigation: branching (edit after undo) is exercised too
    if (step % 17 == 0 && journal->can_undo()) {
      REQUIRE(journal->undo(doc));
      remember_head();
      shadow = text_of(doc); // navigation lands on an already known state
      continue;
    }
    if (step % 29 == 0 && journal->can_redo()) {
      REQUIRE(journal->redo(doc));
      remember_head();
      shadow = text_of(doc);
      continue;
    }

    const std::size_t len = shadow.size();
    const unsigned kind = rng() % 10;
    std::uint64_t seq = 0;
    if (kind < 6) {
      const std::size_t at = position(len);
      std::string text = random_text(rng);
      seq = insert_at(*journal, doc, at, text);
      shadow.insert(at, text);
    } else if (kind < 8) {
      const auto [at, n] = range(len);
      seq = erase_at(*journal, doc, at, n);
      shadow.erase(at, n);
    } else {
      const auto [at, n] = range(len);
      std::string text = random_text(rng);
      seq = replace_at(*journal, doc, at, n, text);
      shadow.replace(at, n, text);
    }
    CHECK(text_of(doc) == shadow); // the whole 1 MiB, every action
    state[seq] = sha256_hex(shadow);
    CHECK(journal->head_seq() == seq);
  }

  const std::uint64_t final_head = journal->head_seq();
  const std::size_t final_entries = journal->entry_count();
  const std::string final_text = shadow;
  (void)journal->flush();
  journal->drain_writes(); // the worker's saves commit before the image
  copy_journal(dir, (std::filesystem::path(snaps) / "crash").string());
  journal.reset();

  // the process died: the manifest is stale, the WAL carries the whole
  // 300-action timeline back
  auto recovered = otter::test::open_journal(
      (std::filesystem::path(snaps) / "crash").string(), sha256_hex(base));
  REQUIRE(recovered);
  CHECK(recovered->base_seq() == 0);
  CHECK(recovered->head_seq() == final_head);
  CHECK(recovered->entry_count() == final_entries);

  Document restored;
  restored.insert(0, base);
  REQUIRE(recovered->restore_to_head(restored));
  CHECK(text_of(restored) == final_text);

  std::size_t undos = 0;
  while (recovered->can_undo()) {
    REQUIRE(recovered->undo(restored));
    const auto it = state.find(recovered->head_seq());
    REQUIRE(it != state.end());
    CHECK(sha256_hex(text_of(restored)) == it->second);
    ++undos;
  }
  CHECK(undos > 0);
  CHECK(text_of(restored) == base); // all the way back to the load state

  while (recovered->head_seq() != final_head) {
    REQUIRE(recovered->can_redo());
    REQUIRE(recovered->redo(restored));
    const auto it = state.find(recovered->head_seq());
    REQUIRE(it != state.end());
    CHECK(sha256_hex(text_of(restored)) == it->second);
  }
  CHECK(text_of(restored) == final_text);

  recovered.reset();
  std::filesystem::remove_all(dir);
  std::filesystem::remove_all(snaps);
}

TEST_CASE("integration: an idle-flushed burst survives a crash") {
  const std::string dir = otter::test::fresh_temp_dir("otter_histint_idle");
  const std::string snaps =
      otter::test::fresh_temp_dir("otter_histint_idle_snaps");
  std::filesystem::create_directories(snaps);

  const std::string base = "base\n";
  Document doc;
  doc.insert(0, base);
  {
    Editor editor(doc);
    REQUIRE(editor.open_history(dir, sha256_hex(base)));
    editor.on_click(doc.byte_length());
    REQUIRE(editor.on_text_input("burst")); // the group is still open
    // the frame loop's tick seals it without any closing action
    editor.flush_idle_history(otter::history::now_ms() + 1000);
    copy_journal(dir, (std::filesystem::path(snaps) / "crash").string());
  }

  {
    Document restored;
    restored.insert(0, base);
    Editor editor(restored);
    REQUIRE(editor.open_history(
        (std::filesystem::path(snaps) / "crash").string(), sha256_hex(base)));
    CHECK(text_of(restored) == "base\nburst");
    REQUIRE(editor.undo());
    CHECK(text_of(restored) == base); // one step, exactly as typed
    CHECK_FALSE(editor.undo());
  }

  std::filesystem::remove_all(dir);
  std::filesystem::remove_all(snaps);
}

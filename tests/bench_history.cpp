// Manual undo-history benchmark (not part of `xmake test`): the save-path
// latency measurement for the async journal-writer work. Fixture: repeated
// small edits on a persistent journal in a local-disk temp directory,
// crossing the 2048-record auto-checkpoint threshold several rounds.
//
//   xmake run bench_history
//
// Phase A keeps the DEFAULT threshold (2048): a threshold crossing
// enqueues a checkpoint job (the fold + rotation run on the journal's
// worker); the per-record stall it leaves is the enqueue-side mutex
// window a record waits behind while a job is mid-fold. Phase B disables
// the auto-checkpoint and times the mark_saved ENQUEUE alone (hashing
// happens outside the timer) after exactly BENCH_PER_ROUND records, plus
// the drain that waits out the job. Tunables via environment:
// BENCH_PER_ROUND, BENCH_ROUNDS, BENCH_BYTES, BENCH_SEED.

#include "document/document.h"
#include "env_helper.h"
#include "history/anchor.h"
#include "history/sha256.h"
#include "history/transaction.h"
#include "history/undo_journal.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <random>
#include <string>
#include <utility>

using otter::document::Document;
using otter::history::Save_anchor;
using otter::history::sha256_hex;
using otter::history::UndoJournal;
using namespace otter::history;

namespace {

using Clock = std::chrono::steady_clock;

double ms_since(Clock::time_point start) {
  return std::chrono::duration<double, std::milli>(Clock::now() - start)
      .count();
}

std::size_t env_count(const char *name, std::size_t fallback) {
  if (const char *value = std::getenv(name)) {
    const long parsed = std::atol(value);
    if (parsed > 0)
      return static_cast<std::size_t>(parsed);
  }
  return fallback;
}

// One small deterministic edit: journal record + matching document insert.
void edit(UndoJournal &journal, Document &doc, std::mt19937_64 &rng,
          std::size_t bytes) {
  const std::uint64_t at =
      static_cast<std::uint64_t>(rng() % (doc.byte_length() + 1));
  Transaction txn;
  Change change;
  change.offset = at;
  change.ins_text = std::string(bytes, 'x');
  txn.changes.push_back(std::move(change));
  txn.cursor_before = 0;
  txn.cursor_after = 0;
  txn.tag = "typing";
  (void)journal.record(std::move(txn));
  doc.insert(static_cast<std::size_t>(at), std::string(bytes, 'x'));
}

} // namespace

int main() {
  const std::size_t per_round = env_count("BENCH_PER_ROUND", 2048);
  const std::size_t rounds = env_count("BENCH_ROUNDS", 4);
  const std::size_t bytes = env_count("BENCH_BYTES", 16);
  const std::uint64_t seed = env_count("BENCH_SEED", 20261128);

  const std::string dir = otter::test::fresh_temp_dir("otter_bench_history");
  Document doc;
  doc.insert(0, "bench");

  // -- Phase A: default threshold; a crossing enqueues a job (the fold +
  // rotation run on the worker), and the slowest record shows the
  // enqueue-side mutex window behind a mid-fold job.
  {
    auto journal = UndoJournal::open(dir, sha256_hex("bench"));
    if (!journal) {
      std::puts("open failed");
      return 1;
    }
    std::mt19937_64 rng(seed);
    double worst_record = 0.0;
    const auto phase = Clock::now();
    for (std::size_t r = 1; r <= rounds; ++r) {
      double round_worst = 0.0;
      for (std::size_t i = 0; i < per_round; ++i) {
        const auto start = Clock::now();
        edit(**journal, doc, rng, bytes);
        round_worst = std::max(round_worst, ms_since(start));
      }
      worst_record = std::max(worst_record, round_worst);
      std::printf("phase=records round=%zu worst_record_ms=%.3f\n", r,
                  round_worst);
    }
    const double phase_ms = ms_since(phase);
    // Anchor the final state once; only the enqueue is timed (hashing
    // happens before the timer starts).
    const std::string final_hash = otter::history::document_hash(doc);
    const auto save_start = Clock::now();
    const auto saved = (*journal)->mark_saved(final_hash);
    const double save_ms = ms_since(save_start);
    (*journal)->drain_writes();
    std::printf("phase=records default_threshold rounds=%zu per_round=%zu "
                "total_ms=%.1f worst_record_ms=%.3f\n",
                rounds, per_round, phase_ms, worst_record);
    std::printf("phase=mark_saved after_records=%zu ok=%d ms=%.3f\n",
                rounds * per_round, static_cast<int>(saved.has_value()),
                save_ms);
  }

  // -- Phase B: auto-checkpoint disabled; the mark_saved ENQUEUE isolated
  // per round (hashing outside the timer) -------------------------------
  {
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    auto journal = UndoJournal::open(dir, sha256_hex("bench"));
    if (!journal) {
      std::puts("open failed");
      return 1;
    }
    (*journal)->set_checkpoint_threshold(1000000);
    std::mt19937_64 rng(seed + 1);
    for (std::size_t r = 1; r <= rounds; ++r) {
      const auto fill = Clock::now();
      for (std::size_t i = 0; i < per_round; i++)
        edit(**journal, doc, rng, bytes);
      const double fill_ms = ms_since(fill);

      Save_anchor anchor;
      anchor.strong_hash = otter::history::document_hash(doc);
      otter::history::Block_digest digest;
      if (otter::history::hash_document_block(doc, 0, digest))
        anchor.blocks.push_back(digest);
      // Hashing done; the timer covers the enqueue (snapshot + queue push)
      // only — the fold/manifest run on the worker behind drain_ms.
      const auto save_start = Clock::now();
      const auto saved = (*journal)->mark_saved(anchor);
      const double save_ms = ms_since(save_start);
      const auto drain_start = Clock::now();
      (*journal)->drain_writes();
      std::printf(
          "phase=mark_saved_isolated round=%zu records=%zu fill_ms=%.1f "
          "mark_saved_ms=%.3f drain_ms=%.3f ok=%d\n",
          r, r * per_round, fill_ms, save_ms, ms_since(drain_start),
          static_cast<int>(saved.has_value()));
    }
  }

  std::filesystem::remove_all(dir);
  return 0;
}

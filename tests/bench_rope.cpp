// Rope micro-benchmark: baseline numbers for the performance track.
// Hand-rolled timing (steady_clock, min over reps) — these are relative
// numbers for before/after comparisons within this project, not absolute
// cross-project figures. Optional argv[1] scales all sizes (default 1).

#include "document/document.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <iterator>
#include <random>
#include <string>
#include <string_view>
#include <vector>

using otter::document::Rope;

namespace {

// Accumulate results here so the optimizer cannot eliminate the calls.
volatile std::size_t g_sink = 0;

enum class Dist { ascii, cjk, mixed };

const char *dist_name(Dist d) {
  switch (d) {
  case Dist::ascii:
    return "ascii";
  case Dist::cjk:
    return "cjk";
  case Dist::mixed:
    return "mixed";
  }
  return "?";
}

// -- generators (fixed seeds: reruns are comparable) ------------------------

const char *kWords[] = {"int", "foo",  "=",      "42",     "return",
                        "x",   "//",   "TODO",   "vector", "const",
                        "*",   "&",    "auto",   "while",  "0x1b",
                        "if",  "else", "size_t", "static", "nullptr"};
const char *kCjk[] = {"编", "辑", "器", "文", "本", "行",
                      "号", "列", "字", "节", "搜", "索"};

std::string gen_ascii_line(std::mt19937 &rng) {
  const std::size_t want =
      std::uniform_int_distribution<std::size_t>(10, 90)(rng);
  std::string line;
  std::uniform_int_distribution<std::size_t> pick(0, std::size(kWords) - 1);
  while (line.size() < want)
    (line += kWords[pick(rng)]) += ' ';
  line.pop_back();
  return line; // 10..90 bytes, avg ~45
}

std::string gen_cjk_line(std::mt19937 &rng) {
  const std::size_t chars =
      std::uniform_int_distribution<std::size_t>(20, 60)(rng);
  std::string line;
  std::uniform_int_distribution<std::size_t> pick(0, std::size(kCjk) - 1);
  for (std::size_t i = 0; i < chars; ++i)
    line += kCjk[pick(rng)];
  return line; // 60..180 bytes, 3 bytes per char
}

std::string gen_text(Dist d, std::size_t target) {
  std::mt19937 rng(20261030 + static_cast<unsigned>(d));
  std::string s;
  s.reserve(target + 256);
  bool flip = false;
  while (s.size() < target) {
    switch (d) {
    case Dist::ascii:
      s += gen_ascii_line(rng);
      break;
    case Dist::cjk:
      s += gen_cjk_line(rng);
      break;
    case Dist::mixed:
      flip = !flip;
      s += flip ? gen_ascii_line(rng) : gen_cjk_line(rng);
      break;
    }
    s += '\n';
  }
  return s;
}

// -- timing -----------------------------------------------------------------

struct Row {
  const char *phase;
  const char *dist;
  std::size_t ops;
  double ns_per_op; // best rep, already per-op
};

// One warmup pass, then `reps` timed passes; keep the minimum (the
// noise-free estimate). `ops` is the per-pass operation count.
double best_ns_per_op(std::size_t ops, int reps, auto &&body) {
  body();
  double best = 1e300;
  for (int r = 0; r < reps; ++r) {
    const auto t0 = std::chrono::steady_clock::now();
    body();
    const auto t1 = std::chrono::steady_clock::now();
    best = std::min(best,
                    std::chrono::duration<double, std::nano>(t1 - t0).count());
  }
  return best / static_cast<double>(ops);
}

std::vector<std::string_view> split_chunks(std::string_view text,
                                           std::size_t chunk) {
  std::vector<std::string_view> out;
  for (std::size_t off = 0; off < text.size(); off += chunk)
    out.push_back(text.substr(off, std::min(chunk, text.size() - off)));
  return out;
}

std::vector<std::string_view> split_lines(std::string_view text) {
  std::vector<std::string_view> out;
  std::size_t start = 0;
  while (start < text.size()) {
    const std::size_t nl = text.find('\n', start);
    const std::size_t end =
        (nl == std::string_view::npos) ? text.size() : nl + 1;
    out.push_back(text.substr(start, end - start));
    start = end;
  }
  return out;
}

} // namespace

int main(int argc, char **argv) {
  const unsigned scale =
      (argc > 1) ? static_cast<unsigned>(std::stoul(argv[1])) : 1;

  const std::size_t kBulk = 10'000'000 * scale;  // bulk build input
  const std::size_t kTyping = 1'000'000 * scale; // interactive build input
  const std::size_t kQueries = 200'000 * scale;
  const std::size_t kChurn = 20'000 * scale;
  const int kReps = 3;

  const Dist kDists[] = {Dist::ascii, Dist::cjk, Dist::mixed};
  const std::size_t kND = std::size(kDists);

  std::vector<Row> rows;

  // Big ropes: built once (untimed) for the query phases.
  std::vector<std::string> texts;
  texts.reserve(kND);
  for (Dist d : kDists)
    texts.push_back(gen_text(d, kBulk));

  // -- bulk build: 64KB chunks appended (file-open path) --------------------
  for (std::size_t i = 0; i < kND; ++i) {
    const auto chunks = split_chunks(texts[i], 65536);
    rows.push_back({"bulk_build", dist_name(kDists[i]), chunks.size(),
                    best_ns_per_op(chunks.size(), kReps, [&] {
                      Rope r;
                      std::size_t at = 0;
                      for (std::string_view c : chunks) {
                        r.insert(at, c);
                        at += c.size();
                      }
                      g_sink += r.byte_length();
                    })});
  }

  // -- interactive build: line-by-line append (typing path) -----------------
  {
    std::vector<std::string> small;
    for (Dist d : kDists)
      small.push_back(gen_text(d, kTyping));
    for (std::size_t i = 0; i < kND; ++i) {
      const auto lines = split_lines(small[i]);
      rows.push_back({"interactive_build", dist_name(kDists[i]), lines.size(),
                      best_ns_per_op(lines.size(), kReps, [&] {
                        Rope r;
                        std::size_t at = 0;
                        for (std::string_view ln : lines) {
                          r.insert(at, ln);
                          at += ln.size();
                        }
                        g_sink += r.line_count();
                      })});
    }
  }

  // Build the big ropes for the query phases (untimed). Rope is a PIMPL
  // (unique_ptr to a node type that is only complete inside document.cpp),
  // so its move members must not be instantiated here: construct in place
  // inside a plain array instead of a vector.
  std::array<Rope, kND> ropes;
  for (std::size_t i = 0; i < kND; ++i) {
    Rope &r = ropes[i];
    std::size_t at = 0;
    for (std::string_view c : split_chunks(texts[i], 65536)) {
      r.insert(at, c);
      at += c.size();
    }
  }

  // -- queries ---------------------------------------------------------------
  for (std::size_t i = 0; i < kND; ++i) {
    const Rope &r = ropes[i];
    std::mt19937 qrng(777 + i);

    std::vector<std::size_t> offsets(kQueries);
    for (auto &o : offsets)
      o = std::uniform_int_distribution<std::size_t>(0, r.byte_length())(qrng);

    std::vector<std::size_t> lines(kQueries);
    for (auto &l : lines)
      l = std::uniform_int_distribution<std::size_t>(0,
                                                     r.line_count() - 1)(qrng);

    std::vector<std::size_t> chars(kQueries);
    for (auto &c : chars)
      c = std::uniform_int_distribution<std::size_t>(0, r.char_length())(qrng);

    // substring spans as (fraction, length): start resolved against the
    // current length at op time so no stale absolute offsets are needed.
    std::vector<double> span_at(kQueries);
    std::vector<std::size_t> span_len(kQueries);
    for (std::size_t q = 0; q < kQueries; ++q) {
      span_at[q] = std::generate_canonical<double, 32>(qrng);
      span_len[q] = std::uniform_int_distribution<std::size_t>(16, 64)(qrng);
    }

    rows.push_back({"byte_to_line_col", dist_name(kDists[i]), kQueries,
                    best_ns_per_op(kQueries, kReps, [&] {
                      for (std::size_t o : offsets) {
                        const auto [l, c] = r.byte_to_line_col(o);
                        g_sink += l + c;
                      }
                    })});

    rows.push_back({"byte_offset_of_line", dist_name(kDists[i]), kQueries,
                    best_ns_per_op(kQueries, kReps, [&] {
                      for (std::size_t l : lines)
                        g_sink += r.byte_offset_of_line(l);
                    })});

    rows.push_back({"char_to_byte", dist_name(kDists[i]), kQueries,
                    best_ns_per_op(kQueries, kReps, [&] {
                      for (std::size_t c : chars)
                        g_sink += r.char_to_byte(c);
                    })});

    rows.push_back({"byte_to_char", dist_name(kDists[i]), kQueries,
                    best_ns_per_op(kQueries, kReps, [&] {
                      for (std::size_t o : offsets)
                        g_sink += r.byte_to_char(o);
                    })});

    rows.push_back({"line_at", dist_name(kDists[i]), kQueries,
                    best_ns_per_op(kQueries, kReps, [&] {
                      for (std::size_t l : lines)
                        g_sink += r.line_at(l).size();
                    })});

    rows.push_back({"substring", dist_name(kDists[i]), kQueries,
                    best_ns_per_op(kQueries, kReps, [&] {
                      for (std::size_t q = 0; q < kQueries; ++q) {
                        const std::size_t a = static_cast<std::size_t>(
                            span_at[q] * static_cast<double>(r.byte_length()));
                        const std::size_t b =
                            std::min(a + span_len[q], r.byte_length());
                        g_sink += r.substring(a, b).size();
                      }
                    })});
  }

  // -- edit churn: alternating insert/erase on the big ropes ----------------
  for (std::size_t i = 0; i < kND; ++i) {
    std::mt19937 qrng(555 + i);
    std::vector<std::string> pieces(kChurn);
    for (auto &p : pieces) {
      const std::size_t want =
          std::uniform_int_distribution<std::size_t>(1, 40)(qrng);
      while (p.size() < want) {
        switch (std::uniform_int_distribution<int>(0, 3)(qrng)) {
        case 0:
          p += kWords[std::uniform_int_distribution<std::size_t>(
              0, std::size(kWords) - 1)(qrng)];
          break;
        case 1:
          p += kCjk[std::uniform_int_distribution<std::size_t>(
              0, std::size(kCjk) - 1)(qrng)];
          break;
        case 2:
          p += '\n';
          break;
        default:
          p += 'x';
        }
      }
    }
    std::vector<double> at(kChurn), eat_at(kChurn);
    std::vector<std::size_t> eat_len(kChurn);
    for (std::size_t q = 0; q < kChurn; ++q) {
      at[q] = std::generate_canonical<double, 32>(qrng);
      eat_at[q] = std::generate_canonical<double, 32>(qrng);
      eat_len[q] = std::uniform_int_distribution<std::size_t>(1, 40)(qrng);
    }

    // One rope shared across reps: churn keeps the size roughly stable and
    // the drift mirrors real editing.
    Rope &r = ropes[i];
    rows.push_back(
        {"edit_churn", dist_name(kDists[i]), kChurn,
         best_ns_per_op(kChurn, kReps, [&] {
           for (std::size_t q = 0; q < kChurn; ++q) {
             const std::size_t pos = static_cast<std::size_t>(
                 at[q] * static_cast<double>(r.byte_length()));
             r.insert(pos, pieces[q]);
             const std::size_t len = std::min(eat_len[q], r.byte_length());
             const std::size_t pos2 = static_cast<std::size_t>(
                 eat_at[q] * static_cast<double>(r.byte_length() - len));
             r.erase(pos2, len);
           }
           g_sink += r.byte_length();
         })});
  }

  // -- report ----------------------------------------------------------------
  std::printf("%-20s %-7s %10s %10s %10s\n", "phase", "dist", "ops", "best_ms",
              "ns/op");
  std::printf("%-20s %-7s %10s %10s %10s\n", "-----", "----", "---", "-------",
              "-----");
  for (const Row &row : rows)
    std::printf("%-20s %-7s %10zu %10.2f %10.1f\n", row.phase, row.dist,
                row.ops, row.ns_per_op * row.ops / 1e6, row.ns_per_op);
  std::printf("(sink %zu)\n", g_sink);
  return 0;
}

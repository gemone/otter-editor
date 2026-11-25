// Document core: a rope-backed text buffer with byte/char/line accounting.
// All public positions are byte offsets; columns are character counts.

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "core/primitives.h"

namespace otter::platform {
class Mapped_file;
}

namespace otter::document {

// A single completed edit, delivered to the change listener AFTER the rope
// has been updated. first_line/line_delta let caches invalidate without
// re-scanning (first_line is in post-edit coordinates; line_delta is
// line_count(after) - line_count(before)). Listeners must not edit the
// document — re-entrant edits throw.
struct Change {
  enum class Kind { insert, erase } kind;
  std::size_t byte_offset;
  std::size_t old_len = 0; // bytes removed (erase only)
  std::size_t new_len = 0; // bytes inserted (insert only)
  std::size_t first_line = 0;
  std::ptrdiff_t line_delta = 0;
  // Pre-edit position of the replaced range's end (== the start for an
  // insert; row + BYTE column). Consumers needing pre-edit geometry —
  // tree-sitter's TSInputEdit — cannot reconstruct it after the fact.
  std::size_t old_end_line = 0;
  std::size_t old_end_col = 0;
};

// An immutable slice of a document taken on the owner's thread: mapped
// leaves keep a reference to the file mapping (zero copy), heap leaves copy
// their text. A background save can read it while the live buffer keeps
// changing — the rope is never touched off the owner's thread.
struct Snapshot_span {
  std::shared_ptr<const platform::Mapped_file> mapping; // null = heap span
  std::uint64_t file_offset = 0;                        // mapped spans only
  std::uint64_t length = 0;                             // mapped spans only
  std::string text;                                     // heap spans only
};

struct Document_snapshot {
  std::vector<Snapshot_span> spans;
  std::size_t byte_length = 0;
  std::uint64_t revision = 0; // Document::revision() at capture time
};

// Walk [start, end) of a snapshot's bytes through `fn` in bounded
// string_views (mapped spans view their mapping; heap spans slice their
// text). `fn` returns false to stop early; the function then returns
// false. Byte ranges outside the snapshot clamp to its length. The
// streaming-cut worker reads doomed bytes this way while the document
// keeps mutating.
bool for_each_snapshot_bytes(const Document_snapshot &snapshot,
                             std::uint64_t start, std::uint64_t end,
                             const std::function<bool(std::string_view)> &fn);

// B-tree internals live in document.cpp; the interface only forward-declares
// the node type so the rope structure never leaks into this header.
struct RopeNode;

class Rope {
public:
  Rope();
  ~Rope();

  Rope(const Rope &) = delete;
  Rope &operator=(const Rope &) = delete;
  Rope(Rope &&) noexcept = default;
  Rope &operator=(Rope &&) noexcept = default;

  // For Write
  void insert(std::size_t byte_offset, std::string_view text);
  // Splice [file_offset, +length) of another mapped file in as mapped
  // leaves (zero copy). The undo/redo replay rebuilds a cut range by
  // mapping payloads.bin instead of materializing gigabytes of heap text.
  void insert_mapped(std::size_t byte_offset,
                     const std::shared_ptr<const platform::Mapped_file> &file,
                     std::uint64_t file_offset, std::size_t length);
  void erase(std::size_t byte_offset, std::size_t byte_len);

  // search
  std::size_t byte_length() const;
  std::size_t char_length() const;
  std::size_t line_count() const;

  // line index
  std::string line_at(std::size_t line) const;             // exclude '\n'
  std::size_t byte_offset_of_line(std::size_t line) const; // line start offset

  // position translate
  std::pair<std::size_t, std::size_t>
  byte_to_line_col(std::size_t byte_offset) const;
  std::size_t line_col_to_byte(std::size_t line, std::size_t byte_col) const;

  // byte <-> char
  std::size_t byte_to_char(std::size_t byte_offset) const;
  std::size_t char_to_byte(std::size_t char_offset) const;

  // Single byte ('\0' past the end) via one weighted descent — the
  // per-byte path for word-motion scans.
  char byte_at(std::size_t byte_offset) const;

  // slice
  std::string substring(std::size_t byte_start, std::size_t byte_end) const;

  // -- streaming source (Level 0 skeleton) ---------------------------------
  // Replace the tree with a shallow skeleton whose leaves are read-only
  // spans of `file` (one per chunk_bytes slice). Mapped leaves carry exact
  // byte weights but no line/char counts until queried; edits split only at
  // the edit point and never copy the surrounding spans.
  void reset_mapped(std::shared_ptr<const platform::Mapped_file> file,
                    std::size_t chunk_bytes);

  // Visit contiguous spans covering [start, end) in order. Each callback
  // receives its absolute offset and at most 1 MiB (mapped views are sliced,
  // never copied); returning false stops the walk. No whole-document copy.
  // Templated so the caller's callable is not type-erased behind a
  // std::function (the walk runs on every save / tree-sitter pass); the
  // header thunk forwards through a void* trampoline to the erased core.
  template <class Fn>
  void for_each_span(std::size_t start, std::size_t end, Fn &&fn) const {
    using Raw = std::remove_reference_t<Fn>;
    static_assert(
        std::is_invocable_r_v<bool, Raw &, std::size_t, std::string_view>,
        "for_each_span callback must be callable as "
        "bool(std::size_t, std::string_view)");
    // Borrow the callable inside a local object: a bare function name is a
    // function reference with no object address, so &fn cannot become the
    // trampoline's void*. Reference-capturing it here gives functions,
    // functors and stored std::function one shared path.
    auto call = [&fn](std::size_t offset, std::string_view chunk) -> bool {
      return static_cast<bool>(fn(offset, chunk));
    };
    for_each_span_erased(
        start, end,
        [](void *ctx, std::size_t offset, std::string_view chunk) {
          return (*static_cast<decltype(call) *>(ctx))(offset, chunk);
        },
        const_cast<void *>(static_cast<const void *>(&call)));
  }

  // A stable view starting at `offset` (at most 64 KiB); empty at/after the
  // document end. Valid until the next edit. This is the tree-sitter input
  // seam: no per-chunk string is materialized.
  std::string_view view_at(std::size_t offset) const;

  // Append the current content as an immutable span list: mapped leaves
  // share the mapping (zero copy), heap leaves copy their text.
  void snapshot_into(std::vector<Snapshot_span> &out) const;

  // Diagnostics (bench/tests): read-only leaves backed by the mapping.
  std::size_t mapped_leaf_count() const;

  // Debug: one walk over the tree for memory reports (OTTER_DEBUG_MEM).
  struct Stats {
    std::size_t nodes = 0;
    std::size_t max_depth = 0;
    std::size_t mapped_leaves = 0;
    std::size_t heap_leaves = 0;
    std::uint64_t mapped_bytes = 0;
    std::uint64_t heap_bytes = 0;      // live characters in heap leaves
    std::uint64_t heap_capacity = 0;   // their std::string capacity
    std::uint64_t max_leaf_bytes = 0;  // largest leaf (mapped or heap)
  };
  Stats stats() const;

private:
  // Erased core of for_each_span: the public template forwards its lambda
  // as `fn(ctx, offset, chunk)` so the recursive walk below never pays for
  // type erasure.
  void for_each_span_erased(std::size_t start, std::size_t end,
                            bool (*fn)(void *, std::size_t, std::string_view),
                            void *ctx) const;
  // Fill lazily-unknown mapped-leaf line/char counts (const cache).
  void ensure_counts(const RopeNode &node) const;
  static void recompute(RopeNode &node);
  static std::unique_ptr<RopeNode> split_node(RopeNode &node,
                                              std::size_t byte_offset);
  // Split an overweight node (leaf or internal) until the left remainder
  // fits its size limit; returns the pieces that follow it, each also fit.
  static std::vector<std::unique_ptr<RopeNode>> split_fits(RopeNode &node);

  std::vector<std::unique_ptr<RopeNode>>
  insert_into(RopeNode &node, std::size_t byte_offset, std::string_view text);
  std::vector<std::unique_ptr<RopeNode>> insert_mapped_into(
      RopeNode &node, std::size_t byte_offset,
      const std::shared_ptr<const platform::Mapped_file> &file,
      std::uint64_t file_offset, std::size_t length);
  void erase_from(RopeNode &node, std::size_t byte_offset,
                  std::size_t byte_len);

  std::unique_ptr<RopeNode> root_;
  // Shape maintenance: big edits flag a pending depth check.
  bool shape_check_pending_ = false;

public:
  // Idle shape maintenance: a huge edit marks the tree for a check; the
  // App's idle slot calls maintain_shape(), which probes the depth (capped)
  // and rebuilds a balanced tree from the leaves when edits degenerated it
  // (the "temporary skew, rebalance later" split). UI thread only.
  void maintain_shape();
  // Measured depth for tests (capped walk).
  std::size_t measured_depth(std::size_t cap = 4096) const;
};

class Document {
public:
  // Out-of-line: the pimpl line index must be complete for the unique_ptr's
  // cleanup paths (same reason as the destructor below).
  Document();

  // write
  void insert(std::size_t byte_offset, std::string_view text);
  // The caller already knows the insert point's (line, column) — the
  // progressive paste tracks it — so the streaming insert skips the
  // line-index line_col resolution (an O(distance) scan that dominated
  // bulk insertions on huge lines).
  void insert(std::size_t byte_offset, std::string_view text, std::size_t line,
              std::size_t col);
  // Mapped-range statistics in ONE pass, no copies: the newline count (what
  // the line index books) and the caret tracking the replay applies.
  struct Mapped_scan {
    std::size_t newlines = 0;
    std::size_t chars = 0;
    // Offset just past the range's last '\n' (npos when none) and the
    // newline count up to it — the line index's checkpoint needs both.
    std::size_t last_start = core::bit_npos;
    std::size_t lines_before_last = 0;
    // Characters after the last newline (the caret column that follows).
    std::size_t chars_after_last = 0;
  };
  static Mapped_scan scan_mapped(const platform::Mapped_file &file,
                                 std::uint64_t offset, std::size_t length);
  // Insert [file_offset, +length) of `file` as MAPPED leaves (zero copy;
  // the bytes are never materialized). `line`/`col` is the insert point's
  // position, `info` its scan_mapped result.
  void insert_mapped(std::size_t byte_offset,
                     const std::shared_ptr<const platform::Mapped_file> &file,
                     std::uint64_t file_offset, std::size_t length,
                     std::size_t line, std::size_t col,
                     const Mapped_scan &info);

  // Idle shape maintenance passthrough (see Rope::maintain_shape).
  void maintain_shape() { rope_.maintain_shape(); }
  std::size_t measured_depth(std::size_t cap = 4096) const {
    return rope_.measured_depth(cap);
  }

  // Idle shape maintenance passthrough (see Rope::maintain_shape).
  void erase(std::size_t byte_offset, std::size_t byte_len);
  // Replace the whole content. Fires the same change events as an
  // erase-all plus insert-all, so caches and the syntax engine follow;
  // the caller resets cursor and viewport around it. A streamed (mapped)
  // buffer is dropped without an erase event — only the insert fires
  // (App::load_file closes its consumers before replacing one).
  void set_text(std::string_view text);

  // Dirty-vs-disk flag: every edit sets it; set_text (freshly loaded
  // content) and mark_clean after a successful save clear it.
  bool modified() const { return modified_; }
  void mark_clean() { modified_ = false; }

  // search
  std::size_t byte_length() const;
  std::size_t char_length() const;
  std::size_t line_count() const;
  std::string line_at(std::size_t line) const;             // exclude '\n'
  std::size_t byte_offset_of_line(std::size_t line) const; // line start
  std::string text_in_range(std::size_t byte_start, std::size_t byte_end) const;
  // First occurrence of `needle` at or after `start`, or npos. The scan
  // walks the rope in bounded windows (no whole-document copy).
  std::size_t find(std::string_view needle, std::size_t start) const;
  // Single byte ('\0' past the end) via one weighted descent.
  char byte_at(std::size_t byte_offset) const {
    return rope_.byte_at(byte_offset);
  }

  // position translate
  std::pair<std::size_t, std::size_t>
  offset_to_line_col(std::size_t byte_offset) const;
  std::size_t line_col_to_offset(std::size_t line, std::size_t byte_col) const;

  // byte <-> char
  std::size_t byte_to_char(std::size_t byte_offset) const;
  std::size_t char_to_byte(std::size_t char_offset) const;

  // Edit notifications: one Change per insert/erase, after the rope is
  // updated. One listener slot (the app fans out internally).
  using Change_listener = std::function<void(const Change &)>;
  void set_change_listener(Change_listener listener);

  // -- streaming files -------------------------------------------------------
  // Replace the content with a shallow skeleton over a read-only mapping.
  // No scan happens here: line numbers are discovered on demand (and, later,
  // by an idle background scan). The caller resets cursors/viewport/syntax.
  static constexpr std::size_t default_mapped_chunk = 128ull * 1024 * 1024;
  void open_mapped(std::shared_ptr<const platform::Mapped_file> file,
                   std::size_t chunk_bytes = default_mapped_chunk);
  bool streaming() const { return streaming_; }

  // Immutable slice for a background save (see Snapshot_span). Taken on
  // the document's thread; the caller may keep editing afterwards.
  Document_snapshot snapshot() const;

  // Bumped by every content change (edit, set_text, open_mapped). A
  // completed save clears the modified flag only when it still matches.
  std::uint64_t revision() const { return revision_; }

  // Line discovery. line_exists scans only as far as the requested line;
  // known_line_count says how many line starts are known (>= 1) and
  // line_index_complete once EOF has been reached. line_count() scans to
  // EOF, so per-frame paths use line_exists/known_line_count instead.
  bool line_exists(std::size_t line) const;
  std::size_t known_line_count() const;
  // The position of the document end for a jump without any scan: line =
  // the last KNOWN line (the count confirmed at load; display shows N+),
  // column = the UTF-8 chars after the last newline in the final 4 MiB.
  // Bounded work, never touches the line index.
  std::pair<std::size_t, std::size_t> tail_line_col() const;
  bool line_index_complete() const;
  std::size_t line_index_scanned_bytes() const;
  // Debug/verification: how many checkpoints the sparse index holds.
  std::size_t line_index_checkpoint_count() const;
  // Debug/verification: rescans the whole document and checks every line
  // index invariant (checkpoints sit on true line starts with the right
  // line numbers; the frontier's line is the newline count before it;
  // a complete index sits at EOF). O(n) — tests only.
  bool line_index_consistent() const;

  // Zero-copy span walk / stable view (tree-sitter input, streaming save).
  // A direct forward: Rope's template owns the type-erasure seam below.
  template <class Fn>
  void for_each_span(std::size_t start, std::size_t end, Fn &&fn) const {
    rope_.for_each_span(start, end, std::forward<Fn>(fn));
  }
  std::string_view view_at(std::size_t offset) const;
  void drop_cache(std::size_t offset, std::size_t length) const;
  // Diagnostics (bench/tests): read-only leaves backed by the mapping.
  std::size_t mapped_leaf_count() const;
  Rope::Stats rope_stats() const;

  // Local character geometry (no global char prefix; used by the editor).
  std::size_t char_count_in_range(std::size_t from, std::size_t to) const;
  std::size_t char_to_byte_on_line(std::size_t line_start,
                                   std::size_t char_col) const;
  std::size_t prev_char(std::size_t byte) const;
  std::size_t next_char(std::size_t byte) const;

  // Idle background line scan (streamed documents only): merge a finished
  // scan when the index has not moved and no edit happened meanwhile, and
  // start a new one when `idle`. Returns true when the known line count or
  // completeness changed (a redraw is due).
  bool poll_background_scan(bool idle);

  ~Document();

private:
  void on_insert(std::size_t byte_offset, std::size_t byte_len,
                 std::size_t newlines);
  void on_erase(std::size_t byte_offset, std::size_t byte_len,
                std::size_t newlines,
                std::pair<std::size_t, std::size_t> old_end);
  // Shared listener path: null check, re-entrancy guard, delivery.
  void notify(const Change &change);

  struct LineIndex;
  Rope rope_;
  // Streaming source kept alive for cache dropping and diagnostics; the
  // rope's mapped leaves also hold references, so this is one more owner.
  std::shared_ptr<const platform::Mapped_file> backing_;
  // Sparse line index, built on demand in streaming mode (mutable: a const
  // query fills checkpoints). Unique_ptr keeps the internals out of here.
  mutable std::unique_ptr<LineIndex> line_index_;
  bool streaming_ = false;

  // Background line scan state (worker thread, handoff slot, generation
  // check). Defined in the .cpp so the header stays free of thread types.
  struct Background_scan;
  void start_background_scan();
  void stop_background_scan();
  // Ask the worker to stop without joining (an edit invalidates its
  // result; the next chunk boundary returns immediately).
  void request_stop_background_scan();
  std::unique_ptr<Background_scan> scan_;
  std::uint64_t edit_generation_ = 0;
  // True only while the Rope still equals the mapped file (no edit since
  // open). A raw-mapping scan is meaningless after the first edit.
  bool mapping_pristine_ = false;
  Change_listener listener_;
  bool in_listener_ = false;
  bool modified_ = false;
  std::uint64_t revision_ = 0;
};

} // namespace otter::document

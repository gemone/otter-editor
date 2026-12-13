// Conflict-marker parsing for a merge result buffer (G-V4). Pure std: the
// worktree file git left behind carries the markers, and the editor parses
// them to paint the marker lines and to replace one region with a side as a
// single edit. No process, no I/O, no logging.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace otter::git {

// Which side of a conflict an Accept command keeps.
enum class Accept_side : std::uint8_t { ours, theirs, both };

// One well-formed conflict region in a buffer.
struct Conflict_region {
  std::size_t begin = 0;        // byte of the '<<<<<<< ' line start
  std::size_t ours_end = 0;     // byte after the ours section (the '======='
                                // line start, or '|||||||' when diff3)
  std::size_t separator = 0;    // byte of the '=======' line start
  std::size_t end = 0;          // byte after the '>>>>>>> ' line's newline
  std::size_t theirs_begin = 0; // byte of the '>>>>>>> ' line start
  std::string ours_label;       // text after the marker (trimmed of EOL)
  std::string theirs_label;
};

// Streaming scanner over the same grammar as find_conflict_regions: feed a
// buffer chunk by chunk (absolute ascending offsets, no gaps — the
// Document::for_each_span contract) and collect regions as they close. The
// state is O(1): the only text kept is each line's first eight bytes, so a
// draw pass can derive marker spans from a document's chunk views without a
// whole-buffer copy. Labels are NOT filled on this path (a marker line's
// tail can be arbitrarily long); find_conflict_regions fills them from the
// whole text.
class Conflict_scan {
public:
  // Appends `chunk` starting at absolute `offset`, which must equal the
  // total bytes fed so far. Skips everything after empty input.
  void feed(std::size_t offset, std::string_view chunk);

  // Moves out the regions closed so far (their labels are empty).
  std::vector<Conflict_region> take();

  // Closes a trailing line without a newline. Idempotent; no later feed is
  // meaningful after it.
  void finish();

private:
  static constexpr std::size_t kNo_offset = std::string_view::npos;

  struct Candidate {
    std::size_t begin = 0;
    std::size_t base_start = kNo_offset;
    std::size_t separator = kNo_offset;
  };

  // Classifies the line whose content ends at `line_next` and advances the
  // candidate state machine.
  void finalize(std::size_t line_next);

  std::optional<Candidate> open_;
  std::vector<Conflict_region> closed_;
  std::size_t next_offset_ = 0;
  std::size_t line_start_ = 0;
  std::size_t line_len_ = 0; // saturated: only '<7 / '>=7 / >7' matters
  std::size_t head_len_ = 0; // bytes of the line head captured (<= 8)
  char head_[8] = {};
  bool finished_ = false;
};

// Scans a whole buffer: every well-formed region (a '<<<<<<<' line, an
// optional '|||||||' base line inside ours, a '=======' line, a '>>>>>>>'
// line, in that order). Marker lines start at a line start with EXACTLY the
// 7-character git prefix ('<<<<<<<', '|||||||', '=======', '>>>>>>>');
// anything else is ordinary text. An unclosed or misordered sequence is
// skipped without a region (never a partial); scanning resumes on the line
// after its start marker. Regions never overlap and are returned in byte
// order.
std::vector<Conflict_region> find_conflict_regions(std::string_view text);

// True when the text has at least one region (the auto-stage trigger).
bool has_conflict_markers(std::string_view text);

// The replacement text for one region: ours keeps the bytes between the
// '<<<<<<< ' line and the separator (the '|||||||' line and its base section
// are excluded when diff3); theirs keeps the bytes after the '=======' line's
// newline up to the '>>>>>>>' line; both concatenates ours then theirs with
// no inserted separator. All marker lines and their newlines are consumed.
// All byte-exact; an empty side yields empty bytes.
std::string accept_replacement(std::string_view text,
                               const Conflict_region &region,
                               Accept_side side);

} // namespace otter::git

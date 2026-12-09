// Conflict-marker parsing for a merge result buffer (G-V4). Pure std: the
// worktree file git left behind carries the markers, and the editor parses
// them to paint the marker lines and to replace one region with a side as a
// single edit. No process, no I/O, no logging.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace otter::git {

// Which side of a conflict an Accept command keeps.
enum class Accept_side : std::uint8_t { ours, theirs, both };

// One well-formed conflict region in a buffer.
struct Conflict_region {
  std::size_t begin = 0;     // byte of the '<<<<<<< ' line start
  std::size_t ours_end = 0;  // byte after the ours section (the '======='
                             // line start, or '|||||||' when diff3)
  std::size_t separator = 0; // byte of the '=======' line start
  std::size_t end = 0;       // byte after the '>>>>>>> ' line's newline
  std::string ours_label;    // text after the marker (trimmed of EOL)
  std::string theirs_label;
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

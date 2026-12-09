#include "git/diff_map.h"

namespace otter::git {
namespace {

std::int64_t clamp_line(std::int64_t value, std::int64_t target) {
  if (target < 1)
    target = 1;
  if (value < 1)
    return 1;
  return value > target ? target : value;
}

} // namespace

std::int64_t map_line(const File_diff &diff, bool from_old, std::int64_t line,
                      std::int64_t target_line_count) {
  // delta_before accumulates new-old in hunk order: old lines shift by
  // +delta into the new side, new lines shift by -delta into the old side.
  std::int64_t delta = 0;
  for (const Hunk &hunk : diff.hunks) {
    if (from_old) {
      if (line < hunk.old_start)
        return clamp_line(line + delta, target_line_count);
      if (line < hunk.old_start + hunk.old_lines) {
        std::int64_t old_pos = hunk.old_start;
        std::int64_t new_pos = hunk.new_start;
        for (const Diff_line &body : hunk.lines) {
          switch (body.kind) {
          case ' ':
            if (old_pos == line)
              return clamp_line(new_pos, target_line_count);
            ++old_pos;
            ++new_pos;
            break;
          case '-':
            // A deleted line anchors at the first surviving new line of the
            // run (or the next context line when the run is empty).
            if (old_pos == line)
              return clamp_line(new_pos, target_line_count);
            ++old_pos;
            break;
          case '+':
            ++new_pos;
            break;
          default: // '\' "No newline" marker carries no position
            break;
          }
        }
      }
    } else {
      if (line < hunk.new_start)
        return clamp_line(line - delta, target_line_count);
      if (line < hunk.new_start + hunk.new_lines) {
        std::int64_t old_pos = hunk.old_start;
        std::int64_t new_pos = hunk.new_start;
        for (const Diff_line &body : hunk.lines) {
          switch (body.kind) {
          case ' ':
            if (new_pos == line)
              return clamp_line(old_pos, target_line_count);
            ++old_pos;
            ++new_pos;
            break;
          case '-':
            ++old_pos;
            break;
          case '+':
            // An added line anchors at the old position current at the run
            // (the next old line that survives past it).
            if (new_pos == line)
              return clamp_line(old_pos, target_line_count);
            ++new_pos;
            break;
          default:
            break;
          }
        }
      }
    }
    delta += hunk.new_lines - hunk.old_lines;
  }
  return clamp_line(from_old ? line + delta : line - delta,
                    target_line_count);
}

} // namespace otter::git

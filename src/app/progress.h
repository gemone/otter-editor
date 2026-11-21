// Live job progress for the status lane: the four badges (save, cut, replay,
// paste) sampled from the job owners at one frame. Progress stays STATUS text
// (docs/notifications.md §1: it never becomes a queued message), but one pure
// sampler owns the strings and their order, so the drawing pass, the Lua
// statusline's width reservation and the tests cannot drift apart.

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace otter::app {

// Mirrors Editor's progressive-paste threshold (src/editor/editor.cpp): from
// this size a paste drains across frames and its backlog/completion is
// reported in MiB. The app layer cannot include the editor's private
// constant, so keep the two equal. The badge, the completion toast and the
// formatter all read THIS one.
inline constexpr std::uint64_t kProgressive_paste_min = 1u << 20;

// "N MiB" for a byte count of at least kProgressive_paste_min.
std::string format_mib(std::uint64_t bytes);

// Raw readings from the job owners (App + Editor) at one frame.
struct Progress_readings {
  bool saving = false;
  int save_percent = 0;
  bool cutting = false;
  int cut_percent = 0;
  bool replaying = false;
  bool replay_redo = false;
  int replay_percent = 0;
  bool pasting = false;
  int paste_percent = 0;
  std::uint64_t paste_pending = 0; // bytes still queued
};

// The status lane's badges, in draw order (save, cut, replay, paste). The
// text is byte-identical to what the lane has always drawn.
std::vector<std::string> progress_badges(const Progress_readings &readings);

} // namespace otter::app

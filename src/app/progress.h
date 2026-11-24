// Live job progress for the status lane: the four badges (save, cut, replay,
// paste) sampled from the job owners at one frame. Progress stays STATUS text
// (docs/notifications.md §1: it never becomes a queued message), but one pure
// sampler owns the strings and their order, so the drawing pass, the Lua
// statusline's width reservation and the tests cannot drift apart.

#pragma once

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace otter::app {

// One mebibyte, the unit both thresholds below count in.
inline constexpr std::uint64_t kMiB = 1u << 20;
// Mirrors Editor's progressive-paste threshold (src/editor/editor.cpp): from
// this size a paste drains across frames and its backlog/completion is
// reported in MiB. The app layer cannot include the editor's private
// constant, so keep the two equal. The badge, the completion toast and the
// formatter all read THIS one.
inline constexpr std::uint64_t kProgressive_paste_min = kMiB;

// Completion-toast thresholds (pinned): a cut smaller than 1 MiB and a
// replay that stayed live for less than half a second would only add noise,
// so both stay silent.
inline constexpr std::uint64_t kCut_toast_min = kMiB;
inline constexpr std::chrono::milliseconds kReplay_toast_min{500};

// Human byte count for a badge or completion line: "N MiB" at/above 1 MiB,
// else "N KiB" (whole KiB, at least 1 for any non-zero count). Pure; every
// byte-count formatter in the app uses it.
std::string format_size(std::uint64_t bytes);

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

// The bulk jobs (paste, cut, replay) share one completion shape: the first
// frame a job is visible captures its sample, and the first frame after it
// ends returns that sample so the caller can decide whether to toast. One
// tracker per job PER BUFFER: a cut may finish while its tab is in the
// background, and the toast belongs to the job, not to the active tab.
struct Completion_tracker {
  struct Sample {
    std::uint64_t bytes = 0;
    std::chrono::steady_clock::time_point started{};
    bool redo = false; // replay direction; unused by paste/cut
  };
  std::optional<Sample> armed;

  // Capture `bytes` (and `redo`) on the job's first visible frame; return
  // the captured sample exactly once, on the frame the job is gone.
  std::optional<Sample> sample(bool active, std::uint64_t bytes,
                               bool redo = false) {
    if (active) {
      if (!armed)
        armed = Sample{bytes, std::chrono::steady_clock::now(), redo};
      return std::nullopt;
    }
    std::optional<Sample> done;
    done.swap(armed);
    return done;
  }
};

} // namespace otter::app

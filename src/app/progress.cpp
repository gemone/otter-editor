#include "app/progress.h"

#include <utility>

namespace otter::app {

std::string format_size(std::uint64_t bytes) {
  if (bytes == 0)
    return "0 KiB";
  if (bytes >= kProgressive_paste_min)
    return std::to_string(bytes >> 20) + " MiB";
  // Whole KiB, rounding up so a non-empty byte count never reads "0 KiB".
  return std::to_string((bytes + 1023) >> 10) + " KiB";
}

std::vector<std::string> progress_badges(const Progress_readings &readings) {
  std::vector<std::string> badges;
  if (readings.saving)
    badges.push_back("Saving... " + std::to_string(readings.save_percent) +
                     "%");
  if (readings.cutting)
    badges.push_back("Cutting... " + std::to_string(readings.cut_percent) +
                     "%");
  if (readings.replaying)
    badges.push_back(std::string(readings.replay_redo ? "Redoing... "
                                                     : "Undoing... ") +
                     std::to_string(readings.replay_percent) + "%");
  if (readings.pasting) {
    // The queue prompt: progress plus the backlog still to insert.
    std::string pasting =
        "Pasting... " + std::to_string(readings.paste_percent) + "%";
    if (readings.paste_pending >= kProgressive_paste_min)
      pasting += " (" + format_size(readings.paste_pending) + " queued)";
    badges.push_back(std::move(pasting));
  }
  return badges;
}

} // namespace otter::app

// Persistence for the linear histories. Navigation and recent files are
// JSON (atomic replace through file::write_atomic); command history is a
// plain one-name-per-line file. All three live in platform::data_dir()
// (the same root as undo/); an empty path means the platform has no data
// directory and persistence is disabled.
//
// Failures are best-effort: a missing or corrupt file loads as empty, and
// a failed save leaves the previous file in place. History is an
// optimization over the session, never a correctness gate.

#pragma once

#include <string>

#include "history/nav_entry.h"
#include "history/navigable_timeline.h"
#include "history/recency_log.h"
#include "history/recent_file.h"
#include "history/replace_pair.h"

namespace otter::history {

// <data_dir>/navigation.json, recent.json, command_history. Empty when
// data_dir() is empty.
std::string navigation_path();
std::string recent_path();
std::string command_path();
std::string search_path();
std::string replace_path();

bool load_navigation(NavigableTimeline<NavEntry> &timeline,
                     const std::string &path);
bool save_navigation(const NavigableTimeline<NavEntry> &timeline,
                     const std::string &path);

bool load_recent(RecencyLog<RecentFile> &log, const std::string &path);
bool save_recent(const RecencyLog<RecentFile> &log, const std::string &path);

bool load_commands(RecencyLog<std::string> &log, const std::string &path);
bool save_commands(const RecencyLog<std::string> &log, const std::string &path);

// Type-dispatched recency I/O: RecentFile -> JSON, std::string -> the
// command-line format (also the search format), ReplacePair -> the escaped
// pair format. Lets generic code (the load merge, the debounced flush) work
// without naming each codec.
bool load_recency(RecencyLog<RecentFile> &log, const std::string &path);
bool load_recency(RecencyLog<std::string> &log, const std::string &path);
bool load_recency(RecencyLog<ReplacePair> &log, const std::string &path);
bool save_recency(const RecencyLog<RecentFile> &log, const std::string &path);
bool save_recency(const RecencyLog<std::string> &log, const std::string &path);
bool save_recency(const RecencyLog<ReplacePair> &log, const std::string &path);

// Search queries use the same one-line format as commands. Replace pairs
// escape tab/backslash/newline inside each field so a tab is the only
// separator.
bool load_search(RecencyLog<std::string> &log, const std::string &path);
bool save_search(const RecencyLog<std::string> &log, const std::string &path);
bool load_replace(RecencyLog<ReplacePair> &log, const std::string &path);
bool save_replace(const RecencyLog<ReplacePair> &log, const std::string &path);

} // namespace otter::history

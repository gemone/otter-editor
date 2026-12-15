#include "git/client.h"

#include "git/command.h"
#include "git/editor.h"
#include "git/executor.h"
#include "log/log.h"
#include "platform/config.h"
#include "platform/path.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace otter::git {

namespace {

const otter::log::Logger log_ = {};

// The single pretty-format shared by the log and show commands. `%x00` is
// git's four-character escape for a NUL byte, not a C string escape: the
// argv stays NUL-free and git frames the six fields itself.
constexpr char k_log_format[] =
    "--format=%H%x00%h%x00%an%x00%ae%x00%at%x00%s";

// A log page is capped so a big ask can never build a huge argv/theoretical
// capture; the cache's own budget is far below this.
constexpr std::size_t k_max_log_limit = 1000;

// Queue-depth monitoring: a lane that backs up this far gets one log line
// (rate-limited), never a popup.
constexpr std::size_t k_queue_warn_depth = 16;

// git refuses an empty history with exit 128 and this phrase; the log is
// then a valid empty page, not a failure.
bool is_unborn_head(const Command_result &result) {
  return result.exit_code == 128 &&
         result.err.find("does not have any commits") != std::string::npos;
}

// The status argv shared by request_status, the merge worker and the
// overwrite probe: the conflict rows and the collision set must come from
// exactly the same shape the cache parses. The two spellings differ only in
// the untracked column: -unormal aggregates a directory, -uall lists files.
// request_status and request_would_overwrite follow the configured mode; the
// merge worker always passes normal.
const std::vector<std::string> &status_argv(Untracked_mode mode) {
  static const std::vector<std::string> normal{
      "status", "--porcelain=v2", "-z", "--branch", "-unormal"};
  static const std::vector<std::string> all{
      "status", "--porcelain=v2", "-z", "--branch", "-uall"};
  return mode == Untracked_mode::all ? all : normal;
}

// The status worker and the merge worker must read a status result the same
// way: one helper keeps the truncation, no-repository and failure rules
// identical.
struct Status_outcome {
  bool cancelled = false;
  bool no_repo = false;
  bool failed = false;
  std::string error;
  std::optional<Repo_status> status;
};

Status_outcome interpret_status(const Command_result &result,
                                const std::stop_token &stop) {
  Status_outcome outcome;
  outcome.cancelled = stop.stop_requested() || result.cancelled;
  if (outcome.cancelled)
    return outcome;
  if (result.output_truncated) {
    // A prefix cut mid-record would parse as a smaller, silently wrong
    // repository state; keep the last good snapshot instead.
    outcome.failed = true;
    outcome.error = "git status output truncated";
  } else if (!result.ok() && !result.spawn_failed && !result.timed_out &&
             result.exit_code == 128 && is_not_a_repository(result)) {
    outcome.no_repo = true;
  } else if (!result.ok()) {
    outcome.failed = true;
    outcome.error = result.err.empty() ? "git status failed" : result.err;
  } else {
    Status_result parsed = parse_status(result.out);
    if (!parsed.ok()) {
      outcome.failed = true;
      outcome.error = parsed.error;
    } else {
      outcome.status = std::move(parsed.status);
    }
  }
  return outcome;
}

// Git's marker files are small plain text (MERGE_HEAD may hold several oids
// for an octopus merge). A missing or unreadable file is an unset marker.
std::optional<std::string> read_marker(const std::filesystem::path &path) {
  std::ifstream in(path, std::ios::binary);
  if (!in.good())
    return std::nullopt;
  return std::string(std::istreambuf_iterator<char>(in),
                     std::istreambuf_iterator<char>());
}

// A commit id is only ever hexadecimal. Anything else (an option, a ref
// expression, an empty string) is rejected before a process starts, so a
// caller-supplied id can never inject git options.
bool is_hex_oid(std::string_view oid) {
  if (oid.empty())
    return false;
  for (const char c : oid) {
    const bool digit = c >= '0' && c <= '9';
    const bool lower = c >= 'a' && c <= 'f';
    const bool upper = c >= 'A' && c <= 'F';
    if (!digit && !lower && !upper)
      return false;
  }
  return true;
}

// rev-parse prints one path plus a newline; CRLF appears on Windows builds.
std::string trim_line(std::string text) {
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
    text.pop_back();
  return text;
}

// `git diff` outside a repository refuses with an upper-case phrase (and the
// usage text) and exits 129; the porcelain commands use the lower-case
// wording. Both mean "no repository here", never a transient failure.
bool is_diff_outside_repo(const Command_result &result) {
  return !result.spawn_failed && !result.timed_out &&
         (result.exit_code == 128 || result.exit_code == 129) &&
         (is_not_a_repository(result) ||
          result.err.find("Not a git repository") != std::string::npos);
}

// A patch temp file name is unique per process/job: one monotonic sequence
// plus the wall clock keeps concurrent jobs and two editor instances from
// colliding in the shared cache directory.
std::filesystem::path patch_temp_path(const std::filesystem::path &dir) {
  static std::atomic<std::uint64_t> sequence{0};
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  std::string name = "otter-";
  name += std::to_string(stamp);
  name.push_back('-');
  name += std::to_string(sequence.fetch_add(1));
  name += ".patch";
  return dir / name;
}

// A discovery settles three ways, and the caller must tell them apart: a
// found repository installs, "not a repository here" clears the state, but
// a transient failure (spawn failure, timeout, a broken git) must NOT wipe
// an already-known repository — the next successful poll will restore it.
enum class Discovery_kind { found, no_repo, failed };

struct Discovery {
  Discovery_kind kind = Discovery_kind::failed;
  std::optional<Repo_info> repo;
  std::string error;
};

// Runs the two rev-parse queries as one sequence. The always-on git
// environment (terminal prompt off, optional locks off) is applied by
// git::run itself.
Discovery discover_repo(const std::filesystem::path &workspace_root,
                        std::stop_token stop) {
  Discovery discovery;
  const Command_result top =
      run(workspace_root, {"rev-parse", "--show-toplevel"}, k_status_timeout,
          stop);
  if (top.cancelled || stop.stop_requested())
    return discovery; // cancelled: the task marks the slot cancelled
  if (!top.ok()) {
    if (!top.spawn_failed && !top.timed_out && is_not_a_repository(top)) {
      discovery.kind = Discovery_kind::no_repo;
      return discovery;
    }
    discovery.error =
        top.err.empty() ? "rev-parse --show-toplevel failed" : top.err;
    return discovery;
  }

  const Command_result git_dir =
      run(workspace_root, {"rev-parse", "--absolute-git-dir"},
          k_status_timeout, stop);
  if (git_dir.cancelled || stop.stop_requested())
    return discovery;
  if (!git_dir.ok()) {
    discovery.error =
        git_dir.err.empty() ? "rev-parse --absolute-git-dir failed"
                            : git_dir.err;
    return discovery;
  }

  std::string root = trim_line(top.out);
  std::string dir = trim_line(git_dir.out);
  if (root.empty() || dir.empty()) {
    discovery.error = "rev-parse returned an empty path";
    return discovery;
  }
  discovery.kind = Discovery_kind::found;
  // git prints paths as UTF-8; the narrow path constructor would decode
  // them through the ANSI code page on Windows.
  discovery.repo = Repo_info{platform::path_from_utf8(root),
                             platform::path_from_utf8(dir)};
  return discovery;
}

// The four list argvs, each pinned to the byte layout its parser records.
const std::vector<std::string> &branch_list_argv() {
  static const std::vector<std::string> argv{
      "branch", "--sort=refname", "-a",
      "--format=%(refname)%00%(refname:short)%00%(HEAD)%00%(upstream:short)"
      "%00%(objectname)"};
  return argv;
}

const std::vector<std::string> &remote_list_argv() {
  static const std::vector<std::string> argv{"remote", "-v"};
  return argv;
}

const std::vector<std::string> &stash_list_argv() {
  static const std::vector<std::string> argv{
      "stash", "list", "-z", "--format=%gd%x00%gs%x00%ci"};
  return argv;
}

const std::vector<std::string> &tag_list_argv() {
  static const std::vector<std::string> argv{
      "tag", "--list", "--sort=refname",
      "--format=%(refname:short)%00%(objectname:short)"};
  return argv;
}

// The worktree listing, first choice -z. A git too old for -z answers 129;
// the caller then retries with the line framing the same parser accepts.
const std::vector<std::string> &worktree_list_argv() {
  static const std::vector<std::string> argv{"worktree", "list", "--porcelain",
                                             "-z"};
  return argv;
}

const std::vector<std::string> &worktree_list_lines_argv() {
  static const std::vector<std::string> argv{"worktree", "list", "--porcelain"};
  return argv;
}

// A worktree path that is safe as a positional argument: absolute, no
// ASCII control (a NUL cannot ride an argv entry), never a leading '-'
// (which would read as an option even though it follows "--").
bool valid_worktree_path(const std::filesystem::path &path) {
  if (!path.is_absolute())
    return false;
  std::string text;
  try {
    text = platform::path_to_utf8(path);
  } catch (const std::exception &) {
    return false;
  }
  if (text.empty() || text.front() == '-')
    return false;
  for (const char c : text) {
    const unsigned char byte = static_cast<unsigned char>(c);
    if (byte < 0x20 || byte == 0x7f)
      return false;
  }
  return true;
}

// The listing plus the per-record rebase recovery and current-root mark,
// without the dirty/unpushed enrichment: the write pre-flight needs the
// branch and path facts but must not pay for a status/log per worktree.
struct Collected_worktrees {
  bool cancelled = false;
  bool no_repo = false;
  bool failed = false;
  std::string error;
  std::optional<std::vector<Worktree_info>> entries;
};

// An in-progress rebase detaches the worktree's HEAD, so the porcelain list
// reports no branch. The operation markers under the worktree's git dir
// still name the branch being rebased; both backends are read. A failure
// leaves the branch empty and never fails the listing.
void recover_rebase_branch(Worktree_info &entry, const std::stop_token &stop,
                           bool &cancelled) {
  const Command_result dir_result = run(
      entry.path, {"rev-parse", "--absolute-git-dir"}, k_worktree_timeout, stop);
  if (stop.stop_requested() || dir_result.cancelled) {
    cancelled = true;
    return;
  }
  if (!dir_result.ok())
    return;
  const std::string dir = trim_line(dir_result.out);
  if (dir.empty())
    return;

  const std::filesystem::path git_dir = platform::path_from_utf8(dir);
  std::optional<std::string> head =
      read_marker(git_dir / "rebase-merge" / "head-name");
  if (!head)
    head = read_marker(git_dir / "rebase-apply" / "head-name");
  if (!head)
    return;
  const std::string name = trim_line(std::move(*head));
  constexpr std::string_view prefix = "refs/heads/";
  if (name.starts_with(prefix))
    entry.branch = name.substr(prefix.size());
}

Collected_worktrees collect_worktrees(const std::filesystem::path &root,
                                      const std::stop_token &stop) {
  Collected_worktrees out;
  Command_result result =
      run(root, worktree_list_argv(), k_worktree_timeout, stop);
  bool cancelled = stop.stop_requested() || result.cancelled;
  if (!cancelled && !result.ok() && !result.spawn_failed && !result.timed_out &&
      result.exit_code == 129) {
    // An old git lacks --porcelain -z; the line framing is the same data.
    result = run(root, worktree_list_lines_argv(), k_worktree_timeout, stop);
    cancelled = stop.stop_requested() || result.cancelled;
  }
  if (cancelled) {
    out.cancelled = true;
    return out;
  }
  if (result.output_truncated) {
    out.failed = true;
    out.error = "git worktree output truncated";
    return out;
  }
  if (!result.ok() && !result.spawn_failed && !result.timed_out &&
      result.exit_code == 128 && is_not_a_repository(result)) {
    out.no_repo = true;
    return out;
  }
  if (!result.ok()) {
    out.failed = true;
    out.error = result.err.empty() ? "git worktree failed" : result.err;
    return out;
  }

  Worktrees_result parsed = parse_worktrees(result.out);
  if (!parsed.ok()) {
    out.failed = true;
    out.error = std::move(parsed.error);
    return out;
  }
  std::vector<Worktree_info> entries = std::move(*parsed.entries);
  const std::filesystem::path current = canonical_worktree_path(root);
  for (Worktree_info &entry : entries) {
    entry.is_current =
        path_is_within(current, canonical_worktree_path(entry.path));
    if (entry.is_prunable || !entry.branch.empty())
      continue;
    if (stop.stop_requested()) {
      out.cancelled = true;
      return out;
    }
    recover_rebase_branch(entry, stop, out.cancelled);
    if (out.cancelled)
      return out;
  }
  out.entries = std::move(entries);
  return out;
}

// Per-record enrichment. A failed probe means "not dirty"/"nothing
// unpushed", never a failed listing; a stop between steps aborts.
void enrich_worktrees(std::vector<Worktree_info> &entries,
                      const std::stop_token &stop, bool &cancelled) {
  for (Worktree_info &entry : entries) {
    if (stop.stop_requested()) {
      cancelled = true;
      return;
    }
    if (entry.is_prunable)
      continue;

    const Command_result status =
        run(entry.path, {"status", "--porcelain"}, k_status_timeout, stop);
    if (stop.stop_requested() || status.cancelled) {
      cancelled = true;
      return;
    }
    entry.is_dirty = status.ok() && !status.out.empty();

    if (entry.branch.empty())
      continue;
    if (stop.stop_requested()) {
      cancelled = true;
      return;
    }
    // The branch expression, not a bare @{u}: after a rebase the worktree's
    // HEAD is detached, so @{u} would resolve for the wrong HEAD.
    const std::string range = entry.branch + "@{u}.." + entry.branch;
    const Command_result log = run(
        entry.path, {"log", "--format=%H", "-n", "1", range},
        k_status_timeout, stop);
    if (stop.stop_requested() || log.cancelled) {
      cancelled = true;
      return;
    }
    entry.has_unpushed = log.ok() && !log.out.empty();
  }
}

// One outcome for every list worker: truncation loses the whole read, an
// exit-128 non-repository phrase is "no repository", any other non-zero is a
// failure carrying stderr, and only an ok read reaches the parser. The slot
// is settled only at the end, under its mutex.
template <typename Slot, typename Parse>
void settle_list(Slot &slot, const Command_result &result,
                 const std::stop_token &stop, std::string_view label,
                 Parse parse) {
  const bool cancelled = stop.stop_requested() || result.cancelled;
  bool no_repo = false;
  bool failed = false;
  std::string error;
  decltype(slot.entries) entries;
  if (!cancelled) {
    if (result.output_truncated) {
      // A prefix cut mid-record would parse as a smaller, silently wrong
      // list; keep the caller's last good value instead.
      failed = true;
      error = "git " + std::string(label) + " output truncated";
    } else if (!result.ok() && !result.spawn_failed && !result.timed_out &&
               result.exit_code == 128 && is_not_a_repository(result)) {
      no_repo = true;
    } else if (!result.ok()) {
      failed = true;
      error = result.err.empty() ? "git " + std::string(label) + " failed"
                                 : result.err;
    } else {
      auto parsed = parse(result.out);
      if (!parsed.ok()) {
        failed = true;
        error = std::move(parsed.error);
      } else {
        entries = std::move(parsed.entries);
      }
    }
  }

  std::lock_guard lock(slot.mutex);
  slot.cancelled = cancelled;
  slot.no_repo = no_repo;
  slot.failed = failed;
  slot.error = std::move(error);
  slot.entries = std::move(entries);
  slot.done = true;
}

// A name that becomes a positional branch/tag/remote argument: non-empty, no
// NUL, no leading '-' (which would read as an option) and no ASCII control.
bool valid_name(std::string_view text) {
  if (text.empty() || text.front() == '-')
    return false;
  for (const char c : text) {
    const unsigned char byte = static_cast<unsigned char>(c);
    if (c == '\0' || byte < 0x20 || byte == 0x7f)
      return false;
  }
  return true;
}

// A URL is passed after "--" as the last positional argument, so spaces are
// fine; only an empty value, a NUL or a leading '-' (an option) is rejected.
bool valid_url(std::string_view text) {
  // Control bytes are rejected: a newline in a URL is accepted by
  // `git remote add`, but then `git remote -v` splits the record and every
  // later remote-list read fails until the remote is removed out-of-band.
  if (text.empty() || text.front() == '-')
    return false;
  for (const char c : text) {
    const unsigned char byte = static_cast<unsigned char>(c);
    if (byte < 0x20 || byte == 0x7f)
      return false; // NUL, newline, tab, DEL
  }
  return true;
}

// A stash message is the value of -m, so a leading '-' is safe; only an
// embedded NUL (which an argv entry cannot carry) is rejected.
bool valid_message(std::string_view text) {
  return text.find('\0') == std::string_view::npos;
}

// A worktree lock reason is stored by git and re-emitted by `worktree list`.
// Reject the bytes git would have to C-quote in its line framing (quotes,
// backslashes, control characters) so editor-set reasons always round-trip.
bool valid_lock_reason(std::string_view text) {
  for (const char c : text) {
    const unsigned char byte = static_cast<unsigned char>(c);
    if (byte < 0x20 || byte == 0x7f || c == '"' || c == '\\')
      return false;
  }
  return true;
}

std::string stash_ref(std::size_t index) {
  return "stash@{" + std::to_string(index) + "}";
}

// A stash reference is exactly stash@{<digits>}: a ref expression, an
// option or an empty string is rejected before a process starts, so a
// caller-supplied value can never become an option. The digit bound is
// defense only (no repository has a billion stashes).
bool valid_stash_ref(std::string_view ref) {
  constexpr std::string_view prefix = "stash@{";
  if (ref.size() <= prefix.size() + 1)
    return false;
  if (ref.substr(0, prefix.size()) != prefix)
    return false;
  if (ref.back() != '}')
    return false;
  const std::string_view digits =
      ref.substr(prefix.size(), ref.size() - prefix.size() - 1);
  if (digits.empty() || digits.size() > 20)
    return false;
  for (const char c : digits)
    if (c < '0' || c > '9')
      return false;
  return true;
}

// A NUL-terminated record list as emitted by the -z reads. A trailing NUL
// leaves no extra empty token (the loop stops at the end of the input).
std::vector<std::string> split_nul_tokens(std::string_view raw) {
  std::vector<std::string> out;
  std::size_t start = 0;
  while (start < raw.size()) {
    const std::size_t at = raw.find('\0', start);
    if (at == std::string_view::npos) {
      out.emplace_back(raw.substr(start));
      break;
    }
    out.emplace_back(raw.substr(start, at - start));
    start = at + 1;
  }
  return out;
}

struct Path_list {
  bool ok = false;
  std::vector<std::string> paths;
  std::string error;
};

// `git diff --name-status -z`: `<status>\0<path>\0` per record, with a
// rename/copy carrying `<R###|C###>\0<old>\0<new>\0`. Both rename sides are
// at risk for an overwrite.
Path_list parse_name_status(std::string_view raw) {
  Path_list out;
  const std::vector<std::string> tokens = split_nul_tokens(raw);
  std::size_t i = 0;
  while (i < tokens.size()) {
    if (tokens[i].empty()) { // a trailing NUL's artefact
      ++i;
      continue;
    }
    const std::string &status = tokens[i];
    const char kind = status.front();
    const bool pair = kind == 'R' || kind == 'C';
    const std::size_t needed = pair ? 2 : 1;
    if (i + needed >= tokens.size()) {
      out.error = "malformed git diff --name-status output";
      return out;
    }
    if (pair) {
      if (tokens[i + 1].empty() || tokens[i + 2].empty()) {
        out.error = "malformed rename record in git diff --name-status";
        return out;
      }
      out.paths.push_back(tokens[i + 1]); // source
      out.paths.push_back(tokens[i + 2]); // destination
    } else {
      if (tokens[i + 1].empty()) {
        out.error = "malformed path in git diff --name-status";
        return out;
      }
      out.paths.push_back(tokens[i + 1]);
    }
    i += needed + 1;
  }
  out.ok = true;
  return out;
}

// `git ls-tree -r -z --name-only`: one path token per record.
Path_list parse_name_list(std::string_view raw) {
  Path_list out;
  out.ok = true;
  for (std::string &path : split_nul_tokens(raw))
    if (!path.empty())
      out.paths.push_back(std::move(path));
  return out;
}

// One outcome for the probe's read commands: the shared "no repository"
// phrases, truncation and cancellation rules, with the generic failure text.
enum class Probe_state { ok, cancelled, no_repo, failed };

struct Probe_outcome {
  Probe_state state = Probe_state::failed;
  std::string error;
};

Probe_outcome interpret_probe(const Command_result &result,
                              const std::stop_token &stop,
                              std::string_view label, bool diff_phrases) {
  Probe_outcome out;
  if (stop.stop_requested() || result.cancelled) {
    out.state = Probe_state::cancelled;
    return out;
  }
  if (result.output_truncated) {
    out.error = "git " + std::string(label) + " output truncated";
    return out;
  }
  if (result.ok()) {
    out.state = Probe_state::ok;
    return out;
  }
  if (!result.spawn_failed && !result.timed_out &&
      result.exit_code == 128 && is_not_a_repository(result)) {
    out.state = Probe_state::no_repo;
    return out;
  }
  if (diff_phrases && is_diff_outside_repo(result)) {
    out.state = Probe_state::no_repo;
    return out;
  }
  out.error = result.timed_out
                  ? "git command timed out"
                  : (result.err.empty() ? "git " + std::string(label) + " failed"
                                        : result.err);
  return out;
}

// A synchronously rejected write still returns a settleable slot (id 0) so
// the caller's poll path is uniform with a submitted job.
Git_request rejected_git(std::string error) {
  auto slot = std::make_shared<Git_slot>();
  std::lock_guard lock(slot->mutex);
  slot->failed = true;
  slot->error = std::move(error);
  slot->done = true;
  return Git_request{0, std::move(slot)};
}

} // namespace

struct Client::Impl {
  // Written by the worker task, read by poll() on the main thread.
  struct Slot {
    std::mutex mutex;
    bool done = false;
    bool cancelled = false;
    bool hard_failure = false; // transient: keep the installed repo
    std::optional<Repo_info> repo; // nullopt = not a repository
  };

  struct Pending {
    std::uint64_t id = 0;
    std::uint64_t generation = 0;
    std::shared_ptr<Slot> slot;
  };

  // Main-thread state: pending results, the installed repo and the
  // generation that guards stale completions.
  std::vector<Pending> pending;
  std::optional<Repo_info> current;
  std::uint64_t generation = 0;
  std::uint64_t last_id = 0;
  bool shutting_down = false;
  // Main-thread policy read at submission time and captured by the worker, so
  // no lock is needed: the worker never touches this member.
  Untracked_mode untracked_mode = Untracked_mode::normal;
  bool history_all = false;

  // Log gate for failed discoveries: a workspace that stays outside any
  // repository must not write a line per poll tick. Lives before the
  // executor so a task still logging during the join sees it alive.
  std::mutex log_mutex;
  std::optional<std::chrono::steady_clock::time_point> last_failure_log;
  std::optional<std::chrono::steady_clock::time_point> last_queue_log;
  // Emitted queue-depth warnings; read by the test seam. Main-thread only,
  // like the poll() that the warning is emitted from.
  std::size_t queue_warnings = 0;

  // Every editor session directory this client created and that has not
  // settled yet. A session forgets its directory when it settles (the
  // cleanup runs before the publish); whatever is still recorded when the
  // client dies is swept here, so an unsettled session cannot outlive the
  // process that owns it. Declared BEFORE the executor on purpose:
  // destruction is reverse order, so both lanes are joined — and a
  // finishing task can still record or forget — before this runs.
  struct Session_dirs {
    std::mutex mutex;
    std::vector<std::filesystem::path> dirs;

    void add(const std::filesystem::path &dir) {
      if (dir.empty())
        return;
      std::lock_guard lock(mutex);
      dirs.push_back(dir);
    }

    void forget(const std::filesystem::path &dir) {
      std::lock_guard lock(mutex);
      std::erase(dirs, dir);
    }

    ~Session_dirs() {
      // No worker is alive any more: the executor joined first.
      for (const std::filesystem::path &dir : dirs)
        editor_detail::remove_dir_quiet(dir);
    }
  };
  Session_dirs session_dirs;

  // Declared last: its destructor requests stop and joins both workers
  // before the state above (which a finishing task may still touch) is
  // destroyed.
  Executor executor;

  void note_failure(std::string_view message) {
    std::lock_guard lock(log_mutex);
    const auto now = std::chrono::steady_clock::now();
    if (last_failure_log && now - *last_failure_log < std::chrono::seconds(5))
      return; // rate limit: one line per five seconds at most
    last_failure_log = now;
    log_.warning("git discovery failed: {}", message);
  }

  // Same gate as note_failure, its own stamp: a lane that stays backed up
  // must not write a line per poll tick, and a discovery failure must not
  // swallow the depth warning (or the other way round). The one stamp is
  // shared by the two lanes, so a double-lane backup is still one line.
  void note_queue_depth(Lane lane, std::size_t depth) {
    std::lock_guard lock(log_mutex);
    const auto now = std::chrono::steady_clock::now();
    if (last_queue_log && now - *last_queue_log < std::chrono::seconds(5))
      return; // rate limit: one line per five seconds at most
    last_queue_log = now;
    ++queue_warnings;
    log_.warning("git {} lane queue depth is {}",
                 lane == Lane::network ? "network" : "local", depth);
  }
};

Client::Client() : impl_(std::make_unique<Impl>()) {
  // Sessions left behind by a crashed editor are useless and unbounded;
  // reaping them is cheap and must never affect startup.
  sweep_stale_editor_dirs();
}
Client::~Client() = default;

void Client::discover(std::filesystem::path workspace_root) {
  if (impl_->shutting_down)
    return;

  const std::uint64_t generation = ++impl_->generation;
  auto slot = std::make_shared<Impl::Slot>();
  Impl *impl = impl_.get();
  impl_->last_id = impl_->executor.submit_task(
      Lane::local, [impl, slot, root = std::move(workspace_root)](
                       std::stop_token stop) {
        {
          // A cancel() before the task started skips the git processes
          // entirely; the slot still settles so poll() can reap it.
          std::lock_guard lock(slot->mutex);
          if (slot->cancelled) {
            slot->done = true;
            return;
          }
        }

        Discovery discovery = discover_repo(root, stop);
        const bool stopped = stop.stop_requested();
        if (!stopped && discovery.kind == Discovery_kind::failed)
          impl->note_failure(discovery.error);

        std::lock_guard lock(slot->mutex);
        if (stopped) {
          slot->cancelled = true;
        } else if (discovery.kind == Discovery_kind::failed) {
          slot->hard_failure = true;
        } else {
          slot->repo = std::move(discovery.repo);
        }
        slot->done = true;
      });
  impl_->pending.push_back(
      Impl::Pending{impl_->last_id, generation, std::move(slot)});
}

void Client::set_untracked_mode(Untracked_mode mode) {
  impl_->untracked_mode = mode;
}

Untracked_mode Client::untracked_mode() const { return impl_->untracked_mode; }

void Client::set_history_all(bool all) { impl_->history_all = all; }

bool Client::history_all() const { return impl_->history_all; }

Status_request Client::request_status(std::filesystem::path repo_root) {
  if (impl_->shutting_down)
    return {};

  auto slot = std::make_shared<Status_slot>();
  const Untracked_mode mode = impl_->untracked_mode;
  const std::uint64_t id = impl_->executor.submit_task(
      Lane::local, [slot, root = std::move(repo_root),
                    mode](std::stop_token stop) {
        // Only the slot, the root and the captured mode are read: the worker
        // never reaches back into the client or the cache that owns the
        // policy.
        {
          // A rebind may cancel this job before the lane starts it; skip the
          // git process entirely and settle the slot so the owner can reap.
          std::lock_guard lock(slot->mutex);
          if (slot->cancelled) {
            slot->done = true;
            return;
          }
        }
        const Command_result result =
            run(root, status_argv(mode), k_status_timeout, stop);
        Status_outcome outcome = interpret_status(result, stop);

        std::lock_guard lock(slot->mutex);
        slot->cancelled = outcome.cancelled;
        slot->no_repo = outcome.no_repo;
        slot->failed = outcome.failed;
        slot->error = std::move(outcome.error);
        slot->status = std::move(outcome.status);
        slot->done = true;
      });
  return Status_request{id, std::move(slot)};
}

Merge_request Client::request_merge_state(std::filesystem::path repo_root) {
  if (impl_->shutting_down)
    return {};

  auto slot = std::make_shared<Merge_slot>();
  const std::uint64_t id = impl_->executor.submit_task(
      Lane::local, [slot, root = std::move(repo_root)](std::stop_token stop) {
        // Only the slot and the root are read: the worker never reaches back
        // into the client or the cache that owns the policy.
        {
          std::lock_guard lock(slot->mutex);
          if (slot->cancelled) {
            slot->done = true;
            return;
          }
        }

        const Command_result git_dir_result = run(
            root, {"rev-parse", "--absolute-git-dir"}, k_status_timeout, stop);
        bool cancelled = stop.stop_requested() || git_dir_result.cancelled;
        bool no_repo = false;
        bool failed = false;
        std::string error;
        std::optional<Merge_state> state;
        std::filesystem::path git_dir;
        if (!cancelled) {
          if (git_dir_result.output_truncated) {
            failed = true;
            error = "git rev-parse output truncated";
          } else if (!git_dir_result.ok() && !git_dir_result.spawn_failed &&
                     !git_dir_result.timed_out &&
                     git_dir_result.exit_code == 128 &&
                     is_not_a_repository(git_dir_result)) {
            no_repo = true;
          } else if (!git_dir_result.ok()) {
            failed = true;
            error = git_dir_result.err.empty()
                        ? "git rev-parse --absolute-git-dir failed"
                        : git_dir_result.err;
          } else {
            const std::string dir = trim_line(git_dir_result.out);
            if (dir.empty()) {
              failed = true;
              error = "rev-parse returned an empty git dir";
            } else {
              git_dir = platform::path_from_utf8(dir);
            }
          }
        }

        if (!cancelled && !no_repo && !failed) {
          // Operation markers only name the operation; they do NOT gate the
          // status run. Unmerged index rows exist without any marker after
          // `git revert`, `stash pop`, `apply --3way` or `checkout -m`, and
          // this seam is what tells the Merge view the index is conflicted.
          Merge_state merge;
          const std::optional<std::string> merge_head =
              read_marker(git_dir / "MERGE_HEAD");
          if (merge_head) {
            std::string oid = trim_line(*merge_head);
            // An octopus merge lists several oids; keep the first.
            const std::size_t newline = oid.find_first_of("\r\n");
            if (newline != std::string::npos)
              oid.resize(newline);
            if (!oid.empty()) {
              merge.in_merge = true;
              merge.merge_head = std::move(oid);
            }
          }
          std::error_code ec;
          merge.rebasing =
              std::filesystem::is_directory(git_dir / "rebase-merge", ec) ||
              std::filesystem::is_directory(git_dir / "rebase-apply", ec);
          std::error_code exists_ec;
          merge.cherry_picking =
              std::filesystem::exists(git_dir / "CHERRY_PICK_HEAD", exists_ec);
          merge.reverting =
              std::filesystem::exists(git_dir / "REVERT_HEAD", exists_ec);

          // The merge view reads only the unmerged rows, so -uall buys
          // nothing here while a large repository could hit the 8 MiB cap or
          // the timeout and turn conflict detection into `failed`. Pin normal;
          // only request_status and request_would_overwrite follow the
          // configured mode.
          const Command_result status_result =
              run(root, status_argv(Untracked_mode::normal), k_status_timeout,
                  stop);
          Status_outcome outcome = interpret_status(status_result, stop);
          cancelled = outcome.cancelled;
          if (!cancelled) {
            if (outcome.no_repo) {
              no_repo = true;
            } else if (outcome.failed) {
              failed = true;
              error = std::move(outcome.error);
            } else {
              for (const File_status &file : outcome.status->files) {
                if (!file.unmerged)
                  continue;
                Conflict_file conflict;
                conflict.path = file.path;
                conflict.code.push_back(file.raw_x);
                conflict.code.push_back(file.raw_y);
                merge.conflicts.push_back(std::move(conflict));
              }
              state = std::move(merge);
            }
          }
        }

        if (!cancelled && !no_repo && !failed && state &&
            !state->conflicts.empty()) {
          // One unmerged listing fills the stage presence for every conflict.
          const Command_result stages_result =
              run(root, {"ls-files", "-u", "-z"}, k_status_timeout, stop);
          cancelled = stop.stop_requested() || stages_result.cancelled;
          if (!cancelled) {
            if (stages_result.output_truncated) {
              failed = true;
              error = "git ls-files output truncated";
            } else if (!stages_result.ok()) {
              failed = true;
              error = stages_result.err.empty() ? "git ls-files failed"
                                                : stages_result.err;
            } else {
              Unmerged_stages_result stages =
                  parse_unmerged_stages(stages_result.out);
              if (!stages.ok()) {
                failed = true;
                error = std::move(stages.error);
              } else {
                apply_stage_presence(state->conflicts, *stages.entries);
              }
            }
          }
        }

        if (cancelled || failed)
          state.reset();

        std::lock_guard lock(slot->mutex);
        slot->cancelled = cancelled;
        slot->no_repo = no_repo;
        slot->failed = failed;
        slot->error = std::move(error);
        slot->state = std::move(state);
        slot->done = true;
      });
  return Merge_request{id, std::move(slot)};
}

Stage_request Client::request_stage_blob(std::filesystem::path repo_root,
                                         std::string path, int stage) {
  if (impl_->shutting_down)
    return {};

  auto slot = std::make_shared<Stage_slot>();
  const auto settle_failed = [&slot](std::string error) {
    std::lock_guard lock(slot->mutex);
    slot->failed = true;
    slot->error = std::move(error);
    slot->done = true;
    return Stage_request{0, std::move(slot)};
  };
  // Reject a bad stage or path before any process starts; a NUL inside the
  // path cannot be expressed in an argv entry.
  if (stage < 1 || stage > 3)
    return settle_failed("invalid stage");
  if (path.empty() || path.find('\0') != std::string::npos)
    return settle_failed("invalid path");

  const std::string spec = ":" + std::to_string(stage) + ":" + std::move(path);
  const std::uint64_t id = impl_->executor.submit_task(
      Lane::local, [slot, root = std::move(repo_root),
                    spec = std::move(spec)](std::stop_token stop) {
        {
          std::lock_guard lock(slot->mutex);
          if (slot->cancelled) {
            slot->done = true;
            return;
          }
        }

        const Command_result result =
            run(root, {"cat-file", "blob", spec}, k_local_timeout, stop);
        bool cancelled = stop.stop_requested() || result.cancelled;
        bool no_repo = false;
        bool failed = false;
        std::string error;
        std::optional<std::string> text;
        if (!cancelled) {
          if (result.output_truncated) {
            // A cut blob is unusable; the caller keeps its last good text.
            failed = true;
            error = "git cat-file output truncated";
          } else if (result.ok()) {
            text = std::move(result.out); // may be empty, still present
          } else if (result.spawn_failed || result.timed_out) {
            failed = true;
            error = result.err.empty() ? "git cat-file failed" : result.err;
          } else if (result.exit_code == 128 && is_not_a_repository(result)) {
            no_repo = true;
          } else {
            // A non-zero blob read may just mean the stage is absent (a
            // deleted side). Confirm with -e: a clean "exists" answer means
            // the stage vanished between the two reads; another non-zero is
            // an absent stage, not a failure. Exit codes only, never stderr.
            const Command_result confirm =
                run(root, {"cat-file", "-e", spec}, k_local_timeout, stop);
            cancelled = stop.stop_requested() || confirm.cancelled;
            if (!cancelled) {
              if (confirm.spawn_failed || confirm.timed_out) {
                failed = true;
                error =
                    confirm.err.empty() ? "git cat-file failed" : confirm.err;
              } else if (confirm.ok()) {
                failed = true;
                error = "stage disappeared during read";
              }
              // A non-zero confirm is an absent stage: an ok slot, no text.
            }
          }
        }

        std::lock_guard lock(slot->mutex);
        slot->cancelled = cancelled;
        slot->no_repo = no_repo;
        slot->failed = failed;
        slot->error = std::move(error);
        slot->text = std::move(text);
        slot->done = true;
      });
  return Stage_request{id, std::move(slot)};
}

Blob_request Client::request_index_blob(std::filesystem::path repo_root,
                                        std::string path) {
  if (impl_->shutting_down)
    return {};

  auto slot = std::make_shared<Blob_slot>();
  const auto settle_failed = [&slot](std::string error) {
    std::lock_guard lock(slot->mutex);
    slot->failed = true;
    slot->error = std::move(error);
    slot->done = true;
    return Blob_request{0, std::move(slot)};
  };
  // The index spec is a repository-relative path: an absolute or control-byte
  // path (and a NUL, which argv cannot carry) never reaches git.
  if (path.empty())
    return settle_failed("invalid path");
  if (path.front() == '/')
    return settle_failed("invalid path");
  // A Windows drive-absolute spelling is not a repository-relative path
  // (POSIX keeps ':' legal in names, so only the drive pattern is refused).
  if (path.size() >= 3 && ((path[0] >= 'A' && path[0] <= 'Z') ||
                           (path[0] >= 'a' && path[0] <= 'z')) &&
      path[1] == ':' && (path[2] == '/' || path[2] == '\\'))
    return settle_failed("invalid path");
  // `:<path>` treats a leading ':' or a leading "<digit>:" as git revision
  // syntax (stage selection), not as part of the filename.
  if (path.front() == ':')
    return settle_failed("invalid path");
  if (path.size() >= 2 && path[0] >= '0' && path[0] <= '9' && path[1] == ':')
    return settle_failed("invalid path");
  for (const unsigned char c : path)
    if (c < 0x20 || c == 0x7f)
      return settle_failed("invalid path");

  const std::string spec = ":" + std::move(path);
  const std::uint64_t id = impl_->executor.submit_task(
      Lane::local, [slot, root = std::move(repo_root),
                    spec = std::move(spec)](std::stop_token stop) {
        {
          std::lock_guard lock(slot->mutex);
          if (slot->cancelled) {
            slot->done = true;
            return;
          }
        }

        const Command_result result =
            run(root, {"show", spec}, k_local_timeout, stop);
        const bool cancelled = stop.stop_requested() || result.cancelled;
        bool no_repo = false;
        bool failed = false;
        std::string error;
        std::string out;
        if (!cancelled) {
          if (result.output_truncated) {
            // A cut blob is unusable; the caller falls back to the disk diff.
            failed = true;
            error = "git show output truncated";
          } else if (result.exit_code == 128 && is_not_a_repository(result)) {
            no_repo = true;
          } else if (!result.ok()) {
            failed = true;
            error = result.err.empty() ? "git show failed" : result.err;
          } else {
            out = std::move(result.out); // may be empty (an empty blob)
          }
        }

        std::lock_guard lock(slot->mutex);
        slot->cancelled = cancelled;
        slot->no_repo = no_repo;
        slot->failed = failed;
        slot->error = std::move(error);
        slot->out = std::move(out);
        slot->err = result.err;
        slot->exit_code = result.exit_code;
        slot->done = true;
      });
  return Blob_request{id, std::move(slot)};
}

Log_request Client::request_log(std::filesystem::path repo_root,
                                std::size_t offset, std::size_t limit) {
  if (impl_->shutting_down)
    return {};

  if (limit > k_max_log_limit)
    limit = k_max_log_limit;

  auto slot = std::make_shared<Log_slot>();
  if (limit == 0) {
    // Nothing to fetch: settle an empty page synchronously so the cache
    // still reaps it, without starting a git process.
    std::lock_guard lock(slot->mutex);
    slot->page = Log_page{{}, offset, 0, false};
    slot->done = true;
    return Log_request{0, std::move(slot)};
  }

  const std::uint64_t id = impl_->executor.submit_task(
      Lane::local, [slot, root = std::move(repo_root), offset, limit,
                    all_refs = impl_->history_all](std::stop_token stop) {
        // A cache rebind may cancel this before the lane starts it: skip
        // the git process and still settle the slot so the owner can reap.
        {
          std::lock_guard lock(slot->mutex);
          if (slot->cancelled) {
            slot->done = true;
            return;
          }
        }

        // One row past the page tells us whether another page exists.
        std::vector<std::string> argv{"log"};
        if (all_refs) {
          // The explicit three flags stop at refs/heads, refs/remotes and
          // refs/tags: unlike `--all`, refs/stash, refs/notes, refs/replace
          // and refs/bisect WIP never enter History. HEAD is named so a
          // detached checkout keeps its own commits (the flags omit it).
          argv.insert(argv.end(),
                      {"HEAD", "--branches", "--remotes", "--tags"});
        }
        argv.insert(argv.end(),
                    {k_log_format, "-z", "-n", std::to_string(limit + 1),
                     "--skip", std::to_string(offset)});
        const Command_result result = run(root, argv, k_local_timeout, stop);

        const bool cancelled = stop.stop_requested() || result.cancelled;
        bool no_repo = false;
        bool failed = false;
        std::string error;
        std::optional<Log_page> page;
        if (!cancelled) {
          if (result.output_truncated) {
            // A cut mid-record would parse as a shorter, silently wrong
            // history; keep the last good page instead.
            failed = true;
            error = "git log output truncated";
          } else if (!result.ok() && !result.spawn_failed &&
                     !result.timed_out && result.exit_code == 128 &&
                     is_not_a_repository(result)) {
            no_repo = true;
          } else if (!result.ok() && is_unborn_head(result)) {
            page = Log_page{{}, offset, limit, false};
          } else if (!result.ok()) {
            failed = true;
            error = result.err.empty() ? "git log failed" : result.err;
          } else {
            Log_result parsed = parse_log(result.out);
            if (!parsed.ok()) {
              failed = true;
              error = parsed.error;
            } else {
              std::vector<Log_entry> entries = std::move(*parsed.entries);
              const bool has_more = entries.size() > limit;
              if (has_more)
                entries.resize(limit);
              page = Log_page{std::move(entries), offset, limit, has_more};
            }
          }
        }

        std::lock_guard lock(slot->mutex);
        slot->cancelled = cancelled;
        slot->no_repo = no_repo;
        slot->failed = failed;
        slot->error = std::move(error);
        slot->page = std::move(page);
        slot->done = true;
      });
  return Log_request{id, std::move(slot)};
}

Detail_request Client::request_show(std::filesystem::path repo_root,
                                    std::string oid) {
  if (impl_->shutting_down)
    return {};

  auto slot = std::make_shared<Detail_slot>();
  if (!is_hex_oid(oid)) {
    std::lock_guard lock(slot->mutex);
    slot->failed = true;
    slot->error = "invalid object id";
    slot->done = true;
    return Detail_request{0, std::move(slot)};
  }

  const std::uint64_t id = impl_->executor.submit_task(
      Lane::local, [slot, root = std::move(repo_root),
                    oid = std::move(oid)](std::stop_token stop) {
        {
          std::lock_guard lock(slot->mutex);
          if (slot->cancelled) {
            slot->done = true;
            return;
          }
        }

        // Two commands on one worker: the header and file list first, then
        // the patch with the header suppressed.
        const Command_result header = run(
            root,
            {"show", "--name-status", "-z", "--find-renames", k_log_format,
             oid},
            k_local_timeout, stop);
        bool cancelled = stop.stop_requested() || header.cancelled;
        bool no_repo = false;
        bool failed = false;
        std::string error;
        std::optional<Commit_detail> detail;
        if (!cancelled) {
          if (header.output_truncated) {
            failed = true;
            error = "git show output truncated";
          } else if (!header.ok() && !header.spawn_failed &&
                     !header.timed_out && header.exit_code == 128 &&
                     is_not_a_repository(header)) {
            no_repo = true;
          } else if (!header.ok()) {
            failed = true;
            error = header.err.empty() ? "git show failed" : header.err;
          }
        }

        if (!cancelled && !no_repo && !failed) {
          // The patch is display text (the file list comes from the -z
          // header above), but it gets the same pinned shape as the parsed
          // diff: UTF-8 bytes verbatim and the a//b/ prefixes even when the
          // repository sets diff.noprefix.
          const Command_result patch = run(
              root,
              {"-c", "core.quotePath=false", "show", "--no-color",
               "--no-ext-diff", "--no-textconv", "-U3", "--format=",
               "--src-prefix=a/", "--dst-prefix=b/", oid},
              k_local_timeout, stop);
          cancelled = stop.stop_requested() || patch.cancelled;
          if (!cancelled) {
            if (patch.output_truncated) {
              // A truncated patch is unusable; the caller keeps the last
              // good detail rather than showing a partial diff.
              failed = true;
              error = "git show output truncated";
            } else if (!patch.ok() && !patch.spawn_failed &&
                       !patch.timed_out && patch.exit_code == 128 &&
                       is_not_a_repository(patch)) {
              no_repo = true;
            } else if (!patch.ok()) {
              failed = true;
              error = patch.err.empty() ? "git show failed" : patch.err;
            } else {
              Show_result parsed = parse_show(header.out, patch.out);
              if (!parsed.ok()) {
                failed = true;
                error = parsed.error;
              } else {
                detail = std::move(parsed.detail);
              }
            }
          }
        }

        std::lock_guard lock(slot->mutex);
        slot->cancelled = cancelled;
        slot->no_repo = no_repo;
        slot->failed = failed;
        slot->error = std::move(error);
        slot->detail = std::move(detail);
        slot->done = true;
      });
  return Detail_request{id, std::move(slot)};
}

Diff_request Client::request_diff(std::filesystem::path repo_root,
                                  Diff_range range, std::string path,
                                  std::string a, std::string b) {
  if (impl_->shutting_down)
    return {};

  auto slot = std::make_shared<Diff_slot>();
  const auto settle_failed = [&slot](std::string error) {
    std::lock_guard lock(slot->mutex);
    slot->failed = true;
    slot->error = std::move(error);
    slot->done = true;
    return Diff_request{0, std::move(slot)};
  };

  // Pin the output shape against user config: no C-quoted paths (UTF-8
  // bytes verbatim), no external/textconv drivers, and the a//b/ prefixes
  // the parser expects even when diff.noprefix or mnemonicPrefix is set.
  std::vector<std::string> args{"-c",       "core.quotePath=false",
                                "diff",     "--no-color",
                                "--no-ext-diff", "--no-textconv",
                                "--src-prefix=a/", "--dst-prefix=b/"};
  switch (range) {
  case Diff_range::worktree_vs_index:
    break;
  case Diff_range::index_vs_head:
    args.push_back("--cached");
    break;
  case Diff_range::worktree_vs_head:
    args.push_back("HEAD");
    break;
  case Diff_range::commit_range:
    // A revision is positional, so a leading '-' would read as an option.
    if (a.empty() || b.empty() || a.front() == '-' || b.front() == '-')
      return settle_failed("invalid commit range");
    args.push_back(std::move(a));
    args.push_back(std::move(b));
    break;
  }
  args.push_back("-U3");
  args.push_back("--");
  args.push_back(std::move(path));

  const std::uint64_t id = impl_->executor.submit_task(
      Lane::local, [slot, root = std::move(repo_root),
                    args = std::move(args)](std::stop_token stop) {
        {
          // A rebind may cancel this job before the lane starts it; skip the
          // git process and still settle the slot so the owner can reap.
          std::lock_guard lock(slot->mutex);
          if (slot->cancelled) {
            slot->done = true;
            return;
          }
        }

        const Command_result result = run(root, args, k_local_timeout, stop);
        const bool cancelled = stop.stop_requested() || result.cancelled;
        bool no_repo = false;
        bool failed = false;
        std::string error;
        std::optional<File_diff> diff;
        if (!cancelled) {
          if (result.output_truncated) {
            // A prefix cut mid-hunk would parse as a smaller, wrong diff.
            failed = true;
            error = "git diff output truncated";
          } else if (is_diff_outside_repo(result)) {
            no_repo = true;
          } else if (!result.ok()) {
            failed = true;
            error = result.err.empty() ? "git diff failed" : result.err;
          } else if (!result.out.empty()) {
            Diff_result parsed = parse_unified_diff(result.out);
            if (!parsed.ok()) {
              failed = true;
              error = parsed.error;
            } else {
              diff = std::move(parsed.diff);
            }
          }
          // Empty stdout is a clean file: an ok slot with no diff.
        }

        std::lock_guard lock(slot->mutex);
        slot->cancelled = cancelled;
        slot->no_repo = no_repo;
        slot->failed = failed;
        slot->error = std::move(error);
        slot->diff = std::move(diff);
        slot->done = true;
      });
  return Diff_request{id, std::move(slot)};
}

Diff_request Client::request_diff_no_index(std::filesystem::path repo_root,
                                           std::string temp_path,
                                           std::string path) {
  if (impl_->shutting_down)
    return {};

  auto slot = std::make_shared<Diff_slot>();
  const std::uint64_t id = impl_->executor.submit_task(
      Lane::local, [slot, root = std::move(repo_root),
                    temp = std::move(temp_path),
                    path = std::move(path)](std::stop_token stop) {
        {
          std::lock_guard lock(slot->mutex);
          if (slot->cancelled) {
            slot->done = true;
            return;
          }
        }

        const Command_result result =
            run(root,
                {"-c", "core.quotePath=false", "diff", "--no-index",
                 "--no-color", "--no-ext-diff", "--no-textconv",
                 "--src-prefix=a/", "--dst-prefix=b/", "-U3", "--", temp,
                 path},
                k_local_timeout, stop);

        const bool cancelled = stop.stop_requested() || result.cancelled;
        bool failed = false;
        std::string error;
        std::optional<File_diff> diff;
        if (!cancelled) {
          if (result.output_truncated) {
            failed = true;
            error = "git diff output truncated";
          } else if (result.spawn_failed || result.timed_out) {
            failed = true;
            error = result.err.empty() ? "git diff failed" : result.err;
          } else if (result.exit_code == 0 || result.exit_code == 1) {
            if (result.exit_code == 1 && result.out.empty()) {
              // --no-index reports differences with 1, but a missing path or
              // a similar error does too; only output proves a real diff.
              failed = true;
              error =
                  result.err.empty() ? "git diff --no-index failed" : result.err;
            } else if (!result.out.empty()) {
              Diff_result parsed = parse_unified_diff(result.out);
              if (!parsed.ok()) {
                failed = true;
                error = parsed.error;
              } else {
                diff = std::move(parsed.diff);
              }
            }
          } else {
            failed = true;
            error = result.err.empty() ? "git diff --no-index failed"
                                       : result.err;
          }
        }

        std::lock_guard lock(slot->mutex);
        slot->cancelled = cancelled;
        slot->failed = failed;
        slot->error = std::move(error);
        slot->diff = std::move(diff);
        slot->done = true;
      });
  return Diff_request{id, std::move(slot)};
}

Apply_request Client::request_apply_patch(std::filesystem::path repo_root,
                                          std::string patch_text, bool cached,
                                          bool reverse) {
  if (impl_->shutting_down)
    return {};

  auto slot = std::make_shared<Apply_slot>();
  if (patch_text.empty()) {
    std::lock_guard lock(slot->mutex);
    slot->failed = true;
    slot->error = "empty patch";
    slot->done = true;
    return Apply_request{0, std::move(slot)};
  }

  const std::uint64_t id = impl_->executor.submit_task(
      Lane::local, [slot, root = std::move(repo_root),
                    patch = std::move(patch_text), cached,
                    reverse](std::stop_token stop) {
        {
          std::lock_guard lock(slot->mutex);
          if (slot->cancelled) {
            slot->done = true;
            return;
          }
        }

        bool cancelled = false;
        bool failed = false;
        std::string error;
        const std::filesystem::path cache = platform::cache_dir();
        if (cache.empty()) {
          failed = true;
          error = "no cache directory for the patch file";
        } else {
          const std::filesystem::path dir = cache / "git-patches";
          std::error_code ec;
          std::filesystem::create_directories(dir, ec);
          if (ec) {
            failed = true;
            error = "cannot create the patch directory: " + ec.message();
          } else {
            const std::filesystem::path temp = patch_temp_path(dir);
            bool written = false;
            {
              std::ofstream out(temp,
                                std::ios::binary | std::ios::trunc);
              if (out.good()) {
                out.write(patch.data(),
                          static_cast<std::streamsize>(patch.size()));
                written = out.good();
                out.close();
                written = written && out.good();
              }
            }
            if (!written) {
              failed = true;
              error = "cannot write the patch file";
              std::filesystem::remove(temp, ec);
            } else {
              std::vector<std::string> args{"apply", "--unidiff-zero"};
              if (cached)
                args.push_back("--cached");
              if (reverse)
                args.push_back("-R");
              args.push_back("--whitespace=nowarn");
              args.push_back("--");
              args.push_back(platform::path_to_utf8(temp));

              const Command_result result =
                  run(root, args, k_local_timeout, stop);
              std::filesystem::remove(temp, ec); // every path, success or not

              cancelled = stop.stop_requested() || result.cancelled;
              if (!cancelled) {
                if (result.output_truncated) {
                  failed = true;
                  error = "git apply output truncated";
                } else if (!result.ok()) {
                  failed = true;
                  error = result.err.empty() ? "git apply failed" : result.err;
                }
              }
            }
          }
        }

        std::lock_guard lock(slot->mutex);
        slot->cancelled = cancelled;
        slot->failed = failed;
        slot->error = std::move(error);
        slot->done = true;
      });
  return Apply_request{id, std::move(slot)};
}

Branch_request Client::request_branches(std::filesystem::path repo_root) {
  if (impl_->shutting_down)
    return {};

  auto slot = std::make_shared<Branch_slot>();
  const std::uint64_t id = impl_->executor.submit_task(
      Lane::local, [slot, root = std::move(repo_root)](std::stop_token stop) {
        {
          // A cancel before the lane starts skips the process and still
          // settles the slot so the owner can reap it.
          std::lock_guard lock(slot->mutex);
          if (slot->cancelled) {
            slot->done = true;
            return;
          }
        }
        const Command_result result =
            run(root, branch_list_argv(), k_status_timeout, stop);
        settle_list(*slot, result, stop, "branch", parse_branches);
      });
  return Branch_request{id, std::move(slot)};
}

Remote_request Client::request_remotes(std::filesystem::path repo_root) {
  if (impl_->shutting_down)
    return {};

  auto slot = std::make_shared<Remote_slot>();
  const std::uint64_t id = impl_->executor.submit_task(
      Lane::local, [slot, root = std::move(repo_root)](std::stop_token stop) {
        {
          std::lock_guard lock(slot->mutex);
          if (slot->cancelled) {
            slot->done = true;
            return;
          }
        }
        const Command_result result =
            run(root, remote_list_argv(), k_status_timeout, stop);
        settle_list(*slot, result, stop, "remote", parse_remotes);
      });
  return Remote_request{id, std::move(slot)};
}

Stash_request Client::request_stashes(std::filesystem::path repo_root) {
  if (impl_->shutting_down)
    return {};

  auto slot = std::make_shared<Stash_slot>();
  const std::uint64_t id = impl_->executor.submit_task(
      Lane::local, [slot, root = std::move(repo_root)](std::stop_token stop) {
        {
          std::lock_guard lock(slot->mutex);
          if (slot->cancelled) {
            slot->done = true;
            return;
          }
        }
        const Command_result result =
            run(root, stash_list_argv(), k_status_timeout, stop);
        settle_list(*slot, result, stop, "stash", parse_stashes);
      });
  return Stash_request{id, std::move(slot)};
}

Stash_patch_request Client::request_stash_patch(
    std::filesystem::path repo_root, std::string ref) {
  if (impl_->shutting_down)
    return {};

  auto slot = std::make_shared<Stash_patch_slot>();
  if (!valid_stash_ref(ref)) {
    std::lock_guard lock(slot->mutex);
    slot->failed = true;
    slot->error = "invalid stash reference";
    slot->done = true;
    return {0, std::move(slot)};
  }

  // Pin the output shape against user config exactly like request_diff: no
  // C-quoted paths, no external/textconv drivers, readable three-line
  // context and the a//b/ prefixes even when diff.noprefix is set. The
  // prefix flags are overridden through config: newer git's `stash show`
  // does not forward --src-prefix/--dst-prefix to its inner diff. The patch
  // is display text (it never reaches the patch parser). The ref is the last
  // positional and cannot start with '-'.
  std::vector<std::string> args{"-c",
                                "core.quotePath=false",
                                "-c",
                                "diff.noprefix=false",
                                "-c",
                                "diff.mnemonicPrefix=false",
                                "stash",
                                "show",
                                "-p",
                                "--no-color",
                                "--no-ext-diff",
                                "--no-textconv",
                                "-U3",
                                std::move(ref)};
  const std::uint64_t id = impl_->executor.submit_task(
      Lane::local, [slot, root = std::move(repo_root),
                    args = std::move(args)](std::stop_token stop) {
        {
          std::lock_guard lock(slot->mutex);
          if (slot->cancelled) {
            slot->done = true;
            return;
          }
        }

        const Command_result result = run(root, args, k_local_timeout, stop);
        const bool cancelled = stop.stop_requested() || result.cancelled;
        bool no_repo = false;
        bool failed = false;
        std::string error;
        std::optional<std::string> patch;
        if (!cancelled) {
          if (result.output_truncated) {
            // A prefix cut mid-hunk is not a usable patch.
            failed = true;
            error = "git stash show output truncated";
          } else if (is_diff_outside_repo(result)) {
            no_repo = true;
          } else if (!result.ok()) {
            failed = true;
            error = result.err.empty() ? "git stash show failed" : result.err;
          } else {
            patch = std::move(result.out); // an empty patch is ok
          }
        }

        std::lock_guard lock(slot->mutex);
        slot->cancelled = cancelled;
        slot->no_repo = no_repo;
        slot->failed = failed;
        slot->error = std::move(error);
        slot->patch = std::move(patch);
        slot->done = true;
      });
  return Stash_patch_request{id, std::move(slot)};
}

Tag_request Client::request_tags(std::filesystem::path repo_root) {
  if (impl_->shutting_down)
    return {};

  auto slot = std::make_shared<Tag_slot>();
  const std::uint64_t id = impl_->executor.submit_task(
      Lane::local, [slot, root = std::move(repo_root)](std::stop_token stop) {
        {
          std::lock_guard lock(slot->mutex);
          if (slot->cancelled) {
            slot->done = true;
            return;
          }
        }
        const Command_result result =
            run(root, tag_list_argv(), k_status_timeout, stop);
        settle_list(*slot, result, stop, "tag", parse_tags);
      });
  return Tag_request{id, std::move(slot)};
}

Worktree_request Client::request_worktrees(std::filesystem::path repo_root) {
  if (impl_->shutting_down)
    return {};

  auto slot = std::make_shared<Worktree_slot>();
  const std::uint64_t id = impl_->executor.submit_task(
      Lane::local, [slot, root = std::move(repo_root)](std::stop_token stop) {
        {
          std::lock_guard lock(slot->mutex);
          if (slot->cancelled) {
            slot->done = true;
            return;
          }
        }

        Collected_worktrees collected = collect_worktrees(root, stop);
        bool cancelled = collected.cancelled;
        bool no_repo = collected.no_repo;
        bool failed = collected.failed;
        std::string error = std::move(collected.error);
        std::optional<std::vector<Worktree_info>> entries;
        if (!cancelled && !no_repo && !failed) {
          entries = std::move(collected.entries);
          bool enriched_cancelled = false;
          enrich_worktrees(*entries, stop, enriched_cancelled);
          if (enriched_cancelled) {
            cancelled = true;
            entries.reset();
          }
        }

        std::lock_guard lock(slot->mutex);
        slot->cancelled = cancelled;
        slot->no_repo = no_repo;
        slot->failed = failed;
        slot->error = std::move(error);
        slot->entries = std::move(entries);
        slot->done = true;
      });
  return Worktree_request{id, std::move(slot)};
}

Git_request Client::request_would_overwrite(std::filesystem::path repo_root,
                                            std::string target,
                                            Overwrite_op op) {
  if (impl_->shutting_down)
    return {};
  if (!valid_name(target))
    return rejected_git("invalid target");

  auto slot = std::make_shared<Git_slot>();
  const Untracked_mode mode = impl_->untracked_mode;
  const std::uint64_t id = impl_->executor.submit_task(
      Lane::local, [slot, root = std::move(repo_root),
                    target = std::move(target), op,
                    mode](std::stop_token stop) {
        {
          std::lock_guard lock(slot->mutex);
          if (slot->cancelled) {
            slot->done = true;
            return;
          }
        }

        const auto settle = [&slot](bool cancelled, bool no_repo, bool failed,
                                    std::string error,
                                    const Overwrite_verdict *verdict) {
          std::lock_guard lock(slot->mutex);
          slot->cancelled = cancelled;
          slot->no_repo = no_repo;
          slot->failed = failed;
          slot->error = std::move(error);
          if (!cancelled && !no_repo && !failed && verdict != nullptr) {
            slot->exit_code = verdict->exit_code();
            slot->out = verdict->payload();
          }
          slot->done = true;
        };

        std::vector<Worktree_info> worktree_entries;
        if (op == Overwrite_op::checkout) {
          Collected_worktrees listed = collect_worktrees(root, stop);
          if (listed.cancelled) {
            settle(true, false, false, {}, nullptr);
            return;
          }
          if (listed.no_repo) {
            settle(false, true, false, {}, nullptr);
            return;
          }
          if (listed.failed) {
            settle(false, false, true, std::move(listed.error), nullptr);
            return;
          }
          worktree_entries = std::move(*listed.entries);
          // Branch identity short-circuits both ways: the branch checked out
          // here is a no-op, and one checked out elsewhere is reported before
          // any status read.
          for (const Worktree_info &entry : worktree_entries) {
            if (entry.branch != target)
              continue;
            Overwrite_verdict verdict;
            if (!entry.is_current) {
              verdict.kind = Overwrite_kind::worktree_elsewhere;
              verdict.worktree = entry.path;
            }
            settle(false, false, false, {}, &verdict);
            return;
          }
        } else {
          // A merge whose source is already an ancestor of HEAD is "Already
          // up to date" and cannot overwrite anything, dirty tree or not.
          const Command_result ancestor =
              run(root, {"merge-base", "--is-ancestor", target, "HEAD"},
                  k_local_timeout, stop);
          if (ancestor.ok()) {
            const Overwrite_verdict verdict;
            settle(false, false, false, {}, &verdict);
            return;
          }
          if (ancestor.cancelled || stop.stop_requested()) {
            settle(true, false, false, {}, nullptr);
            return;
          }
          // Exit 1 means "not an ancestor" (a real merge), not a failure.
          if (ancestor.spawn_failed || ancestor.timed_out ||
              ancestor.exit_code != 1) {
            const Probe_outcome outcome =
                interpret_probe(ancestor, stop, "merge-base", false);
            settle(outcome.state == Probe_state::cancelled,
                   outcome.state == Probe_state::no_repo,
                   outcome.state == Probe_state::failed, outcome.error,
                   nullptr);
            return;
          }
        }

        const Command_result status_result =
            run(root, status_argv(mode), k_local_timeout, stop);
        const Status_outcome status = interpret_status(status_result, stop);
        if (status.cancelled) {
          settle(true, false, false, {}, nullptr);
          return;
        }
        if (status.no_repo) {
          settle(false, true, false, {}, nullptr);
          return;
        }
        if (status.failed) {
          settle(false, false, true, status.error, nullptr);
          return;
        }

        // The local side is dirty when any staged, unstaged or unmerged row
        // exists; untracked rows ride their own set. Ignored rows never
        // count.
        bool dirty = false;
        bool untracked = false;
        for (const File_status &file : status.status->files) {
          if (file.index == Change::ignored || file.worktree == Change::ignored)
            continue;
          if (file.index == Change::untracked ||
              file.worktree == Change::untracked) {
            untracked = true;
            dirty = true;
            continue;
          }
          if (file.unmerged || file.index != Change::none ||
              file.worktree != Change::none)
            dirty = true;
        }
        if (!dirty) {
          const Overwrite_verdict verdict;
          settle(false, false, false, {}, &verdict);
          return;
        }

        // The touched set: both sides of a rename/copy, HEAD..target for a
        // checkout and HEAD...source for a merge.
        std::vector<std::string> touched_args{"diff", "--name-status", "-z"};
        if (op == Overwrite_op::checkout) {
          touched_args.push_back("HEAD");
          touched_args.push_back(target);
        } else {
          touched_args.push_back("HEAD..." + target);
        }
        touched_args.push_back("--");
        const Command_result touched_result =
            run(root, touched_args, k_local_timeout, stop);
        const Probe_outcome touched_outcome =
            interpret_probe(touched_result, stop, "diff", true);
        if (touched_outcome.state != Probe_state::ok) {
          settle(touched_outcome.state == Probe_state::cancelled,
                 touched_outcome.state == Probe_state::no_repo,
                 touched_outcome.state == Probe_state::failed,
                 touched_outcome.error, nullptr);
          return;
        }
        const Path_list touched = parse_name_status(touched_result.out);
        if (!touched.ok) {
          settle(false, false, true, touched.error, nullptr);
          return;
        }

        // Only an untracked row can collide with a path the target tracks
        // without touching it (a target change is already in `touched`).
        Path_list tracked;
        tracked.ok = true;
        if (untracked) {
          const Command_result tree_result =
              run(root, {"ls-tree", "-r", "-z", "--name-only", target},
                  k_local_timeout, stop);
          if (tree_result.output_truncated) {
            if (stop.stop_requested() || tree_result.cancelled) {
              settle(true, false, false, {}, nullptr);
              return;
            }
            // A repository too large for the shared capture cap: fail safe
            // (the user confirms a stash) rather than blocking every smart
            // operation. The collision set is the local untracked paths.
            Overwrite_verdict verdict;
            verdict.kind = Overwrite_kind::would_overwrite;
            for (const File_status &file : status.status->files)
              if (file.worktree == Change::untracked)
                verdict.paths.push_back(file.path);
            std::sort(verdict.paths.begin(), verdict.paths.end());
            verdict.paths.erase(
                std::unique(verdict.paths.begin(), verdict.paths.end()),
                verdict.paths.end());
            if (verdict.paths.size() > 50)
              verdict.paths.resize(50);
            settle(false, false, false, {}, &verdict);
            return;
          }
          const Probe_outcome tree_outcome =
              interpret_probe(tree_result, stop, "ls-tree", false);
          if (tree_outcome.state != Probe_state::ok) {
            settle(tree_outcome.state == Probe_state::cancelled,
                   tree_outcome.state == Probe_state::no_repo,
                   tree_outcome.state == Probe_state::failed,
                   tree_outcome.error, nullptr);
            return;
          }
          tracked = parse_name_list(tree_result.out);
        }

        const Overwrite_verdict verdict = evaluate_overwrite(
            *status.status, touched.paths, tracked.paths, worktree_entries,
            target, op);
        settle(false, false, false, {}, &verdict);
      });
  return Git_request{id, std::move(slot)};
}

Git_request Client::submit_runner(
    Lane lane, std::function<Command_result(std::stop_token)> run,
    Preflight preflight) {
  if (impl_->shutting_down)
    return {};

  auto slot = std::make_shared<Git_slot>();
  const std::uint64_t id = impl_->executor.submit_task(
      lane,
      [slot, run = std::move(run),
       preflight = std::move(preflight)](std::stop_token stop) {
        {
          std::lock_guard lock(slot->mutex);
          if (slot->cancelled) {
            slot->done = true;
            return;
          }
        }

        if (preflight) {
          const Preflight_result outcome = preflight(stop);
          if (stop.stop_requested() || outcome.cancelled) {
            std::lock_guard lock(slot->mutex);
            slot->cancelled = true;
            slot->done = true;
            return;
          }
          if (outcome.no_repo || outcome.failed) {
            std::lock_guard lock(slot->mutex);
            slot->no_repo = outcome.no_repo;
            slot->failed = outcome.failed;
            slot->error = outcome.error;
            slot->done = true;
            return;
          }
        }

        const Command_result result = run(stop);
        // A killed write is reported as cancelled, but the child may have
        // mutated something before the signal landed: the caller must treat a
        // cancelled write as "unknown outcome", not as "nothing happened".
        const bool cancelled = stop.stop_requested() || result.cancelled;
        bool no_repo = false;
        bool failed = false;
        std::string error;
        if (!cancelled) {
          if (result.output_truncated) {
            failed = true;
            error = "git output truncated";
          } else if (!result.ok() && !result.spawn_failed &&
                     !result.timed_out && result.exit_code == 128 &&
                     is_not_a_repository(result)) {
            no_repo = true;
          } else if (!result.ok()) {
            // Exit 1 (checkout pathspec, unmerged -d), 2 (missing remote) and
            // the 128 refusals that are not "no repository" all land here.
            failed = true;
            error = result.timed_out
                        ? "git command timed out"
                        : (result.err.empty() ? "git command failed"
                                              : result.err);
          }
        }

        std::lock_guard lock(slot->mutex);
        slot->cancelled = cancelled;
        slot->no_repo = no_repo;
        slot->failed = failed;
        slot->error = std::move(error);
        slot->out = std::move(result.out);
        slot->err = std::move(result.err);
        slot->exit_code = result.exit_code;
        slot->timed_out = result.timed_out;
        slot->done = true;
      });
  return Git_request{id, std::move(slot)};
}

Editor_request Client::submit_editor(
    Lane lane, std::function<Command_result(std::stop_token)> run,
    std::shared_ptr<Editor_slot> slot) {
  if (impl_->shutting_down)
    return {};

  const std::uint64_t id = impl_->executor.submit_task(
      lane, [impl = impl_.get(), slot,
             run = std::move(run)](std::stop_token stop) {
        {
          std::lock_guard lock(slot->mutex);
          if (slot->cancelled) {
            slot->done = true;
            return;
          }
        }

        try {
        const Command_result result = run(stop);
        const bool cancelled = stop.stop_requested() || result.cancelled;
        bool timed_out = false;
        bool failed = false;
        std::string error;
        if (!cancelled) {
          if (result.timed_out) {
            // A timed-out editor is a failure whose reason is the deadline;
            // the caller still gets the flag so it can say "timeout".
            timed_out = true;
            failed = true;
            error = "git command timed out";
          } else if (!result.ok()) {
            failed = true;
            error = result.output_truncated
                        ? "git output truncated"
                        : (result.err.empty() ? "git command failed"
                                              : result.err);
          }
          // Exit 0 with a truncated capture is still a successful edit: the
          // output is tiny and the message already round-tripped.
        }

        // Cleanup precedes the publish: the caller must never observe a
        // settled slot while its session directory is still on disk.
        std::filesystem::path dir;
        {
          std::lock_guard lock(slot->mutex);
          dir = slot->dir;
        }
        editor_detail::remove_dir_quiet(dir);
        impl->session_dirs.forget(dir);

        std::lock_guard lock(slot->mutex);
        slot->cancelled = cancelled;
        slot->timed_out = timed_out;
        slot->failed = failed;
        slot->error = std::move(error);
        slot->out = std::move(result.out);
        slot->err = std::move(result.err);
        slot->exit_code = result.exit_code;
        slot->done = true;
        } catch (...) {
          // Every outcome settles once: a throw between publishing the dir
          // and the settle must not leave callers polling forever.
          std::filesystem::path dir;
          {
            std::lock_guard lock(slot->mutex);
            dir = slot->dir;
          }
          editor_detail::remove_dir_quiet(dir);
          impl->session_dirs.forget(dir);
          std::lock_guard lock(slot->mutex);
          slot->failed = true;
          slot->error = "editor session failed unexpectedly";
          slot->done = true;
        }
      });
  return Editor_request{id, std::move(slot)};
}

Git_request Client::submit_git(std::filesystem::path root,
                               std::vector<std::string> args,
                               std::chrono::milliseconds timeout,
                               Preflight preflight) {
  // The lambda captures a COPY: argument evaluation order is unspecified,
  // so capturing `root` while also moving it into arg 1 could race the move.
  const std::filesystem::path work_root = root;
  return submit_runner(
      Lane::local,
      [work_root, args = std::move(args),
       timeout](std::stop_token stop) -> Command_result {
        return run(work_root, args, timeout, stop);
      },
      std::move(preflight));
}

Git_request Client::submit_network_git(std::filesystem::path root,
                                       std::vector<std::string> args,
                                       std::chrono::milliseconds timeout,
                                       Preflight preflight) {
  // Same copy-then-capture rule as submit_git; the only difference is the
  // lane, so a fetch/pull/push never blocks the local status/write FIFO.
  const std::filesystem::path work_root = root;
  return submit_runner(
      Lane::network,
      [work_root, args = std::move(args),
       timeout](std::stop_token stop) -> Command_result {
        return run(work_root, args, timeout, stop);
      },
      std::move(preflight));
}

Git_request Client::request_raw(std::filesystem::path repo_root,
                                std::vector<std::string> args,
                                std::chrono::milliseconds timeout) {
  if (args.empty())
    return rejected_git("empty argv");
  for (const std::string &arg : args)
    if (arg.find('\0') != std::string::npos)
      return rejected_git("argument contains a null byte");
  const std::filesystem::path work_root = repo_root;
  return submit_runner(
      Lane::local,
      [work_root, args = std::move(args),
       timeout](std::stop_token stop) -> Command_result {
        return run(work_root, args, timeout, stop);
      });
}

Git_request Client::request_shell(std::filesystem::path repo_root,
                                  std::string command_line,
                                  std::chrono::milliseconds timeout) {
  if (command_line.empty())
    return rejected_git("empty command line");
  if (command_line.find('\0') != std::string::npos)
    return rejected_git("command line contains a null byte");
  const std::filesystem::path work_root = repo_root;
  // A custom shell command may run for minutes; the network lane keeps it
  // off the local FIFO that status/ref/log/write jobs share.
  return submit_runner(
      Lane::network,
      [work_root, line = std::move(command_line),
       timeout](std::stop_token stop) -> Command_result {
        return run_shell(work_root, line, timeout, stop);
      });
}

Editor_request Client::request_editor(std::filesystem::path repo_root,
                                      std::vector<std::string> args,
                                      std::chrono::milliseconds timeout) {
  if (impl_->shutting_down)
    return {};
  if (args.empty())
    return {};
  for (const std::string &arg : args)
    if (arg.find('\0') != std::string::npos)
      return {};

  auto slot = std::make_shared<Editor_slot>();
  const std::filesystem::path work_root = repo_root;
  // The task captures its own reference: the same call also moves `slot`
  // into submit_editor, and argument evaluation order is unspecified (MSVC
  // evaluates right to left). Capturing `slot` there would then copy an
  // already-moved-from pointer and the worker would lock a null slot->mutex.
  const std::shared_ptr<Editor_slot> task_slot = slot;
  return submit_editor(
      Lane::network,
      [impl = impl_.get(), work_root, args = std::move(args), timeout,
       slot = task_slot](std::stop_token stop) -> Command_result {
        // A setup failure is reported through the runner's spawn_failed
        // path so the caller sees one settle shape for every outcome.
        Command_result setup_failure;
        setup_failure.spawn_failed = true;

        const std::filesystem::path cache = platform::cache_dir();
        if (cache.empty()) {
          setup_failure.err = "no cache directory";
          return setup_failure;
        }
        const std::filesystem::path dir = editor_detail::make_editor_dir(cache);
        if (dir.empty()) {
          setup_failure.err = "cannot create the editor session directory";
          return setup_failure;
        }
        // The client owns the directory from here on: a session that never
        // reaches the settle below (a throw before the publish, say) would
        // otherwise outlive the process. The settle forgets it again.
        impl->session_dirs.add(dir);
        if (!editor_detail::write_script(dir)) {
          editor_detail::remove_dir_quiet(dir);
          impl->session_dirs.forget(dir);
          setup_failure.err = "cannot write the editor helper script";
          return setup_failure;
        }

        // Published before git starts: the caller polls this path to learn
        // when the helper is waiting for an answer.
        {
          std::lock_guard lock(slot->mutex);
          slot->dir = dir;
        }

        const std::string editor =
            editor_detail::editor_env_value(editor_detail::script_path(dir));
        return run(work_root, args, timeout, stop,
                   {{"GIT_EDITOR", editor}, {"GIT_SEQUENCE_EDITOR", editor}});
      },
      std::move(slot));
}

Git_request Client::request_checkout(std::filesystem::path repo_root,
                                     std::string branch) {
  if (impl_->shutting_down)
    return {};
  if (!valid_name(branch))
    return rejected_git("invalid branch name");
  // The branch is positional and never follows "--": there it would become a
  // pathspec and checkout would stop switching branches.
  return submit_git(std::move(repo_root), {"checkout", std::move(branch)},
                    k_local_timeout);
}

Git_request Client::request_branch_create(std::filesystem::path repo_root,
                                          std::string name) {
  if (impl_->shutting_down)
    return {};
  if (!valid_name(name))
    return rejected_git("invalid branch name");
  return submit_git(std::move(repo_root), {"checkout", "-b", std::move(name)},
                    k_local_timeout);
}

Git_request Client::request_branch_delete(std::filesystem::path repo_root,
                                          std::string name, bool force) {
  if (impl_->shutting_down)
    return {};
  if (!valid_name(name))
    return rejected_git("invalid branch name");
  return submit_git(std::move(repo_root),
                    {"branch", force ? "-D" : "-d", "--", std::move(name)},
                    k_local_timeout);
}

Git_request Client::request_branch_rename(std::filesystem::path repo_root,
                                          std::string from, std::string to) {
  if (impl_->shutting_down)
    return {};
  if (!valid_name(from) || !valid_name(to))
    return rejected_git("invalid branch name");
  return submit_git(std::move(repo_root),
                    {"branch", "-m", "--", std::move(from), std::move(to)},
                    k_local_timeout);
}

Git_request Client::request_remote_add(std::filesystem::path repo_root,
                                       std::string name, std::string url) {
  if (impl_->shutting_down)
    return {};
  if (!valid_name(name))
    return rejected_git("invalid remote name");
  if (!valid_url(url))
    return rejected_git("invalid url");
  return submit_git(std::move(repo_root),
                    {"remote", "add", "--", std::move(name), std::move(url)},
                    k_local_timeout);
}

Git_request Client::request_remote_remove(std::filesystem::path repo_root,
                                          std::string name) {
  if (impl_->shutting_down)
    return {};
  if (!valid_name(name))
    return rejected_git("invalid remote name");
  return submit_git(std::move(repo_root),
                    {"remote", "remove", "--", std::move(name)},
                    k_local_timeout);
}

Git_request Client::request_fetch(std::filesystem::path repo_root,
                                  std::string remote) {
  if (impl_->shutting_down)
    return {};
  // An empty remote means git's default; a supplied one is positional, so
  // the name validation keeps it from ever reading as an option.
  if (!remote.empty() && !valid_name(remote))
    return rejected_git("invalid remote name");
  std::vector<std::string> args{"fetch"};
  if (!remote.empty())
    args.push_back(std::move(remote));
  return submit_network_git(std::move(repo_root), std::move(args),
                            k_network_timeout);
}

Git_request Client::request_pull(std::filesystem::path repo_root) {
  if (impl_->shutting_down)
    return {};
  // --no-edit keeps a merge from opening an editor; there is no prompt UI.
  // A divergent branch with no configured integration strategy makes git
  // refuse outright ("Need to specify how to reconcile divergent
  // branches"); Otter has no terminal to ask, and its conflict flow is the
  // merge one, so retry as a merge. An explicit pull.rebase/branch.*.rebase
  // (or pull.ff) never produces that refusal and is honored untouched.
  const std::filesystem::path work_root = repo_root;
  constexpr auto timeout = k_network_timeout;
  return submit_runner(
      Lane::network,
      [work_root, timeout](std::stop_token stop) -> Command_result {
        Command_result result =
            run(work_root, {"pull", "--no-edit"}, timeout, stop);
        if (result.ok() || result.cancelled || result.timed_out ||
            result.spawn_failed || stop.stop_requested())
          return result;
        if (result.err.find("Need to specify how to reconcile divergent "
                            "branches") == std::string::npos)
          return result;
        return run(work_root, {"pull", "--no-rebase", "--no-edit"}, timeout,
                   stop);
      });
}

Git_request Client::request_push(std::filesystem::path repo_root,
                                 std::string remote) {
  if (impl_->shutting_down)
    return {};
  if (!remote.empty() && !valid_name(remote))
    return rejected_git("invalid remote name");
  std::vector<std::string> args{"push"};
  if (!remote.empty())
    args.push_back(std::move(remote));
  return submit_network_git(std::move(repo_root), std::move(args),
                            k_network_timeout);
}

Git_request Client::request_stash_push(std::filesystem::path repo_root,
                                       std::string message) {
  if (impl_->shutting_down)
    return {};
  if (!valid_message(message))
    return rejected_git("invalid stash message");
  return submit_git(std::move(repo_root),
                    {"stash", "push", "-u", "-m", std::move(message)},
                    k_local_timeout);
}

Git_request Client::request_stash_pop(std::filesystem::path repo_root,
                                      std::size_t index) {
  if (impl_->shutting_down)
    return {};
  return submit_git(std::move(repo_root), {"stash", "pop", stash_ref(index)},
                    k_local_timeout);
}

Git_request Client::request_stash_apply(std::filesystem::path repo_root,
                                        std::size_t index) {
  if (impl_->shutting_down)
    return {};
  return submit_git(std::move(repo_root),
                    {"stash", "apply", stash_ref(index)}, k_local_timeout);
}

Git_request Client::request_stash_drop(std::filesystem::path repo_root,
                                       std::size_t index) {
  if (impl_->shutting_down)
    return {};
  return submit_git(std::move(repo_root),
                    {"stash", "drop", "--", stash_ref(index)},
                    k_local_timeout);
}

Git_request Client::request_tag_create(std::filesystem::path repo_root,
                                       std::string name) {
  if (impl_->shutting_down)
    return {};
  if (!valid_name(name))
    return rejected_git("invalid tag name");
  return submit_git(std::move(repo_root), {"tag", "--", std::move(name)},
                    k_local_timeout);
}

Git_request Client::request_tag_delete(std::filesystem::path repo_root,
                                       std::string name) {
  if (impl_->shutting_down)
    return {};
  if (!valid_name(name))
    return rejected_git("invalid tag name");
  return submit_git(std::move(repo_root), {"tag", "-d", "--", std::move(name)},
                    k_local_timeout);
}

Git_request Client::request_reset(std::filesystem::path repo_root,
                                  std::string oid, bool hard) {
  if (impl_->shutting_down)
    return {};
  if (oid.size() < 4 || oid.size() > 64 || !is_hex_oid(oid))
    return rejected_git("invalid reset target");
  return submit_git(std::move(repo_root),
                    {"reset", hard ? "--hard" : "--soft", std::move(oid)},
                    k_local_timeout);
}

Git_request Client::request_worktree_add(std::filesystem::path repo_root,
                                         std::filesystem::path path,
                                         Worktree_add_mode mode,
                                         std::string branch, std::string base) {
  if (impl_->shutting_down)
    return {};
  if (!valid_worktree_path(path))
    return rejected_git("invalid worktree path");
  if (mode != Worktree_add_mode::detached && !valid_name(branch))
    return rejected_git("invalid branch name");
  if (!base.empty() && !valid_name(base))
    return rejected_git("invalid base");

  std::vector<std::string> args{"worktree", "add"};
  switch (mode) {
  case Worktree_add_mode::existing_branch:
    args.push_back("--");
    args.push_back(platform::path_to_utf8(path));
    args.push_back(branch);
    break;
  case Worktree_add_mode::new_branch:
    args.push_back("-b");
    args.push_back(branch);
    args.push_back("--");
    args.push_back(platform::path_to_utf8(path));
    if (!base.empty())
      args.push_back(base);
    break;
  case Worktree_add_mode::detached:
    args.push_back("--detach");
    args.push_back("--");
    args.push_back(platform::path_to_utf8(path));
    if (!base.empty())
      args.push_back(base);
    break;
  }

  auto preflight = [root = repo_root, target = path, mode,
                    branch](std::stop_token stop) {
    Preflight_result out;
    Collected_worktrees listed = collect_worktrees(root, stop);
    if (listed.cancelled) {
      out.cancelled = true;
      return out;
    }
    if (listed.no_repo) {
      out.no_repo = true;
      return out;
    }
    if (listed.failed) {
      out.failed = true;
      out.error = std::move(listed.error);
      return out;
    }

    const std::filesystem::path canonical_target =
        canonical_worktree_path(target);
    const std::string wanted_branch =
        mode == Worktree_add_mode::detached ? std::string{} : branch;
    bool duplicate = false;
    for (const Worktree_info &entry : *listed.entries) {
      const std::filesystem::path canonical_entry =
          canonical_worktree_path(entry.path);
      if (canonical_target == canonical_entry) {
        out.failed = true;
        out.error = "path is already a worktree";
        return out;
      }
      if (path_is_within(canonical_target, canonical_entry)) {
        out.failed = true;
        out.error = "path is inside an existing worktree";
        return out;
      }
      if (!wanted_branch.empty() && entry.branch == wanted_branch)
        duplicate = true;
    }
    if (duplicate) {
      out.failed = true;
      out.error = "branch is already checked out in another worktree";
    }
    return out;
  };
  return submit_git(std::move(repo_root), std::move(args), k_worktree_timeout,
                    std::move(preflight));
}

Git_request Client::request_worktree_remove(std::filesystem::path repo_root,
                                            std::filesystem::path path,
                                            bool force) {
  if (impl_->shutting_down)
    return {};
  if (!valid_worktree_path(path))
    return rejected_git("invalid worktree path");

  std::vector<std::string> args{"worktree", "remove"};
  if (force)
    args.push_back("-f");
  args.push_back("--");
  args.push_back(platform::path_to_utf8(path));

  auto preflight = [root = repo_root, target = path,
                    force](std::stop_token stop) {
    Preflight_result out;
    Collected_worktrees listed = collect_worktrees(root, stop);
    if (listed.cancelled) {
      out.cancelled = true;
      return out;
    }
    if (listed.no_repo) {
      out.no_repo = true;
      return out;
    }
    if (listed.failed) {
      out.failed = true;
      out.error = std::move(listed.error);
      return out;
    }

    const std::filesystem::path canonical_target =
        canonical_worktree_path(target);
    const Worktree_info *found = nullptr;
    for (const Worktree_info &entry : *listed.entries) {
      if (canonical_worktree_path(entry.path) == canonical_target) {
        found = &entry;
        break;
      }
    }
    if (found == nullptr) {
      out.failed = true;
      out.error = "worktree not found";
      return out;
    }
    if (found->is_main) {
      out.failed = true;
      out.error = "cannot remove the main worktree";
      return out;
    }
    if (found->is_locked) {
      out.failed = true;
      out.error = "worktree is locked; unlock first";
      return out;
    }
    if (found->is_prunable) {
      out.failed = true;
      out.error = "worktree is prunable; prune instead";
      return out;
    }
    if (force)
      return out;

    // Without force a dirty worktree or one with unpushed commits needs the
    // caller's explicit consent. A failed probe degrades to "clean", so a
    // broken status never blocks a removal git itself would allow.
    const Command_result status = run(
        found->path, {"status", "--porcelain"}, k_status_timeout, stop);
    if (stop.stop_requested() || status.cancelled) {
      out.cancelled = true;
      return out;
    }
    if (status.ok() && !status.out.empty()) {
      out.failed = true;
      out.error = "worktree has local changes; force required";
      return out;
    }
    if (!found->branch.empty()) {
      const std::string range = found->branch + "@{u}.." + found->branch;
      const Command_result log = run(
          found->path, {"log", "--format=%H", "-n", "1", range},
          k_status_timeout, stop);
      if (stop.stop_requested() || log.cancelled) {
        out.cancelled = true;
        return out;
      }
      if (log.ok() && !log.out.empty()) {
        out.failed = true;
        out.error = "worktree has unpushed commits; force required";
      }
    }
    return out;
  };
  return submit_git(std::move(repo_root), std::move(args), k_worktree_timeout,
                    std::move(preflight));
}

Git_request Client::request_worktree_lock(std::filesystem::path repo_root,
                                          std::filesystem::path path,
                                          std::string reason) {
  if (impl_->shutting_down)
    return {};
  if (!valid_worktree_path(path))
    return rejected_git("invalid worktree path");
  if (!valid_lock_reason(reason))
    return rejected_git("invalid lock reason");

  std::vector<std::string> args{"worktree", "lock"};
  if (!reason.empty()) {
    args.push_back("--reason");
    args.push_back(std::move(reason));
  }
  args.push_back("--");
  args.push_back(platform::path_to_utf8(path));
  return submit_git(std::move(repo_root), std::move(args), k_worktree_timeout);
}

Git_request Client::request_worktree_unlock(std::filesystem::path repo_root,
                                            std::filesystem::path path) {
  if (impl_->shutting_down)
    return {};
  if (!valid_worktree_path(path))
    return rejected_git("invalid worktree path");
  return submit_git(std::move(repo_root),
                    {"worktree", "unlock", "--", platform::path_to_utf8(path)},
                    k_worktree_timeout);
}

Git_request Client::request_worktree_move(std::filesystem::path repo_root,
                                          std::filesystem::path from,
                                          std::filesystem::path to) {
  if (impl_->shutting_down)
    return {};
  if (!valid_worktree_path(from) || !valid_worktree_path(to))
    return rejected_git("invalid worktree path");

  auto preflight = [root = repo_root, source = from,
                    destination = to](std::stop_token stop) {
    Preflight_result out;
    Collected_worktrees listed = collect_worktrees(root, stop);
    if (listed.cancelled) {
      out.cancelled = true;
      return out;
    }
    if (listed.no_repo) {
      out.no_repo = true;
      return out;
    }
    if (listed.failed) {
      out.failed = true;
      out.error = std::move(listed.error);
      return out;
    }
    const std::filesystem::path canonical_destination =
        canonical_worktree_path(destination);
    const std::filesystem::path canonical_source =
        canonical_worktree_path(source);
    // The current worktree cannot move itself: `git worktree move` would
    // rename the directory out from under the running process. A repository
    // root inside a linked worktree counts as that worktree being current.
    // This pass runs before the destination checks so the refusal never
    // depends on the order `git worktree list` happens to report.
    // canonical_worktree_path lowercases only under _WIN32, so on a
    // case-insensitive volume elsewhere a case-mismatched `from` can miss
    // this guard. That is the same pre-existing limitation the destination
    // comparison below already carries; the comparison semantics are shared
    // on purpose and must not be changed here.
    for (const Worktree_info &entry : *listed.entries) {
      if (entry.is_current &&
          canonical_worktree_path(entry.path) == canonical_source) {
        out.failed = true;
        out.error = "cannot move the current worktree";
        return out;
      }
    }
    for (const Worktree_info &entry : *listed.entries) {
      const std::filesystem::path canonical_entry =
          canonical_worktree_path(entry.path);
      if (canonical_destination == canonical_entry) {
        out.failed = true;
        out.error = "destination is already a worktree";
        return out;
      }
      if (path_is_within(canonical_destination, canonical_entry)) {
        out.failed = true;
        out.error = "path is inside an existing worktree";
        return out;
      }
    }
    return out;
  };
  return submit_git(std::move(repo_root),
                    {"worktree", "move", "--", platform::path_to_utf8(from), platform::path_to_utf8(to)},
                    k_worktree_timeout, std::move(preflight));
}

Git_request Client::request_worktree_repair(
    std::filesystem::path repo_root, std::vector<std::filesystem::path> paths) {
  if (impl_->shutting_down)
    return {};
  std::vector<std::string> args{"worktree", "repair", "--"};
  for (const std::filesystem::path &path : paths) {
    if (!valid_worktree_path(path))
      return rejected_git("invalid worktree path");
    args.push_back(platform::path_to_utf8(path));
  }
  return submit_git(std::move(repo_root), std::move(args), k_worktree_timeout);
}

Git_request Client::request_worktree_prune(std::filesystem::path repo_root) {
  if (impl_->shutting_down)
    return {};
  return submit_git(std::move(repo_root), {"worktree", "prune"},
                    k_worktree_timeout);
}

bool Client::poll() {
  // Queue-depth monitoring: a lane that backs up past the threshold is a
  // log-only signal (rate-limited), never a popup.
  for (const Lane lane : {Lane::local, Lane::network}) {
    const std::size_t depth = impl_->executor.queued(lane);
    if (depth >= k_queue_warn_depth)
      impl_->note_queue_depth(lane, depth);
  }

  bool installed = false;
  std::vector<Impl::Pending> still_pending;
  still_pending.reserve(impl_->pending.size());
  for (auto &pending : impl_->pending) {
    std::optional<Repo_info> result;
    bool done = false;
    bool cancelled = false;
    bool hard_failure = false;
    {
      std::lock_guard lock(pending.slot->mutex);
      done = pending.slot->done;
      cancelled = pending.slot->cancelled;
      hard_failure = pending.slot->hard_failure;
      result = pending.slot->repo;
    }
    if (!done) {
      still_pending.push_back(std::move(pending));
      continue;
    }
    if (cancelled)
      continue; // explicit cancel drops the result
    if (pending.generation != impl_->generation)
      continue; // a newer discover() superseded this one
    if (hard_failure)
      continue; // transient: never wipe the last known repository
    impl_->current = std::move(result);
    installed = true;
  }
  impl_->pending.swap(still_pending);
  return installed;
}

const std::optional<Repo_info> &Client::repo() const { return impl_->current; }

std::uint64_t Client::last_id() const { return impl_->last_id; }

void Client::cancel(std::uint64_t id) {
  for (auto &pending : impl_->pending) {
    if (pending.id != id)
      continue;
    std::lock_guard lock(pending.slot->mutex);
    pending.slot->cancelled = true;
    return;
  }
}

void Client::shutdown() {
  impl_->shutting_down = true;
  for (auto &pending : impl_->pending) {
    std::lock_guard lock(pending.slot->mutex);
    pending.slot->cancelled = true;
  }
  impl_->pending.clear();
  impl_->executor.shutdown();
}

std::uint64_t Client::generation() const { return impl_->generation; }

std::size_t Client::queued(Lane lane) const {
  return impl_->executor.queued(lane);
}

void Client::record_editor_dir_for_test(const std::filesystem::path &dir) {
  impl_->session_dirs.add(dir);
}

std::size_t Client::queue_warnings_for_test() const {
  return impl_->queue_warnings;
}

bool Client::shutting_down() const { return impl_->shutting_down; }

} // namespace otter::git

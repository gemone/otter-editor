#include "git/client.h"

#include "git/command.h"
#include "git/executor.h"
#include "log/log.h"
#include "platform/config.h"

#include <atomic>
#include <chrono>
#include <cstdint>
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

// git refuses an empty history with exit 128 and this phrase; the log is
// then a valid empty page, not a failure.
bool is_unborn_head(const Command_result &result) {
  return result.exit_code == 128 &&
         result.err.find("does not have any commits") != std::string::npos;
}

// The one status argv shared by request_status and the merge worker: the
// conflict rows must come from exactly the same shape the cache parses.
const std::vector<std::string> &status_argv() {
  static const std::vector<std::string> argv{"status", "--porcelain=v2", "-z",
                                             "--branch", "-unormal"};
  return argv;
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
  discovery.repo = Repo_info{std::filesystem::path(std::move(root)),
                             std::filesystem::path(std::move(dir))};
  return discovery;
}

// The four list argvs, each pinned to the byte layout its parser records.
const std::vector<std::string> &branch_list_argv() {
  static const std::vector<std::string> argv{
      "branch", "--sort=refname", "-a",
      "--format=%(refname)%00%(refname:short)%00%(HEAD)%00%(upstream:short)"};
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

std::string stash_ref(std::size_t index) {
  return "stash@{" + std::to_string(index) + "}";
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

  // Log gate for failed discoveries: a workspace that stays outside any
  // repository must not write a line per poll tick. Lives before the
  // executor so a task still logging during the join sees it alive.
  std::mutex log_mutex;
  std::optional<std::chrono::steady_clock::time_point> last_failure_log;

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
};

Client::Client() : impl_(std::make_unique<Impl>()) {}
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

Status_request Client::request_status(std::filesystem::path repo_root) {
  if (impl_->shutting_down)
    return {};

  auto slot = std::make_shared<Status_slot>();
  const std::uint64_t id = impl_->executor.submit_task(
      Lane::local, [slot, root = std::move(repo_root)](std::stop_token stop) {
        // Only the slot and the root are captured: the worker never reaches
        // back into the client or the cache that owns the policy.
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
            run(root, status_argv(), k_status_timeout, stop);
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
        // Only the slot and the root are captured: the worker never reaches
        // back into the client or the cache that owns the policy.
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
              git_dir = std::filesystem::path(dir);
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

          const Command_result status_result =
              run(root, status_argv(), k_status_timeout, stop);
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
      Lane::local, [slot, root = std::move(repo_root), offset,
                    limit](std::stop_token stop) {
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
        const Command_result result = run(
            root,
            {"log", k_log_format, "-z", "-n", std::to_string(limit + 1),
             "--skip", std::to_string(offset)},
            k_local_timeout, stop);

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
          const Command_result patch = run(
              root,
              {"show", "--no-color", "--no-ext-diff", "--no-textconv", "-U3",
               "--format=", oid},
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
              args.push_back(temp.string());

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

Git_request Client::submit_git(std::filesystem::path root,
                               std::vector<std::string> args,
                               std::chrono::milliseconds timeout) {
  if (impl_->shutting_down)
    return {};

  auto slot = std::make_shared<Git_slot>();
  const std::uint64_t id = impl_->executor.submit_task(
      Lane::local,
      [slot, root = std::move(root), args = std::move(args),
       timeout](std::stop_token stop) {
        {
          std::lock_guard lock(slot->mutex);
          if (slot->cancelled) {
            slot->done = true;
            return;
          }
        }

        const Command_result result = run(root, args, timeout, stop);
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
        slot->done = true;
      });
  return Git_request{id, std::move(slot)};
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

bool Client::poll() {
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

bool Client::shutting_down() const { return impl_->shutting_down; }

} // namespace otter::git

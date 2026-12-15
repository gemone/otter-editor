// Repository discovery for the git kernel (phase 18, D3/D4). One workspace
// root is submitted to a local-lane task that runs `rev-parse` twice and
// writes a typed slot; the main thread installs that slot on poll() only
// when its generation is still current. No porcelain parsing, no cache, no
// UI wiring — those build on this sealed core.
//
// THREAD CONTRACT. discover()/poll()/cancel()/repo() are main-thread only.
// The worker task touches nothing but its own Slot (mutex-protected) and the
// client's rate-limited log gate.

#pragma once

#include "git/command.h"
#include "git/editor.h"
#include "git/log.h"
#include "git/merge.h"
#include "git/overwrite.h"
#include "git/patch.h"
#include "git/refs.h"
#include "git/status.h"
#include "git/worktrees.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

namespace otter::git {

enum class Lane : std::uint8_t; // executor.h defines the enumerators

struct Repo_info {
  std::filesystem::path root; // rev-parse --show-toplevel
  // rev-parse --absolute-git-dir. A linked worktree points inside the main
  // repository's .git/worktrees/<name>, which is stored as reported.
  std::filesystem::path git_dir;
};

// Written by the status worker, read by the cache on the main thread. The
// four flags are mutually exclusive once done is set.
struct Status_slot {
  std::mutex mutex;
  bool done = false;
  bool cancelled = false;
  bool no_repo = false;
  bool failed = false;
  std::string error;
  std::optional<Repo_status> status;
};

// A submitted status job. The slot is null only when the client is already
// shutting down, in which case no job was queued.
struct Status_request {
  std::uint64_t id = 0;
  std::shared_ptr<Status_slot> slot;
};

// Written by the merge worker, read by the caller on the main thread. `state`
// is present exactly when the operation probe succeeded (including the "no
// operation in progress" empty state).
struct Merge_slot {
  std::mutex mutex;
  bool done = false;
  bool cancelled = false;
  bool no_repo = false;
  bool failed = false;
  std::string error;
  std::optional<Merge_state> state;
};

struct Merge_request {
  std::uint64_t id = 0;
  std::shared_ptr<Merge_slot> slot;
};

// Written by the stage worker, read by the caller on the main thread. `text`
// is nullopt for an absent stage (not failed) and "" for an empty blob; the
// flags tell an absent stage from a failure.
struct Stage_slot {
  std::mutex mutex;
  bool done = false;
  bool cancelled = false;
  bool no_repo = false;
  bool failed = false;
  std::string error;
  std::optional<std::string> text;
};

struct Stage_request {
  std::uint64_t id = 0;
  std::shared_ptr<Stage_slot> slot;
};

// Written by the index-blob worker, read by the caller on the main thread.
// `out` is the raw stdout bytes of `git show :<path>` (binary-safe); the
// status fields mirror the write slot so a failed read reports git's stderr
// and exit code.
struct Blob_slot {
  std::mutex mutex;
  bool done = false;
  bool cancelled = false;
  bool no_repo = false;
  bool failed = false;
  std::string error;
  std::string out;
  std::string err;
  int exit_code = -1;
};

struct Blob_request {
  std::uint64_t id = 0;
  std::shared_ptr<Blob_slot> slot;
};

// One page of commit summaries. `limit` is the clamped row count actually
// asked of git (the client caps at 1000); `has_more` is true when git had at
// least one more row past that limit.
struct Log_page {
  std::vector<Log_entry> entries;
  std::size_t offset = 0;
  std::size_t limit = 0;
  bool has_more = false;
};

// Written by the log worker, read by the cache on the main thread. The
// outcome flags are mutually exclusive once done is set.
struct Log_slot {
  std::mutex mutex;
  bool done = false;
  bool cancelled = false;
  bool no_repo = false;
  bool failed = false;
  std::string error;
  std::optional<Log_page> page;
};

struct Log_request {
  std::uint64_t id = 0;
  std::shared_ptr<Log_slot> slot;
};

// Written by the show worker, read by the cache on the main thread.
struct Detail_slot {
  std::mutex mutex;
  bool done = false;
  bool cancelled = false;
  bool no_repo = false;
  bool failed = false;
  std::string error;
  std::optional<Commit_detail> detail;
};

struct Detail_request {
  std::uint64_t id = 0;
  std::shared_ptr<Detail_slot> slot;
};

// Written by the diff worker, read by the caller on the main thread. `diff`
// stays nullopt for a clean file (`git diff` printed nothing) as well as
// when the slot failed; the flags tell the two apart.
struct Diff_slot {
  std::mutex mutex;
  bool done = false;
  bool cancelled = false;
  bool no_repo = false;
  bool failed = false;
  std::string error;
  std::optional<File_diff> diff;
};

struct Diff_request {
  std::uint64_t id = 0;
  std::shared_ptr<Diff_slot> slot;
};

// Written by the apply worker, read by the caller on the main thread.
struct Apply_slot {
  std::mutex mutex;
  bool done = false;
  bool cancelled = false;
  bool failed = false;
  std::string error;
};

struct Apply_request {
  std::uint64_t id = 0;
  std::shared_ptr<Apply_slot> slot;
};

// The four reference-list workers share one outcome shape: `entries` is
// present exactly when the read and its parse succeeded; the flags are
// mutually exclusive once done is set.
struct Branch_slot {
  std::mutex mutex;
  bool done = false;
  bool cancelled = false;
  bool no_repo = false;
  bool failed = false;
  std::string error;
  std::optional<std::vector<Branch_entry>> entries;
};

struct Branch_request {
  std::uint64_t id = 0;
  std::shared_ptr<Branch_slot> slot;
};

struct Remote_slot {
  std::mutex mutex;
  bool done = false;
  bool cancelled = false;
  bool no_repo = false;
  bool failed = false;
  std::string error;
  std::optional<std::vector<Remote_entry>> entries;
};

struct Remote_request {
  std::uint64_t id = 0;
  std::shared_ptr<Remote_slot> slot;
};

struct Stash_slot {
  std::mutex mutex;
  bool done = false;
  bool cancelled = false;
  bool no_repo = false;
  bool failed = false;
  std::string error;
  std::optional<std::vector<Stash_entry>> entries;
};

struct Stash_request {
  std::uint64_t id = 0;
  std::shared_ptr<Stash_slot> slot;
};

// Written by the stash-patch worker, read by the caller on the main thread.
// `patch` is present exactly when the read succeeded (an empty string is a
// valid empty patch); the flags tell an empty patch from a failure.
struct Stash_patch_slot {
  std::mutex mutex;
  bool done = false;
  bool cancelled = false;
  bool no_repo = false;
  bool failed = false;
  std::string error;
  std::optional<std::string> patch;
};

struct Stash_patch_request {
  std::uint64_t id = 0;
  std::shared_ptr<Stash_patch_slot> slot;
};

struct Tag_slot {
  std::mutex mutex;
  bool done = false;
  bool cancelled = false;
  bool no_repo = false;
  bool failed = false;
  std::string error;
  std::optional<std::vector<Tag_entry>> entries;
};

struct Tag_request {
  std::uint64_t id = 0;
  std::shared_ptr<Tag_slot> slot;
};

// Written by the worktree worker, read by the caller on the main thread.
// `entries` is present exactly when the listing and its per-record
// enrichment succeeded; is_current is already set for the queried root.
struct Worktree_slot {
  std::mutex mutex;
  bool done = false;
  bool cancelled = false;
  bool no_repo = false;
  bool failed = false;
  std::string error;
  std::optional<std::vector<Worktree_info>> entries;
};

struct Worktree_request {
  std::uint64_t id = 0;
  std::shared_ptr<Worktree_slot> slot;
};

// How `git worktree add` picks the branch to check out. The base revision is
// optional for new_branch and detached; existing_branch ignores it.
enum class Worktree_add_mode { existing_branch, new_branch, detached };

// How `git status` enumerates untracked paths. `normal` (-unormal) reports an
// untracked directory as one "dir/" record; `all` (-uall) lists every file
// under it. The overwrite probe MUST run the same mode as the status read:
// a "dir/" row does not match a "dir/file" path. Main thread only.
enum class Untracked_mode { normal, all };

// Written by a write worker, read by the caller on the main thread. For a
// successful write the exit code is 0 and the captured stdout/stderr are
// kept verbatim; `error` carries stderr (or a short reason) on failure.
// D13 (refusing writes on a read-only instance) is an owner/Lua policy; the
// client does not know it.
struct Git_slot {
  std::mutex mutex;
  bool done = false;
  bool cancelled = false;
  bool no_repo = false;
  bool failed = false;
  std::string error;
  std::string out;
  std::string err;
  int exit_code = -1;
  bool timed_out = false;
};

struct Git_request {
  std::uint64_t id = 0;
  std::shared_ptr<Git_slot> slot;
};

class Client {
public:
  Client();
  ~Client();

  Client(const Client &) = delete;
  Client &operator=(const Client &) = delete;

  // Queues a discovery on the local lane. Every call bumps generation(), so
  // a result from an older call is dropped by poll(): the newest workspace
  // always wins even when an older rev-parse finishes later.
  void discover(std::filesystem::path workspace_root);

  // Queues a status read on the local lane with `repo_root` as the working
  // directory:
  //   git status --porcelain=v2 -z --branch -u<mode>
  // `mode` is the current untracked mode (default -unormal) and is captured
  // when the request is submitted, so an in-flight job keeps the shape it
  // started with. The worker parses the output and settles the slot as one
  // of ok, no repository, failed or cancelled. Nothing installs on the
  // client side; State_cache owns that policy. Main thread only.
  Status_request request_status(std::filesystem::path repo_root);

  // Chooses the untracked enumeration shared by the typed status refresh and
  // the overwrite probe. Takes effect on the next submission; an already-
  // running job is not invalidated. The merge conflict read stays on normal
  // (it only consumes unmerged rows). Main thread only.
  void set_untracked_mode(Untracked_mode mode);
  Untracked_mode untracked_mode() const;

  // Chooses whether History lists the current HEAD plus every local/remote
  // branch and tag (true: `git log HEAD --branches --remotes --tags`, which
  // excludes the reflog and refs/stash, refs/notes, refs/replace and
  // refs/bisect WIP) or HEAD's ancestors only (false, the default). Captured
  // when a page is submitted, so an in-flight page keeps the shape it started
  // with; invalidate the Log_cache to refetch the visible pages. Main thread
  // only.
  void set_history_all(bool all);
  bool history_all() const;

  // Queues an operation probe on the local lane: `rev-parse
  // --absolute-git-dir`, then the git-dir markers (MERGE_HEAD,
  // rebase-merge/ or rebase-apply/, CHERRY_PICK_HEAD). When no operation is
  // in progress the slot settles an empty Merge_state without a status run;
  // otherwise the worker reads the status snapshot (always -unormal: only
  // unmerged rows matter, and -uall could turn a large repository's read into
  // a truncation failure), keeps its unmerged rows
  // and fills their stage presence from one `git ls-files -u -z`. The worker
  // settles the slot as ok, no repository, failed or cancelled. Main thread
  // only.
  Merge_request request_merge_state(std::filesystem::path repo_root);

  // Queues one conflict stage read on the local lane:
  //   git cat-file blob :<stage>:<path>
  // `stage` must be 1, 2 or 3, `path` non-empty and free of embedded NUL;
  // anything else settles a failed slot without spawning git. A missing
  // stage is confirmed with `git cat-file -e` and settles ok with no text; a
  // truncated read, a spawn failure or a timeout settles failed. The worker
  // settles the slot as ok, no repository, failed or cancelled. Main thread
  // only.
  Stage_request request_stage_blob(std::filesystem::path repo_root,
                                   std::string path, int stage);

  // Queues one index-version blob read on the local lane:
  //   git show :<path>
  // `path` must be a non-empty repository-relative path: no embedded NUL,
  // no leading '/' (an absolute path) and no ASCII control byte; anything
  // else settles a failed slot with id 0 without spawning git. Raw stdout
  // is kept verbatim in `out` (an empty index blob is an ok, empty read); a
  // non-zero exit settles failed with git's stderr. The worker settles the
  // slot as ok, no repository, failed or cancelled. Main thread only.
  Blob_request request_index_blob(std::filesystem::path repo_root,
                                  std::string path);

  // Queues a log page read on the local lane:
  //   git log [HEAD --branches --remotes --tags] --format=<six NUL fields>
  //           -z -n <limit+1> --skip <offset>
  // The flags are inserted after "log" when history_all() is true (captured
  // at submission). The worker fetches one row past `limit` to report
  // has_more, then parses and settles the slot as ok, no repository, failed
  // or cancelled. `limit` is clamped to 1000; a zero limit settles an empty
  // page without starting a git process. Main thread only.
  Log_request request_log(std::filesystem::path repo_root, std::size_t offset,
                          std::size_t limit);

  // Queues a commit detail read on the local lane: the --name-status header
  // plus the filtered patch, run sequentially by one worker. `oid` must be
  // non-empty hexadecimal: anything else settles a failed slot without
  // spawning git, so a crafted id can never become an option. Main thread
  // only.
  Detail_request request_show(std::filesystem::path repo_root, std::string oid);

  // Queues a unified-diff read on the local lane and parses it on the
  // worker:
  //   git diff [--cached | HEAD | <a> <b>] --no-color -U3 -- <path>
  // The worker settles the slot as ok (including an empty diff), no
  // repository, failed or cancelled. For commit_range both revisions must be
  // non-empty and must not start with '-' (a revision is never an option).
  // Main thread only.
  Diff_request request_diff(std::filesystem::path repo_root, Diff_range range,
                            std::string path, std::string a = {},
                            std::string b = {});

  // Queues an unsaved-buffer comparison on the local lane:
  //   git diff --no-index --no-color -U3 -- <temp_path> <path>
  // Exit code 1 means "there are differences" and is a success; a larger
  // code, a spawn failure, a timeout or truncated output is a failure. The
  // temp file belongs to the caller. Main thread only.
  Diff_request request_diff_no_index(std::filesystem::path repo_root,
                                     std::string temp_path, std::string path);

  // Applies `patch_text` to the index (`cached`) or the worktree, optionally
  // in reverse. The patch is written to a unique file under
  // platform::cache_dir()/git-patches/ (the runner has no half-close, so
  // stdin would block) and the file is removed on every path:
  //   git apply --unidiff-zero [--cached] [-R] --whitespace=nowarn <file>
  // An empty patch settles failed "empty patch" without starting a process;
  // the same happens when no cache directory is available. Main thread only.
  Apply_request request_apply_patch(std::filesystem::path repo_root,
                                    std::string patch_text, bool cached,
                                    bool reverse);

  // The four reference-list reads, each on the local lane and each paired
  // with the parser that reads its exact output shape:
  //   git branch --sort=refname -a --format=<4 NUL fields>
  //   git remote -v
  //   git stash list -z --format=%gd%x00%gs%x00%ci
  //   git tag --list --sort=refname --format=<2 NUL fields>
  // A worker settles the slot as ok (including an empty list), no
  // repository, failed (non-zero, truncated output or a parse error) or
  // cancelled. An unborn repository is an ok empty list, not a special
  // case. Main thread only.
  Branch_request request_branches(std::filesystem::path repo_root);
  Remote_request request_remotes(std::filesystem::path repo_root);
  Stash_request request_stashes(std::filesystem::path repo_root);
  Tag_request request_tags(std::filesystem::path repo_root);

  // Queues one stash patch read on the local lane:
  //   git -c core.quotePath=false -c diff.noprefix=false
  //       -c diff.mnemonicPrefix=false stash show -p --no-color --no-ext-diff
  //       --no-textconv -U3 <ref>
  // `ref` must be exactly stash@{<digits>} (anything else settles failed with
  // id 0 without spawning git, so a caller value can never become an option).
  // Exit 0 is ok, including an empty patch. A truncated capture fails (a
  // prefix cut mid-hunk is unusable). The worker settles the slot as ok,
  // no repository, failed or cancelled. Main thread only.
  Stash_patch_request request_stash_patch(std::filesystem::path repo_root,
                                          std::string ref);

  // Queues a linked-worktree listing on the local lane:
  //   git worktree list --porcelain -z
  // Exit 129 (a git too old for -z) retries the same listing without -z and
  // parses the line framing. The worker then recovers a branch name for a
  // record detached by an in-progress rebase, marks the record whose root
  // contains `repo_root` as current, and enriches every non-prunable record
  // with dirty (status --porcelain non-empty) and unpushed (branch@{u}..
  // branch non-empty). A failed enrichment probe means false, never a failed
  // listing. The worker settles the slot as ok, no repository, failed or
  // cancelled. Main thread only.
  Worktree_request request_worktrees(std::filesystem::path repo_root);

  // Non-mutating checkout/merge overwrite probe on the local lane. Settles the
  // Git_slot with failed=false and exit_code 0 (clean) / 1 (would_overwrite) /
  // 2 (worktree_elsewhere); `out` is the NUL-separated overlap or the worktree
  // path. A real failure settles failed=true with git's stderr. Invalid target
  // (empty, NUL, leading '-', control byte) settles failed synchronously with
  // id 0. The verdict comes from the status-dirty intersection with the
  // target's touched paths (a diff --quiet family cannot attribute a
  // difference to a dirty path and cannot see untracked collisions); a merge
  // whose source is already an ancestor of HEAD is clean outright.
  Git_request request_would_overwrite(std::filesystem::path repo_root,
                                      std::string target, Overwrite_op op);

  // Typed writes, all on the local lane with the local timeout. Names are
  // validated before any process starts (non-empty, no NUL, no leading '-',
  // no ASCII control) so a caller-supplied value can never become an
  // option; a bad name/URL/message settles a failed slot synchronously with
  // id 0. `request_checkout` deliberately passes the branch as a positional
  // argument, never after "--" (there it would become a pathspec).
  // A cancelled write is reported as cancelled, but note that killing git
  // mid-command may still leave a partial mutation behind. Main thread only.
  Git_request request_checkout(std::filesystem::path repo_root,
                               std::string branch);
  Git_request request_branch_create(std::filesystem::path repo_root,
                                    std::string name);
  Git_request request_branch_delete(std::filesystem::path repo_root,
                                    std::string name, bool force);
  Git_request request_branch_rename(std::filesystem::path repo_root,
                                    std::string from, std::string to);
  Git_request request_remote_add(std::filesystem::path repo_root,
                                 std::string name, std::string url);
  Git_request request_remote_remove(std::filesystem::path repo_root,
                                    std::string name);

  // Network writes (fetch/pull/push), all on the network lane with
  // k_network_timeout. `remote` empty means git's default remote; a
  // non-empty one must pass the same name validation as the other writes
  // (no leading '-', no control byte), so a caller value can never become an
  // option. Pull runs `git pull --no-edit` (the guard keeps a merge from
  // opening an editor); no confirmation lives in the kernel. Main thread
  // only.
  Git_request request_fetch(std::filesystem::path repo_root,
                            std::string remote);
  Git_request request_pull(std::filesystem::path repo_root);
  Git_request request_push(std::filesystem::path repo_root,
                           std::string remote);
  Git_request request_stash_push(std::filesystem::path repo_root,
                                 std::string message);
  Git_request request_stash_pop(std::filesystem::path repo_root,
                                std::size_t index);
  Git_request request_stash_apply(std::filesystem::path repo_root,
                                  std::size_t index);
  Git_request request_stash_drop(std::filesystem::path repo_root,
                                 std::size_t index);
  Git_request request_tag_create(std::filesystem::path repo_root,
                                 std::string name);
  Git_request request_tag_delete(std::filesystem::path repo_root,
                                 std::string name);

  // `git reset --soft|--hard <oid>` on the local lane. `oid` must be 4..64
  // hexadecimal characters (a caller value can never be an option or a ref
  // expression); anything else settles failed with id 0 without spawning git.
  // A non-zero exit settles failed with stderr. Main thread only.
  Git_request request_reset(std::filesystem::path repo_root, std::string oid,
                            bool hard);

  // Typed worktree writes, all on the local lane with k_worktree_timeout.
  // Path arguments must be absolute, free of control bytes and must not
  // begin with '-' (they still follow "--"), so a caller value can never
  // become an option; a bad path/branch/base/reason settles a failed slot
  // synchronously with id 0. The add/remove/move writes run a listing
  // pre-flight on the worker and refuse a nested path, a duplicate branch,
  // the main worktree, a locked worktree, or (without force) a dirty one
  // before git runs. Main thread only.
  Git_request request_worktree_add(std::filesystem::path repo_root,
                                   std::filesystem::path path,
                                   Worktree_add_mode mode,
                                   std::string branch = {},
                                   std::string base = {});
  Git_request request_worktree_remove(std::filesystem::path repo_root,
                                      std::filesystem::path path, bool force);
  Git_request request_worktree_lock(std::filesystem::path repo_root,
                                    std::filesystem::path path,
                                    std::string reason = {});
  Git_request request_worktree_unlock(std::filesystem::path repo_root,
                                      std::filesystem::path path);
  Git_request request_worktree_move(std::filesystem::path repo_root,
                                    std::filesystem::path from,
                                    std::filesystem::path to);
  // Repair reconnects worktree admin data after a manual move/rename. An
  // empty `paths` runs the bare command (which does NOT repair a moved
  // worktree); pass the moved worktree's path for that case.
  Git_request request_worktree_repair(
      std::filesystem::path repo_root,
      std::vector<std::filesystem::path> paths = {});
  Git_request request_worktree_prune(std::filesystem::path repo_root);

  // Raw transport for the Lua seam (G-K9). `request_raw` runs the argv
  // untouched (never split) on the local lane; `request_shell` runs the
  // line through the platform shell. Both validate synchronously — an
  // empty argv, an embedded NUL or an empty line settles a failed slot
  // with id 0 — and then follow submit_git's settle rules (no repository,
  // truncated output, spawn failure, timeout). No pre-flight: callers own
  // their command's semantics. Main thread only.
  Git_request request_raw(std::filesystem::path repo_root,
                          std::vector<std::string> args,
                          std::chrono::milliseconds timeout = k_local_timeout);
  Git_request request_shell(std::filesystem::path repo_root,
                            std::string command_line,
                            std::chrono::milliseconds timeout =
                                k_network_timeout);

  // Interactive git (G-K10/D17): runs `args` with GIT_EDITOR and
  // GIT_SEQUENCE_EDITOR pointed at a per-session helper script under
  // platform::cache_dir()/git-editor/. The helper copies git's file into
  // message.txt, writes `request`, and waits up to ten minutes for
  // complete(dir, accept) to publish `done`/`exit`; user text only travels
  // through files, never through a shell. The job runs on the network lane
  // (a waiting editor must not block local status/writes) and `timeout` is
  // the hard backstop. An empty argv or an embedded NUL settles
  // synchronously with id 0 and a null slot. The session directory is
  // removed before the slot settles, so `done` implies the directory is
  // gone. shutdown() cancels a waiting editor; cancel(id) cannot (editor
  // jobs are not discovery requests), so the owner waits on the slot.
  // Main thread only.
  Editor_request request_editor(
      std::filesystem::path repo_root, std::vector<std::string> args,
      std::chrono::milliseconds timeout = k_editor_timeout);

  // Main-thread frame seam: installs every completed result whose
  // generation is current and drops stale/cancelled ones. Returns true when
  // a current result was installed — including the "no repository" outcome
  // (current becomes nullopt) — false when nothing settled.
  bool poll();

  // The installed state: a repository after a successful discovery,
  // nullopt outside one or before the first result.
  const std::optional<Repo_info> &repo() const;

  // Job id of the most recent discover(), for cancel().
  std::uint64_t last_id() const;

  // Drops a pending discovery: its result never installs and, if the task
  // has not started, it returns immediately. Unknown/already-consumed ids
  // are ignored.
  void cancel(std::uint64_t id);

  // Stops both lanes now: a running task observes its stop token and any
  // queued discovery is dropped. discover() afterwards has no effect.
  void shutdown();

  // True once shutdown() ran. Owners that poll a submitted slot (the cache)
  // use it to drop the request instead of waiting for a slot the executor
  // may have dropped unstarted.
  bool shutting_down() const;

  std::uint64_t generation() const;

  // Queued (not yet started) jobs on the lane, straight from the executor.
  // A diagnostic view: poll() warns when a lane backs up, and the tests read
  // it to pin the depth without reaching into the executor.
  std::size_t queued(Lane lane) const;

  // Test seams only.
  // Record a session directory as if request_editor had created it, so a test
  // can prove the destructor sweeps what is left when a task never settles.
  void record_editor_dir_for_test(const std::filesystem::path &dir);
  // How many queue-depth warnings have been emitted so far.
  std::size_t queue_warnings_for_test() const;

private:
  // The outcome of a write's worker-side pre-flight. A refusal is reported
  // as failed with its message; no process has started at that point.
  struct Preflight_result {
    bool cancelled = false;
    bool no_repo = false;
    bool failed = false;
    std::string error;
  };
  using Preflight = std::function<Preflight_result(std::stop_token)>;

  // The shared worker exit: runs `run` on the local lane and settles the
  // slot. `run` already owns its root, argv and timeout. An optional
  // pre-flight runs first on the worker and can settle the slot without
  // spawning the command.
  Git_request submit_runner(Lane lane,
                            std::function<Command_result(std::stop_token)> run,
                            Preflight preflight = {});

  // The shared worker exit for the interactive editor: runs `run` (which
  // builds the session and launches git), removes the session directory it
  // published, and only then settles `slot`. Running cleanup before the
  // settle is what makes "done implies the directory is gone" true.
  Editor_request submit_editor(
      Lane lane, std::function<Command_result(std::stop_token)> run,
      std::shared_ptr<Editor_slot> slot);

  // Shared entry for the typed writes: validates nothing itself; callers
  // validate their arguments before calling.
  Git_request submit_git(std::filesystem::path root,
                         std::vector<std::string> args,
                         std::chrono::milliseconds timeout,
                         Preflight preflight = {});

  // The shared entry for the typed network writes (fetch/pull/push): the
  // same settle rules and slot shape as submit_git, but on the network lane
  // with its own deadline.
  Git_request submit_network_git(std::filesystem::path root,
                                 std::vector<std::string> args,
                                 std::chrono::milliseconds timeout,
                                 Preflight preflight = {});

  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace otter::git

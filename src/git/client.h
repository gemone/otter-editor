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

#include "git/log.h"
#include "git/merge.h"
#include "git/patch.h"
#include "git/refs.h"
#include "git/status.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace otter::git {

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
  //   git status --porcelain=v2 -z --branch -unormal
  // The worker parses the output and settles the slot as one of ok, no
  // repository, failed or cancelled. Nothing installs on the client side;
  // State_cache owns that policy. Main thread only.
  Status_request request_status(std::filesystem::path repo_root);

  // Queues an operation probe on the local lane: `rev-parse
  // --absolute-git-dir`, then the git-dir markers (MERGE_HEAD,
  // rebase-merge/ or rebase-apply/, CHERRY_PICK_HEAD). When no operation is
  // in progress the slot settles an empty Merge_state without a status run;
  // otherwise the worker reads the status snapshot, keeps its unmerged rows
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

  // Queues a log page read on the local lane:
  //   git log --format=<six NUL fields> -z -n <limit+1> --skip <offset>
  // The worker fetches one row past `limit` to report has_more, then parses
  // and settles the slot as ok, no repository, failed or cancelled. `limit`
  // is clamped to 1000; a zero limit settles an empty page without starting
  // a git process. Main thread only.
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

private:
  // Shared exit for the typed writes: runs one argv on the local lane and
  // settles the slot. Callers validate their arguments before calling.
  Git_request submit_git(std::filesystem::path root,
                         std::vector<std::string> args,
                         std::chrono::milliseconds timeout);

  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace otter::git

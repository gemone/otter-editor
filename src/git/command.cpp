#include "git/command.h"

#include "process/process.h"
#include "platform/path.h"

#include <chrono>
#include <cstddef>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace otter::git {

namespace {

// A runaway `git log` or `git status` on a pathological repo must not grow
// the capture without bound; the prefix is enough for every parser we have,
// and the truncation flag keeps the failure inspectable.
constexpr std::size_t k_max_capture = 8 * 1024 * 1024;

// The wait loop's granularity: a timeout is honoured to within one poll,
// and cancellation (quit) observes the stop request promptly.
constexpr auto k_poll_interval = std::chrono::milliseconds(10);

Command_result execute(std::string program, std::vector<std::string> args,
                       std::string cwd, std::chrono::milliseconds timeout,
                       std::stop_token stop,
                       std::vector<std::pair<std::string, std::string>> env) {
  Command_result result;
  if (timeout < std::chrono::milliseconds(1))
    timeout = std::chrono::milliseconds(1);

  // The callbacks run on the child's I/O thread. They only append to the
  // result (read after stop() joins that thread), so no locking is needed —
  // the same contract as the compiler invocation in the c_toolchain.
  const auto capture = [&result](std::string &sink, std::string_view chunk) {
    if (sink.size() >= k_max_capture) {
      result.output_truncated = true;
      return;
    }
    const std::size_t room = k_max_capture - sink.size();
    sink.append(chunk.substr(0, room));
    if (chunk.size() > room)
      result.output_truncated = true;
  };

  process::Spawn_options options;
  options.command = std::move(program);
  options.args = std::move(args);
  options.cwd = std::move(cwd);
  options.env = std::move(env);
  options.on_stdout = [&result, &capture](std::string_view chunk) {
    capture(result.out, chunk);
  };
  options.on_stderr = [&result, &capture](std::string_view chunk) {
    capture(result.err, chunk);
  };
  auto child = process::spawn(std::move(options));
  if (child == nullptr) {
    result.spawn_failed = true;
    return result;
  }

  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (child->alive()) {
    if (stop.stop_requested()) {
      child->stop(); // joins the reader thread before we read the capture
      result.cancelled = true;
      return result;
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      child->stop();
      result.timed_out = true;
      return result;
    }
    std::this_thread::sleep_for(k_poll_interval);
  }
  result.exit_code = child->exit_code();
  // stop() closes stdin, escalates a lingering child and joins the reader
  // thread; only then is the captured text safe to read.
  child->stop();
  return result;
}

// Always-on git hygiene, merged centrally so no caller can forget it:
// never wait on a terminal credential prompt, never take index.lock for a
// read-only query, and force the C locale so failure classifications
// (the "not a git repository" / unborn-HEAD phrases) stay recognizable on
// a localized system. A caller override wins.
std::vector<std::pair<std::string, std::string>> hygiene_env() {
  return {{"GIT_TERMINAL_PROMPT", "0"},
          {"GIT_OPTIONAL_LOCKS", "0"},
          {"LC_ALL", "C"},
          {"LANG", "C"}};
}

// The shell path's share of the hygiene: a custom command may run git, and
// that git must not sit on a credential prompt until the network deadline
// nor take index.lock for a read-only query. The locale variables are
// deliberately left out — a user-supplied command may want the user's
// locale for its own output.
std::vector<std::pair<std::string, std::string>> shell_hygiene_env() {
  return {{"GIT_TERMINAL_PROMPT", "0"}, {"GIT_OPTIONAL_LOCKS", "0"}};
}

} // namespace

namespace {

// True when `token` is exactly `name`, or a `name=value` option.
bool is_equals_or_exact(const std::string &token, std::string_view name) {
  if (token == name)
    return true;
  return token.size() > name.size() &&
         token.compare(0, name.size(), name) == 0 &&
         token[name.size()] == '=';
}

// config read modifiers that do not consume a separate value.
bool config_read_flag(const std::string &token) {
  static constexpr std::string_view kFlags[] = {
      "--global",     "--local",          "--system",
      "--worktree",   "-z",               "--null",
      "--name-only",  "--show-origin",    "--show-scope",
      "--includes",   "--no-includes",    "--bool",
      "--int",        "--bool-or-int",    "--path",
      "--expiry-date", "--fixed-value"};
  for (std::string_view flag : kFlags)
    if (is_equals_or_exact(token, flag))
      return true;
  // These take their value with '='; a separate value would count as a
  // positional and is denied, which is safe.
  return is_equals_or_exact(token, "--type") ||
         is_equals_or_exact(token, "--default") ||
         is_equals_or_exact(token, "--file");
}

bool branch_write_flag(const std::string &token) {
  static constexpr std::string_view kFlags[] = {
      "-d",              "-D",               "-m",
      "-M",              "-c",               "-C",
      "-u",              "-f",               "--delete",
      "--move",          "--copy",           "--create",
      "--set-upstream",  "--set-upstream-to", "--unset-upstream",
      "--edit-description", "--track",       "--no-track",
      "--force"};
  for (std::string_view flag : kFlags)
    if (is_equals_or_exact(token, flag))
      return true;
  return false;
}

bool branch_list_flag(const std::string &token) {
  static constexpr std::string_view kExact[] = {
      "--list", "-l", "--show-current", "-a", "-r",
      "-v",     "-vv", "--no-color",    "-z", "--column"};
  for (std::string_view flag : kExact)
    if (token == flag)
      return true;
  return is_equals_or_exact(token, "--format") ||
         is_equals_or_exact(token, "--sort") ||
         is_equals_or_exact(token, "--column");
}

bool tag_write_flag(const std::string &token) {
  static constexpr std::string_view kFlags[] = {
      "-d",           "--delete",   "-a",           "--annotate",
      "-s",           "--sign",     "-f",           "--force",
      "-m",           "--message",  "-F",           "--file",
      "--local-user", "--cleanup",  "--create-reflog"};
  for (std::string_view flag : kFlags)
    if (is_equals_or_exact(token, flag))
      return true;
  return false;
}

bool tag_query_flag(const std::string &token) {
  static constexpr std::string_view kExact[] = {
      "-l",          "--list",      "--contains", "--no-contains",
      "--points-at", "--merged",    "--no-merged", "--columns",
      "--column",    "--no-column", "-n",         "--ignore-case",
      "--no-color"};
  for (std::string_view flag : kExact)
    if (token == flag)
      return true;
  // -n<num> and the equals forms of the query flags.
  if (token.size() > 2 && token[0] == '-' && token[1] == 'n' &&
      token[2] >= '0' && token[2] <= '9')
    return true;
  return is_equals_or_exact(token, "--contains") ||
         is_equals_or_exact(token, "--points-at") ||
         is_equals_or_exact(token, "--merged") ||
         is_equals_or_exact(token, "--no-merged") ||
         is_equals_or_exact(token, "--format") ||
         is_equals_or_exact(token, "--sort");
}

bool symbolic_ref_read_flag(const std::string &token) {
  return token == "-q" || token == "--quiet" || token == "--short" ||
         token == "--no-recurse-submodules";
}

} // namespace

bool argv_is_read_only(const std::vector<std::string> &argv) {
  // Locate the subcommand, skipping global options before it. The value-taking
  // ones consume the next token; an option terminator before the subcommand is
  // not a shape we recognize as a read.
  std::size_t index = 0;
  while (index < argv.size()) {
    const std::string &token = argv[index];
    if (token == "--")
      return false;
    if (token.empty() || token.front() != '-')
      break; // the subcommand
    // Global options that can execute an external program or rewrite config
    // are never read-only: -c can set diff.external / core.pager / aliases,
    // --exec-path can swap git's own binaries, and -p/--paginate can invoke
    // an arbitrary pager.
    if (token == "-c" || token.starts_with("-c") || token == "--config-env" ||
        token.starts_with("--config-env=") || token == "--exec-path" ||
        token.starts_with("--exec-path=") || token == "-p" ||
        token == "--paginate" || token == "--help" || token == "-h" ||
        token.starts_with("-C") || token == "--git-dir" ||
        token.starts_with("--git-dir=") || token == "--work-tree" ||
        token.starts_with("--work-tree=") || token == "--ext-diff" ||
        token == "--textconv" || token == "--filters" ||
        token == "--show-signature")
      return false;
    if (token == "-C" || token == "--git-dir" || token == "--work-tree" ||
        token == "--namespace" || token == "--super-prefix")
      index += 2;
    else
      ++index;
  }
  if (index >= argv.size())
    return false;
  const std::string sub = argv[index];
  const std::vector<std::string> rest(
      argv.begin() + static_cast<std::ptrdiff_t>(index + 1), argv.end());

  // Broad read subcommands: allowed unless they redirect their own output.
  if (sub == "status" || sub == "diff" || sub == "log" || sub == "show" ||
      sub == "rev-parse" || sub == "rev-list" || sub == "ls-files" ||
      sub == "cat-file" || sub == "merge-base" || sub == "for-each-ref" ||
      sub == "diff-tree" || sub == "blame") {
    const bool short_o =
        sub == "diff" || sub == "log" || sub == "show" || sub == "diff-tree";
    for (const std::string &arg : rest) {
      if (arg == "--paginate" || is_equals_or_exact(arg, "--output"))
        return false;
      // Options that run external helpers / signature programs / help
      // viewers are not read-only. The --no-* negations remain allowed.
      if (arg == "--ext-diff" || arg == "--textconv" || arg == "--filters" ||
          arg == "--show-signature" || arg == "--help" || arg == "-h" ||
          arg.find("%G") != std::string::npos)
        return false;
      // `-o <file>` (or -o<file>) redirects output for these subcommands.
      if (short_o && arg.size() >= 2 && arg[0] == '-' && arg[1] == 'o' &&
          (arg.size() == 2 || arg[2] != '-'))
        return false;
    }
    return true;
  }

  // `config` must START with a read form; the rest is bounded by the shape.
  if (sub == "config") {
    if (rest.empty())
      return false;
    const bool get = rest.front() == "--get" || rest.front() == "--get-all";
    const bool list = rest.front() == "--list" || rest.front() == "-l";
    if (!get && !list)
      return false;
    std::size_t positionals = 0;
    for (std::size_t i = 1; i < rest.size(); ++i) {
      const std::string &arg = rest[i];
      if (arg == "--")
        return false;
      if (!arg.empty() && arg.front() == '-') {
        if (!config_read_flag(arg))
          return false;
      } else {
        ++positionals;
      }
    }
    return get ? positionals == 1 : positionals == 0;
  }

  // branch: list/query flags only, at most one pattern with a list flag.
  if (sub == "branch") {
    std::size_t positionals = 0;
    bool has_list = false;
    for (const std::string &arg : rest) {
      if (arg == "--")
        return false;
      if (!arg.empty() && arg.front() == '-') {
        if (branch_write_flag(arg))
          return false;
        if (arg == "--list" || arg == "-l")
          has_list = true;
        if (!branch_list_flag(arg))
          return false;
      } else {
        ++positionals;
        if (positionals > 1)
          return false;
      }
    }
    return positionals == 0 || has_list;
  }

  // tag: list/query flags only, at most one pattern with a query flag.
  if (sub == "tag") {
    std::size_t positionals = 0;
    bool has_query = false;
    for (const std::string &arg : rest) {
      if (arg == "--")
        return false;
      if (!arg.empty() && arg.front() == '-') {
        if (tag_write_flag(arg))
          return false;
        if (!tag_query_flag(arg))
          return false;
        has_query = true;
      } else {
        ++positionals;
        if (positionals > 1)
          return false;
      }
    }
    return positionals == 0 || has_query;
  }

  // remote: bare list, `-v/--verbose`, or `get-url NAME` (local). `remote
  // show NAME` contacts the remote / runs transport helpers, so it is not a
  // client-side read.
  if (sub == "remote") {
    if (rest.empty())
      return true;
    if ((rest.front() == "-v" || rest.front() == "--verbose") &&
        rest.size() == 1)
      return true;
    if (rest.front() == "get-url") {
      if (rest.size() != 2)
        return false;
      const std::string &name = rest[1];
      return !name.empty() && name != "--" && name.front() != '-';
    }
    return false;
  }

  // stash: list/show only; a bare `stash` saves.
  if (sub == "stash") {
    if (rest.empty())
      return false;
    const bool list = rest.front() == "list";
    const bool show = rest.front() == "show";
    if (!list && !show)
      return false;
    std::size_t positionals = 0;
    bool expect_value = false;
    for (std::size_t i = 1; i < rest.size(); ++i) {
      const std::string &arg = rest[i];
      if (arg == "--")
        return false;
      // git forwards diff options here: `--output` redirects to a file, which
      // is a write; external-helper/signature/help options run programs.
      if (is_equals_or_exact(arg, "--output"))
        return false;
      if (arg == "--paginate" || arg == "--ext-diff" ||
          arg == "--textconv" || arg == "--filters" ||
          arg == "--show-signature" || arg == "--help" || arg == "-h" ||
          arg.find("%G") != std::string::npos)
        return false;
      if (expect_value) {
        expect_value = false; // the value of -n / --max-count
        continue;
      }
      if (!arg.empty() && arg.front() == '-') {
        if (arg == "-n" || arg == "--max-count")
          expect_value = true;
      } else {
        ++positionals;
      }
    }
    return show ? positionals <= 1 : positionals == 0;
  }

  // worktree: list only (flags such as --porcelain allowed).
  if (sub == "worktree") {
    if (rest.empty() || rest.front() != "list")
      return false;
    for (std::size_t i = 1; i < rest.size(); ++i) {
      const std::string &arg = rest[i];
      if (arg.empty() || arg == "--" || arg.front() != '-')
        return false;
    }
    return true;
  }

  // symbolic-ref: reading form only (quiet/short flags + exactly one ref).
  if (sub == "symbolic-ref") {
    std::size_t positionals = 0;
    for (const std::string &arg : rest) {
      if (arg == "--")
        return false;
      if (!arg.empty() && arg.front() == '-') {
        if (!symbolic_ref_read_flag(arg))
          return false;
      } else {
        ++positionals;
        if (positionals > 1)
          return false;
      }
    }
    return positionals == 1;
  }

  return false;
}

Command_result run(const std::filesystem::path &repo,
                   const std::vector<std::string> &args,
                   std::chrono::milliseconds timeout,
                   std::stop_token stop,
                   std::vector<std::pair<std::string, std::string>> env) {
  std::vector<std::pair<std::string, std::string>> merged = hygiene_env();
  for (auto &[name, value] : env) {
    bool replaced = false;
    for (auto &[existing_name, existing_value] : merged) {
      if (existing_name == name) {
        existing_value = value;
        replaced = true;
        break;
      }
    }
    if (!replaced)
      merged.emplace_back(std::move(name), std::move(value));
  }
  return execute("git", args, platform::path_to_utf8(repo), timeout, stop,
                 std::move(merged));
}

Command_result run_shell(const std::filesystem::path &repo,
                         const std::string &command_line,
                         std::chrono::milliseconds timeout,
                         std::stop_token stop) {
#if defined(_WIN32)
  return execute("cmd.exe", {"/c", command_line}, platform::path_to_utf8(repo), timeout,
                 stop, shell_hygiene_env());
#else
  return execute("/bin/sh", {"-c", command_line}, platform::path_to_utf8(repo), timeout,
                 stop, shell_hygiene_env());
#endif
}

} // namespace otter::git

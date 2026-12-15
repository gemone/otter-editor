#include "script/language_bindings.h"

#include "log/log.h"
#include "platform/c_toolchain.h"
#include "platform/config.h"
#include "platform/path.h"
#include "syntax/syntax.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <stdexcept>
#include <utility>

namespace otter::script {

const otter::log::Logger Grammar_loader::log_ = {};
const otter::log::Logger Language_bindings::log_ = {};

namespace {

// The cache name for one language: cache_dir()/grammars/<name><ext>.
std::filesystem::path cache_path_for(const std::string &name) {
  const std::filesystem::path cache = platform::cache_dir();
  if (cache.empty())
    return {};
  return cache / "grammars" / (name + std::string(platform::shared_lib_ext()));
}

// Grammar source files: src/parser.c always, src/scanner.c / .cc when the
// checkout ships an external scanner.
std::vector<std::filesystem::path> grammar_sources(const Language_spec &spec) {
  std::vector<std::filesystem::path> sources;
  sources.push_back(spec.source / "src" / "parser.c");
  for (const char *scanner : {"scanner.c", "scanner.cc"}) {
    const auto candidate = spec.source / "src" / scanner;
    std::error_code ec;
    if (std::filesystem::is_regular_file(candidate, ec))
      sources.push_back(candidate);
  }
  return sources;
}

// True when `cache` is newer than every grammar input (mtime cache
// contract; conservative — any unreadable input forces a compile).
bool cache_fresh(const std::filesystem::path &cache,
                 const std::vector<std::filesystem::path> &sources) {
  const auto cache_meta =
      platform::file_metadata(platform::path_to_utf8(cache));
  if (!cache_meta)
    return false;
  for (const auto &source : sources) {
    const auto meta = platform::file_metadata(platform::path_to_utf8(source));
    if (!meta || cache_meta->mtime_ns <= meta->mtime_ns)
      return false; // conservative: any unreadable input forces a compile
  }
  return true;
}

} // namespace

Grammar_loader::~Grammar_loader() {
  // Compile children observe the stop token inside compile_shared_lib's
  // wait loop (the child is killed, a cancelled error is stored), so a
  // destructor join completes in milliseconds even with a compile in
  // flight — shutdown never waits out the 60 s budget.
  for (auto &[name, job] : jobs_)
    if (job->thread.joinable()) {
      job->thread.request_stop();
      job->thread.join();
    }
}

void Grammar_loader::register_language(Language_spec spec,
                                       std::filesystem::path cache_path) {
  if (jobs_.contains(spec.name)) {
    // The in-flight collision is accepted, not an error: the surviving
    // job holds its inputs by value, finishes the build and registers the
    // language + fires on_language_loaded. Throwing here would surface a
    // transient loader condition as a script error — and a reload
    // re-runs init.lua, so the throw would roll the whole config back
    // over a compile that started before it (ruling 1's contract is for
    // genuine script errors, not loader state).
    log_.warning("grammar '{}' is already compiling; ignoring the "
                 "re-registration",
                 spec.name);
    return;
  }
  auto job = std::make_unique<Job>();
  job->spec = spec;
  job->cache_path = std::move(cache_path);
  Job *job_ptr = job.get();
  const std::filesystem::path captured_path = job->cache_path;
  job->thread =
      std::jthread([job_ptr, spec, captured_path, this](std::stop_token stop) {
        const auto store = [&](bool ok, std::string error) {
          std::lock_guard<std::mutex> lock(job_ptr->mutex);
          job_ptr->result = {ok, std::move(error)};
        };
        if (stop.stop_requested()) {
          store(false, "cancelled");
          return;
        }
        const std::vector<std::filesystem::path> sources =
            grammar_sources(spec);
        // The write site creates the leaf dirs (the config.h contract).
        if (const auto made = platform::ensure_dir(captured_path.parent_path());
            !made) {
          store(false, platform::message(made.error()));
          return;
        }
        if (!cache_fresh(captured_path, sources)) {
          compile_count_.fetch_add(1, std::memory_order_relaxed);
          if (const auto built = platform::compile_shared_lib(
                  captured_path, sources, {spec.source / "src"}, stop);
              !built) {
            store(false, platform::message(built.error()));
            return;
          }
        }
        store(true, {});
      });
  jobs_.emplace(spec.name, std::move(job));
  log_.info("grammar '{}' queued for compile ({})", spec.name,
            platform::path_to_utf8(captured_path));
}

void Grammar_loader::drain() {
  for (auto it = jobs_.begin(); it != jobs_.end();) {
    Job &job = *it->second;
    bool completed = false;
    Grammar_loader::Job::Result result;
    {
      std::lock_guard<std::mutex> lock(job.mutex);
      if (job.result) {
        result = std::move(*job.result);
        job.result.reset();
        completed = true;
      }
    }
    if (!completed) {
      ++it; // the thread is still working; try again next tick
      continue;
    }

    const Language_spec &spec = job.spec;
    if (result.ok) {
      // Success: open the library, resolve the entry point, ABI check +
      // registry insert — the language becomes available for the next
      // open. Every failure lands in the same failure path as a compile
      // error.
      platform::Dynamic_library library;
      std::string why;
      std::string detail;
      if (const auto opened = library.open(job.cache_path); !opened) {
        why = "cannot open the compiled grammar";
        detail = platform::message(opened.error());
      } else if (void *sym = library.symbol("tree_sitter_" + spec.name);
                 sym == nullptr) {
        why = "the compiled grammar lacks the tree_sitter entry point";
      } else {
        const auto *language = reinterpret_cast<const TSLanguage *(*)()>(sym)();
        if (language == nullptr)
          why = "tree_sitter_" + spec.name + " returned null";
        else if (auto registered =
                     syntax::Language_registry::instance().register_runtime(
                         spec.name, language, spec.extensions, spec.highlights,
                         std::move(library));
                 !registered) {
          why = "the language was rejected";
          detail = syntax::message(registered.error());
        }
      }
      if (why.empty()) {
        log_.info("runtime language '{}' loaded", spec.name);
        engine_.emit_hook("on_language_loaded", {}, spec.name);
        it = jobs_.erase(it);
        continue;
      }
      result.error = why + (detail.empty() ? "" : ": " + detail);
    }

    // Failure (compile, open, symbol, ABI): one-shot status notice plus a
    // rate-limited log. The language stays unregistered.
    engine_.show_notice("Grammar '" + spec.name + "' failed to load — see log");
    const std::chrono::steady_clock::time_point now =
        std::chrono::steady_clock::now();
    if (auto latch = last_warn_.find(spec.name); latch == last_warn_.end()) {
      last_warn_.emplace(spec.name, now);
      log_.warning("runtime grammar '{}' failed to load: {}", spec.name,
                   result.error);
    } else if (now - latch->second < std::chrono::seconds(60)) {
      // inside the window: the notice fired, the log stays quiet
    } else {
      latch->second = now;
      log_.warning("runtime grammar '{}' failed to load: {}", spec.name,
                   result.error);
    }
    it = jobs_.erase(it);
  }
}

Language_bindings::Language_bindings(ScriptEngine &engine,
                                     std::vector<ApiEntry> *manifest)
    : engine_(engine), manifest_(manifest) {}

void Language_bindings::bind_all(sol::state &lua) {
  // Closures capture copies bound to the engine object and the manifest
  // vector — never `this` (the binder dies when bind_all returns).
  ScriptEngine &engine = engine_;
  std::vector<ApiEntry> *manifest = manifest_;

  sol::table otter = lua["otter"].get_or_create<sol::table>();
  sol::table language = otter["language"].get_or_create<sol::table>();

  // The sync segment (spec §2): validate the spec, compute the cache
  // path, enqueue the background compile. Everything throwing here is a
  // sol2-surfaced script error.
  language.set_function(
      "register", [&engine](const std::string &name, sol::table spec) {
        engine.require_permission(Permission::process_spawn,
                                  "otter.language.register");
        if (name.empty())
          throw std::invalid_argument(
              "register: name must not be empty (it becomes the C symbol "
              "tree_sitter_<name>)");
        for (const char c : name)
          if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_')
            throw std::invalid_argument(
                "register: name must be letters, digits or underscores");
        if (engine.grammar_loader() == nullptr)
          throw std::invalid_argument("register: the engine has no grammar "
                                      "loader (initialize() never ran)");

        if (!spec["source"].is<std::string>() ||
            spec.get<std::string>("source").empty())
          throw std::invalid_argument("register: source = <path> required");
        const std::filesystem::path source =
            platform::path_from_utf8(spec.get<std::string>("source"));

        std::string highlights;
        const sol::object highlights_field = spec["highlights"];
        if (highlights_field.get_type() == sol::type::string)
          highlights = highlights_field.as<std::string>();
        else if (highlights_field.get_type() != sol::type::lua_nil)
          throw std::invalid_argument(
              "register: highlights must be a path string or nil");

        if (!spec["extensions"].is<sol::table>())
          throw std::invalid_argument("register: extensions = {…} required");
        std::vector<std::string> extensions;
        for (const auto &entry : spec.get<sol::table>("extensions")) {
          (void)entry.first;
          if (!entry.second.is<std::string>())
            throw std::invalid_argument(
                "register: extensions must be a table of strings");
          std::string extension = entry.second.as<std::string>();
          if (!extension.empty() && extension.front() == '.')
            extension.erase(0, 1);
          if (extension.empty())
            throw std::invalid_argument(
                "register: extensions must not contain empty strings");
          extensions.push_back(std::move(extension));
        }
        if (extensions.empty())
          throw std::invalid_argument("register: extensions must not be empty");

        // The source is a grammar checkout with src/parser.c (spec §2's
        // fixed layout); the include dir rides along.
        std::error_code ec;
        if (!std::filesystem::is_directory(source, ec))
          throw std::invalid_argument(
              "register: source is not a directory: " +
              platform::path_to_utf8(source));
        if (!std::filesystem::is_regular_file(source / "src" / "parser.c", ec))
          throw std::invalid_argument(
              "register: no src/parser.c under " +
              platform::path_to_utf8(source));

        const std::filesystem::path cache_path = cache_path_for(name);
        if (cache_path.empty())
          throw std::invalid_argument(
              "register: no cache directory (OTTER_CACHE_DIR / XDG_CACHE_HOME "
              "must resolve)");

        engine.grammar_loader()->register_language(
            Language_spec{name, source, highlights, extensions}, cache_path);
      });
  record_api_entry(manifest, "language.register", "name:string, spec:table",
                   "");
}

} // namespace otter::script

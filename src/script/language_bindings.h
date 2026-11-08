// The runtime grammar loader (spec §2): otter.language.register(name,
// spec{source, highlights, extensions}) compiles a grammar checkout into
// cache_dir()/grammars/<name><ext> on a background thread (the Document
// background-scan shape: one jthread, mutex-guarded handoff, main-thread
// poll), then — still on the main thread — opens the library, resolves
// tree_sitter_<name>, ABI-checks and registers the language, and fires
// on_language_loaded. A failure is a one-shot status notice plus a
// rate-limited log; the language stays unregistered.

#pragma once

#include "script/api_bindings.h"

#include <sol/sol.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace otter::log {
class Logger;
}

namespace otter::script {

// One registered runtime language request (validated by
// otter.language.register, compiled on the loader's worker thread).
struct Language_spec {
  std::string name;             // C symbol component (tree_sitter_<name>)
  std::filesystem::path source; // grammar checkout root
  std::string highlights;       // highlights.scm path, empty = none
  std::vector<std::string> extensions; // dot-less ("hosts", not ".hosts")
};

// The engine-owned background compiler. One jthread per language job;
// completions are consumed by the main thread through drain() (the
// ScriptEngine::tick entry).
class Grammar_loader {
  static const otter::log::Logger log_;

public:
  explicit Grammar_loader(ScriptEngine &engine) : engine_(engine) {}

  Grammar_loader(const Grammar_loader &) = delete;
  Grammar_loader &operator=(const Grammar_loader &) = delete;

  ~Grammar_loader(); // stops and joins any running compile

  // The sync segment of otter.language.register: a build for `name`
  // already in flight is accepted with a warning (no second job — the
  // in-flight job holds its inputs by value, finishes the build, and
  // registers the language + fires on_language_loaded), so a reload
  // re-running init.lua cannot fail over a compile that started before
  // it. Genuine spec-validation failures throw from the Lua binding.
  void register_language(Language_spec spec, std::filesystem::path cache_path);

  // Main-thread completion processing (ScriptEngine::tick).
  void drain();

  // How many background compile operations ran (mtime skips excluded) —
  // the test-visible cache contract.
  std::size_t compile_count() const { return compile_count_.load(); }

private:
  struct Job {
    Language_spec spec;
    std::filesystem::path cache_path;
    std::jthread thread;
    std::mutex mutex;
    struct Result {
      bool ok = false;
      std::string error;
    };
    std::optional<Result> result; // set once; the mutex-guarded handoff
  };

  ScriptEngine &engine_;
  // Main-thread-only: written by register_language/drain, both called on
  // the main thread (bind_all and tick).
  std::unordered_map<std::string, std::unique_ptr<Job>> jobs_;
  std::atomic<std::size_t> compile_count_{0};
  // One warning per language per 60 s (the failure path may repeat).
  std::unordered_map<std::string, std::chrono::steady_clock::time_point>
      last_warn_;
};

// The Lua-facing registration surface (spec §0's otter.language table).
class Language_bindings {
  static const otter::log::Logger log_;

public:
  Language_bindings(ScriptEngine &engine, std::vector<ApiEntry> *manifest);

  void bind_all(sol::state &lua);

private:
  ScriptEngine &engine_;
  std::vector<ApiEntry> *manifest_;
};

} // namespace otter::script

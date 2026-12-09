// The status cache: one repository snapshot behind a pull-based policy.
//
// State_cache never owns a thread and never installs on its own. Callers ask
// ensure_fresh() (the panel is visible, the tree wants marks, Lua read the
// status) and drain poll() on the frame seam. All policy — TTL, dirty,
// dedupe, generation, install, clear — lives here so Client stays a sealed
// execute-and-parse seam.
//
// THREAD CONTRACT. Every method is main-thread only. A submitted job carries
// only its shared slot and root; the worker never touches this object. The
// owning state declares Client BEFORE State_cache, so the executor outlives
// the cache and its worker joins after the cache is gone.

#pragma once

#include "git/status.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>

namespace otter::git {

class Client;

class State_cache {
public:
  explicit State_cache(Client &client);
  ~State_cache();

  State_cache(const State_cache &) = delete;
  State_cache &operator=(const State_cache &) = delete;

  // Points the cache at a repository root (or clears it). Callers pass the
  // canonical discovered root; an alternate spelling of the same directory
  // counts as a new root. A changed root bumps the generation, drops the
  // snapshot and cancels the in-flight job (a queued one skips its git
  // process; a running one finishes but its result is dropped).
  void bind(std::optional<std::filesystem::path> repo_root);

  const std::optional<std::filesystem::path> &root() const;

  // The installed snapshot, or nullopt before the first install / after a
  // no-repository result / after invalidate_status(). The reference is owned
  // by the cache and is invalidated by bind()/poll()/invalidate_*(): hold a
  // copy when it must outlive a frame seam.
  const std::optional<Repo_status> &get() const;

  // Submits only when the snapshot is cold, dirty or TTL-expired AND no job
  // is in flight. True iff a job was submitted.
  bool ensure_fresh();

  // Installs the current-generation result, then clears the job. A
  // no-repository result clears the snapshot; a failure keeps it; a stale
  // result is dropped and marks the cache dirty. True iff a current-
  // generation result installed or a no-repository result cleared a
  // non-empty snapshot.
  bool poll();

  // Forces the next ensure_fresh() to submit even inside the TTL; the
  // current snapshot stays visible. Survives an in-flight job.
  void mark_dirty();

  // Drops the snapshot and bumps the generation: an in-flight result is
  // dropped, and the next ensure_fresh() refetches after it settles.
  void invalidate_status();

  // checkout/reset/merge: everything is stale. Today this is the same as
  // invalidate_status().
  void invalidate_all();

  bool in_flight() const;

  std::uint64_t generation() const;

  // Monotonic content sequence: bumped whenever get() changes (a bind, an
  // install, or a no-repository clear). Consumers that derive material from
  // the snapshot (the git panel's rows) rebuild only when it moves.
  std::uint64_t install_seq() const;

  // Monotonic event sequence: one per mark_dirty(). Derived material that
  // does not follow the porcelain bytes (the ref lists: a branch can appear
  // or vanish with no working-tree change at all) watches this instead.
  std::uint64_t events() const;

  // Diagnostics/tests: one per accepted job.
  std::uint64_t submissions() const;

  void set_ttl(std::chrono::milliseconds ttl);
  std::chrono::milliseconds ttl() const;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace otter::git

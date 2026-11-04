// Commands: the single entity behind key bindings, M-x and which-key.
// A command bundles a stable id, a unique name, a description and a
// handler; keymaps store ids, never handlers, so rebinding and overriding
// never dangle.

#pragma once

#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace otter::command {

using CommandId = std::uint64_t;

enum class Error_code {
  empty_name,
  duplicate_name,
  unknown_command,
  no_handler,
  handler_failed,
};

struct Error {
  Error_code code = Error_code::empty_name;
  std::string name;   // command name when known
  std::string detail; // handler / Lua error text
};

template <class T> using Result = std::expected<T, Error>;

// A command body reports failure as a value: no exception crosses the
// registry or the Lua boundary.
using Handler = std::function<Result<void>()>;

std::string message(const Error &error);

struct Command {
  CommandId id = 0;
  std::string name;        // unique, the M-x / lookup key
  std::string description; // which-key and M-x display text
  std::string category;    // coarse grouping ("edit", "file", "app", ...)
  Handler handler;
  bool visible_in_mx = true;
  bool visible_in_which_key = true;
};

class CommandRegistry {
public:
  // Register a command; returns its id. A duplicate name is an error
  // unless override is set — overriding KEEPS the original id so every
  // keymap binding follows the new implementation.
  [[nodiscard]] Result<CommandId> register_command(Command cmd,
                                                   bool override = false);
  // Remove a command. Keymaps still holding the id are cleaned up by the
  // caller (the registry knows nothing about keymaps — the dependency is
  // one-way); do that before calling this or bindings dangle briefly.
  bool unregister_command(CommandId id);

  // Stable pointer (unique_ptr-backed, rehash-safe); null when unknown.
  Command *get(CommandId id);
  const Command *get(CommandId id) const;
  Command *find_by_name(std::string_view name);
  const Command *find_by_name(std::string_view name) const;

  // Run a command. Unknown ids and handler failures are values; the
  // caller decides whether to log, notice or ignore them.
  Result<void> execute(CommandId id);

  // M-x candidates: visible commands, ordered by name.
  std::vector<const Command *> list_for_mx() const;
  // Case-insensitive substring search over name and description.
  std::vector<const Command *> search(std::string_view query) const;
  const std::string &description_of(CommandId id) const;

  // Every command, ordered by name (config rollback snapshots these).
  std::vector<const Command *> all() const;
  // Put a snapshotted command back under its ORIGINAL id (config
  // rollback): bindings captured before the script keep working. Only
  // for ids not currently registered — re-adding an existing name goes
  // through register_command(override).
  void restore(Command cmd);

  std::size_t size() const { return by_id_.size(); }

private:
  std::unordered_map<CommandId, std::unique_ptr<Command>> by_id_;
  std::unordered_map<std::string, CommandId> by_name_;
  CommandId next_id_ = 1;
  // list_for_mx's sorted snapshot; invalidated by every mutation above
  mutable std::optional<std::vector<const Command *>> mx_cache_;
};

} // namespace otter::command

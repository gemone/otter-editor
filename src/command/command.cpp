#include "command/command.h"

#include <algorithm>
#include <cctype>
#include <utility>

namespace otter::command {

std::string message(const Error &error) {
  switch (error.code) {
  case Error_code::empty_name:
    return "command name must not be empty";
  case Error_code::duplicate_name:
    return "duplicate command name: '" + error.name + "'";
  case Error_code::unknown_command:
    return "unknown command: '" + error.name + "'";
  case Error_code::no_handler:
    return "command has no handler: '" + error.name + "'";
  case Error_code::handler_failed:
    return "command '" + error.name + "' failed: " + error.detail;
  }
  return "command error";
}

Result<CommandId> CommandRegistry::register_command(Command cmd,
                                                    bool override) {
  if (cmd.name.empty())
    return std::unexpected(Error{Error_code::empty_name, ""});
  mx_cache_.reset();

  if (const auto it = by_name_.find(cmd.name); it != by_name_.end()) {
    if (!override)
      return std::unexpected(Error{Error_code::duplicate_name, cmd.name});
    // keep the id: bindings reference it and must follow the new handler
    const CommandId id = it->second;
    cmd.id = id;
    *by_id_.at(id) = std::move(cmd);
    return id;
  }

  cmd.id = next_id_++;
  const CommandId id = cmd.id;
  by_name_.emplace(cmd.name, id);
  by_id_.emplace(id, std::make_unique<Command>(std::move(cmd)));
  return id;
}

bool CommandRegistry::unregister_command(CommandId id) {
  const auto it = by_id_.find(id);
  if (it == by_id_.end())
    return false;
  mx_cache_.reset();
  by_name_.erase(it->second->name);
  by_id_.erase(it);
  return true;
}

Command *CommandRegistry::get(CommandId id) {
  const auto it = by_id_.find(id);
  return it == by_id_.end() ? nullptr : it->second.get();
}

const Command *CommandRegistry::get(CommandId id) const {
  return const_cast<CommandRegistry *>(this)->get(id);
}

Command *CommandRegistry::find_by_name(std::string_view name) {
  const auto it = by_name_.find(std::string(name));
  return it == by_name_.end() ? nullptr : get(it->second);
}

const Command *CommandRegistry::find_by_name(std::string_view name) const {
  return const_cast<CommandRegistry *>(this)->find_by_name(name);
}

Result<void> CommandRegistry::execute(CommandId id) {
  const Command *cmd = get(id);
  if (!cmd)
    return std::unexpected(Error{Error_code::unknown_command, "", ""});
  if (!cmd->handler)
    return std::unexpected(Error{Error_code::no_handler, cmd->name});
  return cmd->handler();
}

namespace {

bool contains_case_insensitive(std::string_view haystack,
                               std::string_view needle) {
  if (needle.empty())
    return true;
  const auto lower = [](char c) {
    return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  };
  std::string lo{needle}; // lowered once — the loop-invariant part
  for (char &c : lo)
    c = lower(c);
  return std::search(haystack.begin(), haystack.end(), lo.begin(), lo.end(),
                     [&](char a, char b) { return lower(a) == b; }) !=
         haystack.end();
}

} // namespace

std::vector<const Command *> CommandRegistry::list_for_mx() const {
  // cached: the sorted visible set only changes when the registry mutates,
  // and M-x re-filters on every keystroke
  if (!mx_cache_) {
    std::vector<const Command *> sorted;
    for (const Command *cmd : all())
      if (cmd->visible_in_mx)
        sorted.push_back(cmd);
    mx_cache_ = std::move(sorted);
  }
  return *mx_cache_;
}

std::vector<const Command *>
CommandRegistry::search(std::string_view query) const {
  std::vector<const Command *> out;
  for (const Command *cmd : list_for_mx()) {
    if (contains_case_insensitive(cmd->name, query) ||
        contains_case_insensitive(cmd->description, query))
      out.push_back(cmd);
  }
  return out;
}

const std::string &CommandRegistry::description_of(CommandId id) const {
  static const std::string kEmpty;
  const Command *cmd = get(id);
  return cmd ? cmd->description : kEmpty;
}

std::vector<const Command *> CommandRegistry::all() const {
  std::vector<const Command *> out;
  out.reserve(by_id_.size());
  for (const auto &[id, cmd] : by_id_)
    out.push_back(cmd.get());
  std::sort(out.begin(), out.end(), [](const Command *a, const Command *b) {
    return a->name < b->name;
  });
  return out;
}

void CommandRegistry::restore(Command cmd) {
  if (by_id_.contains(cmd.id))
    return; // id still live: register_command(override) is the path
  mx_cache_.reset();
  by_name_.erase(cmd.name); // drop whatever took the name, if anything
  const CommandId id = cmd.id;
  by_name_.emplace(cmd.name, id);
  by_id_.emplace(id, std::make_unique<Command>(std::move(cmd)));
  if (next_id_ <= id)
    next_id_ = id + 1; // monotonic ids must never collide with restores
}

} // namespace otter::command

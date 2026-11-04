// The prefix tree: the one and only binding mechanism. Arbitrary-length
// key sequences, O(depth) dispatch, and the candidate data which-key
// renders. Keymaps store command ids (never handlers) so rebinding and
// command overrides never dangle.

#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "command/command.h"
#include "key/key.h"

namespace otter::keymap {

enum class Bind_error_code {
  empty_sequence,
  invalid_command,
};

struct Bind_error {
  Bind_error_code code = Bind_error_code::empty_sequence;
};

template <class T> using Result = std::expected<T, Bind_error>;

std::string message(const Bind_error &error);

class Keymap {
public:
  enum class Status { pending, matched, not_found };
  struct Feed_result {
    Status status = Status::not_found;
    command::CommandId command = 0;
    // Set when an ambiguous prefix fired its own binding before the key
    // was retried from the root (the _self case): the dispatcher runs
    // this command first, then handles `status`/`command`.
    command::CommandId prefix_fired = 0;
    bool operator==(const Feed_result &) const = default;
  };

  // Bind seq -> id; returns the binding the node held before, if any.
  // Rebinding clears any pending sequence (the tree changed under it).
  // An empty sequence or a zero id is rejected as a value.
  [[nodiscard]] Result<std::optional<command::CommandId>>
  bind(std::span<const key::Key> seq, command::CommandId id);
  bool unbind(std::span<const key::Key> seq);
  std::optional<command::CommandId> lookup(std::span<const key::Key> seq) const;
  void clear();
  std::size_t binding_count() const { return root_.subtree_bindings; }

  // Feed one key of a sequence. matched: the sequence is complete and
  // pending is cleared. pending: awaiting more keys. not_found: the key
  // fits no binding; pending is cleared.
  Feed_result feed(const key::Key &k);
  void reset_pending() { pending_.clear(); }
  bool has_pending() const { return !pending_.empty(); }
  const key::KeySequence &pending() const { return pending_; }

  // which-key data: the keys that continue `prefix`, with their immediate
  // command (if the child node is a leaf binding) and how many deeper
  // bindings hang below it. Sorted by key for a stable panel.
  struct Candidate {
    key::Key next_key;
    std::optional<command::CommandId> command;
    std::size_t deeper_count;
  };
  std::vector<Candidate> candidates(std::span<const key::Key> prefix) const;

  // Drop every binding of `id` (command unregistration); returns how many
  // went away.
  std::size_t remove_command(command::CommandId id);

  std::vector<std::pair<key::KeySequence, command::CommandId>>
  list_bindings() const;

private:
  struct Node {
    std::unordered_map<std::uint64_t, std::unique_ptr<Node>> children;
    std::optional<command::CommandId> command; // set = this node is a binding
    std::size_t subtree_bindings = 0;          // bindings at or below
  };
  static std::uint64_t key_hash(const key::Key &k) {
    return (static_cast<std::uint64_t>(k.code) << 8) | k.mods;
  }
  static key::Key key_from_hash(std::uint64_t h) {
    return {static_cast<std::uint32_t>(h >> 8),
            static_cast<std::uint8_t>(h & 0xFF)};
  }
  const Node *descend(std::span<const key::Key> seq) const;
  // Recursive arm of remove_command: strip `id` below `node`, prune the
  // emptied branches, and report how many bindings went away.
  std::size_t remove_below(Node &node, command::CommandId id);

  Node root_;
  key::KeySequence pending_;
};

} // namespace otter::keymap

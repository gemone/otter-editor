#include "keymap/keymap.h"

#include <algorithm>
#include <stdexcept>

namespace otter::keymap {

const Keymap::Node *Keymap::descend(std::span<const key::Key> seq) const {
  const Node *node = &root_;
  for (const key::Key &k : seq) {
    const auto it = node->children.find(key_hash(k));
    if (it == node->children.end())
      return nullptr;
    node = it->second.get();
  }
  return node;
}

std::optional<command::CommandId> Keymap::bind(std::span<const key::Key> seq,
                                               command::CommandId id) {
  if (seq.empty())
    throw std::invalid_argument("empty key sequence");
  if (id == 0)
    throw std::invalid_argument("command id must be nonzero");

  std::vector<Node *> path;
  path.reserve(seq.size() + 1);
  Node *node = &root_;
  path.push_back(node);
  for (const key::Key &k : seq) {
    const std::uint64_t h = key_hash(k);
    const auto [it, inserted] = node->children.emplace(h, nullptr);
    if (inserted)
      it->second = std::make_unique<Node>();
    node = it->second.get();
    path.push_back(node);
  }

  const std::optional<command::CommandId> old = node->command;
  node->command = id;
  if (!old.has_value()) {
    for (Node *n : path)
      ++n->subtree_bindings;
  }
  pending_.clear(); // the tree changed under any half-typed sequence
  return old;
}

bool Keymap::unbind(std::span<const key::Key> seq) {
  if (seq.empty())
    return false;
  // walk with parent tracking so the emptied tail can be pruned
  std::vector<Node *> path;
  path.reserve(seq.size() + 1);
  Node *node = &root_;
  path.push_back(node);
  for (const key::Key &k : seq) {
    const auto it = node->children.find(key_hash(k));
    if (it == node->children.end())
      return false;
    node = it->second.get();
    path.push_back(node);
  }
  if (!node->command)
    return false;

  node->command.reset();
  for (Node *n : path)
    --n->subtree_bindings;
  // prune childless, bindingless tail nodes so the trie stays canonical
  for (std::size_t i = path.size() - 1; i > 0; --i) {
    Node *child = path[i];
    if (child->command || !child->children.empty())
      break;
    path[i - 1]->children.erase(key_hash(seq[i - 1]));
  }
  pending_.clear();
  return true;
}

std::optional<command::CommandId>
Keymap::lookup(std::span<const key::Key> seq) const {
  const Node *node = descend(seq);
  return node ? node->command : std::optional<command::CommandId>{};
}

void Keymap::clear() {
  root_ = Node{};
  pending_.clear();
}

Keymap::Result Keymap::feed(const key::Key &k) {
  const Node *node = &root_;
  for (const key::Key &p : pending_) {
    node = node->children.at(key_hash(p)).get(); // pending walks live edges
  }

  const auto it = node->children.find(key_hash(k));
  if (it != node->children.end()) {
    const Node &child = *it->second;
    pending_.push_back(k);
    if (child.children.empty()) {
      // a leaf is necessarily a binding's terminal node
      Result r;
      if (child.command) {
        r.status = Status::matched;
        r.command = *child.command;
      } else {
        r.status = Status::not_found;
      }
      pending_.clear();
      return r;
    }
    return {Status::pending, 0, 0};
  }

  // the key continues nothing. If the stalled node is itself a binding
  // ("g" bound while "g g" was being typed), fire that binding and retry
  // the key from the root — it may start a whole other sequence.
  if (node->command && !pending_.empty()) {
    const command::CommandId prefix_cmd = *node->command;
    pending_.clear();
    Result retry = feed(k); // pending_ is empty: plain root dispatch
    retry.prefix_fired = prefix_cmd;
    return retry;
  }

  pending_.clear();
  return {Status::not_found, 0, 0};
}

std::optional<command::CommandId> Keymap::resolve_on_timeout() const {
  const Node *node = &root_;
  std::optional<command::CommandId> deepest;
  for (const key::Key &p : pending_) {
    const auto it = node->children.find(key_hash(p));
    if (it == node->children.end())
      break;
    node = it->second.get();
    if (node->command)
      deepest = node->command;
  }
  return deepest;
}

std::vector<Keymap::Candidate>
Keymap::candidates(std::span<const key::Key> prefix) const {
  std::vector<Candidate> out;
  const Node *node = descend(prefix);
  if (!node)
    return out;
  for (const auto &[h, child] : node->children) {
    const std::size_t deeper =
        child->subtree_bindings - (child->command ? 1 : 0);
    out.push_back(
        {key_from_hash(h), child->command, std::min<std::size_t>(deeper, 99)});
  }
  std::sort(out.begin(), out.end(), [](const Candidate &a, const Candidate &b) {
    return a.next_key.code != b.next_key.code
               ? a.next_key.code < b.next_key.code
               : a.next_key.mods < b.next_key.mods;
  });
  return out;
}

std::size_t Keymap::remove_command(command::CommandId id) {
  const std::size_t removed = remove_below(root_, id);
  pending_.clear();
  return removed;
}

std::size_t Keymap::remove_below(Node &node, command::CommandId id) {
  std::size_t removed = 0;
  for (auto it = node.children.begin(); it != node.children.end();) {
    removed += remove_below(*it->second, id);
    if (!it->second->command && it->second->children.empty())
      it = node.children.erase(it); // pruned: nothing hangs here anymore
    else
      ++it;
  }
  if (node.command == id) {
    node.command.reset();
    ++removed;
  }
  node.subtree_bindings -= removed;
  return removed;
}

std::vector<std::pair<key::KeySequence, command::CommandId>>
Keymap::list_bindings() const {
  std::vector<std::pair<key::KeySequence, command::CommandId>> out;
  key::KeySequence path;
  const auto walk = [&](const Node &node, auto &self) -> void {
    if (node.command)
      out.emplace_back(path, *node.command);
    std::vector<std::uint64_t> hashes;
    hashes.reserve(node.children.size());
    for (const auto &[h, child] : node.children)
      hashes.push_back(h);
    std::sort(hashes.begin(), hashes.end());
    for (const std::uint64_t h : hashes) {
      path.push_back(key_from_hash(h));
      self(*node.children.at(h), self);
      path.pop_back();
    }
  };
  walk(root_, walk);
  return out;
}

} // namespace otter::keymap

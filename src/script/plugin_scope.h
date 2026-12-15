// The active plugin owner, phase 20. Every Lua file runs under its owner id
// and every stored callback re-pushes the owner that registered it, so a
// permission check sees the code that is actually running — not the caller
// that happened to trigger it.
//
// The stack starts empty: an empty owner is the host (C++/tests/direct
// safe_script), which the catalog treats as trusted. A Plugin_scope always
// pushes, including an empty owner, so a host callback invoked from inside
// a plugin shadows the plugin owner instead of inheriting it.
#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace otter::script {

class Owner_stack {
public:
  void push(std::string owner) { stack_.push_back(std::move(owner)); }
  void pop() {
    if (!stack_.empty())
      stack_.pop_back();
  }
  void clear() { stack_.clear(); }

  [[nodiscard]] std::string_view current() const {
    return stack_.empty() ? std::string_view{}
                          : std::string_view{stack_.back()};
  }
  [[nodiscard]] std::size_t depth() const { return stack_.size(); }

private:
  std::vector<std::string> stack_;
};

// RAII push/pop. Null is legal (registry-only tests construct registries
// without an engine), in which case the scope is a no-op.
class Plugin_scope {
public:
  Plugin_scope(Owner_stack *stack, std::string_view owner) : stack_(stack) {
    if (stack_ != nullptr)
      stack_->push(std::string(owner));
  }
  ~Plugin_scope() {
    if (stack_ != nullptr)
      stack_->pop();
  }

  Plugin_scope(const Plugin_scope &) = delete;
  Plugin_scope &operator=(const Plugin_scope &) = delete;

private:
  Owner_stack *stack_ = nullptr;
};

} // namespace otter::script

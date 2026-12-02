#include "app/macro.h"

#include <utility>

namespace otter::app {

void Macro_book::start(std::string name) {
  if (name.empty())
    name = "default";
  recording_ = std::move(name);
  draft_.clear();
}

void Macro_book::stop() {
  if (recording_.empty())
    return;
  // The stop key (normal-mode q) is recorded before the command runs; it is
  // the marker that ends the macro, never part of it. Only an unmodified q
  // can be the stop binding, so a modifier chord is left alone.
  if (!draft_.empty()) {
    const Macro_event &last = draft_.back();
    if (last.kind == Macro_event::Kind::key && last.key.code == 'q' &&
        last.key.mods == key::mod_none)
      draft_.pop_back();
  }
  if (draft_.empty()) {
    recording_.clear();
    return; // an empty macro would only shadow an older one under this name
  }
  macros_[recording_] = std::move(draft_);
  last_ = recording_;
  draft_.clear();
  recording_.clear();
}

void Macro_book::record_key(const key::Key &key) {
  if (recording_.empty() || key::is_modifier_key(key.code))
    return;
  Macro_event event;
  event.kind = Macro_event::Kind::key;
  event.key = key;
  draft_.push_back(std::move(event));
}

void Macro_book::record_text(std::string text) {
  if (recording_.empty() || text.empty())
    return;
  Macro_event event;
  event.kind = Macro_event::Kind::text;
  event.text = std::move(text);
  draft_.push_back(std::move(event));
}

const std::vector<Macro_event> *Macro_book::find(std::string_view name) const {
  const auto it = macros_.find(std::string(name));
  return it == macros_.end() ? nullptr : &it->second;
}

std::vector<std::string> Macro_book::names() const {
  std::vector<std::string> out;
  out.reserve(macros_.size());
  for (const auto &[name, events] : macros_) {
    (void)events;
    out.push_back(name);
  }
  return out;
}

void Macro_book::clear() {
  macros_.clear();
  draft_.clear();
  recording_.clear();
  last_.clear();
}

} // namespace otter::app

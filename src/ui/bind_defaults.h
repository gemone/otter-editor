// Panel key-layer wiring: every panel exposes the same static table of
// default sequences and binds it once commands exist. Keeping the loop here
// means a new panel supplies only its table instead of copying the
// parse/lookup/skip block.

#pragma once

#include <span>
#include <string_view>

#include "command/command.h"
#include "key/key.h"
#include "keymap/keymap.h"

namespace otter::ui {

struct Binding {
  std::string_view seq;
  std::string_view command;
};

inline void bind_defaults(keymap::Keymap &keymap,
                          const command::CommandRegistry &commands,
                          std::span<const Binding> defaults) {
  for (const Binding &entry : defaults) {
    const command::Command *cmd = commands.find_by_name(entry.command);
    const auto seq = key::parse_seq(entry.seq);
    // A missing command or unparsable sequence is a wiring mistake; keep the
    // other bindings rather than aborting the whole layer.
    if (cmd == nullptr || !seq)
      continue;
    static_cast<void>(keymap.bind(*seq, cmd->id));
  }
}

} // namespace otter::ui

// One UTF-8 line editor: the buffer+caret pair that the four overlay
// surfaces (M-x palette, prompt dialog, fuzzy finder, file browser) each
// carried and re-implemented — the same caret math four times. Ops snap
// to codepoint boundaries exactly like the math they replace; a caret
// that somehow lands mid-codepoint snaps back to its lead byte on the
// next move.
#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace otter::app {

struct Line_edit {
  std::string buffer;
  std::size_t caret = 0; // byte offset; always a codepoint boundary

  bool empty() const { return buffer.empty(); }

  // A UTF-8 continuation byte (10xx'xxxx).
  static bool continuation(char c) {
    return (static_cast<unsigned char>(c) & 0xC0) == 0x80;
  }

  // Erase the codepoint before the caret; no-op at the start.
  void erase_before() {
    if (caret == 0)
      return;
    std::size_t b = caret;
    while (b > 0 && continuation(buffer[b - 1]))
      --b;
    if (b > 0)
      --b; // the lead byte
    buffer.erase(b, caret - b);
    caret = b;
  }

  // Erase the codepoint at the caret; no-op at the end.
  void erase_ahead() {
    if (caret >= buffer.size())
      return;
    std::size_t e = caret + 1;
    while (e < buffer.size() && continuation(buffer[e]))
      ++e;
    buffer.erase(caret, e - caret);
  }

  // Move to the previous/next codepoint boundary; clamp at the ends.
  void move_left() {
    if (caret == 0)
      return;
    --caret;
    while (caret > 0 && continuation(buffer[caret]))
      --caret;
  }

  void move_right() {
    if (caret >= buffer.size())
      return;
    ++caret;
    while (caret < buffer.size() && continuation(buffer[caret]))
      ++caret;
  }

  void move_start() { caret = 0; }
  void move_end() { caret = buffer.size(); }

  // Erase from the caret to the end of the line.
  void kill_to_end() { buffer.erase(caret); }

  // Insert UTF-8 text at the caret.
  void insert(std::string_view text) {
    buffer.insert(caret, text);
    caret += text.size();
  }
};

} // namespace otter::app

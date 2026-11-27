// Key definitions, parsing and formatting — the vocabulary of the keymap.
// No SDL dependency: the code values below mirror SDL3 keycodes (verified
// by static_asserts in sdl.cpp, the one TU that sees SDL headers), so the
// sdl layer passes keycodes through as plain integers.

#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace otter::key::alias {
class Name_registry;
}

namespace otter::key {

// Modifier bitmask. Left/right variants fold together; "meta" resolves to
// alt at parse time and is never stored.
enum Modifier : std::uint8_t {
  mod_none = 0,
  mod_ctrl = 1 << 0,
  mod_shift = 1 << 1,
  mod_alt = 1 << 2,
  mod_super = 1 << 3,
  mod_hyper = 1 << 4,
};

inline constexpr std::uint8_t operator|(Modifier a, Modifier b) {
  return static_cast<std::uint8_t>(a) | static_cast<std::uint8_t>(b);
}
inline constexpr std::uint8_t operator&(std::uint8_t a, Modifier b) {
  return a & static_cast<std::uint8_t>(b);
}

struct Key {
  // SDL keycode, letters always lowercase ('a' == 0x61); extended keys
  // (arrows, F-rows, ...) carry the 0x4000'0000 scancode bit.
  std::uint32_t code = 0;
  std::uint8_t mods = mod_none;
  bool operator==(const Key &) const = default;
};

using KeySequence = std::vector<Key>;

// Keycode constants — values identical to SDL3's SDLK_* (checked in
// sdl.cpp). Printable and control keys are their ASCII code points;
// extended keys are 0x4000'0000 | usb-scancode.
inline constexpr std::uint32_t kExtendedBit = 0x4000'0000u;
// Modifier keys themselves: SDL delivers scancode key_downs while the
// user is HOLDING them (starting a chord) — they are never chords, so
// dispatch must filter them out before touching any keymap.
inline constexpr std::uint32_t kLCtrl = kExtendedBit | 0xE0;
inline constexpr std::uint32_t kRCtrl = kExtendedBit | 0xE4;
inline constexpr std::uint32_t kLShift = kExtendedBit | 0xE1;
inline constexpr std::uint32_t kRShift = kExtendedBit | 0xE5;
inline constexpr std::uint32_t kLAlt = kExtendedBit | 0xE2;
inline constexpr std::uint32_t kRAlt = kExtendedBit | 0xE6;
inline constexpr std::uint32_t kLGui = kExtendedBit | 0xE3;
inline constexpr std::uint32_t kRGui = kExtendedBit | 0xE7;
// Mouse gestures as keymap codes: the App turns a click/drag into one of
// these pseudo-keys so pointer bindings live in the same configurable
// keymap as keyboard chords (<mouse-left>, ctrl-<mouse-left>, ...).
inline constexpr std::uint32_t kMouseBase = kExtendedBit | 0x1'0000u;
inline constexpr std::uint32_t kMouseLeft = kMouseBase | 1;
inline constexpr std::uint32_t kMouseDouble = kMouseBase | 2;
inline constexpr std::uint32_t kMouseTriple = kMouseBase | 3;
inline constexpr std::uint32_t kMouseDrag = kMouseBase | 4;
// One wheel notch (the app folds fractional trackpad motion first).
inline constexpr std::uint32_t kMouseWheelUp = kMouseBase | 5;
inline constexpr std::uint32_t kMouseWheelDown = kMouseBase | 6;
// Scrollbar gestures share this space: the App hit-tests the overlay bars
// on a press and dispatches the bar's pseudo key instead of <mouse-left>.
// A press enters the bar; motion while dragging becomes <scrollbar-drag>;
// the button release is its own event (<mouse-release>).
inline constexpr std::uint32_t kMouseRelease = kMouseBase | 7;
inline constexpr std::uint32_t kScrollbarVertical = kMouseBase | 8;
inline constexpr std::uint32_t kScrollbarHorizontal = kMouseBase | 9;
inline constexpr std::uint32_t kScrollbarDrag = kMouseBase | 10;
// Right-button press (the context-menu gesture; chords like ctrl-<mouse-right>
// are ordinary keymap rows). A right RELEASE is deliberately not a key: the
// App drops it before the gesture layer, so no <mouse-right-up> exists.
inline constexpr std::uint32_t kMouseRight = kMouseBase | 11;

inline constexpr bool is_modifier_key(std::uint32_t code) {
  switch (code) {
  case kLCtrl:
  case kRCtrl:
  case kLShift:
  case kRShift:
  case kLAlt:
  case kRAlt:
  case kLGui:
  case kRGui:
    return true;
  }
  return false;
}
inline constexpr std::uint32_t kEsc = 0x1B;  // '\033'
inline constexpr std::uint32_t kRet = 0x0D;  // '\r' (SDL reports CR)
inline constexpr std::uint32_t kBspc = 0x08; // '\b'
inline constexpr std::uint32_t kTab = 0x09;  // '\t'
inline constexpr std::uint32_t kSpace = 0x20;
inline constexpr std::uint32_t kDel = 0x7F;
inline constexpr std::uint32_t kIns = kExtendedBit | 0x49;
inline constexpr std::uint32_t kHome = kExtendedBit | 0x4A;
inline constexpr std::uint32_t kPgUp = kExtendedBit | 0x4B;
inline constexpr std::uint32_t kEnd = kExtendedBit | 0x4D;
inline constexpr std::uint32_t kPgDn = kExtendedBit | 0x4E;
inline constexpr std::uint32_t kRight = kExtendedBit | 0x4F;
inline constexpr std::uint32_t kLeft = kExtendedBit | 0x50;
inline constexpr std::uint32_t kDown = kExtendedBit | 0x51;
inline constexpr std::uint32_t kUp = kExtendedBit | 0x52;
// F1..F12 = extended | 0x3A..0x45, F13..F24 = extended | 0x68..0x73.
inline constexpr std::uint32_t f_key(int n) {
  return kExtendedBit |
         (n >= 1 && n <= 12 ? static_cast<std::uint32_t>(0x3A + n - 1)
                            : static_cast<std::uint32_t>(0x68 + n - 13));
}

// The Leader key: a user-settable prefix that stands in for custom
// sequences. Defaults to space.
void set_leader(Key k);
Key leader_key();

// Grammar:  key := modifier "-" (modifier "-")* base
//           base := single char | "<" special name ">"
// A single uppercase letter implies shift ("G" == shift-g). Modifiers may
// appear in any order and repeat. "<leader>" expands to leader_key().
// Parse failures are values: the error names the offending token and its
// byte position in the input.
enum class Parse_error_code {
  empty,
  empty_sequence,
  dangling_modifier,
  unknown_key,
  not_a_key,
  control_character,
};

struct Parse_error {
  Parse_error_code code = Parse_error_code::empty;
  std::string token;
  std::size_t position = 0;
};

template <class T> using Result = std::expected<T, Parse_error>;

std::string message(const Parse_error &error);

[[nodiscard]] Result<Key> parse_single_key(std::string_view s);

// Space-separated keys; each token first resolves through `names` (an
// alias registry) and falls back to parse_single_key. "<leader>" likewise
// expands. An empty input is `empty_sequence` — a binding of nothing is
// invalid.
[[nodiscard]] Result<KeySequence>
parse_seq(std::string_view s, const alias::Name_registry *names = nullptr);

// Canonical text forms: modifiers print in fixed ctrl- shift- alt-
// super- hyper- order, letters as lowercase codes ("G" formats as
// "shift-g"), special keys as <esc>/<ret>/<f1>/...
std::string format_key(const Key &k);
std::string format_seq(std::span<const Key> seq);

} // namespace otter::key

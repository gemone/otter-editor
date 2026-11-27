#include "key/key.h"

#include "key/alias.h"

namespace otter::key {

// Function-local storage keeps the translation unit free of init-order
// surprises; the key layer is main-thread only (like the rest of the app).
Key &leader_storage() {
  static Key leader{kSpace, mod_none};
  return leader;
}

void set_leader(Key k) { leader_storage() = k; }

Key leader_key() { return leader_storage(); }

namespace {

struct SpecialName {
  std::string_view name;
  std::uint32_t code;
};

// Order matters only for lookup; f1..f24 are generated in code_key.
constexpr SpecialName kSpecials[] = {
    {"esc", kEsc},
    {"ret", kRet},
    {"enter", kRet},
    {"tab", kTab},
    {"bspc", kBspc},
    {"backspace", kBspc},
    {"del", kDel},
    {"delete", kDel},
    {"space", kSpace},
    {"ins", kIns},
    {"insert", kIns},
    {"home", kHome},
    {"end", kEnd},
    {"pgup", kPgUp},
    {"pgdn", kPgDn},
    {"pageup", kPgUp},
    {"pagedown", kPgDn},
    {"up", kUp},
    {"down", kDown},
    {"left", kLeft},
    {"right", kRight},
    {"mouse-left", kMouseLeft},
    {"mouse-click", kMouseLeft},
    {"mouse-right", kMouseRight},
    {"mouse-double", kMouseDouble},
    {"mouse-triple", kMouseTriple},
    {"mouse-drag", kMouseDrag},
    {"wheel-up", kMouseWheelUp},
    {"wheel-down", kMouseWheelDown},
    {"mouse-wheel-up", kMouseWheelUp},
    {"mouse-wheel-down", kMouseWheelDown},
    {"mouse-release", kMouseRelease},
    {"scrollbar-vertical", kScrollbarVertical},
    {"scrollbar-horizontal", kScrollbarHorizontal},
    {"scrollbar-drag", kScrollbarDrag},
};

std::uint32_t code_key(std::string_view name) {
  for (const SpecialName &sp : kSpecials) {
    if (name == sp.name)
      return sp.code;
  }
  if (name == "leader")
    return leader_key().code; // <leader>: mods handled by the caller
  // <f1>..<f24>
  if (name.size() >= 2 && name[0] == 'f') {
    int n = 0;
    for (const char c : name.substr(1)) {
      if (c < '0' || c > '9')
        return 0;
      n = n * 10 + (c - '0');
      if (n > 24)
        return 0;
    }
    if (n >= 1)
      return f_key(n);
  }
  return 0;
}

std::string_view name_key(std::uint32_t code) {
  for (const SpecialName &sp : kSpecials) {
    if (code == sp.code)
      return sp.name;
  }
  return {};
}

bool modifier_bit(std::string_view name, std::uint8_t &mods) {
  if (name == "ctrl" || name == "control")
    mods |= mod_ctrl;
  else if (name == "shift")
    mods |= mod_shift;
  else if (name == "alt" || name == "option")
    mods |= mod_alt;
  else if (name == "meta") // alias: stored as alt
    mods |= mod_alt;
  else if (name == "super" || name == "cmd" || name == "win")
    mods |= mod_super;
  else if (name == "hyper")
    mods |= mod_hyper;
  else
    return false;
  return true;
}

} // namespace

std::string message(const Parse_error &error) {
  std::string out;
  switch (error.code) {
  case Parse_error_code::empty:
    out = "empty key";
    break;
  case Parse_error_code::empty_sequence:
    out = "empty key sequence";
    break;
  case Parse_error_code::dangling_modifier:
    out = "dangling modifier in key '" + error.token + "'";
    break;
  case Parse_error_code::unknown_key:
    out = "unknown key '" + error.token + "'";
    break;
  case Parse_error_code::not_a_key:
    out = "key must be one char or <name>: '" + error.token + "'";
    break;
  case Parse_error_code::control_character:
    out = "control characters must use <name>: '" + error.token + "'";
    break;
  }
  if (error.position != 0)
    out += " (at byte " + std::to_string(error.position) + ")";
  return out;
}

Result<Key> parse_single_key(std::string_view s) {
  if (s.empty())
    return std::unexpected(Parse_error{Parse_error_code::empty, {}});

  std::uint8_t mods = mod_none;
  std::string_view rest = s;

  // consume leading modifier- segments
  for (;;) {
    const auto dash = rest.find('-');
    if (dash == std::string_view::npos)
      break;
    const std::string_view head = rest.substr(0, dash);
    // "<f1>"-style or single chars like "-" or "5" have no modifier head;
    // a head is a modifier only when it is a known name
    if (!modifier_bit(head, mods)) {
      // not a modifier: only legal if this is the base key itself, i.e.
      // the whole token is one char ("-" binds the minus key)
      break;
    }
    rest = rest.substr(dash + 1);
    if (rest.empty())
      return std::unexpected(
          Parse_error{Parse_error_code::dangling_modifier, std::string(s)});
  }

  const std::size_t base_pos = s.size() - rest.size();
  Key k;
  if (rest.size() > 1 && rest.front() == '<' && rest.back() == '>') {
    const std::string_view name = rest.substr(1, rest.size() - 2);
    const std::uint32_t code = code_key(name);
    if (code == 0)
      return std::unexpected(Parse_error{Parse_error_code::unknown_key,
                                         std::string(rest), base_pos});
    k.code = code;
    if (name == "leader")
      k.mods = static_cast<std::uint8_t>(mods | leader_key().mods);
    else
      k.mods = mods;
    return k;
  }

  if (rest.size() != 1)
    return std::unexpected(
        Parse_error{Parse_error_code::not_a_key, std::string(rest), base_pos});
  const char c = rest[0];
  const unsigned char uc = static_cast<unsigned char>(c);
  if (uc < 0x20 || uc == 0x7F)
    return std::unexpected(
        Parse_error{Parse_error_code::control_character, std::string(s)});
  if (c >= 'A' && c <= 'Z') {
    k.code = static_cast<std::uint32_t>(c - 'A' + 'a');
    k.mods = static_cast<std::uint8_t>(mods | mod_shift);
  } else {
    k.code = static_cast<std::uint32_t>(uc);
    k.mods = mods;
  }
  return k;
}

Result<KeySequence> parse_seq(std::string_view s,
                              const alias::Name_registry *names) {
  KeySequence seq;
  std::size_t pos = 0;
  bool any = false;
  while (pos < s.size()) {
    const auto space = s.find(' ', pos);
    const std::string_view token = s.substr(
        pos, space == std::string_view::npos ? s.size() - pos : space - pos);
    if (!token.empty()) {
      any = true;
      if (names) {
        if (const auto expansion = names->resolve(token)) {
          seq.insert(seq.end(), expansion->begin(), expansion->end());
          pos = space == std::string_view::npos ? s.size() : space + 1;
          continue;
        }
      }
      // the bare word "leader" is reserved the same way <leader> is
      if (token == "leader") {
        seq.push_back(leader_key());
        pos = space == std::string_view::npos ? s.size() : space + 1;
        continue;
      }
      auto parsed = parse_single_key(token);
      if (!parsed) {
        Parse_error error = std::move(parsed.error());
        error.position += pos; // relative to the whole sequence
        return std::unexpected(std::move(error));
      }
      seq.push_back(*parsed);
    }
    pos = space == std::string_view::npos ? s.size() : space + 1;
  }
  if (!any)
    return std::unexpected(
        Parse_error{Parse_error_code::empty_sequence, std::string(s)});
  return seq;
}

std::string format_key(const Key &k) {
  std::string out;
  if (k.mods & mod_ctrl)
    out += "ctrl-";
  if (k.mods & mod_shift)
    out += "shift-";
  if (k.mods & mod_alt)
    out += "alt-";
  if (k.mods & mod_super)
    out += "super-";
  if (k.mods & mod_hyper)
    out += "hyper-";
  if (const std::string_view name = name_key(k.code); !name.empty()) {
    out += '<';
    out += name;
    out += '>';
    return out;
  }
  if (k.code >= kExtendedBit) {
    // reverse of f_key(): the only non-F extended keys are named above
    const std::uint32_t sc = k.code & ~kExtendedBit;
    if (sc >= 0x3A && sc <= 0x45) {
      out += "<f" + std::to_string(sc - 0x3A + 1) + ">";
      return out;
    }
    if (sc >= 0x68 && sc <= 0x73) {
      out += "<f" + std::to_string(sc - 0x68 + 13) + ">";
      return out;
    }
    out += "<0x" + std::to_string(k.code) + ">"; // unknown extended: opaque
    return out;
  }
  if (k.code >= 0x20 && k.code < 0x7F) {
    out += static_cast<char>(k.code);
    return out;
  }
  out += "<0x" + std::to_string(k.code) + ">";
  return out;
}

std::string format_seq(std::span<const Key> seq) {
  std::string out;
  for (const Key &k : seq) {
    if (!out.empty())
      out += ' ';
    out += format_key(k);
  }
  return out;
}

} // namespace otter::key

// The ONLY place in the repository that includes SDL headers. Everything SDL
// is confined to this translation unit; the public surface is sdl.h.

#include <SDL3/SDL_clipboard.h>
#include <SDL3/SDL_dialog.h>
#include <SDL3/SDL_error.h>
#include <SDL3/SDL_events.h>
#include <SDL3/SDL_filesystem.h>
#include <SDL3/SDL_hints.h>
#include <SDL3/SDL_init.h>
#include <SDL3/SDL_keyboard.h>
#include <SDL3/SDL_keycode.h>
#include <SDL3/SDL_log.h>
#include <SDL3/SDL_platform.h>
#include <SDL3/SDL_rect.h>

#include <deque>
#include <SDL3/SDL_render.h>
#include <SDL3/SDL_video.h>
#include <SDL3_ttf/SDL_ttf.h>

#include "sdl/sdl.h"

#include "key/key.h"
#include "log/log.h"
#include "platform/config.h"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace otter::sdl {

namespace {
const otter::log::Logger log_;
}

const otter::log::Logger Font::log_;

// The key module's constants mirror SDL keycodes by value; this is the one
// translation unit that can prove it. If SDL ever changes, the build breaks
// here instead of the keymap silently mismatching.
static_assert(key::kEsc == SDLK_ESCAPE);
static_assert(key::kRet == SDLK_RETURN);
static_assert(key::kTab == SDLK_TAB);
static_assert(key::kBspc == SDLK_BACKSPACE);
static_assert(key::kSpace == SDLK_SPACE);
static_assert(key::kDel == SDLK_DELETE);
static_assert(key::kIns == SDLK_INSERT);
static_assert(key::kHome == SDLK_HOME);
static_assert(key::kEnd == SDLK_END);
static_assert(key::kPgUp == SDLK_PAGEUP);
static_assert(key::kPgDn == SDLK_PAGEDOWN);
static_assert(key::kLeft == SDLK_LEFT);
static_assert(key::kRight == SDLK_RIGHT);
static_assert(key::kUp == SDLK_UP);
static_assert(key::kDown == SDLK_DOWN);
static_assert(key::f_key(1) == SDLK_F1);
static_assert(key::f_key(12) == SDLK_F12);
static_assert(key::f_key(13) == SDLK_F13);
static_assert(key::f_key(24) == SDLK_F24);

namespace {

// SDL_GetPlatform() names the platform this binary was built for; it is
// fixed for the process lifetime.
bool is_macos() {
  static const bool macos = [] {
    const char *p = SDL_GetPlatform();
    return p != nullptr && std::strcmp(p, "macOS") == 0;
  }();
  return macos;
}

// SDL's KMOD_* bits into the key module's compact mask.
std::uint8_t mod_mask(SDL_Keymod mod) {
  return static_cast<std::uint8_t>(
      ((mod & SDL_KMOD_CTRL) ? key::mod_ctrl : 0) |
      ((mod & SDL_KMOD_SHIFT) ? key::mod_shift : 0) |
      ((mod & SDL_KMOD_ALT) ? key::mod_alt : 0) |
      ((mod & SDL_KMOD_GUI) ? key::mod_super : 0));
}

// SDL's thread-local error string plus the operation that failed.
Error sdl_error(Error_code code, std::string_view context) {
  std::string detail(context);
  const char *err = SDL_GetError();
  if (err && *err) {
    detail += ": ";
    detail += err;
  }
  return {code, std::move(detail)};
}

} // namespace

std::string message(const Error &error) {
  switch (error.code) {
  case Error_code::init:
    return "SDL init failed: " + error.detail;
  case Error_code::base_path:
    return "base path unavailable: " + error.detail;
  case Error_code::window:
    return "window creation failed: " + error.detail;
  case Error_code::font:
    return "font unavailable: " + error.detail;
  case Error_code::text_engine:
    return "text engine creation failed: " + error.detail;
  case Error_code::text:
    return "text update failed: " + error.detail;
  case Error_code::clipboard:
    return "clipboard write failed: " + error.detail;
  }
  return error.detail;
}

Result<std::unique_ptr<Instance>> Instance::create() {
#if defined(SDL_PLATFORM_LINUX)
  // A Wayland session usually also exports DISPLAY for XWayland, and SDL's
  // default driver choice then lands on x11. Prefer the native Wayland
  // window, keep X11 as the fallback, and let an explicit SDL_VIDEO_DRIVER
  // or SDL_VIDEODRIVER override the preference.
  if (std::getenv("WAYLAND_DISPLAY") != nullptr &&
      std::getenv("SDL_VIDEO_DRIVER") == nullptr &&
      std::getenv("SDL_VIDEODRIVER") == nullptr)
    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "wayland,x11");
#endif
  if (!SDL_Init(SDL_INIT_VIDEO))
    return std::unexpected(sdl_error(Error_code::init, "SDL_Init"));
  if (!TTF_Init()) {
    // roll back SDL_Init before reporting the TTF failure
    const Error error = sdl_error(Error_code::init, "TTF_Init");
    SDL_Quit();
    return std::unexpected(error);
  }
  return std::unique_ptr<Instance>(new Instance());
}

// Tear down in reverse order of initialization.
Instance::~Instance() {
  TTF_Quit();
  SDL_Quit();
}

Result<std::string> base_path() {
  const char *base = SDL_GetBasePath();
  if (!base)
    return std::unexpected(sdl_error(Error_code::base_path, "SDL_GetBasePath"));
  return std::string(base);
}

std::string clipboard_text() {
  char *text = SDL_GetClipboardText();
  if (!text)
    return {};
  std::string out = text; // copy out of the SDL-owned buffer
  SDL_free(text);
  return out;
}

std::uint32_t ticks_ms() { return SDL_GetTicks(); }

bool composes_alt() { return is_macos(); }

Result<void> set_clipboard_text(std::string_view text) {
  if (!SDL_SetClipboardText(std::string(text).c_str()))
    return std::unexpected(
        sdl_error(Error_code::clipboard, "SDL_SetClipboardText"));
  return {};
}

namespace {

// OTTER_DEBUG_KEYS=1 logs every key event to stderr. Input debugging on
// platforms whose key delivery differs (macOS modifiers, IME quirks).
bool debug_keys() {
  static const bool on = platform::env_var("OTTER_DEBUG_KEYS").has_value();
  return on;
}

// base keycode -> the character the active layout produces with shift only
// (e.g. ';' -> ':'). Built from the reverse lookup, which follows the
// compositor keymap; SDL's forward composition misreports some punctuation
// on Wayland (shift+; stays ';' while shift+4 gives '$'). Letters are left
// out on purpose: the keymap spells them base+shift ("G" == shift-g).
// Rebuilt lazily after a keymap change (layout or IME switch).
struct Shift_char_cache {
  std::unordered_map<std::uint32_t, std::uint32_t> map;
  bool valid = false;
};

Shift_char_cache &shift_char_cache() {
  static Shift_char_cache cache;
  return cache;
}

void build_shift_char_map(Shift_char_cache &cache) {
  cache.map.clear();
  for (std::uint32_t code = 0x21; code < 0x7F; ++code) {
    const bool alnum = (code >= '0' && code <= '9') ||
                       (code >= 'A' && code <= 'Z') ||
                       (code >= 'a' && code <= 'z');
    if (alnum)
      continue;
    SDL_Keymod mod = SDL_KMOD_NONE;
    const SDL_Scancode scancode =
        SDL_GetScancodeFromKey(static_cast<SDL_Keycode>(code), &mod);
    if (scancode == SDL_SCANCODE_UNKNOWN || mod != SDL_KMOD_SHIFT)
      continue;
    const SDL_Keycode base =
        SDL_GetKeyFromScancode(scancode, SDL_KMOD_NONE, false);
    if (base != SDLK_UNKNOWN && base != static_cast<SDL_Keycode>(code))
      cache.map[static_cast<std::uint32_t>(base)] = code;
  }
  cache.valid = true;
}

const std::unordered_map<std::uint32_t, std::uint32_t> &shift_char_map() {
  Shift_char_cache &cache = shift_char_cache();
  if (!cache.valid)
    build_shift_char_map(cache);
  return cache.map;
}

void invalidate_shift_char_map() { shift_char_cache().valid = false; }

// macOS: Command stands in for Control in the chord vocabulary. Field
// report (2026-11-04): a Mac whose modifier mapping turns the physical
// Ctrl key into Command delivered every chord as super — the Emacs
// C-x/C-c bindings never matched. With no Ctrl held, fold super into
// ctrl (bindings see ctrl; explicit super bindings would need ctrl+super
// pressed, which stays untouched).
void fold_super_into_ctrl(Event &e) {
  if (!is_macos() || !(e.key_mods & key::mod_super) ||
      (e.key_mods & key::mod_ctrl))
    return;
  e.key_mods =
      static_cast<std::uint8_t>((e.key_mods & ~key::mod_super) | key::mod_ctrl);
}

// Translate one SDL event; false when it should be dropped.
// Test seam (see push_mouse_button): per-event otter key::mod bits for
// synthetic button events, consumed in push order. SDL button events carry
// no per-event modifier field, and stashing the test bits in the event's
// padding byte made PRODUCTION read uninitialized stack garbage there —
// a nonzero garbage value (149 once) overrode the real modifier state and
// every plain click became an unmatchable <mouse-left>+junk chord. The
// queue is empty outside tests, so the translator reads the global state.
namespace {
std::deque<std::uint8_t> g_test_mouse_mods;

// The SDL user-event type for cross-thread wakeups (0 = not registered yet).
std::atomic<std::uint32_t> g_wake_event{0};

std::uint32_t wake_event_type() {
  std::uint32_t type = g_wake_event.load(std::memory_order_relaxed);
  if (type != 0)
    return type;
  const std::uint32_t registered = SDL_RegisterEvents(1);
  if (registered == static_cast<std::uint32_t>(-1))
    return 0;
  std::uint32_t expected = 0;
  if (g_wake_event.compare_exchange_strong(expected, registered))
    return registered;
  return expected; // another thread won the registration race
}
} // namespace

bool translate(const SDL_Event &in, Event &out) {
  if (const std::uint32_t wake = wake_event_type();
      wake != 0 && in.type == wake) {
    out.type = Event_type::wakeup;
    return true;
  }
  switch (in.type) {
  // A layout or input-method switch changes what shift produces; the
  // character map rebuilds on the next shift-only press.
  case SDL_EVENT_KEYMAP_CHANGED:
  case SDL_EVENT_KEYBOARD_ADDED:
  case SDL_EVENT_KEYBOARD_REMOVED:
    invalidate_shift_char_map();
    return false;
  case SDL_EVENT_QUIT:
    out.type = Event_type::quit;
    return true;
  case SDL_EVENT_WINDOW_EXPOSED:
  case SDL_EVENT_WINDOW_RESIZED:
    out.type = Event_type::window;
    return true;
  case SDL_EVENT_KEY_DOWN:
    out.type = Event_type::key_down;
    out.key_code = in.key.key; // SDL reports letters lowercase already
    out.key_mods = mod_mask(in.key.mod);
    // Keymap keys name the character the layout produces (":" on shift+;),
    // so a shift-only press resolves to that character; letters stay
    // base+shift ("G" == shift-g). The map is lazy: it must be built after
    // the compositor keymap is live.
    if (out.key_mods == key::mod_shift) {
      const auto &map = shift_char_map();
      if (const auto it = map.find(out.key_code); it != map.end()) {
        out.key_code = it->second;
        out.key_mods = key::mod_none;
      }
    }
    fold_super_into_ctrl(out);
    out.key_shift = (out.key_mods & key::mod_shift) != 0;
    out.key_alt = (out.key_mods & key::mod_alt) != 0;
    if (debug_keys()) {
      log_.debug("[key_down] code=0x{:08X} mods=0x{:02X} scan=0x{:X}",
                 out.key_code, static_cast<unsigned>(out.key_mods),
                 static_cast<unsigned>(in.key.scancode));
    }
    return true;
  case SDL_EVENT_TEXT_INPUT:
    out.type = Event_type::text_input;
    out.text = in.text.text;
    if (debug_keys()) {
      log_.debug("[text_input] \"{}\"", out.text);
    }
    return true;
  case SDL_EVENT_TEXT_EDITING:
    out.type = Event_type::text_editing;
    out.text = in.edit.text;
    // SDL3 reports the range in UTF-8 CHARACTERS; -1 is unset. An unset
    // cursor belongs at the composition's end (where typing continues).
    out.text_start = in.edit.start < 0
                         ? SDL_utf8strlen(in.edit.text)
                         : static_cast<std::size_t>(in.edit.start);
    out.text_length =
        in.edit.length < 0 ? 0 : static_cast<std::size_t>(in.edit.length);
    if (debug_keys()) {
      log_.debug("[text_editing] \"{}\" start={} len={}", out.text,
                 in.edit.start, in.edit.length);
    }
    return true;
  case SDL_EVENT_MOUSE_WHEEL: {
    // Normalize direction here, once: FLIPPED means the platform's
    // "natural scrolling" setting inverts the raw axis. Multi-window
    // setups should also check in.wheel.windowID (single window for now).
    float y = in.wheel.y;
    if (in.wheel.direction == SDL_MOUSEWHEEL_FLIPPED)
      y = -y;
    if (y == 0.0f)
      return false; // horizontal-only motion: unused, drop
    out.type = Event_type::mouse_wheel;
    out.wheel_y = y;
    out.wheel_x = in.wheel.x;
    out.mouse_x = in.wheel.mouse_x;
    out.mouse_y = in.wheel.mouse_y;
    // wheel chords (ctrl-wheel etc.) are keymap-bindable: carry the global
    // modifier state like mouse buttons do
    out.key_mods = mod_mask(SDL_GetModState());
    return true;
  }
  case SDL_EVENT_MOUSE_BUTTON_DOWN:
  case SDL_EVENT_MOUSE_BUTTON_UP:
    // Left click places the caret / extends the selection; right press is
    // the context-menu gesture. Middle/X1/X2 have no action yet and stay
    // dropped at the seam. Multi-window setups should check windowID.
    if (in.button.button != SDL_BUTTON_LEFT &&
        in.button.button != SDL_BUTTON_RIGHT)
      return false;
    out.mouse_button = static_cast<Mouse_button>(in.button.button);
    out.type = Event_type::mouse_button;
    out.mouse_down = in.button.down;
    out.mouse_clicks = in.button.clicks;
    out.mouse_x = in.button.x;
    out.mouse_y = in.button.y;
    // Button events carry no modifiers: read the global state so
    // shift+click works; synthetic test events carry their bits in an
    // ordered side queue (push_mouse_button) because the global state
    // cannot vary per queued event. The padding byte is NOT consulted:
    // SDL leaves it uninitialized in real events.
    out.key_mods = [] {
      if (!g_test_mouse_mods.empty()) {
        const std::uint8_t mods = g_test_mouse_mods.front();
        g_test_mouse_mods.pop_front();
        return mods;
      }
      return static_cast<std::uint8_t>(mod_mask(SDL_GetModState()));
    }();
    out.key_shift = (out.key_mods & key::mod_shift) != 0;
    out.key_alt = (out.key_mods & key::mod_alt) != 0;
    return true;
  case SDL_EVENT_MOUSE_MOTION:
    // Bare motion feeds hover tracking; mouse_down tells the drag path from
    // it. Idle CPU is unaffected: no motion means no events.
    out.type = Event_type::mouse_motion;
    out.mouse_x = in.motion.x;
    out.mouse_y = in.motion.y;
    out.mouse_down = (in.motion.state & SDL_BUTTON_LMASK) != 0;
    return true;
  case SDL_EVENT_WINDOW_MOUSE_LEAVE:
    out.type = Event_type::mouse_leave;
    return true;
  default:
    return false;
  }
}

} // namespace

std::optional<Event> poll() {
  SDL_Event event;
  while (SDL_PollEvent(&event)) {
    Event out;
    if (translate(event, out))
      return out;
  }
  return std::nullopt;
}

bool push_wakeup() {
  const std::uint32_t type = wake_event_type();
  if (type == 0)
    return false; // SDL not initialized yet: the producer keeps polling
  SDL_Event event;
  SDL_zero(event);
  event.type = type;
  return SDL_PushEvent(&event);
}

void push_text_input(std::string_view text) {
  SDL_Event event;
  SDL_zero(event);
  event.type = SDL_EVENT_TEXT_INPUT;
  // SDL_PushEvent copies the event STRUCT, not what pointers reference, so
  // every pushed string must outlive its event: retain them all (test-only
  // seam, bounded by the number of pushes).
  static std::deque<std::string> held;
  held.emplace_back(text);
  event.text.text = held.back().c_str();
  SDL_PushEvent(&event);
}

void push_text_editing(std::string_view text, int start, int length) {
  SDL_Event event;
  SDL_zero(event);
  event.type = SDL_EVENT_TEXT_EDITING;
  static std::deque<std::string> held; // see push_text_input
  held.emplace_back(text);
  event.edit.text = held.back().c_str();
  event.edit.start = start;
  event.edit.length = length;
  SDL_PushEvent(&event);
}

void push_key(Key key, bool shift, bool ctrl) {
  SDL_Keycode code = 0;
  switch (key) {
  case Key::escape:
    code = SDLK_ESCAPE;
    break;
  case Key::left:
    code = SDLK_LEFT;
    break;
  case Key::right:
    code = SDLK_RIGHT;
    break;
  case Key::up:
    code = SDLK_UP;
    break;
  case Key::down:
    code = SDLK_DOWN;
    break;
  case Key::home:
    code = SDLK_HOME;
    break;
  case Key::end:
    code = SDLK_END;
    break;
  case Key::backspace:
    code = SDLK_BACKSPACE;
    break;
  case Key::del:
    code = SDLK_DELETE;
    break;
  case Key::enter:
    code = SDLK_RETURN;
    break;
  case Key::tab:
    code = SDLK_TAB;
    break;
  case Key::none:
    return;
  }
  SDL_Event event;
  SDL_zero(event);
  event.type = SDL_EVENT_KEY_DOWN;
  event.key.key = code;
  event.key.mod = static_cast<SDL_Keymod>((shift ? SDL_KMOD_SHIFT : 0) |
                                          (ctrl ? SDL_KMOD_CTRL : 0));
  SDL_PushEvent(&event);
}

void push_ctrl_key(char letter, bool shift) {
  push_raw_key(static_cast<std::uint32_t>(letter), shift, /*ctrl=*/true);
}

void push_raw_key(std::uint32_t keycode, bool shift, bool ctrl, bool alt) {
  SDL_Event event;
  SDL_zero(event);
  event.type = SDL_EVENT_KEY_DOWN;
  event.key.key = static_cast<SDL_Keycode>(keycode);
  event.key.mod = static_cast<SDL_Keymod>((shift ? SDL_KMOD_SHIFT : 0) |
                                          (ctrl ? SDL_KMOD_CTRL : 0) |
                                          (alt ? SDL_KMOD_ALT : 0));
  SDL_PushEvent(&event);
}

void push_wheel(float y, bool flipped, float x, float py) {
  SDL_Event event;
  SDL_zero(event);
  event.type = SDL_EVENT_MOUSE_WHEEL;
  event.wheel.y = y;
  event.wheel.x = 0.0f;
  event.wheel.direction =
      flipped ? SDL_MOUSEWHEEL_FLIPPED : SDL_MOUSEWHEEL_NORMAL;
  event.wheel.mouse_x = x;
  event.wheel.mouse_y = py;
  SDL_PushEvent(&event);
}

void push_mouse_button(float x, float y, int clicks, bool down,
                       std::uint8_t mods, Mouse_button button) {
  SDL_Event event;
  SDL_zero(event);
  event.type = down ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP;
  event.button.button = static_cast<Uint8>(button);
  event.button.clicks = static_cast<Uint8>(clicks);
  event.button.down = down;
  event.button.x = x;
  event.button.y = y;
  // Button events carry no modifier bits, and the global modifier state
  // cannot express per-event values here (a test pushes every event before
  // the app polls, so a state change would apply to the whole batch). The
  // bits ride an ordered side queue consumed by translate() — never the
  // event's padding byte, which SDL leaves uninitialized in real events.
  g_test_mouse_mods.push_back(mods);
  SDL_PushEvent(&event);
}

void push_mouse_motion(float x, float y) {
  SDL_Event event;
  SDL_zero(event);
  event.type = SDL_EVENT_MOUSE_MOTION;
  event.motion.state = SDL_BUTTON_LMASK; // the drag seam: button held
  event.motion.x = x;
  event.motion.y = y;
  SDL_PushEvent(&event);
}

void push_quit() {
  SDL_Event event;
  SDL_zero(event);
  event.type = SDL_EVENT_QUIT;
  SDL_PushEvent(&event);
}

std::optional<Event> wait(std::uint32_t timeout_ms) {
  SDL_Event event;
  while (SDL_WaitEventTimeout(&event, static_cast<Sint32>(timeout_ms))) {
    Event out;
    if (translate(event, out))
      return out;
    // dropped events: keep waiting within the remaining timeout
  }
  return std::nullopt;
}

void Renderer::set_draw_color(Rgba c) {
  SDL_SetRenderDrawColor(renderer_, c.r, c.g, c.b, c.a);
}

void Renderer::clear() { SDL_RenderClear(renderer_); }

void Renderer::fill_rect(const FRect &rect) {
  SDL_FRect r{rect.x, rect.y, rect.w, rect.h};
  SDL_RenderFillRect(renderer_, &r);
}

void Renderer::present() { SDL_RenderPresent(renderer_); }

Result<Texture> Renderer::create_target(int width, int height) {
  SDL_Texture *texture =
      SDL_CreateTexture(renderer_, SDL_PIXELFORMAT_ARGB8888,
                        SDL_TEXTUREACCESS_TARGET, width, height);
  if (texture == nullptr)
    return std::unexpected(
        sdl_error(Error_code::window, "SDL_CreateTexture(TARGET)"));
  // Opaque composite: the frame texture is the whole window, so blending it
  // back would double-apply alpha.
  SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_NONE);
  return Texture(texture, width, height);
}

Result<Texture> Renderer::create_image_texture(const std::uint8_t *rgba,
                                                int width, int height) {
  if (rgba == nullptr || width <= 0 || height <= 0)
    return std::unexpected(sdl_error(Error_code::window, "bad image size"));
  SDL_Texture *texture =
      SDL_CreateTexture(renderer_, SDL_PIXELFORMAT_ABGR8888,
                        SDL_TEXTUREACCESS_STATIC, width, height);
  if (texture == nullptr)
    return std::unexpected(
        sdl_error(Error_code::window, "SDL_CreateTexture(STATIC)"));
  if (!SDL_UpdateTexture(texture, nullptr, rgba, width * 4)) {
    SDL_DestroyTexture(texture);
    return std::unexpected(
        sdl_error(Error_code::window, "SDL_UpdateTexture(STATIC)"));
  }
  SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_BLEND);
  return Texture(texture, width, height);
}

void Renderer::draw_texture_rect(const Texture &texture, const FRect &dst) {
  const SDL_FRect r{dst.x, dst.y, dst.w, dst.h};
  SDL_RenderTexture(renderer_, texture.texture_, nullptr, &r);
}

bool Renderer::set_target(Texture *texture) {
  return SDL_SetRenderTarget(renderer_,
                             texture == nullptr ? nullptr : texture->texture_);
}

void Renderer::draw_texture(const Texture &texture, float x, float y) {
  const SDL_FRect dst{x, y, static_cast<float>(texture.width_),
                      static_cast<float>(texture.height_)};
  SDL_RenderTexture(renderer_, texture.texture_, nullptr, &dst);
}

std::pair<int, int> Renderer::output_size() const {
  int width = 0;
  int height = 0;
  if (!SDL_GetRenderOutputSize(renderer_, &width, &height))
    return {0, 0};
  return {width, height};
}

void Renderer::set_clip(const FRect &rect) {
  const SDL_Rect clip{static_cast<int>(rect.x), static_cast<int>(rect.y),
                      static_cast<int>(rect.w), static_cast<int>(rect.h)};
  SDL_SetRenderClipRect(renderer_, &clip);
}

void Renderer::clear_clip() { SDL_SetRenderClipRect(renderer_, nullptr); }

Texture::Texture(SDL_Texture *texture, int width, int height)
    : texture_(texture), width_(width), height_(height) {}

Texture::Texture(Texture &&other) noexcept
    : texture_(other.texture_), width_(other.width_), height_(other.height_) {
  other.texture_ = nullptr;
  other.width_ = 0;
  other.height_ = 0;
}

Texture &Texture::operator=(Texture &&other) noexcept {
  if (this != &other) {
    release();
    texture_ = other.texture_;
    width_ = other.width_;
    height_ = other.height_;
    other.texture_ = nullptr;
    other.width_ = 0;
    other.height_ = 0;
  }
  return *this;
}

void Texture::release() noexcept {
  if (texture_ != nullptr) {
    SDL_DestroyTexture(texture_);
    texture_ = nullptr;
  }
}

Texture::~Texture() { release(); }

Renderer::Renderer(SDL_Renderer *renderer) : renderer_(renderer) {
  // translucent fills (selection background); opaque colors are unchanged
  SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
}

Result<std::unique_ptr<Window>> Window::create(std::string_view title,
                                               int width, int height) {
  auto window = std::unique_ptr<Window>(new Window());
  window->window_ = SDL_CreateWindow(std::string(title).c_str(), width, height,
                                     SDL_WINDOW_RESIZABLE);
  if (!window->window_)
    return std::unexpected(sdl_error(Error_code::window, "SDL_CreateWindow"));

  // Renderer choice is a POLICY here, not a hard pin: the editor draws
  // through render::Backend, so the SDL backend can be swapped without
  // touching any widget. Measured on the same 1280x800 window and a 60
  // notch/s scroll loop: software present costs ~3.5 ms/frame (~29% CPU),
  // SDL3's GPU backend ~0.3 ms (~8.5% CPU). Priority:
  //
  //   gpu -> vulkan -> opengl -> software
  //
  // The dummy video driver (headless tests/benchmarks) draws into a memory
  // surface and must stay on software: probing GPU backends there only
  // wastes time and can emit spurious window events.
  // OTTER_RENDERER=<name> tries that driver first (benchmark/diagnostic),
  // then the chain.
  std::vector<const char *> chain{"gpu", "vulkan", "opengl", "software"};
  if (const char *video = SDL_GetCurrentVideoDriver();
      video != nullptr && std::strcmp(video, "dummy") == 0)
    chain = {"software"};
  const char *requested = std::getenv("OTTER_RENDERER");
  if (requested != nullptr && requested[0] != '\0') {
    window->renderer_ = SDL_CreateRenderer(window->window_, requested);
    if (!window->renderer_)
      log_.warning(std::string("renderer '") + requested +
                   "' unavailable; falling back");
  }
  for (const char *driver : chain) {
    if (window->renderer_)
      break;
    if (requested != nullptr && std::strcmp(driver, requested) == 0)
      continue; // already tried
    window->renderer_ = SDL_CreateRenderer(window->window_, driver);
  }
  if (!window->renderer_)
    return std::unexpected(sdl_error(Error_code::window, "SDL_CreateRenderer"));
  // One line so a user report can name the backend in use. SDL3 dropped
  // SDL_RendererInfo; the driver name is the diagnostic that matters.
  if (const char *chosen = SDL_GetRendererName(window->renderer_);
      chosen != nullptr)
    log_.info(std::string("renderer: ") + chosen);
  return window;
}

Window::~Window() {
  if (renderer_) {
    SDL_DestroyRenderer(renderer_);
    renderer_ = nullptr;
  }
  if (window_) {
    SDL_DestroyWindow(window_);
    window_ = nullptr;
  }
}

bool Window::has_keyboard_focus() const {
  return (SDL_GetWindowFlags(window_) & SDL_WINDOW_INPUT_FOCUS) != 0;
}

Renderer Window::renderer() const { return Renderer(renderer_); }

void Window::set_title(std::string_view title) {
  SDL_SetWindowTitle(window_, std::string(title).c_str());
}

int Window::display_refresh_hz() const {
  const SDL_DisplayID display = SDL_GetDisplayForWindow(window_);
  if (display == 0)
    return 0;
  const SDL_DisplayMode *mode = SDL_GetCurrentDisplayMode(display);
  if (mode == nullptr || mode->refresh_rate <= 0.0f)
    return 0;
  return static_cast<int>(mode->refresh_rate + 0.5f);
}

void File_dialog::callback(void *userdata, const char *const *filelist, int) {
  // canceled -> an empty list; error -> a null list: both mean "no path"
  std::string path;
  if (filelist && filelist[0])
    path = filelist[0];
  static_cast<File_dialog *>(userdata)->deliver(std::move(path));
}

void File_dialog::deliver(std::string path) {
  const std::lock_guard lock(mutex_);
  pending_ = true;
  path_ = std::move(path);
}

namespace {

// The dummy video driver (headless tests/benchmarks) has no desktop to host
// an OS dialog: SDL still reaches the native panel on macOS and blocks in
// runModal. Treat the request as an immediate cancel, matching the Linux
// headless behavior, so tests never freeze on a save/open panel.
bool headless_video() {
  const char *video = SDL_GetCurrentVideoDriver();
  return video != nullptr && std::strcmp(video, "dummy") == 0;
}

} // namespace

void File_dialog::show_open(const Window &window) {
  if (headless_video()) {
    deliver(std::string());
    return;
  }
  SDL_ShowOpenFileDialog(callback, this, window.window_, nullptr, 0, nullptr,
                         false);
}

void File_dialog::show_save(const Window &window) {
  if (headless_video()) {
    deliver(std::string());
    return;
  }
  SDL_ShowSaveFileDialog(callback, this, window.window_, nullptr, 0, nullptr);
}

std::optional<std::string> File_dialog::poll() {
  const std::lock_guard lock(mutex_);
  if (!pending_)
    return std::nullopt;
  pending_ = false;
  std::string path = std::move(path_);
  if (path.empty()) // canceled or failed: consumed, nothing to do
    return std::nullopt;
  return path;
}

void Window::start_text_input() { SDL_StartTextInput(window_); }

void Window::stop_text_input() { SDL_StopTextInput(window_); }

void Window::set_text_input_area(int x, int y, int w, int h) {
  const SDL_Rect rect{x, y, w, h};
  SDL_SetTextInputArea(window_, &rect, 0);
}

std::pair<int, int> Window::size() const {
  int w = 0, h = 0;
  SDL_GetWindowSize(window_, &w, &h);
  return {w, h};
}

Result<Font> Font::create(const std::string &path, float pixel_size) {
  Font font;
  font.pixel_size_ = pixel_size;
  font.font_ = TTF_OpenFont(path.c_str(), pixel_size);
  if (!font.font_)
    return std::unexpected(
        sdl_error(Error_code::font, "TTF_OpenFont '" + path + "'"));
  return font;
}

Font::Font(Font &&other) noexcept
    : font_(other.font_), fallbacks_(std::move(other.fallbacks_)),
      pixel_size_(other.pixel_size_), style_(other.style_) {
  other.font_ = nullptr;
  other.fallbacks_.clear();
  other.style_ = 0;
}

Font &Font::operator=(Font &&other) noexcept {
  if (this != &other) {
    release();
    font_ = other.font_;
    fallbacks_ = std::move(other.fallbacks_);
    pixel_size_ = other.pixel_size_;
    style_ = other.style_;
    other.font_ = nullptr;
    other.fallbacks_.clear();
    other.style_ = 0;
  }
  return *this;
}

void Font::release() noexcept {
  for (TTF_Font *fb : fallbacks_) {
    if (font_)
      TTF_RemoveFallbackFont(font_, fb);
    TTF_CloseFont(fb);
  }
  fallbacks_.clear();
  if (font_) {
    TTF_CloseFont(font_);
    font_ = nullptr;
  }
}

Font::~Font() { release(); }

void Font::add_fallback(const std::string &path) {
  TTF_Font *fb = TTF_OpenFont(path.c_str(), pixel_size_);
  if (!fb) {
    log_.warning("TTF_OpenFont failed for fallback '" + path +
                 "': " + std::string(SDL_GetError()));
    return;
  }
  if (!TTF_AddFallbackFont(font_, fb)) {
    log_.warning("TTF_AddFallbackFont failed for '" + path +
                 "': " + std::string(SDL_GetError()));
    TTF_CloseFont(fb);
    return;
  }
  // SDL_ttf does not inherit the primary face's style into a fallback.
  if (style_ != 0) {
    int flags = 0;
    if ((style_ & 1) != 0)
      flags |= TTF_STYLE_BOLD;
    if ((style_ & 2) != 0)
      flags |= TTF_STYLE_ITALIC;
    TTF_SetFontStyle(fb, flags);
  }
  fallbacks_.push_back(fb);
}

void Font::set_style(bool bold, bool italic) {
  style_ = static_cast<std::uint8_t>((bold ? 1 : 0) | (italic ? 2 : 0));
  int flags = 0;
  if (bold)
    flags |= TTF_STYLE_BOLD;
  if (italic)
    flags |= TTF_STYLE_ITALIC;
  if (font_)
    TTF_SetFontStyle(font_, flags);
  for (TTF_Font *fallback : fallbacks_)
    if (fallback)
      TTF_SetFontStyle(fallback, flags);
}

float Font::line_height() const { return TTF_GetFontHeight(font_); }

float Font::ascent() const { return TTF_GetFontAscent(font_); }

float Font::measure_text(std::string_view text) const {
  if (text.empty())
    return 0.0f;
  int w = 0, h = 0;
  TTF_GetStringSize(font_, text.data(), text.size(), &w, &h);

  return static_cast<float>(w);
}

Result<Text_engine> Text_engine::create(const Renderer &renderer) {
  Text_engine engine;
  // The glyph atlas holds every rasterized glyph; SDL_ttf's default 1024²
  // fills under a full-screen editor with CJK/emoji fallbacks, and an
  // overflowing atlas adds a second texture — which splits every text draw
  // into one geometry call per atlas. 2048² is still a 16 MiB streaming
  // texture. The properties constructor is used only when the packaged
  // SDL_ttf supports it; the plain constructor is the fallback.
  SDL_PropertiesID props = SDL_CreateProperties();
  if (props != 0) {
    SDL_SetNumberProperty(
        props, TTF_PROP_RENDERER_TEXT_ENGINE_ATLAS_TEXTURE_SIZE, 2048);
    SDL_SetPointerProperty(props, TTF_PROP_RENDERER_TEXT_ENGINE_RENDERER,
                           renderer.renderer_);
    engine.engine_ = TTF_CreateRendererTextEngineWithProperties(props);
    SDL_DestroyProperties(props);
  }
  if (!engine.engine_)
    engine.engine_ = TTF_CreateRendererTextEngine(renderer.renderer_);
  if (!engine.engine_)
    return std::unexpected(
        sdl_error(Error_code::text_engine, "TTF_CreateRendererTextEngine"));
  return engine;
}

Text_engine::Text_engine(Text_engine &&other) noexcept
    : engine_(other.engine_) {
  other.engine_ = nullptr;
}

Text_engine &Text_engine::operator=(Text_engine &&other) noexcept {
  if (this != &other) {
    if (engine_)
      TTF_DestroyRendererTextEngine(engine_);
    engine_ = other.engine_;
    other.engine_ = nullptr;
  }
  return *this;
}

Text_engine::~Text_engine() {
  if (engine_)
    TTF_DestroyRendererTextEngine(engine_);
}

Result<std::unique_ptr<Text>> Text::create(const Text_engine &engine,
                                           const Font &font,
                                           std::string_view content) {
  auto text = std::unique_ptr<Text>(new Text());
  text->text_ = TTF_CreateText(engine.engine_, font.font_, content.data(),
                               content.size());
  if (!text->text_)
    return std::unexpected(sdl_error(Error_code::text, "TTF_CreateText"));
  return text;
}

Text::~Text() {
  if (text_)
    TTF_DestroyText(text_);
}

Result<void> Text::set_color(Rgba c) {
  if (!TTF_SetTextColor(text_, c.r, c.g, c.b, c.a))
    return std::unexpected(sdl_error(Error_code::text, "TTF_SetTextColor"));
  return {};
}

Result<void> Text::set_text(std::string_view content) {
  if (!TTF_SetTextString(text_, content.data(), content.size()))
    return std::unexpected(sdl_error(Error_code::text, "TTF_SetTextString"));
  return {};
}

void Text::draw(float x, float y) { TTF_DrawRendererText(text_, x, y); }

} // namespace otter::sdl

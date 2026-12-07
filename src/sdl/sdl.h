// Thin RAII layer over SDL3 + SDL3_ttf. sdl.cpp is the only translation
// unit in the repository that includes SDL headers, so nothing SDL leaks
// past this module's boundary.

#pragma once

#include <cstdint>
#include <expected>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// Opaque SDL/TTF handles (defined by the SDL headers included in sdl.cpp).
struct SDL_Window;
struct SDL_Renderer;
struct SDL_Texture;
struct TTF_Font;
struct TTF_TextEngine;
struct TTF_Text;

namespace otter::log {
class Logger;
}

namespace otter::sdl {

// The SDL boundary reports failures as values: constructors are private,
// construction goes through `create`, and the error carries SDL's own
// message text.
enum class Error_code {
  init,        // SDL_Init / TTF_Init
  base_path,   // SDL_GetBasePath
  window,      // SDL_CreateWindow / SDL_CreateRenderer
  font,        // TTF_OpenFont
  text_engine, // TTF_CreateRendererTextEngine
  text,        // TTF_CreateText / TTF_SetTextString / TTF_SetTextColor
  clipboard,   // SDL_SetClipboardText
};

struct Error {
  Error_code code = Error_code::init;
  std::string detail; // SDL_GetError text (or the path that failed)
};

template <class T> using Result = std::expected<T, Error>;

std::string message(const Error &error);

class Instance {
public:
  // SDL_Init(VIDEO) + TTF_Init; a TTF failure rolls SDL back first.
  [[nodiscard]] static Result<std::unique_ptr<Instance>> create();
  ~Instance();

  Instance(const Instance &) = delete;
  Instance &operator=(const Instance &) = delete;
  Instance(Instance &&) = delete;
  Instance &operator=(Instance &&) = delete;

private:
  Instance() = default;
};

[[nodiscard]] Result<std::string> base_path();

// Clipboard exchange. Reading yields an empty string when the clipboard
// is empty or unavailable (pasting nothing is the same no-op either way).
std::string clipboard_text();
[[nodiscard]] Result<void> set_clipboard_text(std::string_view text);

enum class Event_type {
  quit,
  key_down,
  text_input,
  text_editing,
  window,
  mouse_wheel,
  mouse_button,
  mouse_motion,
  mouse_leave,
  // A cross-thread "new output arrived" nudge (the terminal's PTY reader).
  // Carries no payload; the producer keeps at most one in flight, so a flood
  // of output coalesces into one wake per drained frame.
  wakeup,
  other
};

// Abstract key codes. sdl.cpp translates SDL_Keycode into these so this
// header stays free of SDL definitions.
enum class Key {
  none,
  escape,
  left,
  right,
  up,
  down,
  home,
  end,
  backspace,
  del,
  enter,
  tab,
};

// Which physical button a mouse_button event carries. The numbering mirrors
// SDL's (left 1, middle 2, right 3), so translate() passes the raw field
// through; only left and right survive translation today (middle/X1/X2 are
// dropped at the sdl seam like every non-left button was before).
enum class Mouse_button : std::uint8_t { left = 1, middle = 2, right = 3 };

struct Event {
  Event_type type = Event_type::other;
  // text_input: the committed text. text_editing: the IME composition
  // string, with the selection range inside it in UTF-8 CHARACTERS (an
  // unset start becomes the end, an unset length 0).
  std::string text;
  std::size_t text_start = 0;  // text_editing: selection start (chars)
  std::size_t text_length = 0; // text_editing: selection length (chars)
  // Raw SDL keycode (letters always lowercase) plus the modifier mask in
  // otter::key::Modifier bit layout — the keymap layer's vocabulary. The
  // legacy Key enum above stays for the editor's action seam.
  std::uint32_t key_code = 0; // valid when type == key_down
  std::uint8_t key_mods = 0;  // ditto
  // Wheel motion, NORMALIZED: positive = scroll up (view earlier content),
  // negative = scroll down. SDL's platform "natural scrolling" flag is
  // already folded in by translate() — the shared path behind poll() and
  // wait() — so consumers never see FLIPPED.
  float wheel_y = 0.0f;
  float wheel_x = 0.0f; // unused for now; reserved for horizontal scroll
  // Click position in window pixels; valid for mouse_button and
  // mouse_motion (left button only — other buttons are dropped).
  float mouse_x = 0.0f;
  float mouse_y = 0.0f;
  // Left-button press state and click count; mouse_button only.
  bool mouse_down = true;
  int mouse_clicks = 1; // 1 single, 2 double, 3 triple, ...
  // Which button (Mouse_button; mouse_button events only). Left keeps every
  // existing consumer unchanged; right survives translation for the
  // context-menu press, middle/X1/X2 stay dropped at the seam.
  Mouse_button mouse_button = Mouse_button::left;
  // Keyboard modifiers. On key_down they come from the event itself; on
  // mouse_button from the global modifier state (SDL button events do not
  // carry modifiers) — shift+click works either way, and alt+click adds a
  // cursor.
  bool key_shift = false;
  bool key_alt = false;
};

// Next translated event, or nullopt when the queue is empty.
std::optional<Event> poll();

// Wake a sleeping event loop from ANOTHER thread (SDL_PushEvent is
// documented thread-safe). The caller owns the one-in-flight handshake: it
// pushes only on the transition into "outstanding" and re-arms after the UI
// thread drained. Safe before SDL_Init (returns false).
bool push_wakeup();

// Block up to `timeout_ms` (0 = forever) for the next event; nullopt on
// timeout. The idle path of the render loop sleeps here instead of
// spinning.
std::optional<Event> wait(std::uint32_t timeout_ms);

// Test seams: enqueue synthetic events (SDL_PushEvent) so the event loop
// can be driven headless (SDL_VIDEODRIVER=dummy) without a desktop.
void push_text_input(std::string_view text);
// Test seam: an IME composition update (start/length in UTF-8 characters,
// -1 = unset).
void push_text_editing(std::string_view text, int start = -1, int length = -1);
// Test seam: synthetic wheel event; flipped simulates a platform with
// reversed natural scrolling (the value is normalized like the real path).
// The wheel's pointer coordinates default to the body area (360, 400) --
// NOT the tab strip: a strip notch scrolls the strip, so a test that wants
// the body must point away from y<28.
void push_wheel(float y, bool flipped = false, float x = 360.0f,
                float py = 400.0f);
// Test seam: synthetic left-button press at window coordinates (x, y);
// clicks simulates double/triple presses, down=false a release. `mods`
// carries otter key::mod bits (the same layout Event::key_mods uses): the
// real path reads the global modifier state, which a queued test event
// cannot carry, so the seams carry them in an ordered side queue consumed
// per synthetic event (see sdl.cpp). `button`
// selects the physical button (left default; right feeds the context-menu
// press).
void push_mouse_button(float x, float y, int clicks = 1, bool down = true,
                       std::uint8_t mods = 0,
                       Mouse_button button = Mouse_button::left);
// Test seam: synthetic pointer motion while the left button is held (the
// drag path; bare motion is dropped by translation).
void push_mouse_motion(float x, float y);
void push_key(Key key, bool shift = false, bool ctrl = false);
// Test seam: synthetic ctrl+letter press (clipboard-style bindings);
// shift covers ctrl+shift+z-style chords.
void push_ctrl_key(char letter, bool shift = false);
// Test seam: arbitrary keycode with modifiers — the keymap dispatch path
// (alt-x, G = shift+g, <f5>, ...).
void push_raw_key(std::uint32_t keycode, bool shift = false, bool ctrl = false,
                  bool alt = false);
void push_quit();

// Milliseconds since SDL init — pending-sequence timeouts, which-key delay.
std::uint32_t ticks_ms();

// True on macOS: Option (alt) is a composing modifier there — Option+x
// emits a text_input ("≈") that a matched alt chord must swallow. Elsewhere
// alt chords produce no character event.
bool composes_alt();

struct Rgba {
  std::uint8_t r, g, b, a;
};

struct FRect {
  float x, y, w, h;
};

// An offscreen render target owned by the caller. While bound, the renderer
// draws into it; the frame then reaches the window through draw_texture +
// present. The App uses it to keep a persistent frame between dirty-rect
// passes (the backbuffer is undefined after present).
class Texture {
public:
  Texture() = default;
  Texture(Texture &&other) noexcept;
  Texture &operator=(Texture &&other) noexcept;
  ~Texture();
  Texture(const Texture &) = delete;
  Texture &operator=(const Texture &) = delete;

  [[nodiscard]] bool valid() const { return texture_ != nullptr; }
  [[nodiscard]] std::pair<int, int> size() const { return {width_, height_}; }

private:
  friend class Renderer;
  Texture(SDL_Texture *texture, int width, int height);
  void release() noexcept;

  SDL_Texture *texture_ = nullptr;
  int width_ = 0;
  int height_ = 0;
};

// Non-owning handle to the renderer owned by Window.
class Renderer {
public:
  void set_draw_color(Rgba c);
  void clear();
  void fill_rect(const FRect &rect);
  void present();

  // Offscreen targets. `create_target` allocates a window-sized ARGB target
  // (SDL3's software and GPU backends both support it); bind it to redirect
  // drawing, then draw_texture it back onto the window before present.
  [[nodiscard]] Result<Texture> create_target(int width, int height);
  // A static texture from straight-alpha RGBA pixels (SDL_PIXELFORMAT_
  // ABGR8888 byte order): the raster-image path behind Backend::draw_image.
  [[nodiscard]] Result<Texture>
  create_image_texture(const std::uint8_t *rgba, int width, int height);
  bool set_target(Texture *texture); // nullptr restores the window
  void draw_texture(const Texture &texture, float x, float y);
  // The same blit into an explicit destination rect (aspect already decided
  // by the caller).
  void draw_texture_rect(const Texture &texture, const FRect &dst);
  // The window's render output size (differs from the client size on HiDPI).
  [[nodiscard]] std::pair<int, int> output_size() const;

  // Restrict subsequent drawing to `rect` (window space), the primitive a
  // dirty-region pass needs so a panel cannot paint outside its band.
  void set_clip(const FRect &rect);
  void clear_clip();

private:
  friend class Window;
  friend class Text_engine;
  explicit Renderer(SDL_Renderer *renderer);

  SDL_Renderer *renderer_;
};

class Window {
public:
  [[nodiscard]] static Result<std::unique_ptr<Window>>
  create(std::string_view title, int width, int height);
  ~Window();

  Window(const Window &) = delete;
  Window &operator=(const Window &) = delete;
  Window(Window &&) = delete;
  Window &operator=(Window &&) = delete;

  // The window's keyboard-focus flag (the caret's hollow-when-unfocused
  // rule samples it per frame; no event plumbing).
  bool has_keyboard_focus() const;
  Renderer renderer() const;

  void set_title(std::string_view title);

  // The current display mode's refresh rate for the display this window is
  // on (0 when the platform cannot say). The App paces frames to it instead
  // of hard-coding a rate; re-query when a window/display event arrives.
  [[nodiscard]] int display_refresh_hz() const;

  // Enable keyboard text input (incl. IME composition) for this window.
  void start_text_input();
  // Disable it: modal states own the alphabet, so the IME must not see keys.
  void stop_text_input();

  // Tell the IME where the caret is so candidate windows follow it.
  void set_text_input_area(int x, int y, int w, int h);

  std::pair<int, int> size() const; // client width, height

private:
  friend class File_dialog; // the dialog needs the raw window handle
  Window() = default;
  SDL_Window *window_ = nullptr;
  SDL_Renderer *renderer_ = nullptr;
};

// Asynchronous file dialog (SDL3 ships no blocking variant). The callback
// may run on any thread; results are marshalled through a mutex and
// delivered by poll() from the main loop — never touched from the callback
// beyond the hand-off.
class File_dialog {
public:
  File_dialog() = default;
  ~File_dialog() = default;

  File_dialog(const File_dialog &) = delete;
  File_dialog &operator=(const File_dialog &) = delete;

  // SDL3's dialog entry points return void; a failure arrives as a null
  // file list in the callback and surfaces as poll() == nullopt.
  void show_open(const Window &window);
  void show_save(const Window &window);

  // The chosen path, or nullopt when nothing is pending. A canceled or
  // failed dialog (empty list / null list) is consumed and also yields
  // nullopt.
  std::optional<std::string> poll();

private:
  static void callback(void *userdata, const char *const *filelist, int filter);
  void deliver(std::string path);

  std::mutex mutex_;
  bool pending_ = false;
  std::string path_;
};

class Font {
  static const otter::log::Logger log_;

public:
  [[nodiscard]] static Result<Font> create(const std::string &path,
                                           float pixel_size);
  Font(Font &&other) noexcept;
  Font &operator=(Font &&other) noexcept;
  ~Font();

  Font(const Font &) = delete;
  Font &operator=(const Font &) = delete;

  // Glyphs missing from this font fall back to `path` (opened at the same
  // pixel size). Later calls append further fallbacks, tried in order.
  // Failure to open is logged and ignored — fallbacks are an enhancement,
  // not a requirement.
  void add_fallback(const std::string &path);

  // Synthetic emphasis (markup surfaces). Applies to this face and every
  // registered fallback; SDL_ttf requires fallbacks to share the face's
  // style, and style is not inherited. A later fallback picks up style_ on
  // add. TTF_SetFontStyle returns void, so there is no failure to report.
  void set_style(bool bold, bool italic);

  float line_height() const;
  float ascent() const;

  float measure_text(std::string_view text) const;

private:
  friend class Text;
  Font() = default;
  void release() noexcept;

  TTF_Font *font_ = nullptr;
  std::vector<TTF_Font *> fallbacks_;
  float pixel_size_ = 0.0f;
  // 1 = bold, 2 = italic; mirrors TTF_STYLE_* bits so a fallback added
  // later can be styled the same way.
  std::uint8_t style_ = 0;
};

class Text_engine {
public:
  [[nodiscard]] static Result<Text_engine> create(const Renderer &renderer);
  Text_engine(Text_engine &&other) noexcept;
  Text_engine &operator=(Text_engine &&other) noexcept;
  ~Text_engine();

  Text_engine(const Text_engine &) = delete;
  Text_engine &operator=(const Text_engine &) = delete;

private:
  friend class Text;
  Text_engine() = default;

  TTF_TextEngine *engine_ = nullptr;
};

// Wraps one drawable text object. Keep it alive while the string content is
// drawn; use set_text to update content without reallocating.
class Text {
public:
  [[nodiscard]] static Result<std::unique_ptr<Text>>
  create(const Text_engine &engine, const Font &font, std::string_view content);
  ~Text();

  Text(const Text &) = delete;
  Text &operator=(const Text &) = delete;

  [[nodiscard]] Result<void> set_text(std::string_view content);
  [[nodiscard]] Result<void> set_color(Rgba c);
  void draw(float x, float y);

private:
  Text() = default;
  TTF_Text *text_ = nullptr;
};

} // namespace otter::sdl

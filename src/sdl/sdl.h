// Thin RAII layer over SDL3 + SDL3_ttf. sdl.cpp is the only translation
// unit in the repository that includes SDL headers, so nothing SDL leaks
// past this module's boundary.

#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

// Opaque SDL/TTF handles (defined by the SDL headers included in sdl.cpp).
struct SDL_Window;
struct SDL_Renderer;
struct TTF_Font;
struct TTF_TextEngine;
struct TTF_Text;

namespace otter::sdl {

// Throw a runtime_error carrying the current SDL error for `context`.
[[noreturn]] void throw_sdl_error(std::string_view context);

class Instance {
public:
  Instance();
  ~Instance();

  Instance(const Instance &) = delete;
  Instance &operator=(const Instance &) = delete;
  Instance(Instance &&) = delete;
  Instance &operator=(Instance &&) = delete;
};

void log(std::string_view message);

std::string base_path();

enum class Event_type {
  quit,
  key_down,
  text_input,
  window,
  mouse_wheel,
  mouse_button,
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

struct Event {
  Event_type type = Event_type::other;
  Key key{};        // valid only when type == key_down
  std::string text; // valid only when type == text_input
  // Wheel motion, NORMALIZED: positive = scroll up (view earlier content),
  // negative = scroll down. SDL's platform "natural scrolling" flag is
  // already folded in by translate() — the shared path behind poll() and
  // wait() — so consumers never see FLIPPED.
  float wheel_y = 0.0f;
  float wheel_x = 0.0f; // unused for now; reserved for horizontal scroll
  // Click position in window pixels; valid only when type == mouse_button
  // (left button only — other buttons are dropped).
  float mouse_x = 0.0f;
  float mouse_y = 0.0f;
};

bool poll(Event &out);

// Block up to `timeout_ms` (0 = forever) for the next event; false on
// timeout. The idle path of the render loop sleeps here instead of
// spinning.
bool wait(Event &out, std::uint32_t timeout_ms);

// Test seams: enqueue synthetic events (SDL_PushEvent) so the event loop
// can be driven headless (SDL_VIDEODRIVER=dummy) without a desktop.
void push_text_input(std::string_view text);
// Test seam: synthetic wheel event; flipped simulates a platform with
// reversed natural scrolling (the value is normalized like the real path).
void push_wheel(float y, bool flipped = false);
// Test seam: synthetic left-button press at window coordinates (x, y).
void push_mouse_button(float x, float y);
void push_key(Key key);
void push_quit();

struct Rgba {
  std::uint8_t r, g, b, a;
};

struct FRect {
  float x, y, w, h;
};

// Non-owning handle to the renderer owned by Window.
class Renderer {
public:
  void set_draw_color(Rgba c);
  void clear();
  void fill_rect(const FRect &rect);
  void present();

private:
  friend class Window;
  friend class Text_engine;
  explicit Renderer(SDL_Renderer *renderer);

  SDL_Renderer *renderer_;
};

class Window {
public:
  Window(std::string_view title, int width, int height);
  ~Window();

  Window(const Window &) = delete;
  Window &operator=(const Window &) = delete;
  Window(Window &&) = delete;
  Window &operator=(Window &&) = delete;

  Renderer renderer() const;

  // Enable keyboard text input (incl. IME composition) for this window.
  void start_text_input();

  // Tell the IME where the caret is so candidate windows follow it.
  void set_text_input_area(int x, int y, int w, int h);

  std::pair<int, int> size() const; // client width, height

private:
  SDL_Window *window_ = nullptr;
  SDL_Renderer *renderer_ = nullptr;
};

class Font {
public:
  Font(const std::string &path, float pixel_size);
  ~Font();

  Font(const Font &) = delete;
  Font &operator=(const Font &) = delete;

  // Glyphs missing from this font fall back to `path` (opened at the same
  // pixel size). Failure to open is logged and ignored — the fallback is
  // an enhancement, not a requirement.
  void add_fallback(const std::string &path);

  float line_height() const;
  float ascent() const;

  float measure_text(std::string_view text) const;

private:
  friend class Text;

  TTF_Font *font_ = nullptr;
  TTF_Font *fallback_ = nullptr;
  float pixel_size_ = 0.0f;
};

class Text_engine {
public:
  explicit Text_engine(const Renderer &renderer);
  ~Text_engine();

  Text_engine(const Text_engine &) = delete;
  Text_engine &operator=(const Text_engine &) = delete;

private:
  friend class Text;

  TTF_TextEngine *engine_ = nullptr;
};

// Wraps one drawable text object. Keep it alive while the string content is
// drawn; use set_text to update content without reallocating.
class Text {
public:
  Text(const Text_engine &engine, const Font &font, std::string_view content);
  ~Text();

  Text(const Text &) = delete;
  Text &operator=(const Text &) = delete;

  void set_text(std::string_view content);
  bool set_color(Rgba c);
  void draw(float x, float y);

private:
  TTF_Text *text_ = nullptr;
};

} // namespace otter::sdl

// Thin RAII layer over SDL3 + SDL3_ttf. sdl.cpp is the only translation
// unit in the repository that includes SDL headers, so nothing SDL leaks
// past this module's boundary.

#pragma once

#include <cstdint>
#include <string>
#include <string_view>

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

enum class Event_type { quit, key_down, other };

enum class Key : std::uint32_t { escape = 0x1b /* SDLK_ESCAPE */ };

struct Event {
  Event_type type = Event_type::other;
  Key key{}; // valid only when type == key_down
};

bool poll(Event &out);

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

  float line_height() const;

  float measure_text(std::string_view text) const;

private:
  friend class Text;

  TTF_Font *font_ = nullptr;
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

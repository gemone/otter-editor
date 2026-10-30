// The ONLY place in the repository that includes SDL headers. Everything SDL
// is confined to this translation unit; the public surface is sdl.h.

#include <SDL3/SDL_error.h>
#include <SDL3/SDL_events.h>
#include <SDL3/SDL_filesystem.h>
#include <SDL3/SDL_init.h>
#include <SDL3/SDL_keycode.h>
#include <SDL3/SDL_log.h>
#include <SDL3/SDL_rect.h>
#include <SDL3/SDL_render.h>
#include <SDL3/SDL_video.h>
#include <SDL3_ttf/SDL_ttf.h>

#include "sdl/sdl.h"

#include <deque>
#include <stdexcept>
#include <string>
#include <string_view>

namespace otter::sdl {

void throw_sdl_error(std::string_view context) {
  throw std::runtime_error(std::string(context) + ": " + SDL_GetError());
}

Instance::Instance() {
  if (!SDL_Init(SDL_INIT_VIDEO)) {
    throw_sdl_error("SDL_Init failed");
  }
  if (!TTF_Init()) {
    SDL_Quit(); // roll back SDL_Init before reporting the TTF failure
    throw_sdl_error("TTF_Init failed");
  }
}

// Tear down in reverse order of initialization.
Instance::~Instance() {
  TTF_Quit();
  SDL_Quit();
}

void log(std::string_view message) {
  SDL_Log("%.*s", static_cast<int>(message.size()), message.data());
}

std::string base_path() {
  const char *base = SDL_GetBasePath();
  if (!base) {
    throw_sdl_error("SDL_GetBasePath failed");
  }
  return std::string(base);
}

bool poll(Event &out) {
  SDL_Event event;
  while (SDL_PollEvent(&event)) {
    switch (event.type) {
    case SDL_EVENT_QUIT:
      out.type = Event_type::quit;
      return true;
    case SDL_EVENT_KEY_DOWN:
      out.type = Event_type::key_down;
      switch (event.key.key) {
      case SDLK_ESCAPE:
        out.key = Key::escape;
        break;
      case SDLK_LEFT:
        out.key = Key::left;
        break;
      case SDLK_RIGHT:
        out.key = Key::right;
        break;
      case SDLK_UP:
        out.key = Key::up;
        break;
      case SDLK_DOWN:
        out.key = Key::down;
        break;
      case SDLK_HOME:
        out.key = Key::home;
        break;
      case SDLK_END:
        out.key = Key::end;
        break;
      case SDLK_BACKSPACE:
        out.key = Key::backspace;
        break;
      case SDLK_DELETE:
        out.key = Key::del;
        break;
      case SDLK_RETURN:
      case SDLK_KP_ENTER:
        out.key = Key::enter;
        break;
      case SDLK_TAB:
        out.key = Key::tab;
        break;
      default:
        out.key = Key::none;
        break;
      }
      return true;
    case SDL_EVENT_TEXT_INPUT:
      out.type = Event_type::text_input;
      out.text = event.text.text;
      return true;
    default:
      continue; // drop events we do not model yet
    }
  }
  return false;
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

void push_key(Key key) {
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
  SDL_PushEvent(&event);
}

void push_quit() {
  SDL_Event event;
  SDL_zero(event);
  event.type = SDL_EVENT_QUIT;
  SDL_PushEvent(&event);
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

Renderer::Renderer(SDL_Renderer *renderer) : renderer_(renderer) {}

Window::Window(std::string_view title, int width, int height) {
  window_ = SDL_CreateWindow(std::string(title).c_str(), width, height,
                             SDL_WINDOW_RESIZABLE);
  if (!window_) {
    throw_sdl_error("SDL_CreateWindow failed");
  }

  renderer_ = SDL_CreateRenderer(window_, nullptr);
  if (!renderer_) {
    std::string err = SDL_GetError();
    SDL_DestroyWindow(window_);
    window_ = nullptr;
    throw std::runtime_error("SDL_CreateRenderer failed: " + err);
  }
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

Renderer Window::renderer() const { return Renderer(renderer_); }

void Window::start_text_input() { SDL_StartTextInput(window_); }

std::pair<int, int> Window::size() const {
  int w = 0, h = 0;
  SDL_GetWindowSize(window_, &w, &h);
  return {w, h};
}

Font::Font(const std::string &path, float pixel_size) {
  font_ = TTF_OpenFont(path.c_str(), pixel_size);
  if (!font_) {
    throw std::runtime_error("TTF_OpenFont failed for '" + path +
                             "': " + SDL_GetError());
  }
}

Font::~Font() { TTF_CloseFont(font_); }

float Font::line_height() const { return TTF_GetFontHeight(font_); }

float Font::measure_text(std::string_view text) const {
  if (text.empty())
    return 0.0f;
  int w = 0, h = 0;
  TTF_GetStringSize(font_, text.data(), text.size(), &w, &h);

  return static_cast<float>(w);
}

Text_engine::Text_engine(const Renderer &renderer) {
  engine_ = TTF_CreateRendererTextEngine(renderer.renderer_);
  if (!engine_) {
    throw_sdl_error("TTF_CreateRendererTextEngine failed");
  }
}

Text_engine::~Text_engine() { TTF_DestroyRendererTextEngine(engine_); }

Text::Text(const Text_engine &engine, const Font &font,
           std::string_view content) {
  text_ = TTF_CreateText(engine.engine_, font.font_, content.data(),
                         content.size());
  if (!text_) {
    throw_sdl_error("TTF_CreateText failed");
  }
}

Text::~Text() { TTF_DestroyText(text_); }

bool Text::set_color(Rgba c) {
  return TTF_SetTextColor(text_, c.r, c.g, c.b, c.a);
}

void Text::set_text(std::string_view content) {
  if (!TTF_SetTextString(text_, content.data(), content.size())) {
    throw_sdl_error("TTF_SetTextString failed");
  }
}

void Text::draw(float x, float y) { TTF_DrawRendererText(text_, x, y); }

} // namespace otter::sdl

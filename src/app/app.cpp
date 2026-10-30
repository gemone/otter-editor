#include "app/app.h"
#include "render/render.h"

#include <memory>
#include <stdexcept>
#include <string>

namespace otter::app {

namespace {
std::string default_font_path() {
  return sdl::base_path() + OTTER_DEFAULT_FONT;
}
} // namespace

App::App() = default;

App::~App() = default;

int App::run() {
  try {
    window_ = std::make_unique<sdl::Window>("Otter", 1280, 720);
    backend_ = render::BackendFactory::create(window_->renderer(),
                                              default_font_path());
  } catch (const std::exception &e) {
    sdl::log(e.what());
    return 1;
  }

  bool running = true;
  while (running) {
    sdl::Event event;
    while (sdl::poll(event)) {
      if (!handle_event(event)) {
        running = false;
        break;
      }
    }
    if (!running) {
      break;
    }

    backend_->clear({30, 30, 30, 255});
    backend_->draw_text(40.0f, 40.0f, "Hello Otter", {220, 200, 200, 255});
    backend_->draw_rect(100.0f, 100.0f, 200.0f, 120.f, {200, 80, 80, 255});
    backend_->present();
  }

  return 0;
}

bool App::handle_event(const sdl::Event &event) {
  switch (event.type) {
  case sdl::Event_type::quit:
    return false;
  case sdl::Event_type::key_down:
    return event.key != sdl::Key::escape;
  case sdl::Event_type::other:
    return true;
  }
  return true;
}

} // namespace otter::app

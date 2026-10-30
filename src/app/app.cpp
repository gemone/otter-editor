#include "app/app.h"
#include "render/render.h"

#include <algorithm>
#include <exception>
#include <memory>
#include <optional>
#include <string>

namespace otter::app {

namespace {

std::string default_font_path() {
  return sdl::base_path() + OTTER_DEFAULT_FONT;
}

#ifdef OTTER_UNIFONT_FONT
std::string fallback_font_path() {
  return sdl::base_path() + OTTER_UNIFONT_FONT;
}
#else
std::string fallback_font_path() { return {}; }
#endif

// sdl::Key -> editor action; keys we do not model return nullopt.
std::optional<editor::Key_action> map_key(sdl::Key key) {
  switch (key) {
  case sdl::Key::left:
    return editor::Key_action::left;
  case sdl::Key::right:
    return editor::Key_action::right;
  case sdl::Key::up:
    return editor::Key_action::up;
  case sdl::Key::down:
    return editor::Key_action::down;
  case sdl::Key::home:
    return editor::Key_action::home;
  case sdl::Key::end:
    return editor::Key_action::end;
  case sdl::Key::backspace:
    return editor::Key_action::backspace;
  case sdl::Key::del:
    return editor::Key_action::del;
  case sdl::Key::enter:
    return editor::Key_action::enter;
  case sdl::Key::tab:
    return editor::Key_action::tab;
  case sdl::Key::none:
  case sdl::Key::escape:
    break;
  }
  return std::nullopt;
}

} // namespace

App::App() = default;

App::~App() = default;

int App::run() {
  try {
    window_ = std::make_unique<sdl::Window>("Otter", 1280, 720);
    backend_ = render::BackendFactory::create(
        window_->renderer(), default_font_path(), fallback_font_path());
    window_->start_text_input();
  } catch (const std::exception &e) {
    sdl::log(e.what());
    return 1;
  }

  doc_.insert(0, "Otter — an SDL3 code editor in the making.\n"
                 "\xe7\xbc\x96\xe8\xbe\x91\xe5\x99\xa8: "
                 "type to edit, arrows move, Esc quits.\n"
                 "\n");

  // Event-driven loop: redraw only when something changed. While idle the
  // loop sleeps inside sdl::wait (a flat-out poll/present loop burned a
  // full core, especially under software GL); the timeout is the hook for
  // a future caret blink.
  draw();
  bool running = true;
  while (running) {
    sdl::Event event;
    if (!sdl::wait(event, 250))
      continue; // idle tick

    bool dirty = false;
    for (;;) {
      if (!handle_event(event)) {
        running = false;
        break;
      }
      if (event.type != sdl::Event_type::other)
        dirty = true;
      if (!sdl::poll(event))
        break;
    }
    if (running && dirty)
      draw();
  }

  return 0;
}

void App::draw() {
  constexpr float kMargin = 40.0f;

  const float line_h = backend_->line_height();
  const int win_h = window_->size().second;
  const auto rows = static_cast<std::size_t>(
      std::max(0.0f, (static_cast<float>(win_h) - 2 * kMargin) / line_h));
  const std::size_t visible = std::min(doc_.line_count(), rows);

  backend_->clear({30, 30, 30, 255});
  for (std::size_t i = 0; i < visible; ++i)
    backend_->draw_text(kMargin, kMargin + static_cast<float>(i) * line_h,
                        doc_.line_at(i), {208, 208, 208, 255});

  // caret: 2px bar at the cursor's line and column
  const editor::Cursor &cur = editor_.cursor();
  const std::size_t line_start = doc_.line_col_to_offset(cur.line(), 0);
  const std::string prefix =
      doc_.text_in_range(line_start, cur.byte_offset(doc_));
  const float caret_x = kMargin + backend_->measure_text(prefix);
  backend_->draw_rect(caret_x,
                      kMargin + static_cast<float>(cur.line()) * line_h, 2.0f,
                      line_h, {235, 235, 120, 255});
  backend_->present();
}

bool App::handle_event(const sdl::Event &event) {
  switch (event.type) {
  case sdl::Event_type::quit:
    return false;
  case sdl::Event_type::key_down:
    if (event.key == sdl::Key::escape)
      return false;
    if (const auto action = map_key(event.key))
      editor_.on_key_action(*action);
    return true;
  case sdl::Event_type::text_input:
    editor_.on_text_input(event.text);
    return true;
  case sdl::Event_type::window:
  case sdl::Event_type::other:
    return true;
  }
  return true;
}

} // namespace otter::app

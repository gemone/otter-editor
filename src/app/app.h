// Application shell: owns the SDL lifetime, the window and the backend.

#pragma once

#include <memory>

#include "document/document.h"
#include "editor/editor.h"
#include "editor/viewport.h"
#include "sdl/sdl.h"
#include "syntax/syntax.h"

namespace otter::render {
class Backend;
}

namespace otter::app {

class App {
public:
  App();
  ~App();

  App(const App &) = delete;
  App &operator=(const App &) = delete;
  App(App &&) = delete;
  App &operator=(App &&) = delete;

  int run();

  // Replace the document with a file's bytes (the demo seed is skipped
  // when the document is non-empty). False + log when unreadable.
  bool load_file(const std::string &path);

  // Text state (status display and tests read through these).
  document::Document &document() { return doc_; }
  editor::Editor &editor() { return editor_; }
  editor::Viewport &viewport() { return viewport_; }

private:
  bool handle_event(const sdl::Event &event);
  void draw();
  void update_geometry();
  // Pixel position -> byte offset of the caret position under it (the
  // shared math behind clicks, double/triple picks and drag motion).
  std::size_t byte_at(float x, float y);

  // Wheel accumulation: high-precision devices deliver fractional
  // wheel_y; whole lines scroll, the remainder persists across events
  // (never clear it between events or slow trackpad scrolls stall).
  float pending_scroll_ = 0.0f;
  // Caret prefix-width cache: valid while the caret sits at the same
  // (line, byte) pair.
  std::size_t caret_line_ = static_cast<std::size_t>(-1);
  std::size_t caret_byte_ = 0;
  float caret_width_ = 0.0f;

  // Declared first so SDL outlives the window.
  sdl::Instance sdl_;
  std::unique_ptr<sdl::Window> window_;
  // Declared after window_: the backend borrows the renderer owned by
  // Window and must be destroyed before it.
  std::unique_ptr<render::Backend> backend_;
  // Text state; doc_ must outlive editor_ (which holds a reference to it).
  document::Document doc_;
  editor::Editor editor_{doc_};
  editor::Viewport viewport_{doc_};
  syntax::Syntax_engine syntax_;
};

} // namespace otter::app

// Application shell: owns the SDL lifetime, the window and the backend.

#pragma once

#include <memory>

#include "document/document.h"
#include "editor/editor.h"
#include "editor/viewport.h"
#include "file/file.h"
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
  // Window layout: the content area (gutter + text) between the top
  // margin and the status bar. Recomputed each loop iteration, before
  // events, so clicks and rendering share one geometry.
  struct Layout {
    float gutter_width = 0.0f; // line-number gutter, [0, gutter_width)
    float content_top = 0.0f;  // first text row's y
    float content_bottom = 0.0f;
    float status_top = 0.0f; // status bar's top y
    float text_left = 0.0f;  // first text column's x (gutter + margin)
  };

  bool handle_event(const sdl::Event &event);
  void draw();
  void update_geometry();
  // Pixel position -> byte offset of the caret position under it (the
  // shared math behind clicks, double/triple picks and drag motion).
  std::size_t byte_at(float x, float y);

  // File flows: open goes through the session, save writes the document
  // back atomically. Failures land in the status bar, not dialogs.
  void save_file();
  void save_file_as(const std::string &path);
  void update_title();

  Layout layout_;
  // Lines the gutter can number with its current digit count; grows only
  // (crossing 9->10, 99->100 widens it once, it never narrows back).
  std::size_t gutter_capacity_ = 9;

  file::File_session session_;
  sdl::File_dialog dialog_;
  // What a pending dialog answer means once it arrives.
  enum class Dialog_intent { none, open, save_as };
  Dialog_intent dialog_intent_ = Dialog_intent::none;
  // Title text tracks the modified flag's EDGES (SDL_SetWindowTitle on
  // every frame can flicker); true here means "title shows the dot".
  bool title_dirty_ = false;
  // Transient status-bar warning (unsaved-changes close block, I/O
  // errors); cleared by a successful open/save.
  std::string status_notice_;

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

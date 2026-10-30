#include "app/app.h"
#include "render/render.h"

#include <algorithm>
#include <exception>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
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

// scope (tree-sitter capture name) -> color; substring matching covers
// variants like keyword.control / function.call.builtin
render::Color scope_color(std::string_view scope) {
  if (scope.find("keyword") != std::string_view::npos)
    return {198, 120, 221, 255}; // purple
  if (scope.find("string") != std::string_view::npos)
    return {152, 195, 121, 255}; // green
  if (scope.find("comment") != std::string_view::npos)
    return {92, 110, 125, 255}; // gray
  if (scope.find("number") != std::string_view::npos)
    return {209, 154, 102, 255}; // orange
  if (scope.find("function") != std::string_view::npos)
    return {97, 175, 239, 255}; // blue
  if (scope.find("type") != std::string_view::npos)
    return {229, 192, 123, 255}; // yellow
  if (scope.find("constant") != std::string_view::npos)
    return {209, 154, 102, 255};
  if (scope.find("operator") != std::string_view::npos)
    return {86, 182, 194, 255}; // cyan
  return {208, 208, 208, 255};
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
    doc_.set_change_listener([this](const document::Change &c) {
      viewport_.on_change(c);
      syntax_.consume(c, doc_);
    });
  } catch (const std::exception &e) {
    sdl::log(e.what());
    return 1;
  }

  if (doc_.byte_length() == 0) {
    doc_.insert(0, "Otter — an SDL3 code editor in the making.\n"
                   "\xe7\xbc\x96\xe8\xbe\x91\xe5\x99\xa8: "
                   "type to edit, arrows move, Esc quits.\n"
                   "\n");
  }

  // Event-driven loop: redraw only when something changed. While idle the
  // loop sleeps inside sdl::wait (a flat-out poll/present loop burned a
  // full core, especially under software GL); the timeout is the hook for
  // a future caret blink.
  update_geometry();
  draw();
  bool running = true;
  while (running) {
    sdl::Event event;
    if (!sdl::wait(event, 250))
      continue; // idle tick

    // geometry first: scroll clamping needs the current row count
    // (resize events refresh it again below)
    update_geometry();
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

bool App::load_file(const std::string &path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    sdl::log("cannot open '" + path + "'");
    return false;
  }
  std::ostringstream buffer;
  buffer << in.rdbuf();
  pending_scroll_ = 0.0f;
  viewport_.drop_all();
  doc_.erase(0, doc_.byte_length());
  doc_.insert(0, buffer.str());
  // re-parse with the language selected by extension (no grammar -> off)
  const auto lang = syntax::language_for_path(path);
  if (lang.empty())
    syntax_.close();
  else
    syntax_.open(lang, doc_);
  return true;
}

void App::draw() {
  constexpr float kMargin = 40.0f;

  const float line_h = backend_->line_height();
  const editor::Cursor &cur = editor_.cursor();
  const std::size_t first_line = viewport_.first_line();
  const std::size_t rows = viewport_.visible_rows();
  const std::size_t visible = std::min(doc_.line_count() - first_line, rows);

  // highlight spans for the visible byte range (empty when inactive)
  const std::size_t vis_last = first_line + visible;
  const std::size_t first_byte = doc_.line_col_to_offset(first_line, 0);
  const std::size_t last_byte = vis_last < doc_.line_count()
                                    ? doc_.line_col_to_offset(vis_last, 0)
                                    : doc_.byte_length();
  const auto spans = syntax_.active()
                         ? syntax_.highlight_spans(first_byte, last_byte)
                         : std::vector<syntax::Span>{};

  constexpr render::Color kDefaultText{208, 208, 208, 255};
  backend_->clear({30, 30, 30, 255});
  for (std::size_t i = 0; i < visible; ++i) {
    const float y = kMargin + static_cast<float>(i) * line_h;
    const std::string_view text = viewport_.line_text(first_line + i);
    const std::size_t ls = doc_.line_col_to_offset(first_line + i, 0);
    const std::size_t le = ls + text.size();

    // draw the line as colored segments; uncovered gaps in default color
    float x = kMargin;
    std::size_t pos = ls;
    for (const auto &sp : spans) {
      if (sp.end_byte <= pos || sp.start_byte >= le)
        continue;
      const std::size_t gs = std::max(sp.start_byte, pos);
      if (gs > pos) {
        const auto gap = text.substr(pos - ls, gs - pos);
        backend_->draw_text(x, y, gap, kDefaultText);
        x += backend_->measure_text(gap);
      }
      const auto seg = text.substr(gs - ls, std::min(sp.end_byte, le) - gs);
      backend_->draw_text(x, y, seg, scope_color(sp.scope));
      x += backend_->measure_text(seg);
      pos = std::min(sp.end_byte, le);
    }
    if (pos < le) {
      const auto tail = text.substr(pos - ls, le - pos);
      backend_->draw_text(x, y, tail, kDefaultText);
    }
  }

  // caret: 2px bar at the cursor's line and column
  const std::size_t line_start = doc_.line_col_to_offset(cur.line(), 0);
  // caret prefix width: cached while (line, byte) is unchanged
  const std::size_t caret_byte = cur.byte_offset(doc_);
  if (caret_line_ != cur.line() || caret_byte_ != caret_byte) {
    caret_line_ = cur.line();
    caret_byte_ = caret_byte;
    caret_width_ =
        backend_->measure_text(doc_.text_in_range(line_start, caret_byte));
  }
  const float caret_x = kMargin + caret_width_;
  const float caret_y =
      kMargin + static_cast<float>(cur.line() - first_line) * line_h;
  backend_->draw_rect(caret_x, caret_y, 2.0f, line_h, {235, 235, 120, 255});

  // IME candidates anchor at the rect's bottom edge (SDL maps the area to
  // the XIM spot at y + h); ending the rect at the text baseline removes
  // the descent + line-gap offset.
  window_->set_text_input_area(static_cast<int>(caret_x),
                               static_cast<int>(caret_y), 2,
                               static_cast<int>(backend_->text_ascent()));
  backend_->present();
}

bool App::handle_event(const sdl::Event &event) {
  switch (event.type) {
  case sdl::Event_type::quit:
    return false;
  case sdl::Event_type::key_down:
    if (event.key == sdl::Key::escape)
      return false;
    if (const auto action = map_key(event.key)) {
      editor_.on_key_action(*action);
      // caret moved: pull it back into view (NOT after wheel scrolls —
      // browsing away from the caret is fine until it moves again)
      viewport_.ensure_cursor_visible(editor_.cursor().line());
    }
    return true;
  case sdl::Event_type::text_input:
    editor_.on_text_input(event.text);
    viewport_.ensure_cursor_visible(editor_.cursor().line());
    return true;
  case sdl::Event_type::mouse_wheel: {
    // accumulate fractional motion (trackpads); scroll whole lines only.
    // wheel_y > 0 = view earlier content = first line decreases.
    constexpr float kLinesPerUnit = 3.0f;
    pending_scroll_ += event.wheel_y * kLinesPerUnit;
    const int whole = static_cast<int>(pending_scroll_);
    if (whole != 0) {
      viewport_.scroll_by(-whole);
      pending_scroll_ -= whole;
    }
    return true;
  }
  case sdl::Event_type::window:
  case sdl::Event_type::other:
    return true;
  }
  return true;
}

void App::update_geometry() {
  const float line_h = backend_->line_height();
  const int win_h = window_->size().second;
  const auto rows = static_cast<std::size_t>(
      std::max(0.0f, (static_cast<float>(win_h) - 2 * 40.0f) / line_h));
  viewport_.set_geometry(rows);
}

} // namespace otter::app

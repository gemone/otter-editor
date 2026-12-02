#include "terminal/terminal_view.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

#include "key/key.h"
#include "render/render.h"
#include "sdl/sdl.h"
#include "ui/bind_defaults.h"
#include "ui/metrics.h"

namespace otter::terminal {

namespace {

// The terminal default when a theme names nothing. The background matches
// the editor's clear color so the panel reads as the same surface.
Palette default_palette() {
  constexpr std::uint8_t kAnsi[16][3] = {
      {92, 110, 125},  {224, 108, 117}, {152, 195, 121}, {229, 192, 123},
      {97, 175, 239},  {198, 120, 221}, {86, 182, 194},  {208, 208, 208},
      {120, 120, 120}, {245, 140, 148}, {183, 219, 158}, {244, 214, 161},
      {140, 199, 245}, {220, 160, 235}, {130, 208, 216}, {255, 255, 255},
  };
  Palette palette;
  for (int i = 0; i < 16; ++i)
    palette.ansi[i] = {kAnsi[i][0], kAnsi[i][1], kAnsi[i][2], true};
  palette.foreground = {208, 208, 208, true};
  palette.background = {30, 30, 30, true};
  palette.cursor = {208, 208, 208, true};
  return palette;
}

render::Color solid(const Cell_color &color, render::Color fallback) {
  if (!color.present)
    return fallback;
  return {color.r, color.g, color.b, 255};
}

bool same(render::Color a, render::Color b) {
  return a.r == b.r && a.g == b.g && a.b == b.b && a.a == b.a;
}

render::Color lighten(render::Color color) {
  const auto up = [](std::uint8_t v) {
    return static_cast<std::uint8_t>(std::min(255, static_cast<int>(v) + 48));
  };
  return {up(color.r), up(color.g), up(color.b), color.a};
}

render::Color dim(render::Color color) {
  const auto down = [](std::uint8_t v) {
    return static_cast<std::uint8_t>(static_cast<int>(v) * 2 / 3);
  };
  return {down(color.r), down(color.g), down(color.b), color.a};
}

// The panel key layer: only these rows are host commands; every other key
// reaches the shell. Ctrl-W stays the shell's word-delete (unlike the
// design sketch's tab_close row): killing a terminal's most-used readline
// chord to close a tab is a trap, so tab navigation lives on Ctrl-Tab.
constexpr ui::Binding kTerminalBindings[] = {
    {"<esc>", "focus_editor"},
    {"ctrl-shift-c", "terminal_copy"},
    {"ctrl-shift-v", "terminal_paste"},
    // The ONLY way to terminate the shell from the keyboard: the toggle and
    // Esc both leave it running (a closed panel that keeps its long build
    // alive is the sane default; killing it must be explicit).
    {"ctrl-shift-w", "terminal_close"},
    {"shift-<pgup>", "terminal_scroll_page_up"},
    {"shift-<pgdn>", "terminal_scroll_page_down"},
    {"<wheel-up>", "terminal_scroll_up"},
    {"<wheel-down>", "terminal_scroll_down"},
    {"ctrl-<tab>", "tab_next"},
    {"ctrl-shift-<tab>", "tab_prev"},
    {"<f6>", "focus_next_panel"},
    {"shift-<f6>", "focus_prev_panel"},
    {"ctrl-`", "toggle_terminal_panel"},
    // Ctrl-\ as the alternate spelling (the user's C-\ report): layouts that
    // do not deliver the grave keycode still toggle.
    {"ctrl-\\", "toggle_terminal_panel"},
};

} // namespace

Terminal_view::Terminal_view() { palette_ = default_palette(); }

Terminal_view::~Terminal_view() {
  // The surface references the engine; the member order already destroys it
  // first, but an explicit stop keeps the intent visible (and covers a
  // future member reorder).
  stop();
}

// -- lifecycle ---------------------------------------------------------------

void Terminal_view::ensure_engine() {
  if (engine_)
    return;
  // The PTY reader runs on librio's IO thread: it may only flip an atomic
  // and push one SDL user event (thread-safe, coalesced by the engine). A
  // hidden panel's output is not pushed — the show path pulls once.
  engine_ = Engine::create([flag = wake_enabled_] {
    // By value: the flag outlives the engine (see the member comment).
    if (flag->load(std::memory_order_relaxed))
      sdl::push_wakeup();
  });
  if (engine_)
    engine_->set_palette(palette_);
}

bool Terminal_view::start(const std::string &working_dir) {
  if (surface_)
    return false;
  ensure_engine();
  if (!engine_) {
    error_ = "terminal core unavailable";
    return false;
  }
  working_dir_ = working_dir;
  Surface_config config;
  config.shell = shell_;
  config.working_dir = working_dir_;
  config.cols = static_cast<std::uint16_t>(std::max(1, cols_));
  config.rows = static_cast<std::uint16_t>(std::max(1, rows_));
  config.pixel_width = static_cast<std::uint16_t>(
      std::max(0.0f, std::min(65535.0f, cols_ * cell_w_)));
  config.pixel_height = static_cast<std::uint16_t>(
      std::max(0.0f, std::min(65535.0f, rows_ * line_h_)));
  config.scrollback = 10000;
  surface_ = Surface::spawn(*engine_, config);
  if (!surface_) {
    error_ = "cannot start the shell";
    return false;
  }
  surface_id_ = surface_->id();
  exited_ = false;
  dragging_ = false;
  error_.clear();
  return true;
}

bool Terminal_view::restart() {
  stop();
  return start(working_dir_);
}

void Terminal_view::stop() {
  // A child that is still streaming (a build, `yes`) must not make the
  // surface free wait on a live writer: hang up its process group first so
  // the PTY reaches EOF. No-op after the child was reaped.
  if (surface_)
    static_cast<void>(surface_->hangup());
  surface_.reset();
  exited_ = false;
  dragging_ = false;
}

void Terminal_view::poll_close() {
  if (!engine_ || !surface_)
    return;
  if (engine_->take_closed() == surface_id_)
    exited_ = true;
}

bool Terminal_view::running() {
  if (!surface_)
    return false;
  poll_close();
  return !exited_;
}

// -- input -------------------------------------------------------------------

ui::Key_result Terminal_view::on_key(const otter::key::Key &key) {
  if (!surface_)
    return ui::Key_result::not_consumed;
  poll_close();
  if (exited_)
    return ui::Key_result::not_consumed;
  if (otter::key::is_modifier_key(key.code))
    return ui::Key_result::not_consumed;
  surface_->selection_clear();
  // A printable press waits for the platform's text event: that is where
  // the layout's character, a dead key's composition or an IME commit
  // arrives. Encoding it here too would double the input.
  if (text_producing(key, sdl::composes_alt()))
    return ui::Key_result::consumed_with_text;
  Key_event event;
  if (!map_key(key, event))
    return ui::Key_result::not_consumed;
  static_cast<void>(surface_->send_key(event));
  return ui::Key_result::consumed;}

bool Terminal_view::on_text_input(std::string_view text) {
  if (!surface_ || exited_)
    return false;
  surface_->selection_clear();
  surface_->send_text(text);
  return true;
}

void Terminal_view::on_focus_changed(bool focused) {
  Widget::on_focus_changed(focused);
  focused_ = focused;
  if (!focused)
    dragging_ = false;
}

void Terminal_view::on_visibility_changed(bool visible) {
  wake_enabled_->store(visible, std::memory_order_relaxed);
  if (visible && surface_) {
    // Pull whatever accumulated while hidden; the App's visibility event
    // already schedules this frame's draw.
    surface_->update();
    static_cast<void>(engine_ && engine_->take_wake());
  }
}

bool Terminal_view::take_wake() {
  return engine_ != nullptr && engine_->take_wake();
}

bool Terminal_view::take_exit() {
  if (!surface_)
    return false;
  poll_close();
  return exited_;
}

// -- pointer -----------------------------------------------------------------

int Terminal_view::cell_col(float local_x) const {
  const int col = static_cast<int>(local_x / std::max(1.0f, cell_w_));
  return std::clamp(col, 0, std::max(1, cols_) - 1);
}

int Terminal_view::cell_row(float local_y) const {
  const int row = static_cast<int>(local_y / std::max(1.0f, line_h_));
  return std::clamp(row, 0, std::max(1, rows_) - 1);
}

bool Terminal_view::on_mouse_press(float local_x, float local_y,
                                   unsigned clicks, std::uint8_t /*mods*/) {
  if (!surface_)
    return false;
  const int col = cell_col(local_x);
  const int row = cell_row(local_y);
  const bool side_right =
      (local_x - static_cast<float>(col) * cell_w_) > cell_w_ * 0.5f;
  const std::uint8_t kind = clicks >= 3   ? kSelectionLine
                            : clicks == 2 ? kSelectionWord
                                          : kSelectionSimple;
  surface_->selection_begin(row, col, kind, side_right);
  dragging_ = true;
  return true;
}

bool Terminal_view::on_mouse_drag(float local_x, float local_y) {
  if (!surface_ || !dragging_)
    return false;
  surface_->selection_update(cell_row(local_y), static_cast<std::uint16_t>(cell_col(local_x)),
                             (local_x - static_cast<float>(cell_col(local_x)) * cell_w_) >
                                 cell_w_ * 0.5f);
  return true;
}

bool Terminal_view::on_mouse_release(float /*local_x*/, float /*local_y*/) {
  const bool was_dragging = dragging_;
  dragging_ = false;
  return was_dragging;
}

// -- actions -----------------------------------------------------------------

void Terminal_view::send_text(std::string_view text) {
  if (surface_)
    surface_->send_text(text);
}

void Terminal_view::send_paste(std::string_view text) {
  if (surface_)
    surface_->send_paste(text);
}

void Terminal_view::copy_selection() {
  const std::string text = selection_text();
  if (text.empty())
    return;
  static_cast<void>(sdl::set_clipboard_text(text));
}

void Terminal_view::paste_clipboard() {
  std::string text = sdl::clipboard_text();
  if (!text.empty())
    send_paste(text);
}

void Terminal_view::scroll_lines(int lines) {
  if (!surface_ || lines == 0)
    return;
  static_cast<void>(surface_->scroll_wheel(lines, 0, 0, 0));
}

void Terminal_view::scroll_page(int pages) {
  scroll_lines(pages * std::max(1, rows_ - 1));
}

void Terminal_view::clear_selection() {
  if (surface_)
    surface_->selection_clear();
}

std::string Terminal_view::selection_text() const {
  return surface_ ? surface_->selection_text() : std::string{};
}

void Terminal_view::inject(std::string_view bytes) {
  if (surface_)
    surface_->inject(bytes);
}

std::string Terminal_view::cell_text(std::uint16_t line,
                                     std::uint16_t column) const {
  if (!surface_)
    return {};
  std::uint32_t codepoints[16];
  const Cell cell = surface_->cell(line, column);
  if ((cell.style & kCellHasCluster) == 0) {
    char bytes[4];
    const std::uint32_t cp = cell.codepoint != 0 ? cell.codepoint : ' ';
    const std::size_t n = encode_utf8(cp, bytes);
    return std::string(bytes, n);
  }
  const std::size_t count =
      std::min<std::size_t>(surface_->cell_codepoints(line, column, codepoints,
                                                      16),
                            16);
  std::string out;
  for (std::size_t i = 0; i < count; ++i) {
    char bytes[4];
    const std::size_t n = encode_utf8(codepoints[i], bytes);
    out.append(bytes, n);
  }
  if (out.empty())
    out = " ";
  return out;
}

std::string Terminal_view::line_text(int line) const {
  if (!surface_ || line < 0 || line >= surface_->lines())
    return {};
  std::string out;
  const std::uint16_t columns = surface_->columns();
  for (std::uint16_t col = 0; col < columns; ++col)
    out += cell_text(static_cast<std::uint16_t>(line), col);
  while (!out.empty() && out.back() == ' ')
    out.pop_back();
  return out;
}

void Terminal_view::bind_default_keys(const command::CommandRegistry &commands) {
  ui::bind_defaults(keymap_, commands, kTerminalBindings);
}

void Terminal_view::apply_palette(const render::StyleTable &styles) {
  const Palette fallback = default_palette();
  palette_ = fallback;
  const auto cell_of = [&](std::string_view name, const Cell_color &alternate) {
    const render::Color color =
        ui::resolve_color(&styles, name, {alternate.r, alternate.g,
                                          alternate.b, 255});
    return Cell_color{color.r, color.g, color.b, true};
  };
  // ANSI 0-7 take the EDITOR's syntax palette, so ls --color, git diff and
  // prompt themes read like the surrounding code; 8-15 are their lightened
  // variants (bright black is the line-number grey). This is the whole
  // point of the theme hook: the terminal must not look like a different
  // application.
  palette_.ansi[0] = cell_of("comment", fallback.ansi[0]);
  palette_.ansi[1] = cell_of("diag.error", fallback.ansi[1]);
  palette_.ansi[2] = cell_of("string", fallback.ansi[2]);
  palette_.ansi[3] = cell_of("type", fallback.ansi[3]);
  palette_.ansi[4] = cell_of("function", fallback.ansi[4]);
  palette_.ansi[5] = cell_of("keyword", fallback.ansi[5]);
  palette_.ansi[6] = cell_of("operator", fallback.ansi[6]);
  palette_.ansi[7] = cell_of("default", fallback.ansi[7]);
  palette_.ansi[8] = cell_of("line.number", fallback.ansi[8]);
  for (int i = 1; i <= 6; ++i) {
    const Cell_color &base = palette_.ansi[i];
    const render::Color bright =
        lighten({base.r, base.g, base.b, 255});
    palette_.ansi[8 + i] = {bright.r, bright.g, bright.b, true};
  }
  palette_.ansi[15] = {255, 255, 255, true};
  palette_.foreground = palette_.ansi[7];
  palette_.background = cell_of("terminal.background", fallback.background);
  palette_.cursor = cell_of("terminal.cursor", palette_.foreground);
  selection_color_ =
      ui::resolve_color(&styles, "terminal.selection", selection_color_);
  status_color_ = ui::resolve_color(&styles, "terminal.status", status_color_);
  if (engine_)
    engine_->set_palette(palette_);
}

// -- render ------------------------------------------------------------------

void Terminal_view::render(render::Backend &backend, const ui::Rect &rect,
                           const ui::Chrome &chrome) {
  const render::Color bg_default =
      solid(palette_.background, {30, 30, 30, 255});
  const render::Color fg_default =
      solid(palette_.foreground, {208, 208, 208, 255});
  const render::Color selection_color = ui::resolve_color(
      chrome.styles, "terminal.selection", selection_color_);
  const render::Color status_color =
      ui::resolve_color(chrome.styles, "terminal.status", status_color_);
  const render::Color cursor_color =
      solid(palette_.cursor, fg_default);

  backend.draw_rect(rect.x, rect.y, rect.w, rect.h, bg_default);
  // The grid assumes a uniform cell advance; a fallback glyph wider than
  // `cell_w_` (emoji, a CJK in the last column) must not paint into the
  // neighbouring panel.
  backend.set_clip(rect.x, rect.y, rect.w, rect.h);
  cell_w_ = std::max(1.0f, backend.measure_text("M"));
  line_h_ = std::max(1.0f, backend.line_height());
  const int cols = std::max(1, static_cast<int>(rect.w / cell_w_));
  const int rows = std::max(1, static_cast<int>(rect.h / line_h_));

  if (!surface_) {
    const char *hint = error_.empty() ? "Terminal — Ctrl-` starts it"
                                      : error_.c_str();
    backend.draw_text(rect.x + 6.0f, rect.y + 4.0f, hint, status_color);
    cols_ = cols;
    rows_ = rows;
    backend.clear_clip();
    return;
  }

  poll_close();
  if (cols != cols_ || rows != rows_) {
    cols_ = cols;
    rows_ = rows;
    surface_->resize(static_cast<std::uint16_t>(cols),
                     static_cast<std::uint16_t>(rows),
                     static_cast<std::uint16_t>(
                         std::min(65535.0f, cols * cell_w_)),
                     static_cast<std::uint16_t>(
                         std::min(65535.0f, rows * line_h_)));
  }
  surface_->update();

  const int lines = std::min<int>(rows, surface_->lines());
  const int columns = std::min<int>(cols, surface_->columns());
  const Selection sel = surface_->selection();
  // Normalize the linear selection once (the block kind uses the raw
  // columns on every line of the range).
  int sel_first_line = 0;
  int sel_first_col = 0;
  int sel_last_line = 0;
  int sel_last_col = 0;
  if (sel.active) {
    sel_first_line = std::min(sel.start_line, sel.end_line);
    sel_last_line = std::max(sel.start_line, sel.end_line);
    const bool forward = sel.start_line < sel.end_line ||
                         (sel.start_line == sel.end_line &&
                          sel.start_col <= sel.end_col);
    sel_first_col = forward ? sel.start_col : sel.end_col;
    sel_last_col = forward ? sel.end_col : sel.start_col;
  }
  const auto selected = [&](int line, int col) {
    if (!sel.active || line < sel_first_line || line > sel_last_line)
      return false;
    if (sel.block)
      return col >= std::min(sel.start_col, sel.end_col) &&
             col <= std::max(sel.start_col, sel.end_col);
    if (line == sel_first_line && col < sel_first_col)
      return false;
    if (line == sel_last_line && col > sel_last_col)
      return false;
    return true;
  };

  // Text runs are batched per colour: a full-screen cell-by-cell draw_text
  // was thousands of TTF text objects per frame (the "terminal feels
  // laggy" cost), while monospace rows need one call per colour run. The
  // run starts at the cell where its colour began and includes spaces, so
  // the grid stays aligned.
  std::string run;
  run.reserve(static_cast<std::size_t>(columns) * 4 + 16);
  render::Color run_fg{};
  float run_x = rect.x;
  bool run_visible = false;
  const auto flush_run = [&](float y) {
    if (!run.empty() && run_visible)
      backend.draw_text(run_x, y, run, run_fg);
    run.clear();
    run_visible = false;
  };

  for (int line = 0; line < lines; ++line) {
    const float y = rect.y + static_cast<float>(line) * line_h_;
    float x = rect.x;
    for (int col = 0; col < columns; ++col) {
      const Cell cell = surface_->cell(static_cast<std::uint16_t>(line),
                                       static_cast<std::uint16_t>(col));
      render::Color fg = solid(cell.fg, fg_default);
      render::Color bg = solid(cell.bg, bg_default);
      if ((cell.style & kStyleInverse) != 0)
        std::swap(fg, bg);
      if ((cell.style & kStyleBold) != 0)
        fg = lighten(fg);
      if ((cell.style & kStyleDim) != 0)
        fg = dim(fg);
      const bool is_selected = selected(line, col);
      if (is_selected)
        bg = selection_color;
      if (is_selected || !same(bg, bg_default))
        backend.draw_rect(x, y, cell_w_, line_h_, bg);
      if ((cell.style & kStyleHidden) != 0) {
        flush_run(y);
      } else {
        if (run.empty() || !same(fg, run_fg)) {
          flush_run(y);
          run_fg = fg;
          run_x = x;
        }
        if ((cell.style & kCellHasCluster) != 0) {
          std::uint32_t codepoints[16];
          const std::size_t count = std::min<std::size_t>(
              surface_->cell_codepoints(static_cast<std::uint16_t>(line),
                                        static_cast<std::uint16_t>(col),
                                        codepoints, 16),
              16);
          for (std::size_t i = 0; i < count; ++i) {
            char bytes[4];
            const std::size_t n = encode_utf8(codepoints[i], bytes);
            run.append(bytes, n);
            if (codepoints[i] != ' ')
              run_visible = true;
          }
        } else if (cell.codepoint != 0) {
          // A wide glyph's continuation cell carries codepoint 0: the
          // glyph already covers that column, so append nothing (the run's
          // natural advance lands the next character correctly).
          char bytes[4];
          const std::size_t n = encode_utf8(cell.codepoint, bytes);
          run.append(bytes, n);
          if (cell.codepoint != ' ')
            run_visible = true;
        }
      }
      if ((cell.style & kStyleUnderline) != 0)
        backend.draw_rect(x, y + line_h_ - 1.0f, cell_w_, 1.0f, fg);
      if ((cell.style & kStyleStrikeout) != 0)
        backend.draw_rect(x, y + line_h_ * 0.5f, cell_w_, 1.0f, fg);
      x += cell_w_;
    }
    flush_run(y);
  }

  // Cursor: only while the view is not scrolled into history (librio
  // reports HIDDEN then, but the explicit offset check keeps the intent).
  const std::uint32_t offset = surface_->display_offset();
  if (offset == 0) {
    const Cursor cursor = surface_->cursor();
    const std::uint8_t shape = surface_->cursor_shape();
    if (shape != kCursorHidden && cursor.line < lines &&
        cursor.column < columns) {
      const float x = rect.x + static_cast<float>(cursor.column) * cell_w_;
      const float y = rect.y + static_cast<float>(cursor.line) * line_h_;
      if (shape == kCursorBlock) {
        backend.draw_rect(x, y, cell_w_, line_h_, cursor_color);
        // Repaint the glyph in the panel background so it stays readable.
        const std::string text =
            cell_text(cursor.line, static_cast<std::uint16_t>(cursor.column));
        if (text != " ")
          backend.draw_text(x, y, text, bg_default);
      } else if (shape == kCursorBeam) {
        backend.draw_rect(x, y, std::max(1.0f, cell_w_ * 0.15f), line_h_,
                          cursor_color);
      } else {
        backend.draw_rect(x, y + line_h_ - 2.0f, cell_w_, 2.0f, cursor_color);
      }
    }
  } else {
    const std::string tag = "[+" + std::to_string(offset) + "]";
    const float width = backend.measure_text(tag);
    const float x = rect.x + rect.w - width - 6.0f;
    backend.draw_rect(x - 4.0f, rect.y + 2.0f, width + 8.0f, line_h_,
                      bg_default);
    backend.draw_text(x, rect.y + 2.0f, tag, status_color);
  }

  surface_->reset_dirty();
  backend.clear_clip();
}

} // namespace otter::terminal

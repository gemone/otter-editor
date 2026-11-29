// The one translation unit that sees librio's C header. Everything it
// exposes is a neutral type from rio.h; librio identifiers stop here.

#include "terminal/rio.h"

#include <librio.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <utility>

namespace otter::terminal {

// Shared with the C trampolines (defined before them): librio's userdata
// points here for the engine's whole life.
struct Engine::Impl {
  rio_engine_t *handle = nullptr;
  std::function<void()> wake;
  std::atomic<bool> wake_pending{false};
  // One wake in flight: the IO thread pushes a UI event only on the
  // transition, so a flood of output costs one event per drained frame.
  std::atomic<bool> wake_inflight{false};
  std::atomic<std::uint32_t> closed{0};
};

namespace {

Cell_color color_of(const rio_color_s &color) {
  if (color.kind == RIO_COLOR_NONE)
    return {};
  return {color.r, color.g, color.b, true};
}

// librio's style bits are part of the ABI contract rio.h re-declares;
// pin them so a header change cannot drift silently.
static_assert(RIO_STYLE_INVERSE == kStyleInverse);
static_assert(RIO_STYLE_BOLD == kStyleBold);
static_assert(RIO_STYLE_ITALIC == kStyleItalic);
static_assert(RIO_STYLE_DIM == kStyleDim);
static_assert(RIO_STYLE_HIDDEN == kStyleHidden);
static_assert(RIO_STYLE_STRIKEOUT == kStyleStrikeout);
static_assert(RIO_STYLE_UNDERLINE == kStyleUnderline);
static_assert(RIO_CELL_HAS_UNDERLINE_COLOR == kStyleHasUnderlineColor);
static_assert(RIO_CELL_HAS_CLUSTER == kCellHasCluster);

std::uint32_t rio_tag(Key_tag tag) {
  switch (tag) {
  case Key_tag::character:
    return RIO_KEY_CHAR;
  case Key_tag::enter:
    return RIO_KEY_ENTER;
  case Key_tag::tab:
    return RIO_KEY_TAB;
  case Key_tag::backspace:
    return RIO_KEY_BACKSPACE;
  case Key_tag::escape:
    return RIO_KEY_ESCAPE;
  case Key_tag::up:
    return RIO_KEY_UP;
  case Key_tag::down:
    return RIO_KEY_DOWN;
  case Key_tag::left:
    return RIO_KEY_LEFT;
  case Key_tag::right:
    return RIO_KEY_RIGHT;
  case Key_tag::home:
    return RIO_KEY_HOME;
  case Key_tag::end:
    return RIO_KEY_END;
  case Key_tag::page_up:
    return RIO_KEY_PAGE_UP;
  case Key_tag::page_down:
    return RIO_KEY_PAGE_DOWN;
  case Key_tag::insert:
    return RIO_KEY_INSERT;
  case Key_tag::del:
    return RIO_KEY_DELETE;
  case Key_tag::function:
    return RIO_KEY_F;
  case Key_tag::none:
    return RIO_KEY_NONE;
  }
  return RIO_KEY_NONE;
}

// One UTF-8 encoded key event per press. librio consults the terminal's
// live modes (application cursor keys, kitty flags, modifyOtherKeys), so
// this app never builds escape sequences itself.
void call_wakeup(void *userdata, rio_surface_id_t /*surface*/) {
  auto *engine = static_cast<Engine::Impl *>(userdata);
  engine->wake_pending.store(true, std::memory_order_relaxed);
  // Coalesce: only the first callback of an undrained burst pushes a UI
  // event (SDL_PushEvent is thread-safe; everything else stays atomic).
  if (!engine->wake_inflight.exchange(true, std::memory_order_acq_rel) &&
      engine->wake)
    engine->wake();
}

void call_closed(void *userdata, rio_surface_id_t surface) {
  auto *engine = static_cast<Engine::Impl *>(userdata);
  engine->closed.store(surface);
  call_wakeup(userdata, surface);
}

} // namespace

// -- value helpers -----------------------------------------------------------

std::uint8_t map_mods(std::uint8_t otter_mods) {
  std::uint8_t out = 0;
  if (otter_mods & key::mod_shift)
    out |= RIO_MOD_SHIFT;
  if (otter_mods & key::mod_ctrl)
    out |= RIO_MOD_CTRL;
  if (otter_mods & key::mod_alt)
    out |= RIO_MOD_ALT;
  if (otter_mods & key::mod_super)
    out |= RIO_MOD_SUPER;
  return out;
}

bool map_key(const key::Key &key, Key_event &out) {
  out = {};
  out.mods = map_mods(key.mods);
  const std::uint32_t code = key.code;
  switch (code) {
  case key::kRet:
    out.tag = Key_tag::enter;
    return true;
  case key::kTab:
    out.tag = Key_tag::tab;
    return true;
  case key::kBspc:
    out.tag = Key_tag::backspace;
    return true;
  case key::kEsc:
    out.tag = Key_tag::escape;
    return true;
  case key::kUp:
    out.tag = Key_tag::up;
    return true;
  case key::kDown:
    out.tag = Key_tag::down;
    return true;
  case key::kLeft:
    out.tag = Key_tag::left;
    return true;
  case key::kRight:
    out.tag = Key_tag::right;
    return true;
  case key::kHome:
    out.tag = Key_tag::home;
    return true;
  case key::kEnd:
    out.tag = Key_tag::end;
    return true;
  case key::kPgUp:
    out.tag = Key_tag::page_up;
    return true;
  case key::kPgDn:
    out.tag = Key_tag::page_down;
    return true;
  case key::kIns:
    out.tag = Key_tag::insert;
    return true;
  case key::kDel:
    out.tag = Key_tag::del;
    return true;
  default:
    break;
  }
  // F1..F12 = extended | 0x3A..0x45; F13..F24 = extended | 0x68..0x73.
  if (code >= key::kExtendedBit + 0x3A && code <= key::kExtendedBit + 0x45) {
    out.tag = Key_tag::function;
    out.function_key = static_cast<std::uint8_t>(code - key::kExtendedBit - 0x3A + 1);
    return true;
  }
  if (code >= key::kExtendedBit + 0x68 && code <= key::kExtendedBit + 0x73) {
    out.tag = Key_tag::function;
    out.function_key = static_cast<std::uint8_t>(code - key::kExtendedBit - 0x68 + 13);
    return true;
  }
  // Printable keycodes (SDL reports a Unicode code point, letters
  // lowercase, no shift applied). The text event decides the character;
  // this path only serves ctrl/alt chords that produce no text.
  if (code >= 0x20 && code < key::kExtendedBit) {
    out.tag = Key_tag::character;
    out.codepoint = code;
    return true;
  }
  return false;
}

bool text_producing(const key::Key &key, bool composes_alt) {
  // A printable press (any Unicode code point SDL reports as a keycode)
  // is followed by a text event from SDL. Shift only changes the case the
  // text carries; ctrl/super/hyper produce no character. Alt is
  // platform-dependent: macOS Option composes, Linux/Windows does not.
  if (key.code < 0x20 || key.code >= key::kExtendedBit)
    return false;
  const std::uint8_t no_text = key::mod_ctrl | key::mod_super |
                               key::mod_hyper |
                               (composes_alt ? 0 : key::mod_alt);
  return (key.mods & no_text) == 0;
}

std::size_t encode_utf8(std::uint32_t codepoint, char out[4]) {
  if (codepoint > 0x10FFFF || (codepoint >= 0xD800 && codepoint <= 0xDFFF))
    return 0;
  if (codepoint < 0x80) {
    out[0] = static_cast<char>(codepoint);
    return 1;
  }
  if (codepoint < 0x800) {
    out[0] = static_cast<char>(0xC0 | (codepoint >> 6));
    out[1] = static_cast<char>(0x80 | (codepoint & 0x3F));
    return 2;
  }
  if (codepoint < 0x10000) {
    out[0] = static_cast<char>(0xE0 | (codepoint >> 12));
    out[1] = static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F));
    out[2] = static_cast<char>(0x80 | (codepoint & 0x3F));
    return 3;
  }
  out[0] = static_cast<char>(0xF0 | (codepoint >> 18));
  out[1] = static_cast<char>(0x80 | ((codepoint >> 12) & 0x3F));
  out[2] = static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F));
  out[3] = static_cast<char>(0x80 | (codepoint & 0x3F));
  return 4;
}

// -- Engine ------------------------------------------------------------------

std::unique_ptr<Engine> Engine::create(std::function<void()> wake) {
  auto engine = std::unique_ptr<Engine>(new Engine());
  engine->impl_ = std::make_unique<Impl>();
  engine->impl_->wake = std::move(wake);
  rio_runtime_config_s config = {};
  config.userdata = engine->impl_.get();
  config.wakeup_cb = &call_wakeup;
  config.close_surface_cb = &call_closed;
  engine->impl_->handle = rio_engine_new(&config);
  if (engine->impl_->handle == nullptr)
    return nullptr;
  return engine;
}

Engine::~Engine() {
  if (impl_ != nullptr && impl_->handle != nullptr)
    rio_engine_free(impl_->handle);
}

bool Engine::take_wake() {
  // Re-arms the in-flight handshake: the next IO burst pushes again.
  impl_->wake_inflight.store(false, std::memory_order_release);
  return impl_->wake_pending.exchange(false, std::memory_order_relaxed);
}

std::uint32_t Engine::take_closed() { return impl_->closed.exchange(0); }

void Engine::set_palette(const Palette &palette) {
  rio_colors_s colors = {};
  const auto rgb = [](const Cell_color &color) {
    rio_rgb_s out{color.r, color.g, color.b};
    return out;
  };
  for (int i = 0; i < 16; ++i)
    colors.ansi[i] = rgb(palette.ansi[i]);
  colors.foreground = rgb(palette.foreground);
  colors.background = rgb(palette.background);
  colors.cursor = rgb(palette.cursor);
  rio_set_colors(&colors);
}

bool Engine::valid() const { return impl_ != nullptr && impl_->handle != nullptr; }

// -- Surface -----------------------------------------------------------------

struct Surface::Impl {
  Engine *engine = nullptr;
  rio_surface_t *handle = nullptr;
  rio_render_state_t *state = nullptr;
  std::uint32_t id = 0;
};

std::unique_ptr<Surface> Surface::spawn(Engine &engine,
                                        const Surface_config &config) {
  if (!engine.valid())
    return nullptr;
  auto surface = std::unique_ptr<Surface>(new Surface());
  surface->impl_ = std::make_unique<Impl>();
  surface->impl_->engine = &engine;

  rio_surface_config_s native = {};
  native.shell = config.shell.empty() ? nullptr : config.shell.c_str();
  native.working_dir =
      config.working_dir.empty() ? nullptr : config.working_dir.c_str();
  native.cols = config.cols;
  native.rows = config.rows;
  native.pixel_width = config.pixel_width;
  native.pixel_height = config.pixel_height;
  native.scrollback = config.scrollback;
  std::vector<const char *> args;
  args.reserve(config.args.size());
  for (const std::string &arg : config.args)
    args.push_back(arg.c_str());
  native.args = args.empty() ? nullptr : args.data();
  native.args_len = args.size();

  surface->impl_->handle = rio_surface_new(engine.impl_->handle, &native);
  if (surface->impl_->handle == nullptr)
    return nullptr;
  surface->impl_->id = rio_surface_id(surface->impl_->handle);
  surface->impl_->state = rio_render_state_new(surface->impl_->handle);
  if (surface->impl_->state == nullptr) {
    rio_surface_free(surface->impl_->handle);
    surface->impl_->handle = nullptr;
    return nullptr;
  }
  return surface;
}

Surface::~Surface() {
  if (impl_ == nullptr)
    return;
  if (impl_->state != nullptr)
    rio_render_state_free(impl_->state);
  // Hangs up the child's process group and reaps it internally; never
  // signal or killpg from here (the header documents the race).
  if (impl_->handle != nullptr)
    rio_surface_free(impl_->handle);
}

std::uint32_t Surface::id() const { return impl_->id; }

bool Surface::alive() const {
  if (impl_ == nullptr || impl_->engine == nullptr)
    return false;
  const std::uint32_t closed = impl_->engine->impl_->closed.load();
  return closed == 0 || closed != impl_->id;
}

std::uint32_t Surface::child_pid() const {
  return impl_->handle != nullptr ? rio_surface_child_pid(impl_->handle) : 0;
}

bool Surface::hangup() {
  return impl_->handle != nullptr &&
         rio_surface_hangup_child(impl_->handle);
}

void Surface::send_text(std::string_view text) {
  if (impl_->handle != nullptr && !text.empty())
    rio_surface_text(impl_->handle, text.data(), text.size());
}

void Surface::send_paste(std::string_view text) {
  if (impl_->handle != nullptr && !text.empty())
    rio_surface_paste(impl_->handle, text.data(), text.size());
}

bool Surface::send_key(const Key_event &event) {
  if (impl_->handle == nullptr)
    return false;
  rio_key_event_s native = {};
  native.action = RIO_KEY_ACTION_PRESS;
  native.tag = rio_tag(event.tag);
  native.codepoint = event.codepoint;
  native.function_key = event.function_key;
  native.mods = event.mods;
  native.composing = event.composing;
  native.text = event.text.empty() ? nullptr : event.text.c_str();
  native.text_len = event.text.size();
  return rio_surface_key(impl_->handle, &native);
}

void Surface::resize(std::uint16_t cols, std::uint16_t rows,
                     std::uint16_t pixel_width, std::uint16_t pixel_height) {
  if (impl_->handle != nullptr)
    rio_surface_resize(impl_->handle, cols, rows, pixel_width, pixel_height);
}

void Surface::scroll_lines(std::int32_t delta) {
  if (impl_->handle != nullptr)
    rio_surface_scroll(impl_->handle, delta);
}

bool Surface::scroll_wheel(std::int32_t lines, std::uint16_t col,
                           std::uint16_t row, std::uint8_t mods) {
  return impl_->handle != nullptr &&
         rio_surface_scroll_wheel(impl_->handle, lines, col, row, mods);
}

void Surface::selection_begin(std::int32_t viewport_line, std::uint16_t col,
                              std::uint8_t kind, bool side_right) {
  if (impl_->handle != nullptr)
    rio_surface_selection_begin(impl_->handle, viewport_line, col, kind,
                                side_right);
}

void Surface::selection_update(std::int32_t viewport_line, std::uint16_t col,
                               bool side_right) {
  if (impl_->handle != nullptr)
    rio_surface_selection_update(impl_->handle, viewport_line, col,
                                 side_right);
}

void Surface::selection_clear() {
  if (impl_->handle != nullptr)
    rio_surface_selection_clear(impl_->handle);
}

std::string Surface::selection_text() const {
  if (impl_->handle == nullptr)
    return {};
  char *text = rio_surface_selection_text(impl_->handle);
  if (text == nullptr)
    return {};
  std::string out(text);
  rio_text_free(text);
  return out;
}

Selection Surface::selection() const {
  Selection out;
  if (impl_->state == nullptr)
    return out;
  const rio_selection_s native = rio_render_state_selection(impl_->state);
  out.active = native.active;
  out.start_line = native.start_line;
  out.start_col = native.start_col;
  out.end_line = native.end_line;
  out.end_col = native.end_col;
  out.block = native.is_block;
  return out;
}

void Surface::inject(std::string_view bytes) {
  if (impl_->handle != nullptr && !bytes.empty())
    rio_surface_inject_output(impl_->handle, bytes.data(), bytes.size());
}

void Surface::update() {
  if (impl_->state != nullptr)
    rio_render_state_update(impl_->state);
}

void Surface::reset_dirty() {
  if (impl_->state != nullptr)
    rio_render_state_reset_dirty(impl_->state);
}

std::uint16_t Surface::lines() const {
  return impl_->state != nullptr ? rio_render_state_lines(impl_->state) : 0;
}

std::uint16_t Surface::columns() const {
  return impl_->state != nullptr ? rio_render_state_columns(impl_->state) : 0;
}

Cell Surface::cell(std::uint16_t line, std::uint16_t column) const {
  Cell out;
  if (impl_->state == nullptr)
    return out;
  const rio_cell_s native = rio_render_state_cell(impl_->state, line, column);
  out.codepoint = native.codepoint;
  out.fg = color_of(native.fg);
  out.bg = color_of(native.bg);
  out.style = native.style_flags;
  return out;
}

std::size_t Surface::cell_codepoints(std::uint16_t line, std::uint16_t column,
                                     std::uint32_t *out, std::size_t cap) const {
  if (impl_->state == nullptr)
    return 0;
  const Cell base = cell(line, column);
  if ((base.style & kCellHasCluster) != 0) {
    const std::size_t needed = rio_render_state_cell_cluster(
        impl_->state, line, column, out, cap);
    return needed;
  }
  if (cap == 0)
    return 1;
  out[0] = base.codepoint;
  return 1;
}

std::uint8_t Surface::cell_width(std::uint16_t line,
                                 std::uint16_t column) const {
  std::uint32_t codepoints[16];
  const std::size_t count =
      std::min<std::size_t>(cell_codepoints(line, column, codepoints, 16), 16);
  std::uint8_t width = 1;
  if (count > 0 &&
      rio_cluster_width(codepoints, count, &width) > 0)
    return width;
  return 1;
}

Cursor Surface::cursor() const {
  if (impl_->state == nullptr)
    return {};
  const rio_cursor_s native = rio_render_state_cursor(impl_->state);
  return {native.line, native.column};
}

std::uint8_t Surface::cursor_shape() const {
  return impl_->state != nullptr ? rio_render_state_cursor_shape(impl_->state)
                                 : kCursorHidden;
}

std::uint32_t Surface::display_offset() const {
  return impl_->state != nullptr ? static_cast<std::uint32_t>(
                                       rio_render_state_display_offset(impl_->state))
                                 : 0;
}

bool Surface::alt_screen() const {
  return impl_->state != nullptr && rio_render_state_alt_screen(impl_->state);
}

std::uint32_t Surface::mode_bits() const {
  return impl_->handle != nullptr ? rio_surface_mode_bits(impl_->handle) : 0;
}

} // namespace otter::terminal

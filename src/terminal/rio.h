// The terminal core's C++ surface. Everything librio-shaped stays behind
// this header: src/terminal/rio.cpp is the ONLY translation unit that
// includes <librio.h>, and a librio upgrade lands there instead of in the
// widget or the App.
//
// Threading contract (from librio): engine/surface creation, every render
// call and selection query happen on the UI thread; input entry points
// (text/paste/key) are callable from any thread. The wakeup and
// close-surface callbacks fire on librio's PTY IO thread and only touch
// atomics here — they never call back into librio.
//
// The neutral types mirror librio's C structs one-for-one but avoid the
// C header: cell style bits, cursor shapes and key tags are re-declared
// with the same values (static_asserts in rio.cpp pin the mapping).

#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "key/key.h"

namespace otter::terminal {

// -- neutral value types -----------------------------------------------------

// A cell color exactly as the terminal resolved it. `present` false means
// the cell carried no color (RIO_COLOR_NONE) — draw the palette default.
struct Cell_color {
  std::uint8_t r = 0;
  std::uint8_t g = 0;
  std::uint8_t b = 0;
  bool present = false;
};

// One grid cell. Cluster text (combining marks, DEC-2027 graphemes) is not
// inlined; when kCellHasCluster is set, fetch the full codepoint sequence
// with Surface::cell_codepoints.
struct Cell {
  std::uint32_t codepoint = ' ';
  Cell_color fg;
  Cell_color bg;
  std::uint16_t style = 0;
};

// Style bits: the same values as librio's RIO_STYLE_* / RIO_CELL_*.
inline constexpr std::uint16_t kStyleInverse = 1u << 0;
inline constexpr std::uint16_t kStyleBold = 1u << 1;
inline constexpr std::uint16_t kStyleItalic = 1u << 2;
inline constexpr std::uint16_t kStyleDim = 1u << 3;
inline constexpr std::uint16_t kStyleHidden = 1u << 4;
inline constexpr std::uint16_t kStyleStrikeout = 1u << 5;
inline constexpr std::uint16_t kStyleUnderline = 1u << 6;
inline constexpr std::uint16_t kStyleHasUnderlineColor = 1u << 14;
inline constexpr std::uint16_t kCellHasCluster = 1u << 15;

// Cursor shapes (DECSCUSR; HIDDEN also covers a view scrolled into history).
inline constexpr std::uint8_t kCursorBlock = 0;
inline constexpr std::uint8_t kCursorUnderline = 1;
inline constexpr std::uint8_t kCursorBeam = 2;
inline constexpr std::uint8_t kCursorHidden = 3;

// Selection kinds passed to selection_begin().
inline constexpr std::uint8_t kSelectionSimple = 0;
inline constexpr std::uint8_t kSelectionWord = 1;
inline constexpr std::uint8_t kSelectionLine = 2;
inline constexpr std::uint8_t kSelectionBlock = 3;

// Input mode bits from Surface::mode_bits().
inline constexpr std::uint32_t kModeMouse = 1u << 0;
inline constexpr std::uint32_t kModeAppCursor = 1u << 1;
inline constexpr std::uint32_t kModeAltScreen = 1u << 2;
inline constexpr std::uint32_t kModeBracketedPaste = 1u << 3;

struct Cursor {
  std::uint16_t line = 0;
  std::uint16_t column = 0;
};

struct Selection {
  bool active = false;
  std::uint16_t start_line = 0;
  std::uint16_t start_col = 0;
  std::uint16_t end_line = 0;
  std::uint16_t end_col = 0;
  bool block = false;
};

// The 16 ANSI slots plus the named defaults, in the form rio_set_colors
// takes. Solid colors only: a theme either supplies one or the built-in
// xterm-flavored palette stands.
struct Palette {
  Cell_color ansi[16];
  Cell_color foreground;
  Cell_color background;
  Cell_color cursor;
};

// Otter modifier bits -> librio's RIO_MOD_* bits (shift/ctrl/alt/super).
std::uint8_t map_mods(std::uint8_t otter_mods);

enum class Key_tag : std::uint8_t {
  character,
  enter,
  tab,
  backspace,
  escape,
  up,
  down,
  left,
  right,
  home,
  end,
  page_up,
  page_down,
  insert,
  del,
  function,
  none,
};

// One platform key event in librio's vocabulary. `text` carries what the
// platform produced (a composing key's commit); empty for control keys.
struct Key_event {
  Key_tag tag = Key_tag::none;
  std::uint32_t codepoint = 0;
  std::uint8_t function_key = 0; // 1..24 when tag == function
  std::uint8_t mods = 0;         // map_mods() bits
  bool composing = false;
  std::string text;
};

// Translate an Otter key to librio's tag vocabulary. False for keys that
// have no terminal encoding (modifier-only keys, mouse pseudo-keys).
[[nodiscard]] bool map_key(const key::Key &key, Key_event &out);

// True when the key is a printable press that SDL will follow with a
// text_input carrying the character (the platform's Alt-compose rule
// applies). Such keys are NOT encoded from the keycode: the widget waits
// for the text event so the platform's character wins.
[[nodiscard]] bool text_producing(const key::Key &key, bool composes_alt);

// Encode one UTF-32 code point as UTF-8 into out[0..3]; returns the byte
// count (0 for a surrogate or out-of-range code point).
std::size_t encode_utf8(std::uint32_t codepoint, char out[4]);

// -- engine / surface -------------------------------------------------------

struct Surface_config {
  // Empty -> librio's default ($SHELL, falling back to /bin/sh; COMSPEC
  // on Windows).
  std::string shell;
  std::string working_dir;
  std::uint16_t cols = 80;
  std::uint16_t rows = 24;
  std::uint16_t pixel_width = 0;
  std::uint16_t pixel_height = 0;
  std::size_t scrollback = 10000;
  // Arguments after argv[0] when a host command replaces the shell.
  std::vector<std::string> args;
};

class Surface;

// One librio engine per process: it owns the runtime callbacks and the
// process-wide color table. The App creates it lazily with the first
// terminal and keeps it for the process lifetime so a restarted shell
// reuses it.
class Engine {
public:
  // `wake` runs on librio's IO thread when output arrived; it must only
  // schedule a UI wakeup (the terminal view pushes an SDL user event). The
  // engine keeps at most one wake in flight: take_wake() re-arms it.
  static std::unique_ptr<Engine> create(std::function<void()> wake);
  ~Engine();

  Engine(const Engine &) = delete;
  Engine &operator=(const Engine &) = delete;

  // True exactly once per burst of IO-thread activity.
  [[nodiscard]] bool take_wake();  // The id of a surface whose child closed since the last call (0 = none).
  [[nodiscard]] std::uint32_t take_closed();

  // Process-wide palette used to resolve named/indexed cell colors.
  void set_palette(const Palette &palette);

  [[nodiscard]] bool valid() const;

  // Opaque implementation state. Public for the C trampolines' userdata
  // type only; no member is visible here.
  struct Impl;

private:
  friend class Surface;
  Engine() = default;

  std::unique_ptr<Impl> impl_;
};

// One terminal surface (a PTY child + its VT state + the render snapshot).
class Surface {
public:
  static std::unique_ptr<Surface> spawn(Engine &engine,
                                        const Surface_config &config);
  ~Surface();

  Surface(const Surface &) = delete;
  Surface &operator=(const Surface &) = delete;

  [[nodiscard]] std::uint32_t id() const;

  // Child lifecycle. `alive` flips false after librio reports the child
  // closed (the caller frees the surface on the UI thread).
  [[nodiscard]] bool alive() const;
  [[nodiscard]] std::uint32_t child_pid() const;
  // Deliver SIGHUP to the child's process group (no-op after reaping).
  [[nodiscard]] bool hangup();

  // Input. All callable from any thread, though this app stays on the UI
  // thread: text is UTF-8 the program should receive verbatim; paste adds
  // bracketing when the program asked for it; key encodes through the
  // terminal's current modes.
  void send_text(std::string_view text);
  void send_paste(std::string_view text);
  [[nodiscard]] bool send_key(const Key_event &event);

  void resize(std::uint16_t cols, std::uint16_t rows, std::uint16_t pixel_width,
              std::uint16_t pixel_height);
  // Scroll the scrollback view (positive = older lines). Programs on the
  // alternate screen scroll with the wheel path instead.
  void scroll_lines(std::int32_t delta);
  // Wheel dispatch with the mode rules: a mouse report when the program
  // asked for mouse events, cursor keys on the alternate screen, otherwise
  // the scrollback view. True when the program consumed it.
  [[nodiscard]] bool scroll_wheel(std::int32_t lines, std::uint16_t col,
                                  std::uint16_t row, std::uint8_t mods);

  // Selection (viewport lines, 0 = top of the visible grid).
  void selection_begin(std::int32_t viewport_line, std::uint16_t col,
                       std::uint8_t kind, bool side_right);
  void selection_update(std::int32_t viewport_line, std::uint16_t col,
                        bool side_right);
  void selection_clear();
  [[nodiscard]] std::string selection_text() const;
  [[nodiscard]] Selection selection() const;

  // Test/replay seam: feed display bytes without a running program.
  void inject(std::string_view bytes);

  // -- render pull (UI thread only) -----------------------------------------
  void update();
  void reset_dirty();
  [[nodiscard]] std::uint16_t lines() const;
  [[nodiscard]] std::uint16_t columns() const;
  [[nodiscard]] Cell cell(std::uint16_t line, std::uint16_t column) const;
  // Writes the cell's full codepoint sequence (base + cluster) into out.
  // Returns the count needed; values past cap are dropped.
  std::size_t cell_codepoints(std::uint16_t line, std::uint16_t column,
                              std::uint32_t *out, std::size_t cap) const;
  [[nodiscard]] std::uint8_t cell_width(std::uint16_t line,
                                        std::uint16_t column) const;
  [[nodiscard]] Cursor cursor() const;
  [[nodiscard]] std::uint8_t cursor_shape() const;
  [[nodiscard]] std::uint32_t display_offset() const;
  [[nodiscard]] bool alt_screen() const;
  [[nodiscard]] std::uint32_t mode_bits() const;

private:
  Surface() = default;

  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace otter::terminal

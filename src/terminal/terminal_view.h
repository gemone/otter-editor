// The terminal panel's content widget: librio owns the PTY, the VT parser
// and the terminal state; this class turns the pull-render API into cells
// painted through render::Backend, feeds keys/text back, and owns the
// scrollback view, selection and clipboard gestures.
//
// Keys reach this widget only after the panel's key layer missed, and only
// while the panel is focused (App::dispatch_key). Plain printables are not
// encoded from the keycode: the widget answers consumed_with_text and the
// App routes the platform's text event here, so IME/layout characters win.
//
// No SDL header leaks in: sdl::push_wakeup/clipboard and the terminal core
// are ordinary dependencies of this target (it lives above ui/render like
// ui_panel does).

#pragma once

#include <atomic>
#include <memory>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "keymap/keymap.h"
#include "render/render.h"
#include "terminal/rio.h"
#include "ui/widget.h"

namespace otter::command {
class CommandRegistry;
}

namespace otter::terminal {

class Terminal_view final : public ui::Widget {
public:
  Terminal_view();
  ~Terminal_view() override;

  Terminal_view(const Terminal_view &) = delete;
  Terminal_view &operator=(const Terminal_view &) = delete;

  ui::Widget_kind kind() const override { return ui::Widget_kind::terminal; }
  void render(render::Backend &backend, const ui::Rect &rect,
              const ui::Chrome &chrome) override;
  keymap::Keymap *key_layer() override { return &keymap_; }

  ui::Key_result on_key(const otter::key::Key &key) override;
  bool on_text_input(std::string_view text) override;
  bool wants_text_input() const override { return true; }

  bool on_mouse_press(float local_x, float local_y, unsigned clicks,
                      std::uint8_t mods) override;
  bool on_mouse_drag(float local_x, float local_y) override;
  bool on_mouse_release(float local_x, float local_y) override;
  void on_focus_changed(bool focused) override;
  void on_visibility_changed(bool visible) override;

  // The panel key layer's defaults; App calls this once commands exist
  // (otter.panel.bind overrides individual rows afterwards).
  void bind_default_keys(const command::CommandRegistry &commands);

  // -- lifecycle -------------------------------------------------------------
  // Starts the shell when nothing is running. `working_dir` is captured at
  // call time by the caller (App passes the workspace root).
  bool start(const std::string &working_dir);
  bool restart();
  void stop();
  // The next start uses this shell; empty keeps librio's platform default.
  void set_shell(std::string shell) { shell_ = std::move(shell); }
  [[nodiscard]] bool running();
  [[nodiscard]] bool started() const { return surface_ != nullptr; }
  [[nodiscard]] const std::string &last_error() const { return error_; }

  // -- input / view actions (also the Lua surface) ---------------------------
  void send_text(std::string_view text);
  void send_paste(std::string_view text);
  void copy_selection();
  void paste_clipboard();
  void scroll_lines(int lines);
  void scroll_page(int pages);
  void clear_selection();
  [[nodiscard]] std::string selection_text() const;

  // The App's poll hook: true when new output (or an exit) arrived since the
  // last call, and true while a visible surface should be polled at the
  // fast cadence. A hidden terminal is never polled — its VT state buffers
  // and the show path pulls once.
  // Arms the next IO-thread wake again and reports whether output arrived.
  [[nodiscard]] bool take_wake();
  // True once when the shell exited (Ctrl-D, `exit`, a crash). The App
  // closes the panel in response — a dead terminal is not a modal prompt.
  [[nodiscard]] bool take_exit();

  // Process-wide palette (theme foreground/background/cursor/selection).
  void apply_palette(const render::StyleTable &styles);

  // -- test seams ------------------------------------------------------------
  void inject(std::string_view bytes);
  [[nodiscard]] std::string line_text(int line) const;

private:
  void ensure_engine();
  void poll_close();
  [[nodiscard]] std::string cell_text(std::uint16_t line,
                                      std::uint16_t column) const;
  [[nodiscard]] int cell_col(float local_x) const;
  [[nodiscard]] int cell_row(float local_y) const;

  keymap::Keymap keymap_;

  // Shared with the PTY reader's wake lambda and declared BEFORE the engine
  // on purpose: the engine destructor joins the IO thread, and the lambda
  // must still see a live flag while that join runs (capturing `this` would
  // read a member that reverse-order destruction had already torn down).
  std::shared_ptr<std::atomic<bool>> wake_enabled_ =
      std::make_shared<std::atomic<bool>>(false);
  // Destruction order: the surface (which references the engine) dies
  // before the engine.
  std::unique_ptr<Engine> engine_;
  std::unique_ptr<Surface> surface_;

  std::string shell_;       // empty = librio's default ($SHELL / COMSPEC)
  std::string working_dir_;
  std::string error_;
  bool exited_ = false;
  bool dragging_ = false;
  bool focused_ = false;

  // Geometry from the last render pass; the pointer and the resize logic
  // read the same numbers the cells were laid out with.
  float cell_w_ = 1.0f;
  float line_h_ = 1.0f;
  int cols_ = 80;
  int rows_ = 24;

  // Theme-resolved colors; the engine receives the palette at creation and
  // on every theme application.
  Palette palette_;
  render::Color selection_color_{64, 96, 200, 120};
  render::Color status_color_{170, 170, 170, 255};

  std::uint64_t surface_id_ = 0;
};

} // namespace otter::terminal

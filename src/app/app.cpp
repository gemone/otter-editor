#include "app/app.h"
#include "history/paths.h"
#include "history/sha256.h"
#include "keymap/default_bindings.h"
#include "lua/lua.h"
#include "platform/config.h"
#include "render/render.h"

#include <algorithm>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>

namespace otter::app {

namespace {

// Blank space around the text on all sides (draw + row-count math).
constexpr float kMargin = 40.0f;
// Status bar: a fixed-height strip at the bottom; the content area ends
// a little above it so the last row does not touch it.
constexpr float kStatusHeight = 24.0f;
constexpr float kBottomPad = 10.0f;
// Line-number gutter: digits right-align at gutter_width - kGutterPad.
constexpr float kGutterPad = 8.0f;

sdl::Result<std::string> default_font_path() {
  auto base = sdl::base_path();
  if (!base)
    return std::unexpected(base.error());
  return *base + OTTER_DEFAULT_FONT;
}

#ifdef OTTER_UNIFONT_FONT
sdl::Result<std::string> fallback_font_path() {
  auto base = sdl::base_path();
  if (!base)
    return std::unexpected(base.error());
  return *base + OTTER_UNIFONT_FONT;
}
#else
sdl::Result<std::string> fallback_font_path() { return std::string(); }
#endif

// The default user-config path: $OTTER_CONFIG (a file path) overrides
// outright; otherwise the platform config dir + init.lua.
// OTTER_NO_CONFIG disables auto-loading for tests.
std::string default_config_path() {
  if (auto custom = platform::env_var("OTTER_CONFIG"))
    return *custom;
  const std::filesystem::path dir = platform::config_dir();
  return dir.empty() ? std::string() : (dir / "init.lua").string();
}

// A bare printable press (no modifiers, plain ASCII): real SDL follows
// its key_down with a text_input of the same character. When the keymap
// layer consumes such a key, that text must die with it or the character
// leaks into the document on top of whatever the binding did.
bool text_producing(const key::Key &k) {
  if (k.code < 0x20 || k.code >= 0x7F)
    return false;
  // shift only changes the case SDL puts in text_input; ctrl/super/hyper
  // chords produce no character event. Alt is platform-dependent: macOS
  // Option composes (Option+x emits a text_input "≈", which must die
  // with the M-x chord); Linux/Windows alt chords emit nothing.
  const std::uint8_t no_text = key::mod_ctrl | key::mod_super | key::mod_hyper |
                               (sdl::composes_alt() ? 0 : key::mod_alt);
  return (k.mods & no_text) == 0;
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

// Chrome colors: panels (gutter, status bar) sit slightly darker than
// the text background; the current line gets a solid, slightly brighter
// band (no translucency needed).
constexpr render::Color kPanelBg{24, 24, 24, 255};
constexpr render::Color kCurrentLineBg{45, 45, 45, 255};
constexpr render::Color kLineNoFg{120, 120, 120, 255};
constexpr render::Color kLineNoCurFg{208, 208, 208, 255};
constexpr render::Color kStatusFg{170, 170, 170, 255};
constexpr render::Color kSeparator{52, 52, 52, 255};
constexpr render::Color kNoticeFg{230, 192, 100, 255}; // warnings, amber

} // namespace

App::App() {
  if (auto instance = sdl::Instance::create())
    sdl_ = std::move(*instance);
  else
    sdl_startup_error_ = instance.error();
  setup_keymap();
}

App::~App() = default;

namespace {

// Log and report a startup step's failure; the message already names the
// failing operation.
int startup_failed(const sdl::Error &error) {
  sdl::log("startup failed: " + sdl::message(error));
  return 1;
}

} // namespace

int App::run() {
  if (sdl_startup_error_)
    return startup_failed(*sdl_startup_error_);

  auto window = sdl::Window::create("Otter", 1280, 720);
  if (!window)
    return startup_failed(window.error());
  window_ = std::move(*window);

  auto font_path = default_font_path();
  if (!font_path)
    return startup_failed(font_path.error());
  auto fallback = fallback_font_path();
  if (!fallback)
    return startup_failed(fallback.error());
  auto backend = render::BackendFactory::create(window_->renderer(), *font_path,
                                                *fallback);
  if (!backend)
    return startup_failed(backend.error());
  backend_ = std::move(*backend);

  window_->start_text_input();
  doc_.set_change_listener([this](const document::Change &c) {
    viewport_.on_change(c);
    syntax_.consume(c, doc_);
  });

  if (doc_.byte_length() == 0) {
    doc_.insert(0,
                "Otter — an SDL3 code editor in the making.\n"
                "\xe7\xbc\x96\xe8\xbe\x91\xe5\x99\xa8: "
                "type to edit, arrows move, M-x runs commands, C-x C-c quits.\n"
                "\n");
    doc_.mark_clean(); // demo seed, not a user edit: start untitled-clean
  }
  update_title();

  // built-in plugins ship next to the executable and load FIRST, so the
  // user's init.lua overrides anything they define (OTTER_NO_PLUGIN is
  // the test escape; a missing file means the pure-Emacs baseline)
  if (!platform::env_var("OTTER_NO_PLUGIN")) {
    if (auto base = sdl::base_path())
      load_plugin(*base + "modal_vim.lua");
    else
      sdl::log(sdl::message(base.error()));
  }
  // the user's init.lua mutates the same keymaps the defaults loaded
  // into (failures roll back inside; OTTER_NO_CONFIG is the test escape)
  if (!platform::env_var("OTTER_NO_CONFIG")) {
    const std::string cfg = default_config_path();
    if (!cfg.empty())
      load_config(cfg);
  }

  // Event-driven loop: redraw only when something changed. While idle the
  // loop sleeps inside sdl::wait (a flat-out poll/present loop burned a
  // full core, especially under software GL); the timeout is the hook for
  // a future caret blink. A half-typed key sequence shortens the sleep so
  // its timeout and the which-key panel stay responsive.
  update_geometry();
  draw();
  while (!quit_requested_) {
    std::optional<sdl::Event> waiting =
        sdl::wait(base_keymap_.has_pending() ? 50u : 250u);

    // geometry first: scroll clamping needs the current row count
    // (resize events refresh it again below)
    update_geometry();
    bool dirty = false;
    // file-dialog answers arrive here: async callback -> main loop
    if (const auto chosen = dialog_.poll()) {
      if (dialog_intent_ == Dialog_intent::open)
        load_file(*chosen);
      else if (dialog_intent_ == Dialog_intent::save_as)
        save_file_as(*chosen);
      dialog_intent_ = Dialog_intent::none;
      dirty = true;
    }
    while (waiting) {
      handle_event(*waiting);
      if (waiting->type != sdl::Event_type::other)
        dirty = true;
      if (quit_requested_)
        break;
      waiting = sdl::poll();
    }
    if (!quit_requested_ && service_timers())
      dirty = true;
    if (!quit_requested_ && dirty)
      draw();
  }

  return 0;
}

bool App::load_file(const std::string &path) {
  // replacing the buffer would silently discard unsaved work
  if (doc_dirty()) {
    status_notice_ = "Unsaved changes — save or M-x quit_forget first";
    return false;
  }
  auto loaded = session_.load(path);
  if (!loaded) {
    const std::string why = file::message(loaded.error());
    sdl::log("open failed: " + why);
    status_notice_ = "Open failed — " + why;
    return false;
  }
  const std::string content = std::move(*loaded);
  pending_scroll_ = 0.0f;
  viewport_.drop_all();
  editor_.reset();
  caret_line_ = static_cast<std::size_t>(-1); // force a caret re-measure
  // the old grammar must not parse the new content while set_text streams
  // its change events; the extension-selected grammar opens afterwards
  syntax_.close();
  doc_.set_text(content);
  // The undo journal is keyed by the absolute path and anchored to this
  // exact content; a hash mismatch (external edit) starts it over rather
  // than replaying offsets that belong to another state. A valid history
  // may replay unsaved edits, so the grammar opens over the final text.
  const std::string undo_dir = history::undo_dir_for(path);
  std::optional<history::Error> history_error;
  if (!undo_dir.empty()) {
    if (auto opened =
            editor_.open_history(undo_dir, history::sha256_hex(content));
        !opened)
      history_error = opened.error();
  }
  const auto lang = syntax::language_for_path(path);
  if (!lang.empty()) {
    if (auto opened = syntax_.open(lang, doc_); !opened)
      sdl::log("syntax highlighting unavailable: " +
               syntax::message(opened.error()));
  }
  status_notice_.clear();
  history_error_noted_ = false; // a new buffer, a new journal
  if (history_error) {
    // editing still works, only persistence is lost
    sdl::log("undo history unavailable: " + history::message(*history_error));
    status_notice_ = history_error->code == history::Error_code::locked
                         ? "Undo history in use by another instance"
                         : "Undo history unavailable — see log";
  }
  update_title();
  return true;
}

void App::save_file() {
  if (!session_.has_path()) {
    // nothing to save over yet: route through save-as
    dialog_intent_ = Dialog_intent::save_as;
    dialog_.show_save(*window_);
    return;
  }
  const std::string content = doc_.text_in_range(0, doc_.byte_length());
  if (auto saved = session_.save(content); !saved) {
    const std::string why = file::message(saved.error());
    sdl::log("save failed: " + why);
    status_notice_ = "Save failed — " + why;
    return;
  }
  doc_.mark_clean();
  editor_.mark_saved(history::sha256_hex(content));
  status_notice_.clear();
  update_title();
}

void App::save_file_as(const std::string &path) {
  const std::string content = doc_.text_in_range(0, doc_.byte_length());
  if (auto saved = session_.save_as(path, content); !saved) {
    const std::string why = file::message(saved.error());
    sdl::log("save failed: " + why);
    status_notice_ = "Save failed — " + why;
    return;
  }
  doc_.mark_clean();
  // the buffer changed identity: carry its history to the new path's
  // journal (an untitled buffer migrates its RAM history here); the move
  // anchors the saved content, so no separate mark_saved is needed
  const std::string content_hash = history::sha256_hex(content);
  const std::string undo_dir = history::undo_dir_for(path);
  status_notice_.clear();
  if (!undo_dir.empty()) {
    if (auto moved = editor_.relocate_history(undo_dir, content_hash); !moved) {
      // the bytes are saved; the old path's history stays behind (a live
      // instance owns the target, or the target cannot be written)
      sdl::log("save-as: " + history::message(moved.error()));
      status_notice_ = "Saved — undo history did not move to the new path";
    }
  } else {
    editor_.mark_saved(content_hash); // no usable data dir: RAM anchor
  }
  update_title();
}

void App::update_title() {
  if (!window_)
    return; // pre-run loads: run() titles the window once it exists
  std::string title = "Otter — " + session_.display_name();
  if (doc_dirty())
    title += " •";
  window_->set_title(title);
  title_dirty_ = doc_dirty();
}

void App::draw() {
  const float line_h = backend_->line_height();
  const editor::Cursor &cur = editor_.cursor();
  const std::size_t first_line = viewport_.first_line();
  const std::size_t rows = viewport_.visible_rows();
  const std::size_t visible = std::min(doc_.line_count() - first_line, rows);

  // highlight spans for the visible byte range (empty when the engine is
  // inactive; memoized while the tree is unchanged)
  const std::size_t vis_last = first_line + visible;
  const std::size_t first_byte = viewport_.line_offset(first_line);
  const std::size_t last_byte = vis_last < doc_.line_count()
                                    ? doc_.byte_offset_of_line(vis_last)
                                    : doc_.byte_length();
  const auto spans = syntax_.highlight_spans(first_byte, last_byte);

  constexpr render::Color kDefaultText{208, 208, 208, 255};
  // selection background, translucent (the renderer blend mode is set
  // once at renderer creation)
  constexpr render::Color kSelectionColor{64, 96, 200, 90};
  // the caret may be scrolled out of view while the selection is not:
  // the background renders independently of the caret block below
  const auto sel = editor_.selection_range();
  const bool selected = editor_.has_selection();

  backend_->clear({30, 30, 30, 255});

  // chrome under the text: gutter panel + separator, then the current
  // line's band (text area only — the gutter keeps its own background)
  const float win_w = static_cast<float>(window_->size().first);
  backend_->draw_rect(0.0f, 0.0f, layout_.gutter_width, layout_.status_top,
                      kPanelBg);
  backend_->draw_rect(layout_.gutter_width, 0.0f, 1.0f, layout_.status_top,
                      kSeparator);
  if (cur.line() >= first_line && cur.line() - first_line < visible) {
    const float hl_y = layout_.content_top +
                       static_cast<float>(cur.line() - first_line) * line_h;
    backend_->draw_rect(layout_.text_left, hl_y, win_w - layout_.text_left,
                        line_h, kCurrentLineBg);
  }

  std::size_t next_span = 0; // spans are sorted: advance, never rescan
  for (std::size_t i = 0; i < visible; ++i) {
    const float y = kMargin + static_cast<float>(i) * line_h;
    const std::string_view text = viewport_.line_text(first_line + i);
    const std::size_t ls = viewport_.line_offset(first_line + i);
    const std::size_t le = ls + text.size();

    // line number, right-aligned in the gutter; the caret's line is
    // brighter so the gutter and the current-line band echo each other
    const std::string number = std::to_string(first_line + i + 1);
    const float number_w = backend_->measure_text(number);
    backend_->draw_text(layout_.gutter_width - kGutterPad - number_w, y, number,
                        first_line + i == cur.line() ? kLineNoCurFg
                                                     : kLineNoFg);

    // selection background under the text; the trailing '\n' of a
    // full-line selection is deliberately not painted
    if (selected && sel.second > ls && sel.first < le) {
      const std::size_t cs = std::max(sel.first, ls);
      const std::size_t ce = std::min(sel.second, le);
      const float x0 =
          layout_.text_left + backend_->measure_text(text.substr(0, cs - ls));
      const float x1 =
          x0 + backend_->measure_text(text.substr(cs - ls, ce - cs));
      backend_->draw_rect(x0, y, x1 - x0, line_h, kSelectionColor);
    }

    // draw the line as colored segments; uncovered gaps in default color
    float x = layout_.text_left;
    std::size_t pos = ls;
    while (next_span < spans.size() && spans[next_span].end_byte <= ls)
      ++next_span;
    for (std::size_t k = next_span;
         k < spans.size() && spans[k].start_byte < le; ++k) {
      const auto &sp = spans[k];
      if (sp.end_byte <= pos)
        continue; // a span left over from the previous line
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

  // caret: 2px bar at the cursor's line and column. Skipped while scrolled
  // out of view (wheel browsing past the caret): the size_t row difference
  // would wrap, and the float->int casts feeding the IME area would be UB.
  // Also skipped while a redirect state (M-x) owns the keyboard: the echo
  // line draws its own caret and takes the IME anchor with it.
  const bool echo_mode = states_.active() != nullptr &&
                         states_.active()->text_input_policy ==
                             keymap::state::Text_input_policy::redirect;
  if (!echo_mode && cur.line() >= first_line &&
      cur.line() - first_line < visible) {
    const std::size_t line_start = viewport_.line_offset(cur.line());
    // caret prefix width: cached while (line, byte) is unchanged
    const std::size_t caret_byte = cur.byte_offset(doc_);
    if (caret_line_ != cur.line() || caret_byte_ != caret_byte) {
      caret_line_ = cur.line();
      caret_byte_ = caret_byte;
      const auto line = viewport_.line_text(cur.line());
      caret_width_ =
          backend_->measure_text(line.substr(0, caret_byte - line_start));
    }
    const float caret_x = layout_.text_left + caret_width_;
    const float caret_y =
        kMargin + static_cast<float>(cur.line() - first_line) * line_h;
    backend_->draw_rect(caret_x, caret_y, 2.0f, line_h, {235, 235, 120, 255});

    // IME candidates anchor at the rect's bottom edge (SDL maps the area to
    // the XIM spot at y + h); ending the rect at the text baseline removes
    // the descent + line-gap offset.
    window_->set_text_input_area(static_cast<int>(caret_x),
                                 static_cast<int>(caret_y), 2,
                                 static_cast<int>(backend_->text_ascent()));
  }

  // status bar: cursor position on the left, line count on the right
  backend_->draw_rect(0.0f, layout_.status_top,
                      static_cast<float>(window_->size().first), kStatusHeight,
                      kPanelBg);
  const editor::Editor_state st = editor_.state();
  const std::string pos = "Ln " + std::to_string(st.cursor_line + 1) +
                          ", Col " + std::to_string(st.cursor_char_col + 1);
  const std::string total = std::to_string(st.line_count) + " lines";
  const float status_y = layout_.status_top + (kStatusHeight - line_h) / 2.0f;
  backend_->draw_text(kMargin, status_y, pos, kStatusFg);
  // mode indicator: whatever state is active names itself here — plugin
  // modes get the badge for free (nothing shows in the pure-Emacs shape)
  if (const auto *active = states_.active();
      active != nullptr && !active->display_name.empty()) {
    const float pos_w = backend_->measure_text(pos);
    backend_->draw_text(kMargin + pos_w + 24.0f, status_y, active->display_name,
                        kLineNoCurFg);
  }
  const float total_w = backend_->measure_text(total);
  backend_->draw_text(static_cast<float>(window_->size().first) - kMargin -
                          total_w,
                      status_y, total, kStatusFg);
  // transient warning (blocked close, I/O errors), centered
  if (!status_notice_.empty()) {
    const float notice_w = backend_->measure_text(status_notice_);
    backend_->draw_text((static_cast<float>(window_->size().first) - notice_w) /
                            2.0f,
                        status_y, status_notice_, kNoticeFg);
  }

  // -- floating panels above the status bar ---------------------------------
  // While the echo line owns the keyboard the editor surface dims: the
  // interface has switched, the body is out of focus.
  if (echo_mode)
    backend_->draw_rect(0.0f, 0.0f, static_cast<float>(window_->size().first),
                        layout_.status_top, {0, 0, 0, 130});
  if (echo_active())
    draw_mx_panel(line_h);
  else if (which_key_visible_)
    draw_which_key(line_h);

  // the title tracks the modified flag's edges only (setting it every
  // frame can make the window system flicker)
  if (doc_dirty() != title_dirty_) {
    if (!doc_dirty())
      status_notice_.clear(); // the warning dies with the dirty state
    update_title();
  }
  backend_->present();
}

// -- floating panels ---------------------------------------------------------

void App::draw_mx_panel(float line_h) {
  const float win_w = static_cast<float>(window_->size().first);
  const float panel_w = std::min(560.0f, win_w - 2.0f * kMargin);
  const float panel_x = (win_w - panel_w) / 2.0f;
  const float panel_y = 12.0f;
  const std::size_t rows = std::min(mx_.filtered.size(), mx_max_visible_);
  const float panel_h = (static_cast<float>(rows) + 1.0f) * line_h + 10.0f;
  const float text_x = panel_x + 12.0f;

  // 1px frame from two nested rects
  backend_->draw_rect(panel_x, panel_y, panel_w, panel_h, kSeparator);
  backend_->draw_rect(panel_x + 1.0f, panel_y + 1.0f, panel_w - 2.0f,
                      panel_h - 2.0f, kPanelBg);

  const std::string query_line = "M-x " + mx_.query;
  const float query_y = panel_y + 6.0f;
  backend_->draw_text(text_x, query_y, query_line, kNoticeFg);
  // the palette owns the caret and the IME anchor while mx is up; the
  // bar sits AT the caret's byte offset, not just at the end
  const float prefix_w =
      backend_->measure_text(query_line.substr(0, 4 + mx_.caret));
  backend_->draw_rect(text_x + prefix_w, query_y, 2.0f, line_h,
                      {235, 235, 120, 255});
  window_->set_text_input_area(static_cast<int>(text_x + prefix_w),
                               static_cast<int>(query_y), 2,
                               static_cast<int>(backend_->text_ascent()));
  // a hairline under the query separates input from the candidates
  backend_->draw_rect(panel_x + 1.0f, query_y + line_h + 1.0f, panel_w - 2.0f,
                      1.0f, kSeparator);

  for (std::size_t i = 0; i < rows; ++i) {
    const float y = query_y + static_cast<float>(i + 1) * line_h + 2.0f;
    const auto &[cmd, name_w] = mx_.filtered[i]; // width measured at refilter
    if (i == mx_.selected)
      backend_->draw_rect(panel_x + 1.0f, y, panel_w - 2.0f, line_h,
                          kCurrentLineBg);
    backend_->draw_text(text_x, y, cmd->name,
                        i == mx_.selected ? kLineNoCurFg : kStatusFg);
    const std::string desc =
        "  " + (cmd->description.empty() ? cmd->name : cmd->description);
    backend_->draw_text(text_x + name_w + 16.0f, y, desc, kLineNoFg);
  }
  if (mx_.filtered.empty()) {
    backend_->draw_text(text_x, query_y + line_h + 2.0f, "no match", kLineNoFg);
  } else if (mx_.filtered.size() > mx_max_visible_) {
    const std::string more =
        "+" + std::to_string(mx_.filtered.size() - mx_max_visible_) +
        " more  (C-n/C-p)";
    const float more_w = backend_->measure_text(more);
    backend_->draw_text(panel_x + panel_w - more_w - 10.0f, query_y, more,
                        kLineNoFg);
  }
}

void App::draw_which_key(float line_h) {
  const keymap::Keymap *km = pending_keymap();
  if (!km || !km->has_pending())
    return;
  auto cands = km->candidates(km->pending());
  // commands can hide from the panel (visible_in_which_key=false); a
  // prefix-only candidate has no command and always shows
  const auto hidden = [this](const keymap::Keymap::Candidate &c) {
    if (!c.command)
      return false;
    const command::Command *cmd = commands_.get(*c.command);
    return cmd != nullptr && !cmd->visible_in_which_key;
  };
  cands.erase(std::remove_if(cands.begin(), cands.end(), hidden), cands.end());
  if (cands.empty())
    return;
  const float panel_h = static_cast<float>(cands.size()) * line_h + 8.0f;
  const float panel_y = layout_.status_top - panel_h - 4.0f;
  backend_->draw_rect(kMargin - 8.0f, panel_y, 380.0f, panel_h, kPanelBg);
  backend_->draw_rect(kMargin - 8.0f, panel_y, 380.0f, 1.0f, kSeparator);
  for (std::size_t i = 0; i < cands.size(); ++i) {
    const float y = panel_y + 4.0f + static_cast<float>(i) * line_h;
    const std::string key_str = key::format_key(cands[i].next_key); // once
    backend_->draw_text(kMargin, y, key_str, kNoticeFg);
    std::string label;
    if (cands[i].command) {
      const std::string &desc = commands_.description_of(*cands[i].command);
      label = desc.empty() ? "command" : desc;
    } else {
      label = "… (" + std::to_string(cands[i].deeper_count) + " more)";
    }
    const float key_w = backend_->measure_text(key_str); // reuses key_str
    backend_->draw_text(kMargin + key_w + 16.0f, y, label, kStatusFg);
  }
}

void App::handle_event(const sdl::Event &event) {
  switch (event.type) {
  case sdl::Event_type::quit:
    // window X: same guarded path as the quit command
    request_quit();
    return;
  case sdl::Event_type::key_down:
    dispatch_key(key::Key{event.key_code, event.key_mods});
    return;
  case sdl::Event_type::text_input: {
    // a half-typed sequence swallows the text its keys would produce
    if (pending_keymap() != nullptr)
      return; // a half-typed sequence swallows the text its keys would produce
    // ...and so does a key that just completed or died in one: the key
    // died with the sequence, its text dies too (one event, one clear)
    if (swallow_next_text_) {
      swallow_next_text_ = false;
      return;
    }
    const auto *st = states_.active();
    const auto policy =
        st ? st->text_input_policy : keymap::state::Text_input_policy::insert;
    switch (policy) {
    case keymap::state::Text_input_policy::insert:
      editor_.on_text_input(event.text);
      viewport_.ensure_cursor_visible(editor_.cursor().line());
      return;
    case keymap::state::Text_input_policy::swallow:
      return;
    case keymap::state::Text_input_policy::redirect:
      if (st->on_text_input) {
        if (auto fed = st->on_text_input(event.text); !fed)
          sdl::log("text input hook failed: " + command::message(fed.error()));
      }
      return;
    }
    return;
  }
  case sdl::Event_type::mouse_wheel: {
    // under the echo line the wheel pages the candidates, not the body
    if (echo_active()) {
      pending_scroll_ += event.wheel_y;
      const int whole = static_cast<int>(pending_scroll_);
      if (whole != 0) {
        // a config may unregister or rename the pagers: skip the tick
        // rather than dereference a dead lookup
        if (const command::Command *cmd =
                commands_.find_by_name(whole > 0 ? "mx_prev" : "mx_next"))
          execute(cmd->id);
        else
          sdl::log("wheel under the echo line: mx_prev/mx_next missing");
        pending_scroll_ -= whole;
      }
      return;
    }
    // accumulate fractional motion (trackpads); scroll whole lines only.
    // wheel_y > 0 = view earlier content = first line decreases.
    constexpr float kLinesPerUnit = 3.0f;
    pending_scroll_ += event.wheel_y * kLinesPerUnit;
    const int whole = static_cast<int>(pending_scroll_);
    if (whole != 0) {
      viewport_.scroll_by(-whole);
      pending_scroll_ -= whole;
    }
    return;
  }
  case sdl::Event_type::mouse_button: {
    if (!event.mouse_down)
      return; // release: the press/drag own the selection state
    // a click in the document is focus moving back to the body: any
    // echo-line state (M-x) yields before the caret lands
    if (echo_active())
      switch_state_off();
    const std::size_t byte = byte_at(event.mouse_x, event.mouse_y);
    switch (event.mouse_clicks) {
    case 2: // double: the word run under the pointer
      editor_.on_double_click(byte);
      break;
    case 3: // triple: the whole line (SDL keeps counting past 3)
      editor_.on_triple_click(byte);
      break;
    default:
      editor_.on_click(byte, event.key_shift); // shift+click extends
      break;
    }
    // a click is a cursor move: pull the view back if it jumped outside
    viewport_.ensure_cursor_visible(editor_.cursor().line());
    return;
  }
  case sdl::Event_type::mouse_motion:
    // drag: the press set the anchor; the caret follows the pointer and
    // extends the selection (the view follows the caret)
    editor_.on_click(byte_at(event.mouse_x, event.mouse_y), /*extend=*/true);
    viewport_.ensure_cursor_visible(editor_.cursor().line());
    return;
  case sdl::Event_type::window:
  case sdl::Event_type::other:
    return;
  }
}

std::size_t App::byte_at(float x, float y) {
  // pixel -> line: rows are line_h tall under the top margin (truncation
  // is fine: negative rows clamp to 0 anyway); rows past the content
  // clamp onto the last line, so bottom-margin clicks land there
  const float line_h = backend_->line_height();
  const auto row =
      static_cast<std::ptrdiff_t>((y - layout_.content_top) / line_h);
  const auto max_row = static_cast<std::ptrdiff_t>(doc_.line_count() - 1 -
                                                   viewport_.first_line());
  const std::size_t line = viewport_.first_line() +
                           static_cast<std::size_t>(std::clamp<std::ptrdiff_t>(
                               row, 0, std::max(max_row, {})));

  // pixel -> byte column: walk UTF-8 characters (continuation bytes stay
  // with their lead byte); the caret goes on the left edge of the glyph
  // whose left half was clicked, past the end it sits at end-of-line
  const std::size_t ls = viewport_.line_offset(line);
  const std::string_view text = viewport_.line_text(line);
  // clicks left of the text (gutter or the gap behind the text) clamp to
  // column 0 naturally: a non-positive offset stops the walk immediately
  float px = x - layout_.text_left;
  std::size_t byte = 0;
  while (px > 0.0f && byte < text.size()) {
    std::size_t next = byte + 1;
    while (next < text.size() &&
           (static_cast<unsigned char>(text[next]) & 0xC0) == 0x80)
      ++next;
    const float w = backend_->measure_text(text.substr(byte, next - byte));
    if (px < w / 2.0f)
      break; // left half of the glyph: caret before it
    px -= w;
    byte = next;
  }
  return ls + byte;
}

void App::update_geometry() {
  const float line_h = backend_->line_height();
  const int win_h = window_->size().second;
  // the gutter tracks the line count's digit count and only ever grows:
  // crossing 9->10 or 99->100 widens it once, never back
  while (doc_.line_count() > gutter_capacity_)
    gutter_capacity_ *= 10;
  std::size_t digits = 1;
  for (std::size_t cap = gutter_capacity_; cap >= 10; cap /= 10)
    ++digits;
  // measure_text("0") + breathing room on both sides
  layout_.gutter_width =
      static_cast<float>(digits) * backend_->measure_text("0") + kGutterPad +
      4.0f;
  layout_.content_top = kMargin;
  layout_.status_top = static_cast<float>(win_h) - kStatusHeight;
  layout_.content_bottom = layout_.status_top - kBottomPad;
  layout_.text_left = layout_.gutter_width + kMargin;
  const auto rows = static_cast<std::size_t>(
      std::max(0.0f, (layout_.content_bottom - layout_.content_top) / line_h));
  viewport_.set_geometry(rows);
}

// -- key dispatch -----------------------------------------------------------

void App::add_command(std::string name, std::string description,
                      std::string category, std::function<void()> handler) {
  // the common C++ case: a handler that cannot fail
  add_command(std::move(name), std::move(description), std::move(category),
              command::Handler(
                  [handler = std::move(handler)]() -> command::Result<void> {
                    handler();
                    return {};
                  }));
}

void App::add_command(std::string name, std::string description,
                      std::string category, command::Handler handler) {
  command::Command cmd;
  cmd.name = std::move(name);
  cmd.description = std::move(description);
  cmd.category = std::move(category);
  cmd.handler = std::move(handler);
  if (auto added = commands_.register_command(std::move(cmd)); !added)
    sdl::log("command registration failed: " + command::message(added.error()));
}

void App::switch_state_back() {
  if (auto switched = states_.switch_back(); !switched)
    sdl::log("state switch failed: " +
             keymap::state::message(switched.error()));
}

void App::switch_state_off() {
  if (auto left = states_.switch_to_none(); !left)
    sdl::log("state exit failed: " + keymap::state::message(left.error()));
}

void App::setup_keymap() {
  // -- editor primitives ---------------------------------------------------
  const auto motion = [&](const char *name, const char *desc,
                          editor::Key_action action, bool extend) {
    add_command(name, desc, "edit", [this, action, extend] {
      editor_.on_key_action(action, extend);
    });
  };
  motion("move_char_left", "Move left one character", editor::Key_action::left,
         false);
  motion("move_char_right", "Move right one character",
         editor::Key_action::right, false);
  motion("move_line_up", "Move up one line", editor::Key_action::up, false);
  motion("move_line_down", "Move down one line", editor::Key_action::down,
         false);
  motion("move_line_start", "Move to start of line", editor::Key_action::home,
         false);
  motion("move_line_end", "Move to end of line", editor::Key_action::end,
         false);
  motion("extend_char_left", "Extend selection left", editor::Key_action::left,
         true);
  motion("extend_char_right", "Extend selection right",
         editor::Key_action::right, true);
  motion("extend_line_up", "Extend selection up", editor::Key_action::up, true);
  motion("extend_line_down", "Extend selection down", editor::Key_action::down,
         true);
  motion("extend_line_start", "Extend selection to start of line",
         editor::Key_action::home, true);
  motion("extend_line_end", "Extend selection to end of line",
         editor::Key_action::end, true);
  motion("delete_char_back", "Delete the character before the caret",
         editor::Key_action::backspace, false);
  motion("delete_char_fwd", "Delete the character at the caret",
         editor::Key_action::del, false);
  motion("insert_newline", "Insert a newline", editor::Key_action::enter,
         false);
  motion("insert_tab", "Insert a tab (spaces)", editor::Key_action::tab, false);

  add_command("move_word_forward", "Move to the next word start", "edit",
              [this] { editor_.move_word_forward(); });
  add_command("move_word_backward", "Move to the previous word start", "edit",
              [this] { editor_.move_word_backward(); });
  add_command("extend_word_forward", "Extend selection to the next word start",
              "edit", [this] { editor_.move_word_forward(/*extend=*/true); });
  add_command("extend_word_backward",
              "Extend selection to the previous word start", "edit",
              [this] { editor_.move_word_backward(/*extend=*/true); });
  add_command("move_word_end", "Move to the end of the word", "edit",
              [this] { editor_.move_word_end(); });
  add_command("extend_word_end", "Extend selection to the word end", "edit",
              [this] { editor_.move_word_end(/*extend=*/true); });
  add_command("move_line_smart_start", "Move to the line's first non-blank",
              "edit", [this] { editor_.move_line_smart_start(); });
  add_command("extend_line_smart_start",
              "Extend selection to the line's first non-blank", "edit",
              [this] { editor_.move_line_smart_start(/*extend=*/true); });
  add_command("paste_before", "Paste before the caret / a line above",
              "clipboard",
              [this] { editor_.paste_before(sdl::clipboard_text()); });
  add_command("join_lines", "Join the next line into this one", "edit",
              [this] { editor_.join_lines(); });
  add_command("select_char_backward", "Mark the character before the caret",
              "edit", [this] { editor_.select_char_backward(); });
  add_command("move_doc_start", "Move to the start of the document", "edit",
              [this] { editor_.move_doc_start(); });
  add_command("move_doc_end", "Move to the end of the document", "edit",
              [this] { editor_.move_doc_end(); });
  add_command("extend_doc_start", "Extend selection to the document start",
              "edit", [this] { editor_.move_doc_start(/*extend=*/true); });
  add_command("extend_doc_end", "Extend selection to the document end", "edit",
              [this] { editor_.move_doc_end(/*extend=*/true); });
  add_command("select_line", "Mark whole lines from the cursor line (V)",
              "edit", [this] { editor_.select_line(); });
  add_command("select_charwise", "Mark by characters (v)", "edit",
              [this] { editor_.select_charwise(); });
  add_command("select_char_forward", "Mark the character at the caret", "edit",
              [this] { editor_.select_char_forward(); });
  add_command("switch_back", "Return to the previous mode", "app",
              [this] { switch_state_back(); });
  add_command(
      "scroll_half_up", "Scroll the view half a page up", "view", [this] {
        viewport_.scroll_by(-static_cast<int>(viewport_.visible_rows() / 2));
      });
  add_command(
      "scroll_half_down", "Scroll the view half a page down", "view", [this] {
        viewport_.scroll_by(static_cast<int>(viewport_.visible_rows() / 2));
      });
  add_command("view_center", "Keep the cursor line centered in the view",
              "view", [this] { viewport_.center_on(editor_.cursor().line()); });
  add_command("delete_to_line_end",
              "Delete to end of line (join at end of line)", "edit",
              [this] { editor_.delete_to_line_end(); });
  add_command("delete_line", "Delete the current line", "edit",
              [this] { editor_.delete_line(); });
  add_command("delete_word_forward", "Delete to the next word start", "edit",
              [this] { editor_.delete_word_forward(); });

  // -- clipboard -------------------------------------------------------------
  const auto copy_to_clipboard = [this](const std::string &text) {
    if (auto copied = sdl::set_clipboard_text(text); !copied)
      sdl::log(sdl::message(copied.error()));
  };
  add_command("copy_selection", "Copy the selection to the clipboard",
              "clipboard", [this, copy_to_clipboard] {
                if (const auto text = editor_.copy_selection())
                  copy_to_clipboard(*text);
              });
  add_command("cut_selection", "Cut the selection to the clipboard",
              "clipboard", [this, copy_to_clipboard] {
                if (const auto text = editor_.cut_selection())
                  copy_to_clipboard(*text);
              });
  add_command("paste", "Paste the clipboard at the caret", "clipboard",
              [this] { editor_.paste(sdl::clipboard_text()); });
  add_command(
      "yank_line", "Copy the current line to the clipboard", "clipboard",
      [this, copy_to_clipboard] { copy_to_clipboard(editor_.yank_line()); });
  add_command(
      "paste_after", "Paste the clipboard at/after the caret (line-wise below)",
      "clipboard", [this] { editor_.paste_after(sdl::clipboard_text()); });
  add_command("delete_selection", "Delete the selection", "edit",
              [this] { editor_.delete_selection(); });
  add_command("clear_selection", "Drop the selection, keep the caret", "edit",
              [this] { editor_.clear_selection(); });

  // -- history ----------------------------------------------------------------
  add_command("undo", "Undo the last edit", "history",
              [this] { editor_.undo(); });
  add_command("redo", "Redo the undone edit", "history",
              [this] { editor_.redo(); });

  // -- files ------------------------------------------------------------------
  add_command("save_file", "Save the current file", "file",
              [this] { save_file(); });
  add_command("save_file_as", "Save to a chosen path", "file", [this] {
    dialog_intent_ = Dialog_intent::save_as;
    dialog_.show_save(*window_);
  });
  add_command("open_file", "Open a file", "file", [this] {
    dialog_intent_ = Dialog_intent::open;
    dialog_.show_open(*window_);
  });

  // -- app / modes
  // --------------------------------------------------------------
  add_command("quit", "Quit (unsaved changes block)", "app",
              [this] { request_quit(); });
  add_command(
      "quit_forget", "Quit now, discarding unsaved changes", "app", [this] {
        if (auto discarded = editor_.discard_unsaved_history(); !discarded)
          sdl::log("quit_forget: " + history::message(discarded.error()));
        quit_requested_ = true;
      });
  // Esc's base rung: dismiss inward-out — selection, then a status
  // notice. Esc never quits; quitting is C-x C-c (or M-x quit).
  add_command("cancel", "Esc: clear the selection or notice", "app", [this] {
    if (editor_.clear_selection())
      return;
    if (!status_notice_.empty())
      status_notice_.clear();
  });
  add_command("open_mx", "Execute a command by name (M-x)", "app", [this] {
    if (states_.find("mx")) {
      if (auto switched = states_.switch_to("mx"); !switched)
        sdl::log("mx switch failed: " +
                 keymap::state::message(switched.error()));
    }
  });
  add_command("exit_state", "Leave the active mode (back to typing)", "app",
              [this] { switch_state_off(); });
  // -- M-x echo line
  // --------------------------------------------------------------
  // UTF-8 continuation-byte test for the query caret math
  const auto mx_cont = [](char c) {
    return (static_cast<unsigned char>(c) & 0xC0) == 0x80;
  };
  add_command("mx_backspace", "M-x: erase the character before the caret",
              "app", [this, mx_cont] {
                if (mx_.caret == 0)
                  return;
                std::size_t b = mx_.caret;
                while (b > 0 && mx_cont(mx_.query[b - 1]))
                  --b;
                if (b > 0)
                  --b; // the lead byte
                mx_.query.erase(b, mx_.caret - b);
                mx_.caret = b;
                mx_refilter();
              });
  add_command("mx_delete", "M-x: erase the character at the caret", "app",
              [this, mx_cont] {
                if (mx_.caret >= mx_.query.size())
                  return;
                std::size_t e = mx_.caret + 1;
                while (e < mx_.query.size() && mx_cont(mx_.query[e]))
                  ++e;
                mx_.query.erase(mx_.caret, e - mx_.caret);
                mx_refilter();
              });
  add_command("mx_left", "M-x: move the query caret left", "app",
              [this, mx_cont] {
                if (mx_.caret == 0)
                  return;
                --mx_.caret;
                while (mx_.caret > 0 && mx_cont(mx_.query[mx_.caret]))
                  --mx_.caret;
              });
  add_command(
      "mx_right", "M-x: move the query caret right", "app", [this, mx_cont] {
        if (mx_.caret >= mx_.query.size())
          return;
        ++mx_.caret;
        while (mx_.caret < mx_.query.size() && mx_cont(mx_.query[mx_.caret]))
          ++mx_.caret;
      });
  add_command("mx_home", "M-x: query caret to start", "app",
              [this] { mx_.caret = 0; });
  add_command("mx_end", "M-x: query caret to end", "app",
              [this] { mx_.caret = mx_.query.size(); });
  add_command("mx_kill_to_end", "M-x: erase from the caret to the end", "app",
              [this] {
                mx_.query.erase(mx_.caret);
                mx_refilter();
              });
  add_command("mx_prev", "M-x: previous candidate", "app", [this] {
    if (mx_.selected > 0)
      --mx_.selected;
    else if (!mx_.filtered.empty())
      mx_.selected = mx_.filtered.size() - 1;
  });
  add_command("mx_next", "M-x: next candidate", "app", [this] {
    if (!mx_.filtered.empty())
      mx_.selected = (mx_.selected + 1) % mx_.filtered.size();
  });
  add_command("mx_confirm", "M-x: run the selected command", "app", [this] {
    if (mx_.selected >= mx_.filtered.size()) {
      switch_state_off(); // nothing to run: just leave
      return;
    }
    const command::CommandId id = mx_.filtered[mx_.selected].cmd->id;
    // exit BEFORE executing: the command may switch modes itself
    switch_state_back();
    execute(id);
  });
  add_command("mx_cancel", "M-x: dismiss without running", "app",
              [this] { switch_state_back(); });

  // -- state skeleton: only mx is engine-owned (the echo line mechanism).
  // normal/insert/visual are PLUGIN territory — see plugins/modal_vim.lua.
  // None is active by default: zero states is the pure-Emacs baseline.
  keymap::state::State mx;
  mx.name = "mx";
  mx.display_name = "M-x";
  mx.text_input_policy = keymap::state::Text_input_policy::redirect;
  mx.on_enter = keymap::state::as_hook([this] {
    mx_.query.clear();
    mx_.caret = 0;
    mx_refilter();
  });
  mx.on_exit = keymap::state::as_hook([this] { mx_.query.clear(); });
  mx.on_text_input = keymap::state::as_text_hook([this](std::string_view text) {
    mx_.query.insert(mx_.caret, text);
    mx_.caret += text.size();
    mx_refilter();
  });
  if (auto added = states_.register_state(std::move(mx)); !added)
    sdl::log("mx state registration failed: " +
             keymap::state::message(added.error()));

  // -- default bindings: data, loaded with validation -------------------------
  for (const keymap::Default_binding &b : keymap::k_default_bindings) {
    keymap::Keymap *km = nullptr;
    if (b.layer == "base") {
      km = &base_keymap_;
    } else if (auto *st = states_.find(std::string(b.layer))) {
      km = &st->keymap;
    }
    const command::Command *cmd = commands_.find_by_name(b.command);
    if (!km || !cmd) {
      sdl::log("default binding skipped: layer=" + std::string(b.layer) +
               " seq=" + std::string(b.seq) +
               " command=" + std::string(b.command));
      continue;
    }
    auto seq = key::parse_seq(b.seq);
    if (!seq) {
      sdl::log("default binding failed: " + std::string(b.seq) + ": " +
               key::message(seq.error()));
      continue;
    }
    if (auto bound = km->bind(*seq, cmd->id); !bound)
      sdl::log("default binding failed: " + std::string(b.seq) + ": " +
               keymap::message(bound.error()));
  }

  // the wheel pagers by id: no per-tick name lookups
  if (const auto *prev = commands_.find_by_name("mx_prev"))
    mx_pager_[0] = prev->id;
  if (const auto *next = commands_.find_by_name("mx_next"))
    mx_pager_[1] = next->id;
}

void App::mx_refilter() {
  std::vector<const command::Command *> hits =
      mx_filter_ ? mx_filter_(mx_.query, commands_.list_for_mx())
                 : commands_.search(mx_.query);
  mx_.filtered.clear();
  mx_.filtered.reserve(hits.size());
  for (const command::Command *cmd : hits)
    mx_.filtered.push_back({cmd, backend_->measure_text(cmd->name)});
  mx_.selected = 0;
}

keymap::Keymap *App::pending_keymap() {
  // derived, never stored: dispatch order guarantees at most one live
  // pending — the active state's keymap, else base
  if (auto *st = states_.active(); st != nullptr && st->keymap.has_pending())
    return &st->keymap;
  return base_keymap_.has_pending() ? &base_keymap_ : nullptr;
}

void App::cancel_pending() {
  base_keymap_.reset_pending();
  if (auto *st = states_.active())
    st->keymap.reset_pending();
}

void App::execute(command::CommandId id) {
  if (auto ran = commands_.execute(id); !ran)
    sdl::log("command failed: " + command::message(ran.error()));
  // motions and edits both end here; keeping the caret in view covers
  // both (a no-op when it never left). Echo-line commands never drag the
  // body viewport: the query is the focus, not the buffer.
  if (!echo_active())
    viewport_.ensure_cursor_visible(editor_.cursor().line());
}

bool App::echo_active() const {
  const auto *st = states_.active();
  return st != nullptr &&
         st->text_input_policy == keymap::state::Text_input_policy::redirect;
}

bool App::text_would_insert() const {
  const auto *st = states_.active();
  return st == nullptr ||
         st->text_input_policy == keymap::state::Text_input_policy::insert;
}

void App::dispatch_key(const key::Key &k) {
  // Holding a modifier to start a chord delivers key_downs for the
  // modifier ITSELF (scancodes) — those are never chords and must not
  // kill a pending sequence or reach any keymap. The chord is judged
  // when its real key arrives.
  if (key::is_modifier_key(k.code))
    return;
  // A swallow flag only ever guards the text of THIS key: that text, if
  // any, arrives before the next real key_down. Clearing here bounds a
  // platform that produced no text for the matched key (Linux alt chords
  // emit none) — the flag must never eat a later keystroke's character.
  swallow_next_text_ = false;
  // Esc cancels a half-typed sequence before anything else — the esc
  // bindings must not fire mid-sequence. Derived: a pending sequence
  // exists iff pending_keymap() is non-null.
  if (k.code == key::kEsc && k.mods == key::mod_none &&
      pending_keymap() != nullptr) {
    cancel_pending();
    return;
  }

  // The echo line must ALWAYS be exitable: Esc (tolerating stray mods,
  // some IMEs deliver them) and the Emacs C-g leave a redirect state
  // before any keymap is consulted.
  if (const auto *st = states_.active();
      st != nullptr &&
      st->text_input_policy == keymap::state::Text_input_policy::redirect &&
      (k.code == key::kEsc || (k.code == 'g' && k.mods == key::mod_ctrl))) {
    switch_state_back(); // the mx_cancel dance lives in the registry
    return;
  }

  // 1. a pending sequence only continues in the keymap it started in
  // (the owner is DERIVED — at most one keymap can hold a pending)
  if (keymap::Keymap *km = pending_keymap()) {
    const auto r = km->feed(k);
    if (r.prefix_fired)
      execute(r.prefix_fired);
    if (r.status == keymap::Keymap::Status::matched) {
      // the key died with the sequence; its text dies too (set BEFORE
      // execute: the command may switch states and change the policy)
      swallow_next_text_ = text_producing(k);
      execute(r.command);
      return;
    }
    if (r.status == keymap::Keymap::Status::pending) {
      pending_since_ = sdl::ticks_ms(); // timeout restarts per key
      return;
    }
    // not_found: the stray key dies with the sequence — and so does the
    // text it would have produced (covers the prefix_fired retry too:
    // its status is the retried key's outcome)
    swallow_next_text_ = text_producing(k);
    return;
  }

  // 2. the active state sees the key first
  if (auto *st = states_.active()) {
    const auto r = st->keymap.feed(k);
    if (r.prefix_fired)
      execute(r.prefix_fired);
    if (r.status == keymap::Keymap::Status::matched) {
      // the state's keymap consumed the key: its text dies, UNCONDITIONALLY
      // — evaluating the policy here would read the OUTGOING state, while
      // the command below may switch to insert and let the text through
      // (the A/i/o bug). redirect states never reach this with a
      // printable: their unbound keys die in the redirect branch below.
      swallow_next_text_ = text_producing(k);
      execute(r.command);
      return;
    }
    if (r.status == keymap::Keymap::Status::pending) {
      pending_since_ = sdl::ticks_ms();
      return;
    }
    // not found in the state: a redirect state OWNS the keyboard — its
    // key path only ever SWALLOWS (text_input is the single text source)
    if (st->text_input_policy == keymap::state::Text_input_policy::redirect)
      return;
    // swallow/insert states fall through to base on purpose: the Emacs
    // chords stay available inside normal/insert
  }

  // 3. base
  const auto r = base_keymap_.feed(k);
  if (r.prefix_fired)
    execute(r.prefix_fired);
  if (r.status == keymap::Keymap::Status::matched) {
    // consumed by base: same unconditional rule — base commands can
    // switch states too (open_mx from a future bare binding)
    swallow_next_text_ = text_producing(k);
    execute(r.command);
    return;
  }
  if (r.status == keymap::Keymap::Status::pending) {
    pending_since_ = sdl::ticks_ms();
    return;
  }

  // 4. unbound with no owning state: character production itself arrives
  // as a text_input event, which applies the policy — nothing to do here
}

bool App::service_timers() {
  // history::now_ms (steady clock), never the SDL tick clock below
  editor_.flush_idle_history();
  bool dirty = false;
  // One honest notice per session: the journal keeps working in memory,
  // but the disk copy stopped at the failure point.
  if (!history_error_noted_ && editor_.history_write_failed()) {
    history_error_noted_ = true;
    sdl::log("undo history write failed; continuing in memory");
    status_notice_ = "Undo history could not be saved — check disk space";
    dirty = true;
  }
  const std::uint32_t now = sdl::ticks_ms();

  // No timers kill a pending sequence any more: a prefix key has exactly
  // one meaning (binding OR prefix, never both — ruling 4), so there is
  // no ambiguity to resolve by timeout. A pending lives until its next
  // key, an escape, or a mode switch; which-key stays up the whole time.
  (void)now;

  const bool want_panel = which_key_enabled_ && pending_keymap() != nullptr &&
                          now - pending_since_ >= which_key_delay_ms_;
  if (want_panel != which_key_visible_) {
    which_key_visible_ = want_panel;
    dirty = true;
  }
  return dirty;
}

lua::Result<void> App::load_plugin(const std::string &path) {
  return load_config(path); // the same snapshot/rollback contract
}

lua::Result<void> App::load_config(const std::string &path) {
  if (!config_)
    config_ = std::make_unique<lua::Config>(*this);
  auto loaded = config_->load(path);
  if (!loaded)
    sdl::log("config failed, defaults retained: " +
             lua::message(loaded.error()));
  return loaded;
}

void App::request_quit() {
  // data safety first: unsaved work blocks closing until saved (or
  // explicitly discarded via quit_forget; a real Save/Discard/Cancel
  // dialog is a later phase)
  if (doc_dirty()) {
    status_notice_ =
        "Unsaved changes — C-x C-s saves; M-x quit_forget discards";
    return;
  }
  quit_requested_ = true;
}

bool App::doc_dirty() {
  // the raw flag says "some edit happened"; the save point says whether
  // undos walked the content back to what is on disk
  return doc_.modified() && !editor_.at_saved_position();
}

} // namespace otter::app

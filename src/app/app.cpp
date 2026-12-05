#include "app/app.h"
#include "app/progress.h"
#include "app/session.h"
#include "document/property.h"
#include "editor/wrap.h"
#include "file/file.h"
#include "file/operations.h"
#include "history/blake3.h"
#include "history/linear_history.h"
#include "history/paths.h"
#include "history/payload_store.h"
#include "history/transaction.h"
#include "keymap/default_bindings.h"
#include "log/log.h"
#include "lsp/features.h"
#include "lsp/position.h"
#include "platform/config.h"
#include "platform/heap.h"
#include "platform/mmap.h"
#include "platform/uri.h"
#include "render/render.h"
#include "script/loader.h"
#include "script/mode_manager.h"
#include "script/script.h"
#include "terminal/terminal_view.h"
#include "ui/bind_defaults.h"
#include "ui/editor_view.h"
#include "ui/file_tree_view.h"
#include "ui/list_view.h"
#include "ui/metrics.h"
#include "ui/output_view.h"
#include "ui/placeholder_view.h"
#include "ui/text_fit.h"
#include <cstdio>
#include <cstdlib>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <system_error>
#include <vector>

namespace otter::app {

const otter::log::Logger App::log_;

namespace {
std::string action_row_text(std::string_view tag, std::string_view label) {
  return "[" + std::string(tag) + "] " + std::string(label);
}

// Fire one hook along the focused document's canonical mode stack through
// the engine's emit_hook. One variadic template, not per-shape member
// overloads: the tab/session stage alone emits four argument shapes
// (none / one string / two indices / one count), and every shape wants
// the SAME null-safe, false-stops semantics — a new shape never needs a
// new overload.
template <class... Args>
bool emit_script_hook(App &app, std::string_view name, Args &&...args) {
  if (app.script() == nullptr)
    return false;
  const std::vector<std::string> stack = app.script()->focused_mode_stack();
  return app.script()->emit_hook(name, std::span<const std::string>(stack),
                                 std::forward<Args>(args)...);
}
} // namespace

std::string popup_action_row(std::size_t slot, std::string_view label) {
  return action_row_text(std::to_string(slot + 1), label);
}

std::string popup_action_key_rows(std::string_view key,
                                  std::string_view label) {
  return action_row_text(key, label);
}

std::string popup_action_hint(std::string_view label) {
  return "Enter: " + std::string(label) + "  Esc dismiss";
}

std::string popup_action_hint(std::string_view label, std::size_t count) {
  if (count > 1)
    return "Enter: " + std::string(label) +
           "  \xE2\x86\x91\xE2\x86\x93 select"
           "  Esc dismiss";
  return popup_action_hint(label);
}

Action_window popup_action_window(std::span<const Popup_action> actions,
                                  std::size_t selected) {
  Action_window window;
  if (actions.empty())
    return window;
  window.visible = std::min(actions.size(), kPopupActionVisible);
  // Keep the selection inside the window (the shared list-view rule, so the
  // reveal edge cannot drift from the panels).
  window.scroll =
      ui::list_view::scroll_to_show(0, std::min(selected, actions.size() - 1),
                                    actions.size(), window.visible);
  window.more_above = window.scroll > 0;
  window.more_below = window.scroll + window.visible < actions.size();
  window.rows.reserve(window.visible + 2);
  if (window.more_above)
    window.rows.push_back("\xE2\x86\x91 more");
  for (std::size_t i = window.scroll; i < window.scroll + window.visible; ++i) {
    const Popup_action &action = actions[i];
    // The number is the ABSOLUTE slot, so digits keep matching the rows the
    // card renders even while the window is scrolled.
    window.rows.push_back(
        action.key.empty() ? popup_action_row(i, action.label)
                           : popup_action_key_rows(action.key, action.label));
  }
  if (window.more_below)
    window.rows.push_back("\xE2\x86\x93 more");
  return window;
}

namespace {
// The one table both directions read: name <-> anchor cannot drift.
struct Anchor_name {
  Popup_anchor anchor;
  std::string_view name;
};
constexpr Anchor_name kAnchor_names[] = {
    {Popup_anchor::top_left, "top-left"},
    {Popup_anchor::top_center, "top-center"},
    {Popup_anchor::top_right, "top-right"},
    {Popup_anchor::center_left, "center-left"},
    {Popup_anchor::center, "center"},
    {Popup_anchor::center_right, "center-right"},
    {Popup_anchor::bottom_left, "bottom-left"},
    {Popup_anchor::bottom_center, "bottom-center"},
    {Popup_anchor::bottom_right, "bottom-right"},
};
} // namespace

std::optional<Popup_anchor> parse_popup_anchor(std::string_view name) {
  for (const Anchor_name &row : kAnchor_names)
    if (row.name == name)
      return row.anchor;
  return std::nullopt;
}

std::string_view popup_anchor_name(Popup_anchor anchor) {
  for (const Anchor_name &row : kAnchor_names)
    if (row.anchor == anchor)
      return row.name;
  return "top-center";
}

namespace {
// Stale action cards post one of these two warnings (bytes pinned by tests).
constexpr std::string_view kAction_unavailable_reloaded =
    "Action unavailable — script reloaded";
constexpr std::string_view kAction_unavailable_removed =
    "Action unavailable — script removed it";

// The shared refusals, one wording per state so the same condition cannot
// read two ways across the command surface (bytes pinned by tests).
constexpr std::string_view kStreaming_open_notice =
    "Finishing the edit... open again when it drains";
constexpr std::string_view kSaving_in_progress_notice =
    "Saving already in progress";
constexpr std::string_view kBusy_close_notice =
    "Busy — close again when it finishes";
constexpr std::string_view kUnsaved_close_notice =
    "Unsaved changes — close again to confirm";

// The confirm card's answer hint: the visible default plus the universal exit.
std::string popup_confirm_hint(bool default_yes) {
  return std::string(default_yes ? "[Y/n]" : "[y/N]") + "  Esc cancels";
}
} // namespace

ui::Layout_node make_default_panel_layout() {
  // Editor 3 / terminal 1 / output 1 inside the main column. The terminal
  // and the output log both start hidden, so the initial split is still the
  // 75/25 editor/output shape; showing the terminal grows the column to
  // thirds without moving the sidebar's 4:1 share.
  ui::Layout_node column = ui::Layout_node::split(
      ui::Split_direction::column, {ui::Layout_node::leaf("editor", 3.0f),
                                    ui::Layout_node::leaf("terminal", 1.0f),
                                    ui::Layout_node::leaf("output", 1.0f)});
  column.set_weight(4.0f);
  return ui::Layout_node::split(
      ui::Split_direction::row,
      {ui::Layout_node::leaf("files", 1.0f), std::move(column)});
}

namespace {

// Blank space around the text on all sides (draw + row-count math). The
// editor body and the overlays share the ui panel metrics.
constexpr float kMargin = ui::kMargin;
// Status bar: a fixed-height strip at the bottom; the content area ends
// a little above it so the last row does not touch it.
constexpr float kStatusHeight = kStatusBarHeight;
// Open-document watching timers. Self-writes are our own save temp+rename
// landing as events; the debounce folds that burst (and repeated MODIFY
// events) into the one outcome. The polling backend's stat sweep is cheap
// but not free, so App runs it once a second while native events drain
// every loop iteration.
constexpr std::uint64_t kWatchSelfWriteMs = 500;
constexpr std::uint64_t kWatchDebounceMs = 150;
constexpr std::uint64_t kWatchPollMs = 1000;
// Long-line budget: one pathological line (a 1 GiB log line) must not be
// parsed, laid out or measured whole every frame. A window is far narrower
// than this, and a normal document's whole visible range fits the budget
// (per-line prefix * visible rows), so ordinary lines are unchanged.
constexpr std::size_t kLineDrawBytes = editor::kMaxWrapBytes;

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

#ifdef OTTER_UNIFONT_UPPER_FONT
sdl::Result<std::string> upper_font_path() {
  auto base = sdl::base_path();
  if (!base)
    return std::unexpected(base.error());
  return *base + OTTER_UNIFONT_UPPER_FONT;
}
#else
sdl::Result<std::string> upper_font_path() { return std::string(); }
#endif

// A cheap font-file probe for OTTER_ICON_FONT. is_regular_file() only stats,
// so an unreadable or non-font file would still reach sdl::Font::add_fallback,
// whose TTF_OpenFont failure logs at WARNING on every launch. Reading the
// first four bytes and matching a known sfnt/WOFF signature keeps mistyped
// paths (a directory, a text/image file) on the silent debug path.
bool looks_like_font_file(const std::string &path) {
  std::ifstream in(path, std::ios::binary);
  if (!in)
    return false; // missing, unreadable, or a directory
  unsigned char magic[4] = {};
  in.read(reinterpret_cast<char *>(magic), sizeof magic);
  if (in.gcount() != static_cast<std::streamsize>(sizeof magic))
    return false;
  const auto matches = [&](const char *signature) {
    return std::equal(magic, magic + 4,
                      reinterpret_cast<const unsigned char *>(signature));
  };
  // 0x00010000 is TrueType/OpenType; "true"/"typ1" Apple, "ttcf" collections,
  // "OTTO" OpenType CFF, "wOFF"/"wOF2" web fonts. SDL_ttf opens all of them.
  return matches("\x00\x01\x00\x00") || matches("true") || matches("typ1") ||
         matches("ttcf") || matches("OTTO") || matches("wOFF") ||
         matches("wOF2");
}

// Diagnostics paint over syntax (priority 100 in the render property tree).
// Theme style names mirror the LSP severities; an unknown style falls back
// to the default text color.
std::uint32_t diagnostic_face(const render::Applied_theme &theme,
                              const lsp::Diagnostic &diagnostic) {
  switch (diagnostic.severity) {
  case lsp::DiagnosticSeverity::error:
    return theme.styles.find("diag.error");
  case lsp::DiagnosticSeverity::warning:
    return theme.styles.find("diag.warning");
  case lsp::DiagnosticSeverity::information:
    return theme.styles.find("diag.info");
  case lsp::DiagnosticSeverity::hint:
    return theme.styles.find("diag.hint");
  }
  return render::StyleTable::kDefaultStyleId;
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

// IME composing-text offsets arrive in UTF-8 CHARACTERS (SDL3's contract);
// drawing needs byte offsets, so walk the lead bytes and clamp at the end.
std::size_t utf8_byte_at(std::string_view text, std::size_t chars) {
  std::size_t byte = 0;
  for (std::size_t i = 0; i < chars && byte < text.size(); ++i) {
    ++byte;
    while (byte < text.size() &&
           (static_cast<unsigned char>(text[byte]) & 0xC0) == 0x80)
      ++byte;
  }
  return byte;
}

// Rewrites `line` as the rename will: the occurrence's UTF-16 range becomes
// the new name. Returns the byte span the new name occupies (for the green
// "this is what changes" mark); both surfaces of the gR confirm share it.
std::pair<std::size_t, std::size_t>
splice_rename_line(std::string &line, const lsp::Ref_location &ref,
                   std::string_view new_name) {
  // `line` is ONE line of text, so the edit's line component is spent:
  // map its columns against a line-0 position (passing start.line through
  // would walk to EOF and append the name at the end of the line), and an
  // end that runs past this line clamps to its end.
  const auto column = [&](const lsp::Position &pos) -> std::size_t {
    if (pos.line > ref.start.line)
      return line.size();
    return lsp::from_lsp_position(std::string_view(line),
                                  lsp::Position{0, pos.character});
  };
  std::size_t begin = column(ref.start);
  std::size_t end = column(ref.end);
  if (end < begin)
    std::swap(begin, end);
  begin = std::min(begin, line.size());
  end = std::min(end, line.size());
  line.replace(begin, end - begin, new_name);
  return {begin, begin + new_name.size()};
}

// Chrome colors: the editor view owns the body palette; the overlays
// reuse the same shared constants so the two cannot drift apart.
constexpr render::Color kPanelBg = ui::kPanelBg;
constexpr render::Color kCurrentLineBg = ui::kCurrentLineBg;
constexpr render::Color kLineNoFg = ui::kLineNoFg;
constexpr render::Color kLineNoCurFg = ui::kLineNoCurFg;
constexpr render::Color kStatusFg{170, 170, 170, 255};
// The gR confirm's new-name mark (peek line): the one span the rename
// rewrites, drawn apart from the line's syntax colours.
constexpr render::Color kRenameHitFg{120, 200, 120, 255};
constexpr render::Color kSeparator = ui::kSeparator;
// Warnings, amber: ONE definition (ui::kTabDirtyFg, tab_bar.h) for the
// notice lane and the tab strip's dirty marker, so the two surfaces cannot
// drift apart. The status bar's tab segment does NOT use this colour — it
// draws kLineNoCurFg like the mode badge.
constexpr render::Color kNoticeFg = ui::kTabDirtyFg;
constexpr render::Color kMessage_success{120, 200, 120, 255};
constexpr render::Color kMessage_error{235, 120, 110, 255};

// The M-x palette and the modal popup are one card: same width cap, top
// offset and text padding, so the two surfaces cannot drift apart.
constexpr float kOverlayWidth = 560.0f;
constexpr float kOverlayTop = 12.0f;
constexpr float kOverlayPad = 12.0f;
// The action band's fixed top pad inside the card (title inset + the gap
// under the hairline + the first row's inset): the same 12.0f draw_popup
// lays the band out with, so the hit-test cannot drift from the drawer.
// The hit-test band offset (popup_row_at) must equal the draw offsets —
// title at +6, body at title+line_h+4, rows at body+rows*line_h+2 — so
// the band and the drawn rows cannot drift apart. Sum the draw constants.
constexpr float kPopupBandPad = 6.0f + 4.0f + 2.0f;

// The status line's "working" notice for the n/N window sweep (progress is
// appended where the sweep reports a percentage).
constexpr std::string_view kSearching_notice =
    "Searching for the next match...";

std::string_view diagnostic_severity_name(lsp::DiagnosticSeverity severity) {
  switch (severity) {
  case lsp::DiagnosticSeverity::error:
    return "error";
  case lsp::DiagnosticSeverity::warning:
    return "warning";
  case lsp::DiagnosticSeverity::information:
    return "info";
  case lsp::DiagnosticSeverity::hint:
    return "hint";
  }
  return "diagnostic";
}

// Trim a status-bar notice to the free span between the left and right
// segments, so a narrow window never paints it over "Ln/Col NORMAL" or
// the line count. UTF-8 code points stay intact; "..." is the suffix.
std::string fit_status_text(const render::Backend &backend,
                            std::string_view text, float max_width) {
  if (backend.measure_text(text) <= max_width)
    return std::string(text);
  constexpr std::string_view kEllipsis = "...";
  const float ellipsis_width = backend.measure_text(kEllipsis);
  if (max_width <= ellipsis_width)
    return {};
  std::size_t end = text.size();
  while (end > 0) {
    --end;
    while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80)
      --end;
    const std::string_view prefix = text.substr(0, end);
    if (backend.measure_text(prefix) + ellipsis_width <= max_width)
      return std::string(prefix) + std::string(kEllipsis);
  }
  return {};
}

// ---- markdown surfaces ---------------------------------------------------

// A style name resolves through the theme; a theme that predates the
// markup.* keys (or a plain-text run with no style) keeps a readable
// fallback per role.
render::Color markup_color(const render::StyleTable *styles,
                           std::string_view style, render::Color base) {
  if (style.empty())
    return base;
  render::Color fallback = base;
  if (style == "markup.heading" || style == "markup.link")
    fallback = kNoticeFg;
  else if (style == "markup.code" || style == "markup.list")
    fallback = kLineNoCurFg;
  else if (style == "markup.quote" || style == "markup.rule")
    fallback = kLineNoFg;
  return ui::resolve_color(styles, style, fallback);
}

// Draw one parsed Markdown line at (x, y), fitting the tail to `width`.
// Emphasis goes through draw_text_styled (bold/italic faces); links also
// paint the underline the backend cannot express on a text run.
void draw_markdown_line(render::Backend &backend,
                        const render::StyleTable *styles, float x, float y,
                        float line_h, float width,
                        const render::Markdown_line &line) {
  if (width <= 0.0f)
    return;
  float run_x = x;
  const float limit = x + width;
  const auto measure = [&](std::string_view text, bool bold, bool italic) {
    return backend.measure_text_styled(text, bold, italic);
  };
  for (const render::Markdown_run &run : line.runs) {
    if (run_x >= limit)
      break;
    const render::Color colour = markup_color(styles, run.style, kStatusFg);
    std::string_view part = run.text;
    const float run_w = measure(part, run.bold, run.italic);
    std::string fitted_storage;
    if (run_w > limit - run_x) {
      const float ellipsis_w = measure("...", run.bold, run.italic);
      const auto fit = ui::text_fit::ellipsize(
          part, limit - run_x, ellipsis_w,
          [&](std::string_view s) { return measure(s, run.bold, run.italic); });
      if (fit.prefix.empty() && !fit.truncated)
        break;
      fitted_storage = std::string(fit.prefix);
      if (fit.truncated)
        fitted_storage += "...";
      part = fitted_storage;
    }
    backend.draw_text_styled(run_x, y, part, colour, run.bold, run.italic);
    const float drawn_w = measure(part, run.bold, run.italic);
    if (run.underline)
      backend.draw_rect(run_x, y + line_h - 1.0f, drawn_w, 1.0f, colour);
    if (run.strike)
      backend.draw_rect(run_x, y + line_h * 0.5f, drawn_w, 1.0f, colour);
    if (run_w > limit - run_x)
      break; // the rest of this line is clipped anyway
    run_x += drawn_w;
  }
}

// Build a hover tooltip with its Markdown runs parsed once (the panel is
// re-drawn for as long as the tooltip lives; parsing per frame would be
// wasted work).
App::Hover_panel make_hover_panel(std::string text, float x, float y) {
  App::Hover_panel panel;
  panel.markdown = render::parse_markdown(text);
  panel.text = std::move(text);
  panel.x = x;
  panel.y = y;
  return panel;
}

// LuaLS fallback configuration (the configpath restart): workspace.library
// pinned at the shipped type definitions. The build drops a template next
// to otter.lua; this runtime refresh rewrites it with the absolute path —
// LuaLS resolves relative library entries against the workspace root, not
// the config file's directory, so a relative entry would land on the
// opened file's folder instead of the types dir. Best-effort: on failure
// the restart still passes --configpath at the build-time template.
bool write_luals_config(const std::string &types_dir) {
  std::error_code ec;
  std::filesystem::create_directories(types_dir, ec);
  if (ec)
    return false;
  std::ofstream out(std::filesystem::path(types_dir) / "config.lua",
                    std::ios::binary | std::ios::trunc);
  if (!out)
    return false;
  out << "-- LuaLS fallback configuration: the built-in editor API type\n"
      << "-- definitions (types/otter.lua). Rewritten by the editor\n"
      << "-- at the configpath restart with the runtime path.\n"
      << "return {\n"
      << "    workspace = { library = { '" << types_dir << "' } },\n"
      << "}\n";
  return out.good();
}

// std::filesystem::path::string() throws std::system_error on Windows when the
// name is not representable in the active code page. Every path that reaches
// a status notice or a file operation goes through this guard (the tree
// model's to_name() guards the same conversion).
std::optional<std::string> path_string(const std::filesystem::path &path) {
  try {
    return path.string();
  } catch (const std::system_error &) {
    return std::nullopt;
  }
}

// Absolute form of `path` when it is relative. Every prompt prefill and
// resolve_typed_path() join must agree on ONE stable base: a document opened
// as "src/foo.txt" otherwise looks like a relative base and its own parent is
// appended a second time (src/src/foo.txt). Best-effort — an absolute()
// failure keeps the original path so the operation surfaces the OS error.
std::filesystem::path absolute_path(const std::filesystem::path &path) {
  if (!path.is_relative())
    return path;
  std::error_code ec;
  const auto absolute = std::filesystem::absolute(path, ec);
  return ec ? path : absolute;
}

// Stable compare key for watched paths: absolute + lexical normalization so
// "src/foo.txt" and "/cwd/src/foo.txt" name the same registration. Empty
// when the narrow conversion or absolute() fails (the event is then
// ignored, never fatal).
std::string watch_key(const std::filesystem::path &path) {
  return path_string(absolute_path(path).lexically_normal()).value_or("");
}

// True when a tab's buffer differs from what was last saved: the raw
// modified flag AND the editor's undo save point (undoing back to the
// on-disk content clears this, unlike the flag alone). One predicate for
// the status dot, the close guard, the quit guard and the tab info.
bool unsaved(const Tab &t) {
  return t.doc.modified() && !t.editor.at_saved_position();
}

} // namespace

render::Color App::message_color(Severity severity) const {
  // Severity colours are theme keys (docs/notifications.md §6); a theme that
  // omits one keeps the palette's exact pixels.
  switch (severity) {
  case Severity::success:
    return ui::resolve_color(&applied_theme_.styles, "message.success",
                             kMessage_success);
  case Severity::error:
    return ui::resolve_color(&applied_theme_.styles, "message.error",
                             kMessage_error);
  case Severity::warn:
    return ui::resolve_color(&applied_theme_.styles, "message.warn", kNoticeFg);
  case Severity::info:
    break; // info is the fallback colour (and the unreachable default)
  }
  return ui::resolve_color(&applied_theme_.styles, "message.info", kStatusFg);
}

App::App() {
  // Frame-pacing budget: 120 Hz by default (the project's smoothness
  // target). OTTER_FRAME_HZ pins it explicitly; otherwise run() adopts the
  // display's own refresh rate once the window exists (a 60 Hz panel should
  // not be driven at 120). Clamped to 30..240 so a typo cannot turn the loop
  // into a spin or a slideshow.
  if (const auto hz = platform::env_var("OTTER_FRAME_HZ"); hz && !hz->empty()) {
    try {
      const long parsed = std::stol(*hz);
      frame_hz_ = static_cast<unsigned>(std::clamp<long>(parsed, 30, 240));
      frame_hz_explicit_ = true;
    } catch (const std::exception &) {
      log_.warning("OTTER_FRAME_HZ is not a number: " + *hz);
    }
  }
  // The session gate reads ONCE here (the process environment is stable
  // during a session; every later save/restore path stays branch-cheap) —
  // the SDL dummy-driver static cache uses the same one-read pattern.
  // "" counts as unset per the platform env contract, so a POSIX-only
  // OTTER_NO_SESSION="" stays enabled.
  const auto no_session = platform::env_var("OTTER_NO_SESSION");
  session_enabled_ = !no_session || no_session->empty();

  // The startup workspace: OTTER_WORKSPACE (the workspace-root env the
  // launcher contract reserves) first, then OTTER_ROOT (tests and
  // launchers pin it), then the cwd. Either env only seeds the INITIAL
  // value — set_workspace (C-x C-p) still overrides at runtime, so the
  // explicit workspace model stands.
  std::optional<std::string> startup_root =
      platform::env_var("OTTER_WORKSPACE");
  if (!startup_root || startup_root->empty())
    startup_root = platform::env_var("OTTER_ROOT");
  if (startup_root && !startup_root->empty()) {
    static_cast<void>(set_workspace(*startup_root));
  } else {
    std::error_code ec;
    if (const auto cwd = std::filesystem::current_path(ec); !ec)
      static_cast<void>(set_workspace(cwd));
  }

  // The first buffer exists from construction on: every accessor and the
  // panel wiring below dereference the active tab, and the list never
  // empties (closing the last tab opens a fresh untitled one).
  append_tab();

  // Registration order IS the focus cycle order, so register in layout
  // pre-order: "files" first, then "editor". Each Panel is a container; the
  // File_tree_view/Editor_view/Output_view it hosts owns only content state.
  // The sidebar keeps Panel's visible default; callers that want a full-width
  // editor hide it through set_panel_visible (no env escape).
  auto file_tree_view = std::make_unique<ui::File_tree_view>(file_tree_);
  file_tree_view_ = file_tree_view.get();
  auto file_tree_panel =
      std::make_unique<ui::Panel>("files", std::move(file_tree_view));
  file_tree_container_ =
      focus_manager_.register_panel(std::move(file_tree_panel));
  // A FILE activation opens through the session (unsaved-changes guard
  // included) and hands the keyboard to the editor only on success; a
  // directory toggles inside the widget and never reaches here. The same
  // body backs otter.filetree.open.
  file_tree_view_->set_activate([this](const std::filesystem::path &path) {
    tree_click_open_ = true;
    const bool opened = open_path(path);
    tree_click_open_ = false;
    return opened;
  });
  // The filetree.render ask chain (mirrors set_activate): the view stays
  // script-agnostic; App owns the slot walk, the frame budget scope and
  // the mode-stack copy.
  install_filetree_asks(*file_tree_view_);
  // The editor body is a view over the active tab's buffer; it owns its
  // own viewport (line cache, scroll mirror, visible-row geometry), so the
  // same buffer can later be shown by a second body. attach() rebinds the
  // body on every later switch.
  auto editor_view = std::make_unique<ui::Editor_view>(tab().doc, tab().editor);
  editor_view_ = editor_view.get();
  editor_container_ = focus_manager_.register_panel(
      std::make_unique<ui::Panel>("editor", std::move(editor_view)));
  // The first pane: the body already exists, so only the routing record is
  // new. Every split appends another record + Panel; the primary stays the
  // panel existing tests and Lua call editor_panel() on.
  {
    auto pane = std::make_unique<Editor_pane>();
    pane->id = "editor";
    pane->container = editor_container_;
    pane->view = editor_view_;
    pane->view_slot = 0;
    // The constructor's initial buffer(s) all belong to the first pane.
    for (const auto &tab : tabs_)
      pane->tabs.push_back(tab.get());
    pane->active_tab = pane->tabs.empty() ? 0 : pane->tabs.size() - 1;
    focused_pane_ = pane.get();
    editor_panes_.push_back(std::move(pane));
  }
  // The output log starts HIDDEN, so it reserves no space and is never
  // focused. The first append_output shows it without stealing focus;
  // toggle_output_panel and a future otter.output binding drive it
  // explicitly.
  auto output_view = std::make_unique<ui::Output_view>();
  output_view_ = output_view.get();
  auto output_panel =
      std::make_unique<ui::Panel>("output", std::move(output_view));
  output_panel->set_visible(false);
  output_container_ = focus_manager_.register_panel(std::move(output_panel));
  // The terminal panel is built in, hidden, and LAZILY spawned: no shell
  // runs until the first open. It registers after output so F6's cycle
  // order is files -> editor -> output -> terminal.
  auto terminal_view = std::make_unique<terminal::Terminal_view>();
  terminal_view_ = terminal_view.get();
  auto terminal_panel =
      std::make_unique<ui::Panel>("terminal", std::move(terminal_view));
  terminal_panel->set_visible(false);
  terminal_container_ =
      focus_manager_.register_panel(std::move(terminal_panel));
  // Startup focus is the editor, NOT the first visible panel: the sidebar
  // registers first and is visible by default, so first-visible auto-focus
  // would land there. Set it now, after every panel exists and BEFORE the
  // change hook, so this transition fires only the content's no-op
  // on_focus_changed and never the hook that touches SDL/IME before
  // sdl::Instance::create(). A test that hides the sidebar after construction
  // finds the editor already focused, so this is a no-op for it too.
  focus_manager_.set_focus(editor_container_->id());
  // Any focus move changes who owns the keyboard: drop a stale composition
  // and half-typed sequence, then re-sync SDL text input/IME. The editor's
  // state, cursor, selection and scroll are untouched — focus is not a
  // modal state.
  focus_manager_.set_change_hook([this](std::string_view, std::string_view) {
    clear_preedit();
    cancel_pending();
    sync_text_input();
    sync_editor_focus();
  });

  if (auto instance = sdl::Instance::create())
    sdl_ = std::move(*instance);
  else
    sdl_startup_error_ = instance.error();

  // The built-in asset root, resolved once: the Lua language server's
  // types library and the loader's builtin_dir both derive from it.
  if (auto base = sdl::base_path())
    builtin_base_ = *base;

  // Built-in palette first; an explicit OTTER_THEME wins, otherwise the
  // shipped themes/dark.json. A missing file is fine — defaults stand.
  theme_ = render::default_theme();
  if (auto custom = platform::env_var("OTTER_THEME")) {
    if (!render::load_theme(*custom, theme_))
      log_.warning("theme: cannot read " + *custom);
  } else if (auto dir = platform::executable_dir(); !dir.empty()) {
    const std::string path = (dir / "themes" / "dark.json").string();
    std::error_code ec;
    if (std::filesystem::exists(path, ec) && !render::load_theme(path, theme_))
      log_.warning("theme: cannot read " + path);
  }
  // The one theme application path (see apply_theme); the emission is a
  // no-op here — the script engine does not exist yet — so the startup
  // application notifies Lua through run()'s post-load_all re-application
  // below.
  apply_theme();

  // Built-in language servers. Missing executables are not an error: the
  // matching document simply opens without LSP features. Registered here
  // (not in run()) because main loads the file before the loop starts.
  lsp_.register_server(
      "clangd", "cpp",
      {".c", ".h", ".cc", ".cpp", ".cxx", ".hh", ".hpp", ".hxx"}, "clangd");
  lsp_.register_server("pyright", "python", {".py"}, "pyright-langserver",
                       {"--stdio"});
  lsp_.register_server("rust-analyzer", "rust", {".rs"}, "rust-analyzer");
  // The Lua language server rides on the built-in type definitions:
  // types/ (otter.lua) reaches LuaLS through a generated config.lua whose
  // workspace.library points at the directory: LuaLS's --doc flag is its
  // documentation EXPORT mode (it writes docs and exits), not a library
  // loader, so it must never be passed to a server. A server that fails to
  // start with the configpath gets ONE restart with no arguments. Missing
  // executable: the same "cannot start" warning as the other built-ins.
  // Missing otter.lua: register plain and say so once — the server still
  // works, just without the otter.* completions.
  // The types dir resolves like the loader's builtin_asset: the install
  // root (<OTTER_RESOURCE_DIR>/types) is the read location even when the
  // SDL base path failed (builtin_base_ empty) — the exe-dir types/
  // serves only without the env root, and a miss keeps the env-rooted
  // path so the warning names the install location.
  std::filesystem::path types_dir;
  if (const auto root = platform::resource_dir(); !root.empty())
    types_dir = root / "types";
  else if (!builtin_base_.empty())
    types_dir = std::filesystem::path(builtin_base_) / "types";
  if (!types_dir.empty()) {
    std::error_code ec;
    if (std::filesystem::exists(types_dir / "otter.lua", ec)) {
      const std::string types = types_dir.generic_string();
      lsp_.register_server(
          "lua-language-server", "lua", {".lua"}, "lua-language-server",
          [types]() -> std::vector<std::string> {
            (void)write_luals_config(types);
            return {
                "--configpath=" +
                (std::filesystem::path(types) / "config.lua").generic_string()};
          },
          []() -> std::vector<std::string> { return {}; });
    } else {
      log_.warning("lua-language-server: type definitions missing (" +
                   (types_dir / "otter.lua").string() +
                   "); registering without the otter.lua library");
      lsp_.register_server("lua-language-server", "lua", {".lua"},
                           "lua-language-server");
    }
  } else {
    lsp_.register_server("lua-language-server", "lua", {".lua"},
                         "lua-language-server");
  }

  setup_keymap();

  // The script engine (batch A1 skeleton): the Lua state exists from
  // startup. A failed build means Lua is absent this session — log and
  // keep the built-in behavior (batch A4 moves config/plugin loading
  // through the engine's loader).
  script_ = std::make_unique<script::ScriptEngine>(this);
  if (!script_->initialize()) {
    log_.warning("script engine: initialize failed; Lua is disabled");
    script_.reset();
  }
  // The buffer is the focused document from the first frame: the
  // otter.buffer sugar, hooks and the rule driver all resolve through
  // it (load_file re-notifies open + focus when a file replaces it).
  if (script_) {
    script_->set_focused_doc(&tab().doc);
    // otter.ts.spans reads the focused document's syntax chain; the
    // App-owned engine holds the ACTIVE document's parse.
    script_->set_syntax(&syntax_);
    // Compile failures surface through the status bar's notice lane.
    script_->set_notice_channel(
        [this](const std::string &text) { show_status_notice(text); });
  }

  // The saved session does NOT restore here: restore fires on_open /
  // didOpen and run()'s config-specific server reattach covers only tab(),
  // so a constructor-end restore would run before plugins/init.lua exist
  // and strand every restored background tab without its config-specific
  // server. main() restores right after this constructor and before its
  // argv open; an explicit open of an already-restored path dedupes through
  // load_file's find-by-identity.
}

editor::Viewport &App::viewport() {
  // The body owns the live line cache; no caller runs before the panel
  // exists (constructor-end restore and tests both follow construction).
  return editor_view_->viewport();
}

// -- editor panes (C-w s / C-w v) -------------------------------------------

App::Editor_pane *App::pane_for_panel(ui::Panel *panel) const {
  if (panel == nullptr)
    return nullptr;
  for (const auto &pane : editor_panes_)
    if (pane->container == panel)
      return pane.get();
  return nullptr;
}

App::Editor_pane *App::pane_at(float x, float y) const {
  return pane_for_panel(panel_at(x, y));
}

std::optional<std::size_t> App::pane_index_of_tab(std::uint64_t tab_id) const {
  const auto find_in =
      [tab_id](const Editor_pane *pane) -> std::optional<std::size_t> {
    if (pane == nullptr)
      return std::nullopt;
    for (std::size_t i = 0; i < pane->tabs.size(); ++i)
      if (pane->tabs[i]->id == tab_id)
        return i;
    return std::nullopt;
  };
  if (auto found = find_in(focused_editor_pane()))
    return found;
  for (const auto &pane : editor_panes_)
    if (auto found = find_in(pane.get()))
      return found;
  return std::nullopt;
}

App::Editor_pane *App::focused_editor_pane() const {
  if (Editor_pane *pane = pane_for_panel(focus_manager_.focus()))
    return pane;
  // Focus sits on a non-editor panel: the last focused editor still owns
  // the body commands (scroll keys, IME anchors) they address.
  if (focused_pane_ != nullptr)
    return focused_pane_;
  return editor_panes_.empty() ? nullptr : editor_panes_.front().get();
}

App::Editor_pane &App::primary_pane() const { return *editor_panes_.front(); }

ui::Editor_view &App::active_editor_view() {
  Editor_pane *pane = focused_editor_pane();
  return *(pane != nullptr ? pane->view : editor_view_);
}

void App::sync_focused_pane_slot() {
  Editor_pane *pane = pane_for_panel(focus_manager_.focus());
  if (pane == nullptr)
    return;
  focused_pane_ = pane;
  if (Tab *tab = pane->tab())
    tab->editor.set_active_view(pane->view_slot);
}

void App::sync_editor_focus() {
  Editor_pane *pane = pane_for_panel(focus_manager_.focus());
  if (pane == nullptr)
    return;
  focused_pane_ = pane;
  Tab *next = pane->tab();
  if (next == nullptr)
    return;
  next->editor.set_active_view(pane->view_slot);
  if (next == syntax_tab_)
    return;
  // Focus moved to a pane showing another buffer: the single live parse moves
  // with it (per-pane syntax windows are stage-16 follow-up work).
  if (syntax_tab_ != nullptr)
    syntax_.park(syntax_tab_->id, syntax_tab_->doc);
  syntax_tab_ = next;
  open_syntax_for(*next);
  if (script_)
    script_->set_focused_doc(&next->doc);
  update_title();
  search_highlights_dirty_ = true;
  layout_dirty_ = true;
}

void App::rebind_editor_panes(bool force) {
  for (auto &pane : editor_panes_) {
    Tab *t = pane->tab();
    if (t == nullptr)
      continue;
    // An already-bound pane keeps its live state: attach() drops the
    // line/wrap caches and resets the scroll to the parked anchor, which
    // would throw away a sibling pane's position even when nothing changed
    // for it. finish_buffer_swap and session restore pass force=true (the
    // same Document streams new bytes; restored anchors must land even
    // though the open pass already attached the view).
    if (!force && pane->view->is_bound_to(t->doc, t->editor, pane->view_slot))
      continue;
    // A pane's slot id is per VIEW and per TAB: the tab may never have
    // shown this pane, so the slot is created from its home caret here.
    t->editor.ensure_view(pane->view_slot);
    editor::Visual_row anchor{};
    if (pane->view_slot == 0) {
      // Slot 0 is the buffer's home view; its anchor is the tab's single
      // session anchor (park_active_tab keeps it current, and the session
      // restore writes it before this attach).
      anchor = t->scroll;
    } else if (auto it = pane->scroll_by_tab.find(t->id);
               it != pane->scroll_by_tab.end()) {
      anchor = it->second;
    }
    pane->view->attach(t->doc, t->editor, pane->view_slot, anchor);
    pane->search_highlight_first_line = static_cast<std::size_t>(-1);
  }
  sync_focused_pane_slot();
}

void App::park_editor_panes() {
  for (auto &pane : editor_panes_) {
    if (Tab *t = pane->tab())
      pane->scroll_by_tab[t->id] = pane->view->scroll_anchor();
  }
}

void App::for_each_pane_view(const std::function<void(ui::Editor_view &)> &fn) {
  for (const auto &pane : editor_panes_)
    fn(*pane->view);
}

void App::clone_view_config(ui::Editor_view &dst) {
  dst.set_padding(editor_view_->padding());
  dst.set_wrap_enabled(editor_view_->wrap_enabled());
  dst.set_tab_width(editor_view_->tab_width());
  dst.set_whitespace(editor_view_->whitespace());
  dst.set_caret_style(editor_view_->caret_style());
}

App::Editor_pane *App::build_editor_pane(const std::string &id,
                                         editor::Editor::View_id slot,
                                         document::Document &doc,
                                         editor::Editor &editor) {
  auto view = std::make_unique<ui::Editor_view>(doc, editor, slot);
  ui::Editor_view *view_ptr = view.get();
  clone_view_config(*view_ptr);
  auto panel = std::make_unique<ui::Panel>(id, std::move(view));
  ui::Panel *container = focus_manager_.register_panel(std::move(panel));
  if (container == nullptr)
    return nullptr; // caller rolls back its own split/seed bookkeeping
  auto pane = std::make_unique<Editor_pane>();
  pane->id = id;
  pane->pane_no = ++next_pane_no_;
  pane->container = container;
  pane->view = view_ptr;
  pane->view_slot = slot;
  editor_panes_.push_back(std::move(pane));
  return editor_panes_.back().get();
}

App::Editor_pane *App::create_editor_pane(const std::string &id,
                                          editor::Editor::View_id slot) {
  Tab *seed = tabs_.empty() ? nullptr : tabs_.front().get();
  if (seed == nullptr) {
    free_view_slots_.push_back(slot);
    return nullptr;
  }
  Editor_pane *pane = build_editor_pane(id, slot, seed->doc, seed->editor);
  if (pane == nullptr) {
    // Duplicate id (otter.session.restore run twice): the Panel died inside
    // register_panel; refuse and return the slot to the free list instead of
    // burning the id (a high orphan slot inflates every shown tab's views_).
    status_notice_ = "A pane with this id already exists";
    free_view_slots_.push_back(slot);
    return nullptr;
  }
  return pane;
}

void App::split_editor_pane(ui::Split_direction direction, bool new_first) {
  if (render_phase_) {
    status_notice_ = "Cannot split panes while the frame is drawing";
    return;
  }
  if (render_phase_) {
    status_notice_ = "Cannot split panes while the frame is drawing";
    return;
  }
  if (render_phase_) {
    status_notice_ = "Cannot split panes while the frame is drawing";
    return;
  }
  if (render_phase_) {
    status_notice_ = "Cannot split panes while the frame is drawing";
    return;
  }
  if (render_phase_) {
    status_notice_ = "Cannot split panes while the frame is drawing";
    return;
  }
  if (render_phase_) {
    status_notice_ = "Cannot split panes while the frame is drawing";
    return;
  }
  if (render_phase_) {
    status_notice_ = "Cannot split panes while the frame is drawing";
    return;
  }
  if (render_phase_) {
    status_notice_ = "Cannot split panes while the frame is drawing";
    return;
  }
  if (render_phase_) {
    status_notice_ = "Cannot split panes while the frame is drawing";
    return;
  }
  if (render_phase_) {
    status_notice_ = "Cannot split panes while the frame is drawing";
    return;
  }
  Editor_pane *source = focused_editor_pane();
  if (source == nullptr)
    return;
  constexpr std::size_t kMaxEditorPanes = 16;
  if (editor_panes_.size() >= kMaxEditorPanes) {
    status_notice_ = "Too many editor panes";
    return;
  }
  constexpr std::size_t kMaxSplitDepth = 8;
  if (panel_layout_.depth() >= kMaxSplitDepth) {
    status_notice_ = "Split nesting too deep";
    return;
  }
  // Minimum usable pane before the split: 20 characters wide (side by side)
  // or four text rows (stacked). A window that cannot host two usable panes
  // refuses instead of squeezing both into unusable slivers.
  const ui::Rect &rect = source->container->rect();
  // An empty rect means the layout has not run yet (a command issued before
  // the first geometry pass): allow the split and let the next pass size it.
  if (!rect.empty() && direction == ui::Split_direction::row &&
      rect.w < 160.0f) {
    status_notice_ = "Window too narrow to split";
    return;
  }
  const float row_h = backend_ != nullptr ? backend_->line_height() : 16.0f;
  if (!rect.empty() && direction == ui::Split_direction::column &&
      rect.h < 4.0f * row_h) {
    status_notice_ = "Window too short to split";
    return;
  }

  // The layout split FIRST: the id comes from a monotonic serial, so a
  // duplicate registration cannot follow a successful split, and a failed
  // split leaves no half-built pane to roll back.
  const std::string id = "editor-" + std::to_string(next_editor_pane_serial_++);
  if (!panel_layout_.split_leaf(source->id, id, direction, new_first)) {
    status_notice_ = "Cannot split this editor pane";
    return;
  }
  // The slot comes from the free list (a closed pane's id is reused); the
  // copied tab list below re-clones the state so a reused id cannot
  // resurrect a dead pane's caret.
  const editor::Editor::View_id slot = allocate_pane_view_slot();
  Tab &t = tab();
  // View configuration is a view setting: the new pane starts with the
  // primary body's current padding/wrap/markers (the Lua knobs address the
  // primary body, so panes created later inherit its configuration).
  Editor_pane *pane = build_editor_pane(id, slot, t.doc, t.editor);
  if (pane == nullptr) {
    // Unreachable with the serial id, but a failed registration must roll
    // the layout split back instead of leaving a leaf without a panel.
    static_cast<void>(panel_layout_.remove_leaf(id));
    free_view_slots_.push_back(slot);
    status_notice_ = "Cannot split this editor pane";
    return;
  }
  // The new pane opens the SAME tab list at the same active entry (a split
  // duplicates the current view; per-pane navigation diverges afterwards).
  pane->tabs = source->tabs;
  pane->active_tab = source->active_tab;
  // Every tab in the copied list starts the reused slot from the SOURCE
  // pane's current view state (a stale tombstone must not resurface).
  for (Tab *shown : pane->tabs)
    shown->editor.copy_view_state(source->view_slot, slot);
  // The new pane shows the same top row as the source (spec: inherit the
  // current cursor and scroll position).
  pane->scroll_by_tab[t.id] = source->view->scroll_anchor();
  layout_dirty_ = true;
  search_highlights_dirty_ = true;
  // Focus moves to the new pane: the hook makes its slot the active one
  // (already active here) and the keyboard follows.
  focus_manager_.set_focus(id);
  status_notice_ = direction == ui::Split_direction::row
                       ? (new_first ? "Split left" : "Split right")
                       : (new_first ? "Split up" : "Split down");
}

void App::close_focused_editor_pane() {
  if (render_phase_) {
    status_notice_ = "Cannot close a pane while the frame is drawing";
    return;
  }
  Editor_pane *pane = focused_editor_pane();
  if (pane == nullptr || editor_panes_.size() <= 1) {
    status_notice_ = "Cannot close the last editor pane";
    return;
  }
  if (pane->view_slot == 0) {
    // The primary pane anchors the shell: editor_view_/editor_container_
    // and the session's home pane point at it and nothing re-seats them,
    // so closing it would leave every one of those reads dangling.
    status_notice_ = "Cannot close the primary editor pane";
    return;
  }
  std::size_t index = 0;
  for (std::size_t i = 0; i < editor_panes_.size(); ++i)
    if (editor_panes_[i].get() == pane) {
      index = i;
      break;
    }
  Editor_pane *neighbour =
      editor_panes_[index + 1 < editor_panes_.size() ? index + 1 : index - 1]
          .get();
  // A pane close drops the pane's tabs. Refuse when that would silently
  // throw away bytes no other pane shows: the user must close those tabs
  // through the normal dirty-close card first.
  const std::vector<Tab *> closing_tabs = pane->tabs;
  const auto held_elsewhere = [&](const Tab *tab) {
    for (const auto &candidate : editor_panes_) {
      if (candidate.get() == pane)
        continue;
      for (Tab *held : candidate->tabs)
        if (held == tab)
          return true;
    }
    return false;
  };
  for (Tab *tab : closing_tabs) {
    if (held_elsewhere(tab))
      continue;
    if (unsaved(*tab) || tab->editor.has_pending_edit_job() ||
        save_in_flight_for(*tab)) {
      status_notice_ = "Pane has unsaved tabs — close them first";
      return;
    }
  }
  // The pane record dies with the vector erase below; capture everything the
  // cleanup needs first — including the keep/drop classification, so no
  // step after the erase compares against the dangling `pane` pointer.
  const std::string pane_id = pane->id;
  const editor::Editor::View_id freed_slot = pane->view_slot;
  const std::uint64_t dead_pane_no = pane->pane_no;
  ui::Editor_view *dead_view = pane->view;
  std::vector<Tab *> dying_tabs;
  for (Tab *tab : closing_tabs)
    if (!held_elsewhere(tab))
      dying_tabs.push_back(tab);
  // Move focus BEFORE the panel dies: unregister would otherwise migrate it
  // to an arbitrary visible panel.
  focus_manager_.set_focus(neighbour->id);
  panel_layout_.remove_leaf(pane_id);
  std::unique_ptr<ui::Panel> dead = focus_manager_.unregister_panel(pane_id);
  editor_panes_.erase(editor_panes_.begin() +
                      static_cast<std::ptrdiff_t>(index));
  free_view_slots_.push_back(freed_slot);
  if (focused_pane_ == pane)
    focused_pane_ = neighbour;
  if (mouse_pane_ == pane)
    mouse_pane_ = nullptr;
  if (scrollbar_view_ == dead_view)
    scrollbar_view_ = nullptr;
  // Buffers only this pane showed die with it (a shared buffer survives in
  // the panes that still show it). destroy_tab_entry carries the full
  // identity cleanup (watcher/reopen, buffer close, caches, anchors, live
  // parse, registry erase) so this copy cannot drift from teardown_tab's.
  for (Tab *tab : dying_tabs)
    destroy_tab_entry(*tab, /*record_recently_closed=*/true,
                      /*close_live_parse=*/true, /*remove_registry=*/true);
  // Closed panes' cache rows key on a pane_no that is never reused, so no
  // invalidation path can ever match them again: drop them here.
  for (auto it = syntax_cache_.begin(); it != syntax_cache_.end();) {
    if (it->first.pane_no == dead_pane_no)
      it = syntax_cache_.erase(it);
    else
      ++it;
  }
  // The command may run inside a Lua callback: park the panel and let the
  // frame seam destroy it outside every script entry point.
  if (dead)
    panel_graveyard_.push_back(std::move(dead));
  if (tabs_.empty())
    open_fresh_tab(Tab_origin::refill);
  save_session();
  layout_dirty_ = true;
  search_highlights_dirty_ = true;
  status_notice_ = "Pane closed";
}

App::Editor_pane *App::pane_for_tab(std::uint64_t tab_id) const {
  for (const auto &pane : editor_panes_)
    for (Tab *tab : pane->tabs)
      if (tab->id == tab_id)
        return pane.get();
  return nullptr;
}

editor::Editor::View_id App::allocate_pane_view_slot() {
  // Closed panes return their slot to the free list (bounded arena); a
  // reused id is a tombstone in every tab's editor until the next
  // ensure_view/copy_view_state refills it.
  if (!free_view_slots_.empty()) {
    const editor::Editor::View_id slot = free_view_slots_.back();
    free_view_slots_.pop_back();
    return slot;
  }
  return next_view_slot_++;
}

void App::invalidate_syntax_cache(std::uint64_t tab_id) {
  for (const auto &pane : editor_panes_)
    syntax_cache_.erase({pane->pane_no, tab_id});
}

std::size_t App::parked_anchor_count() const {
  std::size_t total = 0;
  for (const auto &pane : editor_panes_)
    total += pane->scroll_by_tab.size();
  return total;
}

void App::sync_viewport_group() {
  Editor_pane *src = focused_editor_pane();
  if (src == nullptr || src->tab() == nullptr || src->container == nullptr)
    return;
  const editor::Visual_row anchor = src->view->scroll_anchor();
  for (const auto &pane : editor_panes_) {
    if (pane.get() == src || pane->container == nullptr ||
        !pane->container->visible() || pane->container->rect().empty() ||
        pane->tab() != src->tab())
      continue;
    pane->view->set_scroll_anchor(anchor);
    pane->scroll_by_tab[src->tab()->id] = anchor;
  }
}

void App::focus_next_editor_pane() {
  if (editor_panes_.size() <= 1)
    return;
  Editor_pane *current = focused_editor_pane();
  std::size_t index = 0;
  for (std::size_t i = 0; i < editor_panes_.size(); ++i)
    if (editor_panes_[i].get() == current) {
      index = i;
      break;
    }
  const std::size_t next = (index + 1) % editor_panes_.size();
  focus_manager_.set_focus(editor_panes_[next]->id);
}

bool App::move_tab_to_pane(std::size_t index, std::string_view target_pane,
                           std::size_t at) {
  if (render_phase_) {
    status_notice_ = "Cannot move tabs while the frame is drawing";
    return false;
  }
  if (render_phase_) {
    status_notice_ = "Cannot move tabs while the frame is drawing";
    return false;
  }
  if (render_phase_) {
    status_notice_ = "Cannot move tabs while the frame is drawing";
    return false;
  }
  if (render_phase_) {
    status_notice_ = "Cannot move tabs while the frame is drawing";
    return false;
  }
  if (render_phase_) {
    status_notice_ = "Cannot move tabs while the frame is drawing";
    return false;
  }
  if (render_phase_) {
    status_notice_ = "Cannot move tabs while the frame is drawing";
    return false;
  }
  if (render_phase_) {
    status_notice_ = "Cannot move tabs while the frame is drawing";
    return false;
  }
  if (render_phase_) {
    status_notice_ = "Cannot move tabs while the frame is drawing";
    return false;
  }
  if (render_phase_) {
    status_notice_ = "Cannot move tabs while the frame is drawing";
    return false;
  }
  if (render_phase_) {
    status_notice_ = "Cannot move tabs while the frame is drawing";
    return false;
  }
  Editor_pane *src = focused_editor_pane();
  if (src == nullptr || index >= src->tabs.size())
    return false;
  Editor_pane *dst = nullptr;
  for (const auto &pane : editor_panes_)
    if (pane->id == target_pane) {
      dst = pane.get();
      break;
    }
  if (dst == nullptr)
    return false;
  Tab *tab = src->tabs[index];
  // Park the outgoing anchors before the lists move (a drag drop counts
  // as an explicit switch; the outgoing tab keeps its parked position).
  park_active_tab();
  if (dst == src) {
    // Same pane: reorder. `at` is the insertion index AFTER removal.
    src->tabs.erase(src->tabs.begin() + static_cast<std::ptrdiff_t>(index));
    at = std::min(at, src->tabs.size());
    src->tabs.insert(src->tabs.begin() + static_cast<std::ptrdiff_t>(at), tab);
    // activate_tab owns the flip AND the outgoing parse park (setting the
    // index here first would make the outgoing equal the incoming and skip
    // the park).
    activate_tab(at); // full surface rewiring (syntax/LSP/hooks)
    note_session_change();
    return true;
  }
  // Remove from the source pane (a shared buffer stays alive in the panes
  // that still show it).
  src->tabs.erase(src->tabs.begin() + static_cast<std::ptrdiff_t>(index));
  if (src->tabs.empty()) {
    src->active_tab = 0;
  } else if (index < src->active_tab) {
    --src->active_tab;
  } else if (index == src->active_tab) {
    src->active_tab = std::min(index, src->tabs.size() - 1);
  }
  // A destination that already shows the buffer just activates that view;
  // otherwise the tab is inserted at the drop index.
  std::size_t dst_index = dst->tabs.size();
  for (std::size_t i = 0; i < dst->tabs.size(); ++i)
    if (dst->tabs[i] == tab) {
      dst_index = i;
      break;
    }
  if (dst_index == dst->tabs.size()) {
    dst_index = std::min(at, dst->tabs.size());
    dst->tabs.insert(dst->tabs.begin() + static_cast<std::ptrdiff_t>(dst_index),
                     tab);
  }
  dst->active_tab = dst_index;
  if (src->tabs.empty()) {
    // The source ran out of tabs: refill (primary/last pane) or close it.
    refill_or_close_emptied_pane(*src);
  }
  focus_manager_.set_focus(dst->id);
  if (!dst->tabs.empty())
    activate_tab(std::min(dst->active_tab, dst->tabs.size() - 1));
  note_session_change();
  return true;
}

// An emptied pane either refills (primary or last pane: the shell anchors
// editor_view_/editor_container_/session home on them) or closes. Both
// drag-out paths route through this seam so the primary pane is never left
// without a live tab.
void App::refill_or_close_emptied_pane(Editor_pane &pane) {
  focus_manager_.set_focus(pane.id);
  if (pane.view_slot == 0 || editor_panes_.size() == 1) {
    // The primary pane never closes: a fresh untitled buffer takes over.
    open_fresh_tab(Tab_origin::refill);
    return;
  }
  close_focused_editor_pane();
}

void App::split_with_tab(Tab *tab, ui::Split_direction direction,
                         bool new_first) {
  Editor_pane *src = focused_editor_pane();
  if (src == nullptr || tab == nullptr)
    return;
  std::size_t index = src->tabs.size();
  for (std::size_t i = 0; i < src->tabs.size(); ++i)
    if (src->tabs[i] == tab) {
      index = i;
      break;
    }
  if (index == src->tabs.size())
    return;
  // Park before the split copies the lists (the outgoing tab keeps its
  // live anchor; the split itself must not scroll anything).
  park_active_tab();
  const std::size_t before = editor_panes_.size();
  split_editor_pane(direction, new_first);
  if (editor_panes_.size() <= before)
    return; // refused (size/depth)
  Editor_pane *dst = focused_editor_pane();
  if (dst == nullptr || dst == src)
    return;
  // The split copied src's list; the new pane keeps only the dragged tab.
  src->tabs.erase(src->tabs.begin() + static_cast<std::ptrdiff_t>(index));
  if (src->tabs.empty()) {
    src->active_tab = 0;
  } else if (index < src->active_tab) {
    --src->active_tab;
  } else if (index == src->active_tab) {
    src->active_tab = std::min(index, src->tabs.size() - 1);
  }
  dst->tabs = {tab};
  dst->active_tab = 0;
  // The split copied the whole list and cloned every tab's view state into
  // the new slot; the new pane keeps only the dragged tab. Tombstone the
  // orphans' cloned slot entries so a later slot reuse cannot resurrect a
  // stale caret from this drag (destroy_view leaves an empty slot that
  // ensure_view refills from the home state).
  for (Tab *orphan : src->tabs)
    if (orphan != tab)
      orphan->editor.destroy_view(dst->view_slot);
  if (src->tabs.empty()) {
    // The source ran out of tabs: refill (primary/last pane) or close it.
    refill_or_close_emptied_pane(*src);
  }
  focus_manager_.set_focus(dst->id);
  activate_tab(0);
  note_session_change();
}

App::Tab_drop_target App::tab_drop_target_at(float x, float y) const {
  Tab_drop_target out;
  if (!tab_drag_.armed || !tab_drag_.dragging)
    return out;
  Editor_pane *src = nullptr;
  for (const auto &candidate : editor_panes_)
    if (candidate->id == tab_drag_.pane_id)
      src = candidate.get();
  if (src == nullptr)
    return out; // the arming pane died mid-drag
  Editor_pane *target = pane_at(x, y);
  if (src == nullptr || target == nullptr || target->container == nullptr)
    return out;
  const ui::Rect &rect = target->container->rect();
  if (rect.empty() || !rect.contains(x, y))
    return out;
  const float strip_h = std::min(rect.h, ui::kTabBarHeight);
  const bool on_strip = y < rect.y + strip_h;
  out.pane = target;
  if (target == src) {
    if (!on_strip)
      return out; // a same-pane drop outside the strip is a no-op
    // Reorder: insert before the first tab whose centre is right of x.
    std::size_t at = src->tabs.size();
    float line_x = rect.x;
    const ui::Tab_bar_geometry geo = tab_bar_geometry(*src);
    for (const ui::Tab_bar_entry &entry : geo.entries) {
      if (x < entry.tab.x + entry.tab.w * 0.5f) {
        at = entry.index;
        line_x = entry.tab.x;
        break;
      }
      line_x = entry.tab.x + entry.tab.w;
    }
    out.kind = Tab_drop_target::Kind::reorder;
    out.index = at;
    out.preview = ui::Rect{line_x - 1.0f, rect.y, 2.0f, strip_h};
    return out;
  }
  if (on_strip) {
    out.kind = Tab_drop_target::Kind::move;
    out.preview = rect;
    return out;
  }
  // Another pane's body: the outer 20% of an edge creates a split with the
  // dragged tab; the middle moves the tab into the target pane.
  const float fx = (x - rect.x) / rect.w;
  const float fy = (y - rect.y) / rect.h;
  constexpr float kEdge = 0.2f;
  if (fx <= kEdge) {
    out.kind = Tab_drop_target::Kind::split_left;
    out.preview = ui::Rect{rect.x, rect.y, rect.w * 0.5f, rect.h};
  } else if (fx >= 1.0f - kEdge) {
    out.kind = Tab_drop_target::Kind::split_right;
    out.preview =
        ui::Rect{rect.x + rect.w * 0.5f, rect.y, rect.w * 0.5f, rect.h};
  } else if (fy <= kEdge) {
    out.kind = Tab_drop_target::Kind::split_up;
    out.preview = ui::Rect{rect.x, rect.y, rect.w, rect.h * 0.5f};
  } else if (fy >= 1.0f - kEdge) {
    out.kind = Tab_drop_target::Kind::split_down;
    out.preview =
        ui::Rect{rect.x, rect.y + rect.h * 0.5f, rect.w, rect.h * 0.5f};
  } else {
    out.kind = Tab_drop_target::Kind::move;
    out.preview = rect;
  }
  return out;
}

void App::draw_tab_drop_preview(render::Backend &backend) {
  const Tab_drop_target target = tab_drop_target_at(pointer_x_, pointer_y_);
  if (target.kind == Tab_drop_target::Kind::none)
    return;
  const render::Color accent = ui::resolve_color(
      &applied_theme_.styles, "panel.focus", ui::kPanelFocusAccent);
  if (target.kind == Tab_drop_target::Kind::reorder) {
    backend.draw_rect(target.preview.x, target.preview.y, target.preview.w,
                      target.preview.h, accent);
    return;
  }
  // A translucent wash plus a 2px outline marks the move/split landing area.
  backend.draw_rect(target.preview.x, target.preview.y, target.preview.w,
                    target.preview.h,
                    render::Color{accent.r, accent.g, accent.b, 48});
  constexpr float kBorder = 2.0f;
  backend.draw_rect(target.preview.x, target.preview.y, target.preview.w,
                    kBorder, accent);
  backend.draw_rect(target.preview.x,
                    target.preview.y + target.preview.h - kBorder,
                    target.preview.w, kBorder, accent);
  backend.draw_rect(target.preview.x, target.preview.y, kBorder,
                    target.preview.h, accent);
  backend.draw_rect(target.preview.x + target.preview.w - kBorder,
                    target.preview.y, kBorder, target.preview.h, accent);
}

void App::drop_tab_drag(float x, float y) {
  if (!tab_drag_.armed)
    return;
  Editor_pane *src = nullptr;
  for (const auto &candidate : editor_panes_)
    if (candidate->id == tab_drag_.pane_id)
      src = candidate.get();
  if (src == nullptr)
    return; // the arming pane died mid-drag: the drag is void
  if (src == nullptr)
    return;
  std::size_t index = src->tabs.size();
  for (std::size_t i = 0; i < src->tabs.size(); ++i)
    if (src->tabs[i]->id == tab_drag_.tab_id) {
      index = i;
      break;
    }
  if (index == src->tabs.size())
    return;
  Tab *tab = src->tabs[index];
  const Tab_drop_target target = tab_drop_target_at(x, y);
  switch (target.kind) {
  case Tab_drop_target::Kind::none:
    return;
  case Tab_drop_target::Kind::reorder: {
    std::size_t at = target.index;
    if (at > index)
      --at; // original-list insertion -> after-removal index
    move_tab_to_pane(index, src->id, at);
    return;
  }
  case Tab_drop_target::Kind::move:
    move_tab_to_pane(index, target.pane->id, target.pane->tabs.size());
    return;
  case Tab_drop_target::Kind::split_left:
    split_with_tab(tab, ui::Split_direction::row, /*new_first=*/true);
    return;
  case Tab_drop_target::Kind::split_right:
    split_with_tab(tab, ui::Split_direction::row, /*new_first=*/false);
    return;
  case Tab_drop_target::Kind::split_up:
    split_with_tab(tab, ui::Split_direction::column, /*new_first=*/true);
    return;
  case Tab_drop_target::Kind::split_down:
    split_with_tab(tab, ui::Split_direction::column, /*new_first=*/false);
    return;
  }
}

void App::focus_editor_pane_dir(Pane_focus_dir dir) {
  Editor_pane *source = focused_editor_pane();
  if (source == nullptr || source->container == nullptr)
    return;
  const ui::Rect &from = source->container->rect();
  if (from.empty())
    return;
  const float from_cx = from.x + from.w * 0.5f;
  const float from_cy = from.y + from.h * 0.5f;
  Editor_pane *best = nullptr;
  float best_score = 0.0f;
  for (const auto &pane : editor_panes_) {
    if (pane.get() == source || pane->container == nullptr ||
        !pane->container->visible() || pane->container->rect().empty())
      continue;
    const ui::Rect &rect = pane->container->rect();
    const float cx = rect.x + rect.w * 0.5f;
    const float cy = rect.y + rect.h * 0.5f;
    bool in_dir = false;
    float primary = 0.0f;
    switch (dir) {
    case Pane_focus_dir::left:
      in_dir = cx < from_cx;
      primary = from_cx - cx;
      break;
    case Pane_focus_dir::right:
      in_dir = cx > from_cx;
      primary = cx - from_cx;
      break;
    case Pane_focus_dir::up:
      in_dir = cy < from_cy;
      primary = from_cy - cy;
      break;
    case Pane_focus_dir::down:
      in_dir = cy > from_cy;
      primary = cy - from_cy;
      break;
    }
    if (!in_dir || primary <= 1.0f)
      continue;
    const float cross =
        dir == Pane_focus_dir::left || dir == Pane_focus_dir::right
            ? std::abs(cy - from_cy)
            : std::abs(cx - from_cx);
    // Straight-ahead beats diagonal: the cross-axis distance weighs double.
    const float score = primary + 2.0f * cross;
    if (best == nullptr || score < best_score) {
      best = pane.get();
      best_score = score;
    }
  }
  if (best != nullptr)
    focus_manager_.set_focus(best->id);
}

void App::wire_tab(Tab &t) {
  t.editor.set_journal_payload_cache_bytes(history_cache_bytes_);
  // (B3, ruling 7) The indent ask-point answers along the focused mode
  // stack; no engine, nil or an error → -1 → the Editor's built-in default
  // (copy the previous line's blanks).
  t.editor.set_indent_provider([this, doc = &t.doc](std::size_t line,
                                                    std::size_t prev_line) {
    return script_ == nullptr ? -1
                              : script_->indent_columns(*doc, line, prev_line);
  });
  // The listener names its own tab by address. The editor body's caches
  // belong to the ACTIVE view and are guarded; the per-buffer pieces (the
  // LSP didChange and the mergeable hook) always run. A background tab has
  // no line cache of its own any more: the next attach() rebinds the body
  // and drops the old window, so there is nothing to invalidate here.
  t.doc.set_change_listener([this, &t](const document::Change &c) {
    // Other views of this buffer (split panes) ride the change: their byte
    // cursors shift with the edit while the active view is already updated
    // by the edit path.
    t.editor.adjust_inactive_views(c);
    invalidate_syntax_cache(t.id); // the cached spans describe old bytes
    const bool active = &t == &tab();
    if (active) {
      // Every pane showing this tab owns a line cache and a wrap cache over
      // the same document; all of them see the edit before anything queries
      // line text again.
      for (const auto &pane : editor_panes_)
        if (pane->tab() == &t)
          pane->view->on_document_change(c);
      syntax_.consume(c, t.doc);
    }
    lsp_.on_document_changed(t.doc);
    // The document changed under the search: mark the stored offsets stale
    // and let the idle deadline re-scan (a burst of typing must not restart
    // the whole-document scan once per keystroke). The visible window's
    // highlights are repainted from the live bytes on the next frame (draw()
    // honours search_highlights_dirty_ before it paints), so they never lag
    // the edit — and the flag collapses a burst of sub-edits into one scan.
    // NO jump here: a pending selection would close the editor's undo group
    // mid-batch.
    if (active) {
      search_jump_pending_ = false;
      search_jump_record_ = false;
      if (search_query_) {
        // Re-arm on every edit: the rescan must wait for the typing to STOP
        // (arming once would rescan mid-burst, once per window). A clock
        // read per sub-edit is noise beside the edit itself.
        search_rescan_due_ = std::chrono::steady_clock::now() +
                             std::chrono::milliseconds(search_rescan_delay_ms_);
        search_highlights_dirty_ = true;
      }
    }
    // // The mergeable edit hook (ruling 4): no arguments, once per frame.
    if (script_)
      script_->hooks().queue("on_text_change");
  });
}

std::optional<std::size_t> App::index_of_tab(std::uint64_t id) const {
  for (std::size_t i = 0; i < tabs_.size(); ++i)
    if (tabs_[i]->id == id)
      return i;
  return std::nullopt;
}

// The identity compare the single-document open_document_is made:
// equivalent() first, so a relative session path, a symlink or a Windows
// 8.3 alias still match; the lexical absolute forms only when the target is
// already gone (or the compare failed for another reason).
std::vector<Tab *> App::tabs_holding(const std::filesystem::path &path) const {
  std::vector<Tab *> out;
  const std::string want = watch_key(path);
  for (const auto &t : tabs_) {
    if (!t->session.has_path())
      continue;
    const std::filesystem::path open(t->session.path());
    // The common case first (same spelling): a string compare, no syscalls.
    if (!want.empty() && watch_key(open) == want) {
      out.push_back(t.get());
      continue;
    }
    // The identity compare resolves symlinks, Windows 8.3 aliases and other
    // spellings of one file.
    std::error_code ec;
    if (std::filesystem::equivalent(open, path, ec))
      out.push_back(t.get());
  }
  return out;
}

Tab *App::find_tab_by_path(const std::string &path) const {
  const auto holders = tabs_holding(std::filesystem::path(path));
  return holders.empty() ? nullptr : holders.front();
}

Tab *App::find_tab_by_key(const std::string &key) const {
  if (key.empty())
    return nullptr;
  for (const auto &candidate : tabs_)
    if (candidate->session.has_path() &&
        watch_key(std::filesystem::path(candidate->session.path())) == key)
      return candidate.get();
  return nullptr;
}

// Async LSP responses re-find their requesting tab by this: the monotonic
// id outlives switches, and a closed tab's id never resolves again (the
// latch dies with the Tab object, so a close needs no cleanup pass).
Tab *App::find_tab_by_id(const std::uint64_t id) const {
  for (const auto &candidate : tabs_)
    if (candidate->id == id)
      return candidate.get();
  return nullptr;
}

// A rename/move on disk of an open file: every tab holding it adopts the
// new name and the watch registration moves. True when the ACTIVE tab was
// among them (the title and status line follow).
bool App::tabs_follow_rename(const std::vector<Tab *> &holders,
                             const std::filesystem::path &old_path,
                             const std::string &new_text) {
  if (holders.empty())
    return false;
  const Tab *active = &tab();
  bool active_followed = false;
  for (Tab *holder : holders) {
    // The registration was made under the tab's own spelling of the name
    // (an alias may differ from the operation's).
    unwatch_key(watch_key(std::filesystem::path(holder->session.path())));
    holder->session.adopt(new_text);
    active_followed |= holder == active;
  }
  rewatch_path(path_string(old_path).value_or(std::string{}), new_text);
  note_session_change();
  return active_followed;
}

bool App::any_tab_busy() const {
  for (const auto &t : tabs_)
    if (t->editor.has_pending_edit_job())
      return true;
  return false;
}

bool App::save_in_flight_for(const Tab &t) const {
  return save_ != nullptr && save_->owner == &t;
}

bool App::reload_blocked() const {
  return tab_busy(active_tab_index()) || active_streaming_edit();
}

// A close cannot touch this tab yet: the ACTIVE tab adds its streaming edit
// (a paste or replay drives the shared surfaces) to a background tab's cut
// job or save. Byte-for-byte the guard close_tab and the discard answer
// applied inline before this helper existed.
bool App::close_blocked(std::size_t index) const {
  return index == active_tab_index() ? reload_blocked() : tab_busy(index);
}

App::~App() {
  // Stop the shell BEFORE any other member teardown: librio's IO thread may
  // still call the wake trampoline, and SDL is already gone by the time the
  // panel registry (which owns the view) is destroyed.
  if (terminal_view_ != nullptr)
    terminal_view_->stop();
  stop_save();
  // Deterministic teardown: the finder's worker must be joined before the
  // members it reads are destroyed (it is independent, but a join here keeps
  // shutdown free of a background scan's last publish).
  fuzzy_finder_.stop();
}

namespace {

const otter::log::Logger log_;

// OTTER_RENDER_STATS=1: frame/geometry wall time and text-draw counters,
// printed at exit. The benchmark (bench_render) and the manual perf runs read
// this; the disabled path is one cached getenv.
struct Render_stats {
  std::uint64_t frames = 0;
  std::uint64_t draw_ns = 0;
  std::uint64_t geometry_calls = 0;
  std::uint64_t geometry_ns = 0;
  // draw() phases: property/selection prep, clear+panels (editor body
  // included), tab strip, status bar, present.
  std::uint64_t prep_ns = 0;
  std::uint64_t paint_ns = 0;
  std::uint64_t tabs_ns = 0;
  std::uint64_t status_ns = 0;
  std::uint64_t present_ns = 0;
  std::uint64_t max_draw_ns = 0;
  // Frame-time histogram for the plan's P95 acceptance metric (max alone
  // hides the distribution): 0.1 ms buckets up to 51.2 ms; anything slower
  // lands in the overflow count and the max covers it.
  static constexpr std::uint32_t kFrameHistBuckets = 512;
  std::uint32_t frame_hist[kFrameHistBuckets] = {};
  std::uint32_t frame_hist_overflow = 0;
  std::uint64_t pump_ns = 0;
  std::uint64_t terminal_only_frames = 0;
  // Inside prep: the syntax query + property build, and the Lua rule pass.
  std::uint64_t syntax_ns = 0;
  std::uint64_t syntax_query_ns = 0;
  std::uint64_t span_build_ns = 0;
  std::uint64_t window_ns = 0;
  std::uint64_t spans_built = 0;
  std::uint64_t rules_ns = 0;
};
Render_stats g_render_stats;

bool render_stats_enabled() {
  static const bool on = std::getenv("OTTER_RENDER_STATS") != nullptr;
  return on;
}

// Log and report a startup step's failure; the message already names the
// failing operation.
int startup_failed(const sdl::Error &error) {
  log_.error("startup failed: " + sdl::message(error));
  return 1;
}

} // namespace

int App::run() {
  if (std::getenv("OTTER_DEBUG_EVENTS") != nullptr)
    fprintf(stderr, "[run] enter\n");
  if (sdl_startup_error_)
    return startup_failed(*sdl_startup_error_);
  load_linear_history();

  auto window = sdl::Window::create("Otter", kWindowWidth, kWindowHeight);
  if (!window)
    return startup_failed(window.error());
  window_ = std::move(*window);
  // Pace frames to the panel actually in use (unless OTTER_FRAME_HZ pinned
  // a rate). A 60 Hz display driven at 120 only burns CPU; a 144/165 Hz one
  // gets the smoother cadence it can show. Display-change window events
  // refresh this again below.
  if (!frame_hz_explicit_) {
    const int refresh = window_->display_refresh_hz();
    if (refresh > 0)
      frame_hz_ = static_cast<unsigned>(std::clamp(refresh, 30, 240));
  }

  auto font_path = default_font_path();
  if (!font_path)
    return startup_failed(font_path.error());
  auto fallback = fallback_font_path();
  if (!fallback)
    return startup_failed(fallback.error());
  auto upper = upper_font_path();
  if (!upper)
    return startup_failed(upper.error());
  std::vector<std::string> fallbacks{*fallback, *upper};
  // An optional icon font joins LAST so PUA/Nerd glyphs (file-tree icons, a
  // user's prompt symbols) resolve without widening the default coverage for
  // everyone. A missing or unreadable path is ignored: the bundled fonts
  // still cover the built-in icon set, and a typo must not spam a warning on
  // every launch.
  if (auto icon_font = platform::env_var("OTTER_ICON_FONT");
      icon_font && !icon_font->empty()) {
    if (looks_like_font_file(*icon_font))
      fallbacks.push_back(*icon_font);
    else
      log_.debug("OTTER_ICON_FONT is not a readable font file: " + *icon_font);
  }
  auto backend = render::BackendFactory::create(window_->renderer(), *font_path,
                                                fallbacks);
  if (!backend)
    return startup_failed(backend.error());
  backend_ = std::move(*backend);

  // The registry owns every state transition (keys, M-x, Lua, rollback), so
  // this hook is the one place that sees them all: a real mode change ends
  // the typing run, and any change re-syncs the IME policy.
  states_.set_change_hook([this](std::string_view from, std::string_view to) {
    if (from != to) {
      tab().editor.end_typing_run();
      clear_preedit(); // a mode switch cancels the IME composition
    }
    sync_text_input();
  });

  // Seed only a fresh untitled buffer: an empty FILE opened by main() is a
  // real buffer, and saving it must not write the demo text into it.
  if (tab().doc.byte_length() == 0 && !tab().session.has_path()) {
    tab().doc.insert(
        0, "Otter — an SDL3 code editor in the making.\n"
           "\xe7\xbc\x96\xe8\xbe\x91\xe5\x99\xa8: "
           "type to edit, arrows move, M-x runs commands, C-x C-c quits.\n"
           "\n");
    tab().doc.mark_clean(); // demo seed, not a user edit: start untitled-clean
  }
  update_title();

  // The whole startup load sequence runs through the loader now
  // (built-in modal_vim.lua -> user init.lua -> plugins/ scan; ruling 1
  // keeps that order). The OTTER_NO_PLUGIN / OTTER_NO_CONFIG escapes
  // and the OTTER_CONFIG override are read inside.
  if (script_ && script_->loader() != nullptr) {
    const std::size_t lsp_generation = lsp_.config_generation();
    std::string builtin_dir;
    if (auto base = sdl::base_path())
      builtin_dir = *base;
    else
      log_.warning(sdl::message(base.error()));
    script_->loader()->load_all(builtin_dir);
    // The startup file opened before this scan, so its `for` trigger ran
    // against an empty pending table; re-evaluate it (and any document
    // opened through the App earlier) now that plugins are known.
    script_->notify_open_documents();
    // Every document attached its LSP client before init.lua could
    // register or replace a server. Reattach only when a registration
    // actually happened: this is what lets a filename-specific entry (say
    // xmake.lua) apply to `otter xmake.lua` on the command line.
    if (lsp_.config_generation() != lsp_generation) {
      // restart() drops EVERY client and session (a same-name replacement
      // changes the launch args); re-attach every open document, not just
      // the startup one — session-restored tabs were opened before the
      // load sequence ran, and re-attaching only one left the rest without
      // a server for the whole session (gd/grr/hover silently refused).
      std::optional<std::size_t> first;
      for (std::size_t i = 0; i < tabs_.size(); ++i)
        if (tabs_[i]->session.has_path()) {
          first = i;
          break;
        }
      if (first) {
        Tab &lead = *tabs_[*first];
        lsp_.restart(lead.doc, lead.session.path());
        for (std::size_t i = 0; i < tabs_.size(); ++i) {
          if (i == *first || !tabs_[i]->session.has_path())
            continue;
          lsp_.on_document_opened(tabs_[i]->doc, tabs_[i]->session.path());
        }
      }
    }
  }
  // Re-apply the startup theme AFTER the load sequence: the config may
  // register on_theme_changed, and the re-application is idempotent —
  // this is the first application the hook can actually hear.
  apply_theme();
  // The startup state may be modal (NORMAL): settle the IME before the loop.
  sync_text_input();

  // Event-driven loop: redraw only when something changed. While idle the
  // loop sleeps inside sdl::wait (a flat-out poll/present loop burned a
  // full core, especially under software GL); the timeout is the hook for
  // a future caret blink. A half-typed key sequence shortens the sleep so
  // its timeout and the which-key panel stay responsive.
  update_geometry();
  layout_dirty_ = false;
  draw();
  while (!quit_requested_) {
    std::optional<sdl::Event> waiting; // reset by the catch on a bad event
    bool dirty = false;                // set by the catch too
    try {
      // While a save runs, wake often enough to advance its progress bar. The
      // fuzzy popup wants the same cadence: a late index has to repopulate the
      // list within ~50 ms rather than a quarter second.
      const bool jobs_running =
          save_ != nullptr || any_tab_busy() || tab().editor.paste_active() ||
          replace_all_active() || notifications_.current() != nullptr ||
          (search_query_ && search_engine_.running()) || macro_playing_ ||
          // Queued input is work: without this the loop can sleep the idle
          // 250 ms after a bulk job drains before replaying what was typed.
          !paste_queue_.empty();
      unsigned wait_ms =
          tab().editor.paste_active() || tab().editor.history_replay_active()
              ? 5u
              : (jobs_running
                     ? 33u
                     : (pending_keymap() != nullptr || fuzzy_ ? 50u : 250u));
      // An armed search deadline is not work by itself: sleep TO it instead
      // of paying the 33 ms job cadence for the whole idle window.
      if (!jobs_running) {
        const auto now = std::chrono::steady_clock::now();
        for (const auto *due : {&search_debounce_due_, &search_rescan_due_}) {
          if (!*due)
            continue;
          const auto left =
              std::chrono::duration_cast<std::chrono::milliseconds>(**due - now)
                  .count();
          wait_ms = std::min(wait_ms, static_cast<unsigned>(
                                          std::clamp<long long>(left, 1, 250)));
        }
      }
      // A frame held back by the pacing budget is PERSISTENT state: the
      // state change that asked for it must survive until it is painted,
      // even if the next iteration's own event scan sees nothing new. Wake
      // at the due time; once it has passed with nothing to draw the hold
      // is stale and is dropped (the clamp would otherwise tick forever).
      if (frame_pending_) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= next_frame_due_) {
          // Due: paint on this iteration even if `dirty` is false.
        } else {
          const auto left =
              std::chrono::duration_cast<std::chrono::milliseconds>(
                  next_frame_due_ - now)
                  .count();
          wait_ms = std::min(wait_ms, static_cast<unsigned>(
                                          std::clamp<long long>(left, 1, 250)));
        }
      }
      // A visible terminal needs no poll timeout: its IO thread pushes one
      // SDL wakeup per undrained burst (Event_type::wakeup), so an idle
      // session with a live shell sleeps the full idle timeout.
      waiting = sdl::wait(wait_ms);
      if (std::getenv("OTTER_DEBUG_EVENTS") != nullptr) {
        static auto last_report = std::chrono::steady_clock::now();
        static std::uint64_t loops = 0;
        static std::uint64_t idle = 0;
        static std::atomic<int> last_type{-1};
        ++loops;
        if (!waiting)
          ++idle;
        else
          last_type.store(static_cast<int>(waiting->type));
        const auto now = std::chrono::steady_clock::now();
        if (now - last_report >= std::chrono::seconds(1)) {
          fprintf(stderr, "[loop] %llu iters, %llu idle, last_event_type=%d\n",
                  (unsigned long long)loops, (unsigned long long)idle,
                  last_type.load());
          loops = idle = 0;
          last_report = now;
        }
      }

      // geometry first: scroll clamping needs the current row count
      // (resize events refresh it again below)
      update_geometry();
      dirty = false;
      // Classify this iteration's dirty source: when the ONLY thing that
      // changed is terminal output, draw() repaints just the terminal rect
      // inside the frame target instead of the whole window.
      bool saw_terminal_wake = false;
      bool other_dirty = false;
      // file-dialog answers arrive here: async callback -> main loop
      if (const auto chosen = dialog_.poll()) {
        if (dialog_intent_ == Dialog_intent::open)
          load_file(*chosen);
        else if (dialog_intent_ == Dialog_intent::save_as)
          save_file_as(*chosen);
        dialog_intent_ = Dialog_intent::none;
        dirty = true;
        other_dirty = true;
      }
      while (waiting) {
        // Macro playback advances one bounded slice per drained event too:
        // input arriving during a replay must neither starve it nor make a
        // queued quit race ahead of the macro's own effect on the buffer.
        if (macro_playing_ && !quit_requested_)
          macro_tick();
        // A visibility toggle earlier in this same drain left the panel rects
        // stale; recompute before the next event so its pointer hit test sees
        // the layout the user will actually be looking at (not the slot from
        // before the toggle).
        if (layout_dirty_) {
          update_geometry();
          layout_dirty_ = false;
          dirty = true;
          other_dirty = true;
        }
        if (waiting->type == sdl::Event_type::wakeup)
          saw_terminal_wake = true;
        else
          other_dirty = true;
        handle_event(*waiting);
        // the state-change hook already ended the typing run; keep the policy
        // sync as a cheap net for in-place policy edits
        sync_text_input();
        if (waiting->type != sdl::Event_type::other)
          dirty = true;
        if (quit_requested_)
          break;
        waiting = sdl::poll();
      }
      if (!quit_requested_ && service_timers()) {
        dirty = true;
        other_dirty = true;
      }
      // The terminal's IO thread only flags output; sample it here so a
      // poll timeout still paints the frame it was armed for.
      if (!quit_requested_ && terminal_view_ != nullptr &&
          terminal_view_->take_wake()) {
        dirty = true;
        saw_terminal_wake = true;
      }
      // A shell that exited (Ctrl-D, `exit`) closes its panel: no dead
      // terminal and no restart prompt. The next open starts a new one.
      if (!quit_requested_ && terminal_view_ != nullptr &&
          terminal_view_->take_exit()) {
        static_cast<void>(terminal_close());
        dirty = true;
        other_dirty = true;
      }
      // One idle iteration: queue work runs only when no event was waiting
      // (so the user's input never sits behind a paste slice), then the bulk
      // jobs are sampled every iteration so a completion toast cannot miss
      // one that ends between two (throttled) redraws.
      {
        const bool stats_on = render_stats_enabled();
        const auto idle_begin = stats_on
                                    ? std::chrono::steady_clock::now()
                                    : std::chrono::steady_clock::time_point{};
        if (pump_idle(waiting.has_value())) {
          dirty = true;
          other_dirty = true;
        }
        if (stats_on)
          g_render_stats.pump_ns += static_cast<std::uint64_t>(
              std::chrono::duration_cast<std::chrono::nanoseconds>(
                  std::chrono::steady_clock::now() - idle_begin)
                  .count());
      }
      // Destroyed panels park until this seam: the reap sits after all
      // event/idle work (so any Lua callback that destroyed its own panel
      // has long returned) and before layout/draw touch the tree.
      reap_dead_panels();
      // A visibility toggle inside the drained events changed the layout after
      // this iteration's update_geometry: recompute before painting.
      if (!quit_requested_ && layout_dirty_) {
        update_geometry();
        layout_dirty_ = false;
        dirty = true;
        other_dirty = true;
      }
      if (dirty) {
        // Panels/dialogs on top can overlap the terminal rect; repainting
        // only that rect would then erase them, so they force a full frame.
        const bool overlays = echo_active() || popup_count() > 0 || fuzzy_ ||
                              browser_ || hover_panel_ || completion_panel_;
        frame_terminal_only_ = frame_target_ != nullptr && saw_terminal_wake &&
                               !other_dirty && !overlays &&
                               terminal_container_ != nullptr &&
                               terminal_container_->visible();
      }
      const bool want_draw = dirty || frame_pending_;
      if (!quit_requested_ && want_draw) {
        const bool bulk = tab().editor.paste_active();
        const auto now = std::chrono::steady_clock::now();
        const auto frame_gap = std::chrono::microseconds(1'000'000 / frame_hz_);
        if (now < next_frame_due_) {
          // Within the current frame budget: hold the frame. The next
          // iteration's wait is clamped to the remaining time below, so
          // the frame lands on schedule instead of after an idle sleep.
          frame_pending_ = true;
        } else if (!bulk ||
                   now - last_bulk_draw_ >= std::chrono::milliseconds(100)) {
          last_bulk_draw_ = now;
          next_frame_due_ = now + frame_gap;
          frame_pending_ = false;
          draw();
        } else {
          // A bulk paste streams slices; its repaint keeps the 100 ms
          // cadence (a full redraw per slice would eat the paste budget).
          frame_pending_ = true;
        }
      }
    } catch (const std::exception &error) {
      // One bad command or frame (a stale position, a half-applied edit)
      // must not take the editor down: report it and keep the session.
      log_.error(std::string("event loop: ") + error.what());
      show_status_notice(std::string("internal error: ") + error.what());
      waiting.reset(); // drop the event that failed instead of replaying it
      dirty = true;
    }
  }

  debug_memory_dump("exit");
  flush_linear_history(); // the debounce must not drop the tail on quit
  save_session(); // ditto the session: quit's flush captures final state
  if (std::getenv("OTTER_DEBUG_EVENTS") != nullptr)
    fprintf(stderr,
            "[run] exit quit_requested=%d save=%d pending=%d "
            "paste_active=%d queue=%zu\n",
            (int)quit_requested_, (int)(save_ != nullptr),
            (int)tab().editor.has_pending_edit_job(),
            (int)tab().editor.paste_active(), paste_queue_.size());
  if (render_stats_enabled()) {
    const Render_stats &s = g_render_stats;
    const render::Text_stats text = render::text_stats();
    const auto avg_ms = [](std::uint64_t total, std::uint64_t count) {
      return count == 0 ? 0.0
                        : static_cast<double>(total) /
                              static_cast<double>(count) / 1e6;
    };
    fprintf(stderr,
            "[render] frames=%llu draw_ms_avg=%.2f draw_ms_max=%.2f "
            "draw_ms_total=%.1f geom_calls=%llu geom_ms_avg=%.3f\n",
            static_cast<unsigned long long>(s.frames),
            avg_ms(s.draw_ns, s.frames),
            static_cast<double>(s.max_draw_ns) / 1e6,
            static_cast<double>(s.draw_ns) / 1e6,
            static_cast<unsigned long long>(s.geometry_calls),
            avg_ms(s.geometry_ns, s.geometry_calls));
    // Frame percentiles from the histogram: bucket i covers [i, i+1) tenths
    // of a millisecond, so the reported value is that bucket's upper edge.
    const auto percentile_ms = [&s](double p) {
      if (s.frames == 0)
        return 0.0;
      const auto target = std::max<std::uint64_t>(
          1,
          static_cast<std::uint64_t>(p * static_cast<double>(s.frames) + 0.5));
      std::uint64_t seen = 0;
      for (std::uint32_t i = 0; i < Render_stats::kFrameHistBuckets; ++i) {
        seen += s.frame_hist[i];
        if (seen >= target)
          return static_cast<double>(i + 1) * 0.1;
      }
      return static_cast<double>(s.max_draw_ns) / 1e6;
    };
    fprintf(stderr, "[frame] p50=%.2f p95=%.2f p99=%.2f overflow=%u\n",
            percentile_ms(0.50), percentile_ms(0.95), percentile_ms(0.99),
            static_cast<unsigned>(s.frame_hist_overflow));
    fprintf(stderr,
            "[phase] prep=%.2f paint=%.2f tabs=%.2f status=%.2f present=%.2f "
            "syntax=%.2f syn_query=%.2f rules=%.2f\n",
            avg_ms(s.prep_ns, s.frames), avg_ms(s.paint_ns, s.frames),
            avg_ms(s.tabs_ns, s.frames), avg_ms(s.status_ns, s.frames),
            avg_ms(s.present_ns, s.frames), avg_ms(s.syntax_ns, s.frames),
            avg_ms(s.syntax_query_ns, s.frames), avg_ms(s.rules_ns, s.frames));
    fprintf(stderr, "[pump] pump_ms_total=%.1f terminal_only_frames=%llu\n",
            static_cast<double>(s.pump_ns) / 1e6,
            static_cast<unsigned long long>(s.terminal_only_frames));
    fprintf(stderr,
            "[syntax] parses=%llu parse_ms=%.1f spans=%llu span_build_ms=%.2f "
            "window_ms=%.2f\n",
            static_cast<unsigned long long>(syntax_.parse_count()),
            static_cast<double>(syntax_.parse_ns()) / 1e6,
            static_cast<unsigned long long>(s.spans_built),
            static_cast<double>(s.span_build_ns) / 1e6,
            static_cast<double>(s.window_ns) / 1e6);
    fprintf(stderr,
            "[text] draw=%llu draw_misses=%llu measure=%llu "
            "measure_misses=%llu segments=%llu\n",
            static_cast<unsigned long long>(text.draw_calls),
            static_cast<unsigned long long>(text.draw_misses),
            static_cast<unsigned long long>(text.measure_calls),
            static_cast<unsigned long long>(text.measure_misses),
            static_cast<unsigned long long>(text.segments));
    fprintf(stderr, "[calls] per_frame rect=%.0f text=%.0f\n",
            s.frames == 0 ? 0.0
                          : static_cast<double>(text.rect_calls) /
                                static_cast<double>(s.frames),
            s.frames == 0 ? 0.0
                          : static_cast<double>(text.draw_calls) /
                                static_cast<double>(s.frames));
  }
  return 0;
}

bool App::idle_services() {
  bool dirty = false;
  // Idle shape maintenance: a big edit flags the rope; the probe
  // walks every node when flagged, so it is throttled and never runs
  // during bulk replays (their 1 MiB sub-edits re-arm the flag every tick).
  // One tab per pass, round-robin: every tab's rope deserves the probe, but
  // doing them all in one idle slice would multiply the hitch.
  const auto shape_now = std::chrono::steady_clock::now();
  if (shape_now - last_shape_check_ >= std::chrono::seconds(5)) {
    last_shape_check_ = shape_now;
    const std::size_t count = tabs_.size();
    for (std::size_t i = 0; i < count; ++i) {
      const std::size_t index = (shape_tab_ + i) % count;
      Tab &t = *tabs_[index];
      if (t.editor.paste_active() || t.editor.history_replay_active())
        continue;
      t.doc.maintain_shape();
      shape_tab_ = index + 1; // the next pass starts after this one
      break;
    }
  }
  if (tab().editor.paste_active()) {
    tab().editor.advance_paste();
    dirty = true;
    if (!tab().editor.paste_active())
      trim_heap(); // the bulk phase just ended
  } else if (tab().editor.history_replay_active()) {
    tab().editor.advance_history_replay();
    dirty = true; // real frames render between ticks
    if (!tab().editor.history_replay_active()) {
      debug_memory_dump("replay-end");
      trim_heap(); // the replay just ended
    }
  } else if (!paste_queue_.empty() && !tab().editor.has_pending_edit_job() &&
             !replace_all_active()) {
    if (std::getenv("OTTER_DEBUG_EVENTS") != nullptr) {
      const auto &reg = tab().editor.unnamed_register();
      fprintf(stderr, "[replay] queue=%zu reg_parts=%zu linewise=%d\n",
              paste_queue_.size(), reg.parts.size(), (int)reg.linewise);
    }
    // the paste finished: replay queued input through the normal
    // dispatch paths, preserving the key/text distinction
    auto queue = std::move(paste_queue_);
    paste_queue_.clear();
    for (auto &entry : queue) {
      if (auto *key = std::get_if<key::Key>(&entry))
        dispatch_key(*key);
      else
        handle_text_input(std::get<std::string>(entry));
    }
    dirty = true;
  } else if (macro_playing_) {
    // Macro playback slices through the same normal dispatch paths, a
    // bounded number of events per idle tick.
    macro_tick();
    dirty = true;
  }
  return dirty;
}

bool App::pump_idle(bool event_waiting) {
  bool dirty = false;
  // Queue work runs ONLY in idle time: no event was waiting, so the user's
  // input (handled above) never sits behind a paste slice.
  if (!quit_requested_ && !event_waiting)
    dirty = idle_services();
  // Sample the bulk jobs every iteration so a completion toast cannot miss
  // a job that ends between two (throttled) redraws.
  sample_completions();
  return dirty;
}

// The frame-between test seam: see app.h for the run()-structure citation
// (what is replayed, what is intentionally skipped, and why pump-only is
// safe after run() has returned).
void App::pump_frame_for_test() {
  update_geometry();
  bool dirty = false;
  // Prime the drain: run()'s final iteration parks in sdl::wait, which
  // queues an SDL poll sentinel; when quit latches, the drain's quit break
  // skips the closing poll that would normally consume it. The sentinel is
  // dequeued only by the NEXT poll call — which reports "no event" — so a
  // poll can answer empty while real events follow it. Polling again when
  // the first answer is empty walks past the stale sentinel (a second empty
  // answer is a genuinely empty queue).
  std::optional<sdl::Event> waiting = sdl::poll();
  if (!waiting)
    waiting = sdl::poll();
  while (waiting) {
    // Same per-event shape as run()'s drain: re-layout after a visibility
    // toggle earlier in the batch, handle, resync the IME policy, mark
    // dirty. No quit break: run() has already latched quit_requested_.
    if (layout_dirty_) {
      update_geometry();
      layout_dirty_ = false;
      dirty = true;
    }
    handle_event(*waiting);
    sync_text_input();
    if (waiting->type != sdl::Event_type::other)
      dirty = true;
    waiting = sdl::poll();
  }
  // The draw is UNCONDITIONAL (the header's contract): a card opened by
  // run()'s final quit-skipped iteration must get its frame here even
  // when nothing marks the frame dirty — the session-save side effect
  // must not be load-bearing.
  (void)service_timers();
  if (terminal_view_ != nullptr && terminal_view_->take_wake())
    dirty = true;
  if (terminal_view_ != nullptr && terminal_view_->take_exit()) {
    static_cast<void>(terminal_close());
    dirty = true;
  }
  (void)pump_idle(false);
  reap_dead_panels(); // the run() reap, mirrored on the test seam
  if (layout_dirty_) {
    update_geometry();
    layout_dirty_ = false;
  }
  draw();
}

bool App::load_file(const std::string &path) {
  // The active tab's progressive paste (and its queued input, the replay
  // of a big jump) is driven by the ACTIVE editor: switching away from it
  // would replay the old buffer's queued keys into the new one. Refuse
  // until it drains, like the single-document flow did. A cut job or a
  // save is no obstacle: each keeps writing its own buffer.
  if (refuse_if_streaming())
    return false;
  // A file already open in THIS pane switches to its tab; one open only in
  // another pane opens a second view here (stage 16: the same buffer may be
  // shown by several panes); otherwise the file opens in a NEW tab.
  if (const Tab *found = find_tab_by_path(path)) {
    Editor_pane *pane = focused_editor_pane();
    for (std::size_t i = 0; i < pane->tabs.size(); ++i) {
      if (pane->tabs[i]->id == found->id)
        return i == pane->active_tab || switch_tab(i);
    }
    // Not in this pane: add the existing buffer as a second view here.
    Tab *shared = find_tab_by_id(found->id);
    if (shared == nullptr)
      return false;
    pane->tabs.push_back(shared);
    // The outgoing active tab parks before the second view activates
    // (this direct activate_tab bypasses the switch_tab park).
    park_active_tab();
    activate_tab(pane->tabs.size() - 1);
    return true;
  }
  return open_tab(path);
}

bool App::read_for_open(const std::string &path, file::File_session &session,
                        std::string &content,
                        std::shared_ptr<const platform::Mapped_file> &mapped) {
  // Sweep once per process, on the first open: the sweep is a startup
  // cleanup, so re-scanning the whole temp dir on every open is pure
  // waste (a 100k-entry temp dir would tax every file open). A plain
  // static bool, no atomics: App is single-threaded, so read_for_open
  // never runs concurrently. The namespaces are disjoint, so the sweep's
  // position is not correctness-bearing — the unconditional own-pid skip
  // makes any call site safe. The latch lives here, not inside the sweep
  // itself, so the sweep stays re-runnable (the tests drive it directly).
  static bool swept = false;
  if (!swept) {
    swept = true;
    history::sweep_orphan_payloads();
  }
  file::recover_interrupted_save(path);
  std::error_code size_ec;
  const auto file_size = std::filesystem::file_size(path, size_ec);
  const bool stream_open = !size_ec && file_size >= stream_threshold_;
  // Map (streaming) or read (heap) BEFORE anything touches a live buffer: a
  // failure must leave it untouched. The heap read makes `session` adopt
  // the path; a streamed one adopts it in finish_buffer_swap.
  if (stream_open) {
    auto opened = platform::Mapped_file::open(path);
    if (!opened) {
      const std::string why = platform::message(opened.error());
      log_.warning("open failed: " + why);
      post_message(Severity::error, "Open failed — " + why);
      return false;
    }
    mapped = std::make_shared<const platform::Mapped_file>(std::move(*opened));
    return true;
  }
  auto loaded = session.load(path);
  if (!loaded) {
    const std::string why = file::message(loaded.error());
    log_.warning("open failed: " + why);
    post_message(Severity::error, "Open failed — " + why);
    return false;
  }
  content = std::move(*loaded);
  return true;
}

bool App::open_tab(const std::string &path) {
  std::string content;
  std::shared_ptr<const platform::Mapped_file> mapped;
  file::File_session session;
  if (!read_for_open(path, session, content, mapped))
    return false;

  // An untitled, clean active tab is a placeholder — the startup seed, or
  // the fresh one after closing the last tab: the file takes its place
  // instead of leaving an empty "Untitled" behind it. Otherwise the
  // outgoing tab keeps its place and the new tab becomes active BEFORE the
  // open flow runs: every accessor and hook in it resolves to the new
  // buffer. The scratch session carries the heap read's path adoption.
  const bool pane_empty = focused_editor_pane()->tabs.empty();
  const bool placeholder = !pane_empty && !tab().restored_placeholder &&
                           !tab().session.has_path() && !doc_dirty();
  if (!placeholder) {
    // An empty pane has no outgoing buffer to park: append straight in.
    if (!pane_empty) {
      park_active_tab();
      // The outgoing tab's parse survives the swap: switching back to this
      // tab resumes it instead of reparsing (finish_buffer_swap's close()
      // would otherwise discard it).
      syntax_.park(tab().id, tab().doc);
    }
    append_tab();
  }
  tab().session = std::move(session);
  finish_buffer_swap(path, std::move(content), std::move(mapped));
  // The opened hook fires only when a NEW tab was appended — a
  // placeholder-replacement (the startup seed) reuses the existing slot,
  // so nothing "opened" — and never while the session restore replays its
  // open pass (on_session_restored covers the batch; without the gate the
  // every-tab hooks would fire during startup, before any handler could
  // have registered). One policy body: note_tab_opened.
  if (!placeholder)
    note_tab_opened(Tab_origin::user_open, path);
  return true;
}

// Adopt `content` (heap) or `mapped` (streaming) as the ACTIVE tab's buffer
// and run the full open wiring.
void App::finish_buffer_swap(
    const std::string &path, std::string content,
    std::shared_ptr<const platform::Mapped_file> mapped) {
  Tab &t = tab();
  // Captured before open_mapped consumes the pointer: the journal decision
  // below depends on HOW the buffer opened, not on the (then empty) handle.
  const bool streamed = mapped != nullptr;
  drop_buffer_surfaces();
  // The bytes are about to be replaced wholesale, so even a latched
  // response that somehow survived the swaps in between can never answer
  // for the new body — the belt-and-braces reset (the latch normally only
  // ever exists on a background tab, and this runs for the active one).
  t.lsp_latch.reset();
  // The scroll position and the caches over the old bytes go with them.
  for (const auto &pane : editor_panes_) {
    pane->view->viewport().drop_all();
    // Only THIS tab's anchor dies with its bytes; the other tabs' saved
    // anchors must survive a buffer swap.
    pane->scroll_by_tab.erase(t.id);
  }
  t.scroll = {};
  t.editor.reset();
  // the old grammar must not parse the new content while set_text streams
  // its change events; the extension-selected grammar opens afterwards.
  // The swap is a dying buffer: its parse must not linger in the park cache
  // either (the same tab id will resume a stale tree of bytes that are no
  // longer on screen), so the entry goes with it.
  syntax_.close();
  syntax_.evict(t.id);
  invalidate_syntax_cache(t.id);
  // For a buffer being replaced this is the close side for the outgoing
  // body — the B1 lifecycle, before the bytes are replaced. A brand-new
  // tab's document was never opened, so the pair is a no-op there.
  close_document(t.doc);
  t.history_deferred_dir.clear();
  // The body rebinds to this tab BEFORE the bytes land (attach drops the
  // old buffer's anchor and wrap cache), so the change listener's
  // on_document_change sees the right buffer while set_text streams.
  rebind_editor_panes(/*force=*/true);

  if (mapped) {
    t.session.adopt(path);
    t.doc.open_mapped(std::move(mapped));
  } else {
    t.doc.set_text(content);
  }
  // The old document released its mapping with the buffer swap; a file an
  // earlier save renamed aside can now be removed (stale ones too).
  try_remove_aside();
  std::error_code stale_ec;
  std::filesystem::remove(path + ".otter-old", stale_ec);

  // The undo journal is keyed by the absolute path and anchored to the
  // file identity plus 4 MiB block hashes. A metadata match restores
  // without reading the file; otherwise the journal verifies the blocks
  // its replay touches. A streamed file with no journal yet keeps its RAM
  // journal and attaches it on the first save.
  const std::string undo_dir = history::undo_dir_for(path);
  std::optional<history::Error> history_error;
  bool anchor_discarded = false;
  bool weak_base = false;
  if (!undo_dir.empty()) {
    const bool has_journal = std::filesystem::exists(
        std::filesystem::path(undo_dir) / "manifest.json");
    if (streamed && !has_journal) {
      t.history_deferred_dir = undo_dir;
    } else {
      history::Anchor_witness witness;
      // A stat failure leaves an empty identity; the journal then relies
      // on its block hashes (or the strong hash for string anchors).
      if (auto meta = platform::file_metadata(path); meta)
        witness.meta = *meta;
      // The witness outlives this frame: it names the tab's document by
      // address, never through the active-tab accessor (the tab may be in
      // the background by the time a verification runs).
      document::Document *doc = &t.doc;
      witness.block_hash = [doc](std::uint64_t index,
                                 history::Block_digest &out) {
        return history::hash_document_block(*doc, index, out);
      };
      witness.strong_hash = [doc] { return history::document_hash(*doc); };
      if (auto opened = t.editor.open_history(undo_dir, witness); !opened) {
        history_error = opened.error();
      } else {
        anchor_discarded = t.editor.anchor_discarded();
        weak_base = t.editor.weak_base();
      }
    }
  }
  open_syntax_for(t);
  // The manager matches the extension itself and declines quietly when no
  // server is configured for this file type.
  lsp_.on_document_opened(t.doc, path);
  // The script engine opens the buffer under its identity: mode selection
  // by extension, `for` triggers, and the focused-document pointer the
  // otter.buffer sugar resolves through.
  if (script_) {
    script_->on_document_opened(t.doc, path);
    script_->set_focused_doc(&t.doc);
    // (B2) The open/load hooks (path argument), after the engine's own
    // open flow (mode selection, `for` triggers) — the task's order.
    static_cast<void>(emit_script_hook(*this, "on_open", path));
    static_cast<void>(emit_script_hook(*this, "on_load", path));
  }
  status_notice_.clear();
  history_error_noted_ = false; // a new buffer, a new journal
  note_history_error(history_error);
  if (!history_error) {
    if (anchor_discarded)
      post_message(Severity::warn,
                   "Disk file changed outside Otter — undo history reset");
    else if (weak_base)
      log_.warning(
          "undo history: weak base (identity differs, checked blocks match)");
  }
  // The buffer now names this file: watch it (the session adopted the path
  // on both the heap and the streaming open paths).
  watch_path(path);
  note_recent_file(path);
  update_title();
  layout_dirty_ = true;
  note_session_change();
}

// The ACTIVE buffer's transient surfaces. Dropped before a buffer swap and
// before a switch alike: they answer for the bytes that are leaving.
void App::drop_buffer_surfaces() {
  cancel_replace_all();
  cancel_search_nav();
  drop_search_results();
  search_highlights_dirty_ = true;
  // Requests for the old buffer may still be in flight; their responses are
  // judged per-tab by identity + revision (land_lsp_response) and cannot
  // reach the new document, so only the panels — which belong to the old
  // buffer too — reset here.
  close_lsp_panels();
  completion_request_ = 0;
  hover_request_ = 0;
  format_request_ = 0;
  code_action_request_ = 0;
  signature_request_ = 0;
  pending_scroll_ = 0.0f;
}

void App::open_syntax_for(Tab &t) {
  // One parse state: reopen for the buffer that is now visible (streamed
  // documents parse only a viewport window, so this stays cheap; heap
  // documents parse fully here). The close() disposes the OUTGOING buffer's
  // live parse on paths that never park it (buffer swap, the fresh-tab
  // rebind); a switch parked it in activate_tab already, so this is a no-op
  // there.
  // A live parse for this same tab is already the view state: closing and
  // re-parsing the whole buffer for zero visible change hitches the frame
  // (drag reorder/split drop lands here). finish_buffer_swap closes without
  // nulling syntax_tab_, so a swapped buffer still fails active() and
  // reopens for the streamed bytes.
  if (syntax_tab_ == &t && syntax_.active())
    return;
  syntax_.close();
  syntax_tab_ = &t;
  if (!t.session.has_path())
    return;
  const auto lang = syntax::language_for_path(t.session.path());
  if (lang.empty())
    return;
  // The tab's own park survives switches: resume it when the revision and
  // the language still match (tree, query, generation and span memoization
  // ride with the entry). A miss — a background edit bumped the revision,
  // the extension now selects another grammar, or nothing was parked —
  // falls through to the cold open below.
  if (syntax_.resume(t.id, t.doc, lang))
    return;
  if (auto opened = syntax_.open(lang, t.doc); !opened)
    log_.warning("syntax highlighting unavailable: " +
                 syntax::message(opened.error()));
}

Tab &App::append_tab() {
  tabs_.push_back(std::make_unique<Tab>());
  // The monotonic identity the veto ask's re-validation re-locates by
  // (see Tab::id — pointer identity breaks on allocator reuse).
  tabs_.back()->id = ++next_tab_id_;
  Tab *created = tabs_.back().get();
  // The first construction happens before any pane exists; the primary
  // pane adopts the initial registry entry when it is created.
  if (Editor_pane *pane = focused_editor_pane()) {
    pane->tabs.push_back(created);
    pane->active_tab = pane->tabs.size() - 1;
  }
  wire_tab(*created);
  return *created;
}

void App::park_active_tab() {
  // Every pane's anchor belongs to the outgoing tab. Tab::scroll mirrors
  // the FOCUSED pane's anchor (session doc §4): with panes open the
  // primary usually shows another buffer, and the v2/single-pane compat
  // consumers of Tab::scroll read this value back on the next activation.
  park_editor_panes();
  if (Editor_pane *pane = focused_editor_pane())
    tab().scroll = pane->view->scroll_anchor();
  tab().editor.end_typing_run();
}

// The surfaces that belong to the active buffer all move at once: the
// editor body rebinds (its scroll anchor comes with it), the single syntax
// parse reopens for the new buffer, the LSP/search/replace-all state of the
// outgoing buffer drops, the script focus follows.
void App::rebind_active_surfaces() {
  drop_buffer_surfaces();

  Tab &t = tab();
  rebind_editor_panes();
  open_syntax_for(t);
  if (script_)
    script_->set_focused_doc(&t.doc);
  status_notice_.clear();
  update_title();
  layout_dirty_ = true;
}

void App::activate_tab(std::size_t index) {
  Editor_pane *pane = focused_editor_pane();
  if (pane == nullptr || index >= pane->tabs.size())
    return;
  Tab *incoming = pane->tabs[index];
  // No early "same index" return: the close path removes the active entry
  // and its neighbour can land on the SAME numeric index, yet the pane's
  // attached buffer is the dead one — the rebind below is what re-attaches
  // the surfaces, so it must always run.
  // Park the OUTGOING tab's parse before the pane's active entry flips: the
  // cache keys by tab id, so read the still-current pane tab.
  if (Tab *outgoing = pane->tab(); outgoing != nullptr && outgoing != incoming)
    syntax_.park(outgoing->id, outgoing->doc);
  pane->active_tab = index;
  rebind_active_surfaces();
  static_cast<void>(resolve_external_change());
  // Strictly after resolve_external_change: a watcher reload already
  // bumped the revision by now, so the promotion judges the POST-resolve
  // state and a latched response predating the reload drops instead of
  // landing on the reloaded bytes.
  promote_lsp_landing(*incoming);
  note_session_change();
}

// An edit the ACTIVE editor streams frame by frame: a progressive paste,
// a history jump's replay, or the input queued behind a paste. All three
// are driven through tab().editor, so leaving the tab mid-stream would
// replay its queued keys into the next one.
bool App::active_streaming_edit() const {
  return tab().editor.paste_active() || tab().editor.history_replay_active() ||
         !paste_queue_.empty();
}

// The streaming-edit refusal of the open family (load_file, tab_new,
// tab_reopen), one wording for the one state. Each caller places the guard
// where its own flow needs it: tab_reopen before it consumes the reopen
// entry, tab_new never routes through load_file.
bool App::refuse_if_streaming() {
  if (!active_streaming_edit())
    return false;
  status_notice_ = kStreaming_open_notice;
  return true;
}

bool App::switch_tab(std::size_t index) {
  Editor_pane *pane = focused_editor_pane();
  if (pane == nullptr || index >= pane->tabs.size() ||
      index == pane->active_tab)
    return false;
  if (active_streaming_edit()) {
    status_notice_ = "Finishing the edit... switch again when it drains";
    return false;
  }
  park_active_tab();
  const std::size_t old_index = pane->active_tab;
  activate_tab(index);
  // The switched hook fires at the END of switch_tab only — never from
  // activate_tab, whose callers include the close path (a close that
  // activates a neighbour is a closure, not a switch) and the session
  // restore's activation remap. The args are the 0-based indices, per the
  // documented contract: a plugin re-switches with
  // otter.tab.switch_to(new_index), which speaks indices, not paths.
  static_cast<void>(
      emit_script_hook(*this, "on_tab_switched", old_index, index));
  return true;
}

// The live watcher policy, replayed for a tab that was in the background
// when the watcher fired: a dirty buffer keeps its edits and only says so;
// a clean one adopts the disk content silently and puts the caret back
// where it was when the position still exists.
bool App::resolve_external_change() {
  Tab &t = tab();
  if (t.external_change == Tab::External_change::none)
    return false;
  const Tab::External_change kind = t.external_change;
  t.external_change = Tab::External_change::none;
  if (announce_change(kind))
    return true;
  // The adopt re-reads the buffer in place; while an edit or the tab's own
  // save is busy the latch stays and the service tick resolves it.
  if (reload_blocked()) {
    t.external_change = kind;
    return false;
  }
  const std::string path = t.session.path();
  // A failed read keeps the buffer and said so once; nothing retries it.
  return !path.empty() && adopt_external_content(path);
}

// The last tab's teardown and tab_new share one shape: a fresh untitled
// tab takes over and every surface rebinds to it (append_tab alone leaves
// editor_view_ attached to the outgoing buffer). The user_new opened hook
// fires only AFTER the rebind: a handler must see THIS tab's focused
// doc/mode stack, not the outgoing tab's (docs/phase14-tabs.md). The
// policy body keeps the restore/refill suppression.
void App::open_fresh_tab(Tab_origin origin) {
  append_tab();
  rebind_active_surfaces();
  note_tab_opened(origin, std::string_view{});
}

// The one opened-hook policy (see open_fresh_tab/open_tab): the restore's
// replay is silent because on_session_restored covers the batch, and the
// startup seed / a last-close refill are not user activity. Only the user's
// explicit open/new reaches the hook.
void App::note_tab_opened(Tab_origin origin, std::string_view path) {
  if (restoring_session_ ||
      (origin != Tab_origin::user_open && origin != Tab_origin::user_new))
    return;
  static_cast<void>(
      emit_script_hook(*this, "on_tab_opened", std::string(path)));
}

bool App::close_tab(std::size_t index) {
  Editor_pane *pane = focused_editor_pane();
  if (pane == nullptr || index >= pane->tabs.size())
    return false;
  // Busy BEFORE dirty: the card must not offer Save on a tab whose cut job
  // or save has to finish anyway (the answer could land long after the
  // press — busy wins over the card), and a queued retry-save on the same
  // tab would otherwise turn a refused close into a confirmed one.
  if (close_blocked(index)) {
    status_notice_ = kBusy_close_notice;
    return false;
  }
  // The target's identity for the post-ask re-validation: the monotonic
  // tab id, captured BEFORE the ask. The ask runs Lua synchronously, so
  // nothing about the frame is trustworthy when it returns — and pointer
  // identity is unsound across an erase+append inside one ask (the fresh
  // untitled replacement can land at the recycled address, where a
  // pointer match would close the WRONG tab; the re-entrancy test caught
  // exactly that).
  const std::uint64_t target_id = pane->tabs[index]->id;
  const std::string closing_pane_id = pane->id;
  // The script veto sits AFTER busy so a veto can never mask a mechanical
  // refusal, and BEFORE the unsaved check/card so the user never answers a
  // close a script will refuse anyway. Card-confirmed closes do not pass
  // here again (they reach teardown_tab directly), so a veto can never
  // override a decision the user already made; teardown_tab must not fire
  // the ask either (a double ask would put the veto after the user's
  // answer).
  if (!tab_close_ask_active_) {
    tab_close_ask_active_ = true;
    // emit_script_hook answers TRUE on a boolean-false stop (the veto).
    const bool vetoed =
        emit_script_hook(*this, "on_before_tab_close", tab_path(index));
    tab_close_ask_active_ = false;
    if (vetoed) {
      status_notice_ = "A script blocked closing this tab";
      return false;
    }
    // Re-validate frame safety (the ask flag suppresses nested ASKS only):
    // the ask ran Lua, and a handler may have closed tabs through
    // otter.tab.close — THIS one (the nested close completed the whole
    // teardown while this frame still runs; continuing would operate on a
    // dead tab and tear it down twice) or a lower-indexed one (index now
    // names a different tab). Re-locate the target BY ID in this pane and
    // run every remaining step on the fresh index; if the id is gone, the
    // nested close already handled it.
    // The ask ran Lua: a handler may have closed THIS pane itself, which
    // would leave `pane` dangling — re-resolve by id before its tab list.
    Editor_pane *ask_pane = nullptr;
    for (const auto &candidate : editor_panes_)
      if (candidate->id == closing_pane_id)
        ask_pane = candidate.get();
    if (ask_pane == nullptr)
      return false; // the pane (and its tabs) closed inside the ask
    pane = ask_pane;
    std::optional<std::size_t> fresh;
    for (std::size_t i = 0; i < pane->tabs.size(); ++i)
      if (pane->tabs[i]->id == target_id)
        fresh = i;
    if (!fresh)
      return false;
    index = *fresh;
  }
  // The on_tab_closed re-entry latch (see tab_closing_): a handler closing
  // the already-closing tab inside the closed hook would recurse
  // teardown → hook → teardown forever. Refused quietly; a handler closing
  // a DIFFERENT tab still nests cleanly.
  if (tab_closing_ == pane->tabs[index])
    return false;
  Tab &t = *pane->tabs[index];
  if (unsaved(t)) {
    // An untitled dirty tab has no file to save onto (the card's Save would
    // have nothing to write; the save-as flow is a deliberate scope cut),
    // so it keeps the plain refusal.
    if (!t.session.has_path()) {
      status_notice_ = "Unsaved changes — save before closing the tab";
      return false;
    }
    open_close_confirm(t);
    return false;
  }
  return teardown_tab(target_id);
}

// The buffer-identity close side shared by finish_buffer_swap (a replaced
// buffer) and teardown_tab (a closed tab): the LSP session closes and every
// Lua-held doc object goes inert before the bytes are replaced or the tab's
// objects die.
void App::close_document(document::Document &doc) {
  lsp_.on_document_closed(doc);
  if (script_)
    script_->on_document_closed(doc);
}

// The teardown half of close_tab. The guards stay up in close_tab: the
// confirmed close (Save/Don't save) already validated busy/dirty when the
// card was built and re-checks at run time, and duplicating them here would
// silently re-route a confirmed Don't save back into the card. The
// recently-closed entry lands BEFORE the erase, while session.path() is
// still alive.
// The shared tab-destruction tail: watcher + reopen entry (gated), the
// buffer-identity close, the syntax window cache, the parked scroll anchors
// (tab ids are never reused, so a dead id's anchor is dead weight), the
// live parse when this tab owned it, and the registry erase. Every path
// that destroys a Tab funnels through here so a future per-tab resource
// cannot be missed in one copy.
void App::destroy_tab_entry(Tab &tab, bool record_recently_closed,
                            bool close_live_parse, bool remove_registry) {
  if (record_recently_closed && tab.session.has_path()) {
    const std::string key =
        watch_key(std::filesystem::path(tab.session.path()));
    if (!key.empty()) {
      recently_closed_.touch(key);
      unwatch_key(key);
    }
  }
  // The buffer-identity close (LSP didClose, Lua doc handles inert)
  // runs only when the LAST view of the buffer dies: a tab another
  // pane still shows keeps its open-document identity (hover,
  // goto-def, diagnostics and the Lua doc handles stay live for the
  // surviving pane).
  if (remove_registry)
    close_document(tab.doc);
  syntax_.evict(tab.id);
  invalidate_syntax_cache(tab.id);
  for (const auto &candidate : editor_panes_)
    candidate->scroll_by_tab.erase(tab.id);
  if (syntax_tab_ == &tab) {
    if (close_live_parse)
      syntax_.close();
    syntax_tab_ = nullptr;
  }
  if (remove_registry) {
    for (std::size_t i = 0; i < tabs_.size(); ++i)
      if (tabs_[i].get() == &tab) {
        tabs_.erase(tabs_.begin() + static_cast<std::ptrdiff_t>(i));
        break;
      }
  }
}
bool App::teardown_tab(std::uint64_t tab_id) {
  Tab *found = find_tab_by_id(tab_id);
  if (found == nullptr)
    return false;
  if (render_phase_) {
    status_notice_ = "Cannot close a tab while the frame is drawing";
    return false;
  }
  // The pane that owns this close: the focused one when it lists the tab,
  // otherwise the first pane that does (a card can answer after focus moved).
  Editor_pane *pane = nullptr;
  std::size_t index = 0;
  const auto locate = [&](Editor_pane *candidate) {
    if (candidate == nullptr)
      return false;
    for (std::size_t i = 0; i < candidate->tabs.size(); ++i)
      if (candidate->tabs[i]->id == tab_id) {
        pane = candidate;
        index = i;
        return true;
      }
    return false;
  };
  if (!locate(focused_editor_pane())) {
    for (const auto &candidate : editor_panes_)
      if (locate(candidate.get()))
        break;
  }
  if (pane == nullptr)
    return false;
  Tab &t = *found;
  // The dying tab's identity for the post-hook re-location (same shape as
  // close_tab's post-ask re-validation): the hook runs Lua while this tab
  // is still listed, so a handler can close a LOWER-indexed tab through
  // otter.tab.close and shift the erase index onto a neighbour (or past
  // the end). Id, not pointer — the erase+append in a nested teardown can
  // recycle the address (see Tab::id).
  const std::uint64_t dying_id = t.id;
  if (t.session.has_path()) {
    // The watch_key form doubles as the reopen entry: absolute +
    // lexically_normal is exactly what load_file accepts. RecencyLog's
    // dedupe is global — a re-close moves the path to the newest slot —
    // and it caps the list by itself; an empty key (unrepresentable path)
    // is not recorded, it never was openable text.
    const std::string key = watch_key(std::filesystem::path(t.session.path()));
    if (!key.empty())
      recently_closed_.touch(key);
    unwatch_key(key);
  }
  // The closed hook fires here — per the hook contract ("after the
  // confirmation, before the actual close") the tab is still listed and
  // its doc still answers, so a handler sees the full tab. Handlers that
  // close the dying tab again are refused by close_tab's tab_closing_
  // latch (same-tab re-entry would recurse teardown → hook → teardown).
  tab_closing_ = &t;
  const std::string teardown_pane_id = pane->id;
  static_cast<void>(emit_script_hook(*this, "on_tab_closed", tab_path(index)));
  tab_closing_ = nullptr;
  // Re-locate after the hook ran Lua (see dying_id): a handler may have
  // closed THIS pane (window_close), which would leave `pane` dangling.
  Editor_pane *hook_pane = nullptr;
  for (const auto &candidate : editor_panes_)
    if (candidate->id == teardown_pane_id)
      hook_pane = candidate.get();
  if (hook_pane == nullptr)
    return true; // the pane closed with its tabs; the teardown completed
  pane = hook_pane;
  std::optional<std::size_t> erase_at;
  for (std::size_t i = 0; i < pane->tabs.size(); ++i)
    if (pane->tabs[i]->id == dying_id)
      erase_at = i;
  if (!erase_at)
    return false;    // unreachable while the latch holds; refuse defensively
  index = *erase_at; // re-seated after the hook re-location (nested closes
                     // shift it)
  bool held_elsewhere = false;
  for (const auto &candidate : editor_panes_) {
    if (candidate.get() == pane)
      continue;
    for (Tab *tab : candidate->tabs)
      if (tab->id == dying_id)
        held_elsewhere = true;
  }
  // Buffer-identity teardown BEFORE the tab's objects die (see
  // close_document). held_elsewhere was computed above (the scan skips the
  // owner pane, hoisted out of the registry erase's reach); it only decides
  // the registry erase inside the helper.
  const bool was_active = index == pane->active_tab;
  destroy_tab_entry(t, /*record_recently_closed=*/false,
                    /*close_live_parse=*/was_active &&
                        pane == focused_editor_pane(),
                    /*remove_registry=*/!held_elsewhere);
  // A pane close removes the VIEW; the buffer survives while another pane
  // still shows it (stage 16: closing a tab belongs to the pane).
  pane->tabs.erase(pane->tabs.begin() + static_cast<std::ptrdiff_t>(index));
  if (pane->tabs.empty())
    pane->active_tab = 0;
  else if (index < pane->active_tab)
    --pane->active_tab;
  else if (was_active)
    pane->active_tab = std::min(index, pane->tabs.size() - 1);
  try_remove_aside();

  if (pane->tabs.empty()) {
    if (pane->view_slot == 0) {
      // The primary pane never empties and never closes (it anchors the
      // shell): a fresh untitled buffer takes over even while other panes
      // are open, so the pane always keeps a live tab to show.
      focus_manager_.set_focus(pane->id);
      open_fresh_tab(Tab_origin::refill);
      save_session();
      return true;
    }
    if (editor_panes_.size() > 1) {
      // Stage 16: a pane's last tab closes the pane.
      focus_manager_.set_focus(pane->id);
      close_focused_editor_pane();
      save_session();
      return true;
    }
    // The one pane never empties: a fresh untitled buffer takes over (a
    // refill, not a user open — the opened hook stays quiet).
    focus_manager_.set_focus(pane->id);
    open_fresh_tab(Tab_origin::refill);
  } else if (was_active && pane == focused_editor_pane()) {
    // The neighbour takes the keyboard (the closing index clamps to the
    // last tab).
    activate_tab(pane->active_tab);
  }
  if (tabs_.empty())
    open_fresh_tab(Tab_origin::refill);
  // A close writes the session immediately: no service tick runs between a
  // close and a crash, and the next launch would otherwise reopen the tab
  // the user just closed.
  save_session();
  // One closed hook for every close path: the direct seam, the card's
  // Don't save, and the card's Save (whose completion reaches here from
  // service_save). The hook itself fired above, before the tab's
  // resources died.
  return true;
}

// The dirty close's decision card. Modal (open_action_popup forces it): Esc
// and C-g decline through the popup layer's `no` (unset here = cancel), the
// declared keys s/d/c answer their rows, digits 1..3 pick slots. The card's
// actions outlive close_tab's stack frame, and pointer identity is unsound
// across an erase+append (a recycled address can land on a later tab), so
// the actions capture the tab's monotonic id BEFORE the popup opens and
// relocate by it at answer time. A fresh card also resets the tab's pending
// close-after-save intent: the user is making a new decision, which
// supersedes whatever a previous failed close-save still had pending.
void App::open_close_confirm(Tab &t) {
  t.close_after_save = false;
  const std::uint64_t owner_id = t.id;
  Popup_action save_row("Save",
                        [this, owner_id] { close_confirm_save(owner_id); });
  save_row.key = "s";
  Popup_action discard_row(
      "Don't save", [this, owner_id] { close_confirm_discard(owner_id); });
  discard_row.key = "d";
  Popup_action cancel_row("Cancel", [] {});
  cancel_row.key = "c";
  open_action_popup(
      "Close tab", t.session.path() + " has unsaved changes",
      {std::move(save_row), std::move(discard_row), std::move(cancel_row)},
      Severity::warn);
}

// The shared activate-before-save validation of the two actions that start
// a save outside save_file (the retry card and the close card's Save
// answer). Guards ordered so a refusal never changes the active tab: busy
// and the save slot first, only then the switch. The streaming check is
// the predicate close_tab applied before the card — the modal card makes
// it unreachable today, kept as the cheap invariant since callbacks bypass
// close_tab's guards.
bool App::activate_for_save(std::size_t index) {
  if (tab_busy(index) || save_) {
    status_notice_ = kSaving_in_progress_notice;
    return false;
  }
  if (index == active_tab_index() && active_streaming_edit()) {
    status_notice_ = "Finishing the edit... save again when it drains";
    return false;
  }
  if (index != active_tab_index() && !switch_tab(index))
    return false; // refused: switch_tab already said why
  return true;
}

// The Save/Don't-save card can be answered after the focus moved, so its
// two actions resolve the owner BY TAB ID (the index-based helpers above
// address the focused pane's list — the wrong list once focus changed).
bool App::activate_for_save_by_id(std::uint64_t tab_id) {
  Tab *t = find_tab_by_id(tab_id);
  Editor_pane *owner = pane_for_tab(tab_id);
  if (t == nullptr || owner == nullptr)
    return false;
  if (t->editor.has_pending_edit_job() || save_ || save_in_flight_for(*t)) {
    status_notice_ = kSaving_in_progress_notice;
    return false;
  }
  std::size_t index = 0;
  for (std::size_t i = 0; i < owner->tabs.size(); ++i)
    if (owner->tabs[i]->id == tab_id)
      index = i;
  if (owner == focused_editor_pane() && index == owner->active_tab &&
      active_streaming_edit()) {
    status_notice_ = "Finishing the edit... save again when it drains";
    return false;
  }
  if (owner != focused_editor_pane())
    focus_manager_.set_focus(owner->id);
  if (owner->active_tab != index && !switch_tab(index))
    return false; // refused: switch_tab already said why
  return true;
}

// The card's Save answer (the confirmed intent rides ON the tab —
// close_after_save — and service_save consumes it once the outcome is
// known; activate_for_save_by_id may switch tabs and run user Lua, so the
// owner is re-located by its id after the switch).
void App::close_confirm_save(std::uint64_t owner_id) {
  if (!activate_for_save_by_id(owner_id))
    return; // gone or refused: the card answer is inert
  // activate_for_save may switch tabs, and switch_tab runs on_tab_switched
  // (user Lua), which can close the owner: re-locate it by its monotonic id
  // before touching it again.
  const auto current = index_of_tab(owner_id);
  if (!current)
    return;
  // Copy the path: start_save's on_before_save veto is user Lua too and can
  // tear the owner down, so the string must not alias the tab.
  const std::string path = tabs_[*current]->session.path();
  tabs_[*current]->close_after_save = true;
  if (!start_save(path, /*save_as=*/false)) {
    // The on_before_save veto posted its own notice; the tab stays and the
    // pending close intent goes with the refused save (re-located for the
    // same hook reason).
    if (const auto still = index_of_tab(owner_id))
      tabs_[*still]->close_after_save = false;
  }
}

// Don't save: close now, without touching the journal (the tab's editor and
// its undo history die with it). The busy re-check is the one reachable
// race — a queued-ahead retry-save card answered while ours waited promotes
// this card onto a tab that just gained an in-flight save.
void App::close_confirm_discard(std::uint64_t owner_id) {
  // The busy gate is id-based: a card answered after the focus moved must
  // check the OWNER tab, not whichever tab the focused pane lists at that
  // (pane-relative) index.
  if (close_blocked_by_id(owner_id)) {
    status_notice_ = kBusy_close_notice;
    return;
  }
  static_cast<void>(teardown_tab(owner_id));
}

bool App::close_blocked_by_id(std::uint64_t tab_id) const {
  const Tab *t = find_tab_by_id(tab_id);
  if (t == nullptr)
    return false;
  if (t->editor.has_pending_edit_job() || save_in_flight_for(*t))
    return true;
  // The streaming gate only applies to the buffer the FOCUSED pane shows:
  // a streaming paste drives the active view's surfaces; a background
  // pane's copy of the buffer has no stream to drain.
  const Editor_pane *focused = focused_editor_pane();
  if (focused != nullptr && focused->tab() != nullptr &&
      focused->tab()->id == tab_id)
    return active_streaming_edit();
  return false;
}

// -- tab commands (stage 14 F2): the layer the keys and M-x run ------------

void App::tab_next() {
  const std::size_t count = focused_editor_pane()->tabs.size();
  if (count == 0)
    return;
  static_cast<void>(
      switch_tab((focused_editor_pane()->active_tab + 1) % count));
}

void App::tab_prev() {
  const std::size_t count = focused_editor_pane()->tabs.size();
  if (count == 0)
    return;
  static_cast<void>(
      switch_tab((focused_editor_pane()->active_tab + count - 1) % count));
}

bool App::tab_new() {
  if (refuse_if_streaming())
    return false;
  park_active_tab();
  // A fresh untitled tab "opened" too (open_fresh_tab fires the hook for
  // user_new, after the surfaces rebind, with the empty path the bindings
  // and the label slot already use as the untitled spelling).
  open_fresh_tab(Tab_origin::user_new);
  return true;
}

void App::tab_close() {
  static_cast<void>(close_tab(focused_editor_pane()->active_tab));
}

bool App::tab_reopen() {
  // Refuse BEFORE popping: a refused open keeps its entry so the next
  // reopen can try again once the streaming edit drained.
  if (refuse_if_streaming())
    return false;
  // Entry always consumed — a missing file posts "Open failed — why", an
  // already-open one switches (load_file), and repeated reopen walks back
  // through the list.
  const std::optional<std::string> key = recently_closed_.pop_newest();
  if (!key)
    return false; // nothing to reopen: silent, like an empty history
  return load_file(*key);
}

bool App::any_tab_dirty() const {
  for (const auto &t : tabs_)
    if (unsaved(*t))
      return true;
  return false;
}

bool App::any_history_broken() const {
  for (const auto &t : tabs_)
    if (t->editor.history_write_failed() || t->editor.history_degraded())
      return true;
  return false;
}

const document::Document &App::tab_document(std::size_t index) const {
  return focused_editor_pane()->tabs.at(index)->doc;
}

document::Document &App::tab_document_mutable(std::size_t index) {
  return focused_editor_pane()->tabs.at(index)->doc;
}

bool App::tab_dirty(std::size_t index) const {
  return unsaved(*focused_editor_pane()->tabs.at(index));
}

bool App::tab_busy(std::size_t index) const {
  const Tab &t = *focused_editor_pane()->tabs.at(index);
  return t.editor.has_pending_edit_job() || save_in_flight_for(t);
}

std::string App::tab_path(std::size_t index) const {
  const Tab &t = *focused_editor_pane()->tabs.at(index);
  return t.session.has_path() ? t.session.path() : std::string{};
}

std::pair<std::size_t, std::size_t> App::tab_cursor(std::size_t index) const {
  // 1-based for the Lua info rows (the doc methods count from 0, but the
  // info surface spells caret positions 1-based like the status bar).
  const Editor_pane *pane = focused_editor_pane();
  const Tab &t = *pane->tabs.at(index);
  const editor::Cursor &caret = t.editor.cursor(pane->view_slot);
  return {caret.line(t.doc) + 1, caret.char_col(t.doc) + 1};
}

// -- tab bar (stage 14 F3): the strip's data and the status segment --------

std::string App::tab_display_name(std::size_t index) const {
  // The session owns the naming rules (both separators, Windows
  // non-representable names, "Untitled"); this method is a thin test seam
  // over it. A bad index throws, same contract as tab_document.
  return focused_editor_pane()->tabs.at(index)->session.display_name();
}

std::string App::tab_status_text() const {
  // The status bar's passive segment: "<name>[ •] <i+1>/<n>", 1-based, the
  // bullet marking unsaved bytes. Pane-relative (the focused pane's list).
  const std::size_t index = active_tab_index();
  return tab_display_name(index) + (tab_dirty(index) ? " • " : " ") +
         std::to_string(index + 1) + "/" + std::to_string(tab_count());
}

std::vector<ui::Tab_bar_item> App::tab_bar_items() const {
  return tab_bar_items(*focused_editor_pane());
}

std::vector<ui::Tab_bar_item>
App::tab_bar_items(const Editor_pane &pane) const {
  // Snapshot the iteration bound at loop start: the per-tab ask runs Lua
  // (up to the frame budget each), and a handler may open/close tabs
  // mid-loop — a re-read size could shrink under the loop (an index past
  // the live size is UB), and a shifted list would silently retarget the
  // item at a different tab. The live size is re-checked per iteration.
  const std::size_t count = pane.tabs.size();
  std::vector<ui::Tab_bar_item> items;
  items.reserve(count);
  // No-slot fast path: one name-only registry scan per rebuild — the
  // common case (nothing registered tabbar.render) costs zero Lua work
  // per frame.
  const bool ask_labels =
      script_ != nullptr && script_->has_slot("tabbar.render");
  const bool focused_pane = &pane == focused_editor_pane();
  // One focused-mode-stack copy per rebuild, not per tab.
  const std::vector<std::string> mode_stack =
      ask_labels ? script_->focused_mode_stack() : std::vector<std::string>{};
  // One frame-wide memory-guard scope for the whole ask loop.
  if (ask_labels)
    script_->memory_guard().begin_frame(script::MemoryGuard::kTabBarTimeout);
  for (std::size_t i = 0; i < count; ++i) {
    if (i >= pane.tabs.size())
      break;
    const Tab &t = *pane.tabs[i];
    ui::Tab_bar_item item;
    item.name = t.session.display_name();
    item.modified = unsaved(t);
    item.active = i == pane.active_tab;
    // tabbar.render replaces the per-tab LABEL TEXT only. The slot's
    // material reads the FOCUSED pane's list, so only that pane asks; a
    // secondary pane keeps its built-in titles rather than risk a label
    // from another list.
    if (ask_labels && focused_pane && i < ui::kTabMaxVisible &&
        !script_->memory_guard().frame_exhausted())
      label_for(i, item, mode_stack);
    item.width = backend_->measure_text(item.name);
    items.push_back(std::move(item));
  }
  if (ask_labels)
    script_->memory_guard().end_frame();
  return items;
}

// The one tab-strip row (spec §5.2/§7): built fresh from tabs_ at every
// use and feeding BOTH surfaces — the Lua info rows (the binder converts
// it into the table) and the tabbar.render ask's tab_info — so the two
// shapes cannot drift. The label ask's material is the list row itself.
script::Tabbar_material App::tabbar_material(std::size_t index) const {
  script::Tabbar_material row;
  row.index = index;
  row.path = tab_path(index);
  row.name = tab_display_name(index);
  row.modified = tab_dirty(index);
  row.language = std::string(syntax::language_for_path(row.path));
  const auto [line, col] = tab_cursor(index);
  row.cursor_line = line;
  row.cursor_col = col;
  row.is_active = index == active_tab_index();
  row.is_untitled = row.path.empty();
  return row;
}

// One tabbar.render ask, flattened out of tab_bar_items' loop: builds the
// 9-field row via tabbar_material and replaces item.name ONLY on a
// non-empty answer (the caller re-measures the width from the final
// text). The caller owns the slot check, the frame budget scope and the
// live-size re-check — label_for assumes all three.
void App::label_for(std::size_t index, ui::Tab_bar_item &item,
                    const std::vector<std::string> &mode_stack) const {
  script::Tabbar_material material = tabbar_material(index);
  if (std::string label = script_->tabbar_text(material, mode_stack);
      !label.empty())
    item.name = std::move(label);
}

// -- filetree.render asks (the file tree's draw-time name slot) -------------

// The three closures File_tree_view arms per render pass, mirroring
// tab_bar_items' shape one bar over. begin is the no-slot fast path: one
// name-only registry scan per pass — zero Lua work and zero allocations
// when nothing registered filetree.render — then ONE frame-wide budget
// scope for the whole pass (one 20 ms stall per pass, not one per row)
// and one focused-mode-stack copy hoisted for the closures (tab_bar_items'
// stack is a local; the closures cannot share locals). end closes the
// scope. decorate asks one row; a non-empty answer replaces the row's
// name text and the view re-fits the truncation from the final text.
// Mid-pass tree mutations are the view's own generation check (the view
// owns the snapshot; the pass stops reading the invalidated cache).
bool App::filetree_asks_begin() {
  filetree_asks_live_ =
      script_ != nullptr && script_->has_slot("filetree.render");
  if (!filetree_asks_live_)
    return false;
  filetree_mode_stack_ = script_->focused_mode_stack();
  script_->memory_guard().begin_frame(script::MemoryGuard::kFileTreeTimeout);
  return true;
}

void App::filetree_asks_end() {
  if (!filetree_asks_live_)
    return;
  filetree_asks_live_ = false;
  script_->memory_guard().end_frame();
}

std::optional<std::string> App::filetree_decorate(const ui::Filetree_row &row) {
  // The frame budget spent: the remaining rows keep their built-in names.
  if (!filetree_asks_live_ || script_ == nullptr ||
      script_->memory_guard().frame_exhausted())
    return std::nullopt;
  // The view's row arrives as-is: field-identical to what the engine
  // turns into the Lua table, so no per-row material copy.
  std::string answer = script_->filetree_text(row, filetree_mode_stack_);
  if (answer.empty())
    return std::nullopt;
  return answer;
}

// One installer for the two File_tree_view construction sites (the
// sidebar in the constructor and otter.panel.create's instance): the
// both-sites rule is structural, a third site cannot forget the asks.
void App::install_filetree_asks(ui::File_tree_view &view) {
  view.set_ask_begin([this] { return filetree_asks_begin(); });
  view.set_ask_end([this] { filetree_asks_end(); });
  view.set_decorate(
      [this](const ui::Filetree_row &row) { return filetree_decorate(row); });
}

ui::Tab_bar_geometry App::tab_bar_geometry(const Editor_pane &pane) const {
  return ui::compute_tab_bar(pane.container->rect(), tab_bar_items(pane));
}

ui::Rect App::editor_body_rect(const Editor_pane &pane) const {
  // The strip takes layout space at the panel's top; min() keeps a panel
  // shorter than the strip from yielding a negative body height.
  const ui::Rect &panel = pane.container->rect();
  const float strip = std::min(panel.h, ui::kTabBarHeight);
  return ui::Rect{panel.x, panel.y + strip, panel.w, panel.h - strip};
}

// quit_forget quits NOW, so a dirty background tab must not be dropped
// silently: its unsaved history is discarded explicitly, exactly like the
// active tab's.
void App::discard_all_unsaved() {
  for (const auto &t : tabs_) {
    if (auto discarded = t->editor.discard_unsaved_history(); !discarded)
      log_.warning("quit_forget: " + history::message(discarded.error()));
  }
}

bool App::open_path(const std::filesystem::path &path) {
  // path::string() can throw std::system_error on Windows when the native
  // path is not representable in the narrow encoding; the tree model's
  // to_name() guards the same conversion, so fail into a notice instead of
  // letting an exception escape the event loop.
  std::string name;
  try {
    name = path.string();
  } catch (const std::system_error &) {
    show_status_notice("Cannot open file: unrepresentable path");
    return false;
  }
  if (!load_file(name))
    return false;
  // A tree CLICK opens the file but keeps the tree focused (the user is
  // browsing; the next click or wheel must stay in the panel). Every other
  // activation path (fuzzy, file ops, open_recent) hands the keyboard back.
  if (!tree_click_open_) {
    if (Editor_pane *editor = focused_editor_pane())
      focus_manager_.set_focus(editor->container->id());
  }
  return true;
}

void App::save_file() {
  if (tab().editor.has_pending_edit_job()) {
    status_notice_ = "Cutting... save when it finishes";
    return;
  }
  if (save_) {
    status_notice_ = kSaving_in_progress_notice;
    return;
  }
  if (!tab().session.has_path()) {
    // nothing to save over yet: route through save-as
    dialog_intent_ = Dialog_intent::save_as;
    dialog_.show_save(*window_);
    return;
  }
  start_save(tab().session.path(), /*save_as=*/false);
}

void App::save_file_as(const std::string &path) {
  if (tab().editor.has_pending_edit_job()) {
    status_notice_ = "Cutting... save when it finishes";
    return;
  }
  if (save_) {
    status_notice_ = kSaving_in_progress_notice;
    return;
  }
  start_save(path, /*save_as=*/true);
}

// -- open-document watching -------------------------------------------------

void App::watch_path(const std::string &path) {
  // Lazily create the backend on the first successful open. Null means the
  // platform has no watcher: the editor behaves exactly as before.
  if (!watcher_) {
    watcher_ = file::File_watcher::create();
    if (!watcher_)
      return;
  }
  // An unreadable parent is not an error worth a UI: the file simply goes
  // unwatched. watch_file is idempotent for an already-registered path.
  const std::string key = watch_key(std::filesystem::path(path));
  if (!key.empty())
    static_cast<void>(watcher_->watch_file(key));
}

std::string App::watched_path() const {
  const Tab &active = tab();
  if (watcher_ == nullptr || !active.session.has_path())
    return {};
  const std::string key =
      watch_key(std::filesystem::path(active.session.path()));
  return key.empty() || !watcher_->watching(key) ? std::string{} : key;
}

void App::unwatch_key(const std::string &key) {
  if (key.empty())
    return;
  if (watcher_)
    watcher_->unwatch(key); // a no-op for an unregistered path
  pending_watch_.erase(key);
}

void App::rewatch_path(const std::string &old_path,
                       const std::string &new_path) {
  // A save-as or a rename moves the registration: the old name's queued
  // events would name a file the buffer no longer is.
  if (!old_path.empty())
    unwatch_key(watch_key(std::filesystem::path(old_path)));
  watch_path(new_path);
}

void App::forget_path(Tab &t) {
  // The buffer (and its undo history) stays; only the name and the
  // registration go, so a later save asks for a name instead of
  // recreating the deleted file.
  if (t.session.has_path())
    unwatch_key(watch_key(std::filesystem::path(t.session.path())));
  t.session.adopt("");
  // The tab's session row lost its path: the throttled session write must
  // know (the row will now serialize as untitled).
  note_session_change();
}

void App::note_save_for_watch(const std::string &path, std::uint64_t now_ms) {
  last_save_path_ = watch_key(std::filesystem::path(path));
  last_save_ms_ = now_ms;
}

void App::handle_watch_event(const file::Watch_event &event,
                             std::uint64_t now_ms) {
  const std::string key = watch_key(event.path);
  // Tree watches route first: an event for a watched dir (the dir itself)
  // or for an entry inside one collapses to "refresh this dir" through the
  // same 150 ms trailing debounce. The event still falls through to the tab
  // path below — the same path can be an open document at once, and the
  // tree refresh must not swallow the tab's copy.
  if (!key.empty()) {
    if (tree_watched_.contains(key)) {
      const bool gone = event.kind == file::Watch_kind::deleted ||
                        event.kind == file::Watch_kind::renamed;
      // The dir_deleted flag is sticky across the debounce window: a
      // delete followed by a re-create must still re-list the parent.
      Tree_pending_refresh &pending = tree_pending_[key];
      pending.due_ms = now_ms + kWatchDebounceMs;
      pending.dir_deleted |= gone;
    } else {
      const std::string parent = watch_key(event.path.parent_path());
      if (!parent.empty() && tree_watched_.contains(parent)) {
        // Bump the due time only: dir_deleted is sticky across the window,
        // and a child event must not clear a delete that landed earlier in
        // the same debounce span.
        Tree_pending_refresh &pending = tree_pending_[parent];
        pending.due_ms = now_ms + kWatchDebounceMs;
      }
    }
  }
  // Every open tab's file is watched in this detail; an event for a path
  // nothing registered is stale (a closed tab, a retarget).
  if (key.empty() || watcher_ == nullptr || !watcher_->watching(key))
    return;
  // Our own save's temp+rename shows up as an event for the target. Ignore
  // events for the saved path inside the suppression window (a save that
  // finishes just before the event drains is still covered).
  if (!last_save_path_.empty() && key == last_save_path_ &&
      now_ms >= last_save_ms_ && now_ms - last_save_ms_ < kWatchSelfWriteMs)
    return;
  // Trailing debounce: the latest event for a path supersedes any older
  // one, so a temp+rename save (or modify-then-delete) reports its final
  // state exactly once.
  pending_watch_[key] = Pending_watch_event{event, now_ms + kWatchDebounceMs};
}

// One debounce table's due entries: the (due_ms, key) pairs due at or
// before `now_ms`, due time first. The tab path applies oldest-first (the
// earliest event's state decides what the user sees); the tree path is
// order-insensitive but shares the shape.
template <typename Pending>
static std::vector<std::pair<std::uint64_t, std::string>>
drain_due(const Pending &pending, std::uint64_t now_ms) {
  std::vector<std::pair<std::uint64_t, std::string>> due;
  for (const auto &[key, entry] : pending)
    if (entry.due_ms <= now_ms)
      due.emplace_back(entry.due_ms, key);
  std::sort(due.begin(), due.end());
  return due;
}

bool App::watch_events_due(std::uint64_t now_ms) {
  bool dirty = false;

  // Tree refreshes drain first: the same batch can carry a child event
  // that both a watched dir and an open tab care about, and the tree
  // should re-list before the tab policy decides on notices.
  for (const auto &[due_ms, key] : drain_due(tree_pending_, now_ms)) {
    const auto it = tree_pending_.find(key);
    if (it == tree_pending_.end())
      continue;
    const bool dir_deleted = it->second.dir_deleted;
    tree_pending_.erase(it);
    if (apply_tree_watch(key, dir_deleted, now_ms))
      dirty = true;
  }

  // Apply in due order across every watched path.
  for (const auto &[due_ms, key] : drain_due(pending_watch_, now_ms)) {
    const auto it = pending_watch_.find(key);
    if (it == pending_watch_.end())
      continue;
    const file::Watch_event event = it->second.event;
    pending_watch_.erase(it);
    if (apply_watch_event(event))
      dirty = true;
  }
  return dirty;
}

// A clean buffer adopts the disk content silently and restores the SAVED
// BYTE (clamped to the new length): the caret is byte-authority, so the
// absolute position survives whenever the bytes above it did — the session
// pass-2 pattern, replayed when a background tab with a latched change is
// switched to. False keeps the buffer (the reload already set the notice).
bool App::adopt_external_content(const std::string &path) {
  Tab &t = tab();
  const std::size_t saved_byte = t.editor.cursor().byte();
  std::string content;
  std::shared_ptr<const platform::Mapped_file> mapped;
  if (!read_for_open(path, t.session, content, mapped))
    return false;
  finish_buffer_swap(path, std::move(content), std::move(mapped));
  t.editor.select_range(saved_byte, saved_byte);
  if (Editor_pane *focused = focused_editor_pane())
    if (Tab *focused_tab = focused->tab())
      focused->view->viewport().ensure_cursor_visible(
          focused_tab->editor.cursor().line(focused_tab->doc));
  return true;
}

bool App::apply_watch_event(const file::Watch_event &event) {
  const std::string key = watch_key(event.path);
  // A closed tab or a retarget since queueing makes the event stale.
  if (key.empty() || watcher_ == nullptr || !watcher_->watching(key))
    return false;
  Tab *const owner = find_tab_by_key(key);
  if (owner == nullptr)
    return false;
  switch (event.kind) {
  case file::Watch_kind::created:
  case file::Watch_kind::renamed:
    return false; // open-document watching ignores these for now
  case file::Watch_kind::deleted:
    forget_path(*owner);
    if (owner != &tab()) {
      // The notice waits for the switch-in; the path is already gone.
      owner->external_change = Tab::External_change::deleted;
      return false;
    }
    update_title();
    return announce_change(Tab::External_change::deleted);
  case file::Watch_kind::modified:
    break;
  }
  if (owner != &tab()) {
    // A background tab only latches: prompts and the silent adopt are the
    // active tab's, so the switch-in path resolves it then.
    owner->external_change = Tab::External_change::modified;
    return false;
  }
  // The tab's own save is writing: its events are expected (the self-write
  // window covers the ones that follow). Another tab's save does not
  // concern this file.
  if (save_in_flight_for(*owner))
    return false;
  if (announce_change(Tab::External_change::modified))
    return true;
  // A clean buffer adopts the disk content silently; while an edit job or
  // a streaming edit works on it the change latches for the service tick.
  if (reload_blocked()) {
    owner->external_change = Tab::External_change::modified;
    return false;
  }
  const std::string path =
      path_string(event.path).value_or(owner->session.path());
  return adopt_external_content(path);
}

// -- tree watching ----------------------------------------------------------

void App::sync_tree_watches() {
  // The generation gate first: only a tree mutation since the last
  // reconcile can have changed the wanted set, so the per-frame call is
  // otherwise a no-op — and an App that never roots a tree never pays for
  // a watcher backend at all.
  const std::uint64_t generation = file_tree_.generation();
  if (generation == tree_watch_generation_)
    return;
  tree_watch_generation_ = generation;
  // The wanted list, pre-order: the root first, then the visible
  // expanded dirs — the same derivation apply_tree_watch's
  // watched_tree_node uses (the root qualifies even though visible()
  // excludes it). Empty keys (unrepresentable names) are skipped: the
  // reconcile maps keys, not nodes.
  std::vector<std::string> wanted;
  if (const file::TreeNode *root = file_tree_.root_node()) {
    const std::string root_key = watch_key(root->path);
    if (!root_key.empty())
      wanted.push_back(root_key);
  }
  for (const file::TreeNode *node : file_tree_.visible())
    if (node->is_dir && node->expanded) {
      const std::string key = watch_key(node->path);
      if (!key.empty())
        wanted.push_back(key);
    }
  // Nothing to watch: an App that never rooted a tree (or has every dir
  // collapsed) never pays for a watcher backend.
  if (wanted.empty())
    return;
  // Tree watching is independent of open documents: the backend is created
  // on the first reconcile with something to watch — the same lazy
  // construction watch_path uses — so browse-only sessions watch their
  // expanded dirs too. A failed create leaves the generation consumed, so
  // the per-frame call does not retry the construction in a loop.
  if (!watcher_) {
    watcher_ = file::File_watcher::create();
    if (!watcher_)
      return;
  }
  const std::set<std::string> wanted_keys(wanted.begin(), wanted.end());
  const std::uint64_t now = history::now_ms();
  const Tree_watch_diff diff =
      tree_watch_reconcile(std::move(wanted), tree_watched_, tree_touch_stamps_,
                           now, kMaxTreeWatchDirs);
  for (const std::string &key : diff.evict) {
    watcher_->unwatch(key);
    tree_watched_.erase(key);
  }
  for (const std::string &key : diff.add) {
    // A failed registration stays unregistered and unstamped; the next
    // generation bump reconciles again. No notice: a vanished directory is
    // the reconcile's normal degrade, like the one-shot degraded() latch.
    if (watcher_->watch_dir(key)) {
      tree_watched_.insert(key);
      tree_touch_stamps_[key] = now;
    }
  }
  // Prune the stamps of keys that left the wanted set (collapsed, rooted
  // away). A cap eviction is NOT a prune: the evicted dir keeps its stamp,
  // so it stays ranked old instead of rotating back in as "touched now".
  for (auto it = tree_touch_stamps_.begin(); it != tree_touch_stamps_.end();) {
    if (!wanted_keys.contains(it->first))
      it = tree_touch_stamps_.erase(it);
    else
      ++it;
  }
}

App::Tree_watch_diff
App::tree_watch_reconcile(std::vector<std::string> wanted,
                          const std::set<std::string> &registered,
                          const std::map<std::string, std::uint64_t> &stamps,
                          std::uint64_t now, std::size_t cap) {
  Tree_watch_diff out;
  // A dir not yet stamped (just expanded) ranks as touched now, so the
  // newest expansions win the cap; ties fall back to the traversal order,
  // which puts the root — and every ancestor — ahead of its descendants.
  auto rank = [&](const std::string &key) {
    const auto it = stamps.find(key);
    return it == stamps.end() ? now : it->second;
  };
  // The root — always wanted[0] by the caller's contract — is PINNED: it
  // never competes for the cap, so the always-watching root can never be
  // the first cap casualty.
  std::size_t pinned = 0;
  std::set<std::string> kept_keys;
  if (!wanted.empty()) {
    kept_keys.insert(wanted.front());
    pinned = 1;
  }
  std::vector<std::size_t> order(wanted.size() - pinned);
  for (std::size_t i = 0; i < order.size(); ++i)
    order[i] = i + pinned;
  std::stable_sort(order.begin(), order.end(),
                   [&](std::size_t a, std::size_t b) {
                     return rank(wanted[a]) > rank(wanted[b]);
                   });
  // kept_count bounds the NON-ROOT keeps: the pinned head rides outside
  // the cap, so kMaxTreeWatchDirs bounds expanded dirs beyond the root.
  const std::size_t kept_count = std::min(cap, order.size());
  for (std::size_t i = 0; i < kept_count; ++i)
    kept_keys.insert(wanted[order[i]]);
  // add: kept but not (yet) registered — a new expansion, or a dir whose
  // earlier registration died (self-deleted). evict: registered but no
  // longer kept — collapsed, rooted away, or pushed out by the cap.
  for (const std::string &key : wanted)
    if (kept_keys.contains(key) && !registered.contains(key))
      out.add.push_back(key);
  for (const std::string &key : registered)
    if (!kept_keys.contains(key))
      out.evict.push_back(key);
  return out;
}

bool App::apply_tree_watch(const std::string &key, bool dir_deleted,
                           std::uint64_t now_ms) {
  // A root swap or an unwatch since queueing: the event is stale.
  // tree_watched_ is the registration record; a watching(key) re-check
  // would only re-ask the watcher what the set already knows.
  if (watcher_ == nullptr || !tree_watched_.contains(key))
    return false;
  if (dir_deleted) {
    // The watched directory itself vanished (deleted or renamed aside):
    // the watch is dead, and the parent's listing must re-read to show the
    // removal.
    watcher_->unwatch(key);
    tree_watched_.erase(key);
    const std::string parent_key =
        watch_key(std::filesystem::path(key).parent_path());
    if (!parent_key.empty() && tree_watched_.contains(parent_key) &&
        watched_tree_node(parent_key) != nullptr) {
      tree_pending_[parent_key] = {now_ms + kWatchDebounceMs, false};
      return true;
    }
    // Nothing watches the parent (cap-evicted, or the watched dir was the
    // root itself): a full refresh re-lists the removal.
    file_tree_.refresh();
    return true;
  }
  // A child event: the node must still be a materialized expanded
  // directory — a collapse (or a rebuild that dropped it) between event
  // and apply wins; sync_tree_watches already unwatched it on the
  // collapse's own generation bump.
  if (watched_tree_node(key) == nullptr)
    return false;
  file_tree_.refresh_node(std::filesystem::path(key));
  return true;
}

const file::TreeNode *App::watched_tree_node(const std::string &key) const {
  const file::TreeNode *root = file_tree_.root_node();
  if (root == nullptr)
    return nullptr;
  if (key == watch_key(root->path))
    return root;
  // A materialized expanded dir is exactly a visible() node with both
  // flags set (the root is excluded from visible() and handled above).
  for (const file::TreeNode *node : file_tree_.visible())
    if (node->is_dir && node->expanded && watch_key(node->path) == key)
      return node;
  return nullptr;
}

void App::clear_tree_watches() {
  tree_pending_.clear();
  if (watcher_ != nullptr)
    for (const std::string &key : tree_watched_)
      watcher_->unwatch(key);
  tree_watched_.clear();
  tree_touch_stamps_.clear();
}

bool App::announce_change(Tab::External_change kind) {
  if (kind == Tab::External_change::deleted) {
    post_message(Severity::warn, "file deleted on disk");
    return true;
  }
  if (unsaved(tab())) {
    // Local edits are newer than the disk copy: never discard them
    // silently, just say the file changed.
    post_message(Severity::warn, "file changed on disk");
    return true;
  }
  return false;
}

// -- prompt / popup dialogs ------------------------------------------------

void App::open_prompt(Prompt prompt) {
  // A new dialog supersedes whatever is open. Route the outgoing dialog's
  // decline/cancel EXPLICITLY and reset it first: switch_to() is idempotent
  // ("prompt" over "prompt" skips on_exit), so relying on on_exit would drop
  // the callback for a nested/Lua open. Resetting first also keeps on_exit
  // from running it a second time when the states differ.
  if (prompt_) {
    Prompt outgoing = std::move(*prompt_);
    prompt_.reset();
    if (outgoing.cancel)
      outgoing.cancel();
  }
  discard_popups();
  // At most one redirect surface may be open; the fuzzy popup is superseded
  // like the other dialog (its on_exit only clears the storage).
  fuzzy_.reset();
  // An LSP popup (completion list, hover tooltip) is consulted BEFORE the
  // redirect layer in dispatch_key; left open it could eat the prompt's
  // Esc/Enter. A dialog owns the keyboard: drop them.
  close_lsp_panels();
  prompt_ = std::move(prompt);
  // A half-typed chord (or a stale which-key) must not survive the switch.
  cancel_pending();
  clear_preedit();
  // The previous surface (if any) was already reset above; clear its STATE too
  // so switch_to does not record an emptied dialog as the return target.
  clear_superseded_redirect("prompt");
  if (auto switched = states_.switch_to("prompt"); !switched) {
    log_.warning("prompt switch failed: " +
                 keymap::state::message(switched.error()));
    prompt_.reset(); // never leave a dialog with no state to submit it
  }
}

void App::open_popup(Popup popup) {
  // Parse the static body once, here (the sole queue entry): the draw path
  // then only walks runs. The stored body bytes are untouched.
  popup.markdown = render::parse_markdown(popup.body);
  // An ACTION card never supersedes a live prompt/M-x/picker: an async
  // failure (the save retry is the first caller) must not kill a half-typed
  // command line. It queues and the existing promote path takes over once
  // the surface closes. A confirm card keeps the older supersede behavior.
  if (popup.defer_while_redirect && echo_active()) {
    popups_.push_back(std::move(popup));
    popup_promote_pending_ = true;
    return;
  }
  // A non-modal card joins the same queue but never takes the keyboard: no
  // state switch, no focus/IME move. It draws as the front card until Esc or
  // a click dismisses it. A modal queued behind a non-modal front waits too:
  // that card still owns the one visible slot, and the modal takes the
  // keyboard only once it is dismissed (promote_queued_popup).
  if (!popup.modal || (!popups_.empty() && !popups_.front().modal)) {
    popups_.push_back(std::move(popup));
    return;
  }
  // A new dialog supersedes the OTHER redirect surfaces exactly like
  // open_prompt does: their cancel/no runs once, then they are dropped. A
  // live popup is not superseded — the new one queues behind it, so at most
  // one popup is ever visible/keyed.
  if (prompt_) {
    Prompt outgoing = std::move(*prompt_);
    prompt_.reset();
    if (outgoing.cancel)
      outgoing.cancel();
  }
  fuzzy_.reset();
  close_lsp_panels();
  const bool live = popup_modal_active();
  popups_.push_back(std::move(popup));
  if (live)
    return; // "popup" already owns the keyboard; this one waits its turn
  cancel_pending();
  clear_preedit();
  clear_superseded_redirect("popup");
  if (auto switched = states_.switch_to("popup"); !switched) {
    log_.warning("popup switch failed: " +
                 keymap::state::message(switched.error()));
    // Never leave a card with no state to dismiss it — but every queued
    // card still gets its decline callback exactly once.
    discard_popups();
  }
}

void App::dismiss_top_popup() {
  if (popups_.empty())
    return;
  Popup outgoing = std::move(popups_.front());
  popups_.pop_front();
  if (outgoing.no)
    outgoing.no();
  // The menu's one-shot rows go with the card (see erase_menu_rows).
  erase_menu_rows(outgoing);
  // The state is already gone on this path (Esc, C-g, a focus click): the
  // next queued card must take the keyboard, or the remaining popups would
  // draw without any way to answer them and freeze the toast countdown.
  // Switching inside on_exit would transition mid-exit, so the next key
  // dispatch (or the service tick) performs it.
  if (popup_modal_active() && states_.active_name() != "popup")
    popup_promote_pending_ = true;
}

void App::discard_popups() {
  while (!popups_.empty())
    dismiss_top_popup();
}

App::Popup App::take_front_popup() {
  Popup outgoing = std::move(popups_.front());
  popups_.pop_front();
  // Leave the state BEFORE the callback (the popup_yes contract): the data is
  // already out, and the flag keeps the state's on_exit from declining the
  // popup that is now at the front.
  if (outgoing.modal && states_.active_name() == "popup") {
    popup_dismissing_ = true;
    switch_state_back();
    popup_dismissing_ = false;
  }
  return outgoing;
}

void App::popup_dismiss(bool accepted) {
  if (popups_.empty())
    return;
  Popup outgoing = take_front_popup();
  if (accepted) {
    if (!outgoing.actions.empty()) {
      run_action(outgoing, selected_action(outgoing));
    } else if (outgoing.yes) {
      outgoing.yes();
    }
  } else if (outgoing.no) {
    outgoing.no();
  }
  // The menu's one-shot rows go with the card (see erase_menu_rows).
  erase_menu_rows(outgoing);
  // A queued modal becomes live: the front is the only card to show/key now.
  promote_queued_popup();
}

void App::popup_run_action(std::size_t index) {
  if (popups_.empty() || index >= popups_.front().actions.size())
    return; // out of range (or no action at all): the card stays live
  Popup outgoing = take_front_popup();
  // Promote first so a queued card takes the keyboard even if the action
  // opens another surface.
  promote_queued_popup();
  // Exactly once: the card is out of the deque before its callback runs.
  run_action(outgoing, index);
  // The menu's one-shot rows go with the card — AFTER the run (the run must
  // still resolve its own ref), unlike the dismiss paths where the erase
  // lands right after the pop.
  erase_menu_rows(outgoing);
}

void App::run_action(const Popup &outgoing, std::size_t index) {
  if (index >= outgoing.actions.size())
    return;
  const Popup_action &action = outgoing.actions[index];
  if (action.lua_ref != 0 && script_ != nullptr) {
    switch (script_->actions().run(action.lua_ref)) {
    case script::ActionRegistry::Outcome::ran:
      break;
    case script::ActionRegistry::Outcome::stale_generation: // reload path
    case script::ActionRegistry::Outcome::gone:             // rollback path
      log_.warning("stale action on card: " + outgoing.title);
      post_message(Severity::warn, std::string(kAction_unavailable_reloaded),
                   Message_options{.source = "lua"});
      break;
    }
    return;
  }
  if (action.run)
    action.run();
}

// The body rows a card draws: the newline split count clipped to what fits
// above the status bar (draw_popup's cap — the same 14px chrome rows and
// extra_rows math). popup_row_at mirrors the SAME clip: without it a long
// body would place the band at a different line than the drawer.
std::size_t popup_drawn_body_lines(std::size_t split_lines, bool modal,
                                   const Action_window &window, float line_h,
                                   float status_top) {
  const float extra_rows =
      (modal ? 2.0f : 1.0f) + static_cast<float>(window.rows.size());
  const float max_h = std::max(0.0f, status_top - kOverlayTop) - 14.0f;
  const auto max_rows =
      static_cast<std::size_t>(std::max(1.0f, max_h / line_h - extra_rows));
  return std::min(split_lines, max_rows);
}

std::optional<std::size_t> App::popup_row_at(float x, float y) const {
  if (popups_.empty() || !popup_rect_.contains(x, y))
    return std::nullopt;
  const Popup &card = popups_.front();
  if (card.actions.empty())
    return std::nullopt;
  // The drawer's geometry: the title row sits at +6px, the body starts one
  // line lower plus a 4px gap, and the action rows begin 2px below the
  // body's last line (draw_popup). line_height is the render backend's
  // measure — the same value the card was laid out with. kPopupBandPad is
  // the 6+4+2 sum the drawer uses, and the body row count goes through the
  // SHARED clip helper, so a clipped body cannot shift the band.
  const float line_h = backend_ != nullptr ? backend_->line_height() : 0.0f;
  if (line_h <= 0.0f)
    return std::nullopt;
  // The body's drawn rows: the same split (an empty body reserves one row)
  // and the same clip the drawer applies.
  std::size_t split_lines = 1;
  for (const char c : card.body)
    if (c == '\n')
      ++split_lines;
  const Action_window window =
      popup_action_window(card.actions, card.action_selected);
  const float band_top =
      popup_rect_.y + kPopupBandPad +
      static_cast<float>(1 + popup_drawn_body_lines(split_lines, card.modal,
                                                    window, line_h,
                                                    layout_.status_top)) *
          line_h;
  const float offset = y - band_top;
  if (offset < 0.0f)
    return std::nullopt;
  std::size_t row = static_cast<std::size_t>(offset / line_h);
  // Map the drawn row to its absolute slot: the "↑ more" indicator (when
  // shown) occupies drawn row 0, then [scroll, scroll+visible) follows.
  if (window.more_above && row == 0)
    return std::nullopt;
  if (window.more_above)
    --row;
  if (row >= window.visible)
    return std::nullopt; // "↓ more" indicator, hint row, or past the band
  return window.scroll + row;
}

bool App::consume_press_away_card(float x, float y) {
  if (popups_.empty() || !popups_.front().dismiss_on_press_away)
    return false; // no live context menu: nothing consumes the press here
  if (const std::optional<std::size_t> row = popup_row_at(x, y)) {
    popup_run_action(*row);
    return true;
  }
  // A press away (or on the title/hint band): dismiss, and stop here so the
  // same press can never reopen the menu.
  popup_dismiss(false);
  return true;
}

void App::erase_menu_rows(const Popup &card) {
  if (!card.dismiss_on_press_away || script_ == nullptr)
    return; // only a context menu's rows are one-shot
  script::ActionRegistry &registry = script_->actions();
  for (const Popup_action &action : card.actions)
    if (action.lua_ref != 0)
      registry.erase(action.lua_ref);
}

void App::prune_script_actions(bool announce) {
  if (script_ == nullptr)
    return; // no Lua refs can exist without the engine
  script::ActionRegistry &registry = script_->actions();
  const std::uint64_t generation = registry.generation();

  // Every stale ref on a card counts: one card may mix a reloaded ref with
  // one the rollback removed, and each reason gets its own warning.
  bool any_reloaded = false;
  bool any_removed = false;
  const auto drop = [&](const Popup &card) {
    bool reloaded = false;
    bool removed = false;
    for (const Popup_action &action : card.actions) {
      if (action.lua_ref == 0 || registry.alive(action.lua_ref))
        continue;
      if (registry.generation_of(action.lua_ref) != generation)
        reloaded = true;
      else
        removed = true;
    }
    if (!reloaded && !removed)
      return false;
    any_reloaded |= reloaded;
    any_removed |= removed;
    log_.warning("action card dropped: " + card.title + " (" +
                 (reloaded ? "reloaded" : "removed") + ")");
    return true;
  };

  // The front leaves through take_front_popup() so the "popup" state exits
  // exactly as popup_dismiss does (its on_exit must not decline twice).
  if (!popups_.empty() && drop(popups_.front())) {
    Popup outgoing = take_front_popup();
    // The dropped card's one-shot rows go with it (the erase validates the
    // ref, so a ref this very prune already reported stale erases nothing).
    erase_menu_rows(outgoing);
  }
  std::erase_if(popups_, [&](const Popup &card) {
    const bool gone = drop(card);
    if (gone)
      erase_menu_rows(card);
    return gone;
  });

  // At most one message per reason; the centre's dedup collapses repeats.
  // A detection probe is quiet: its file body runs but always rolls back.
  if (announce) {
    if (any_reloaded)
      post_message(Severity::warn, std::string(kAction_unavailable_reloaded),
                   Message_options{.source = "lua"});
    if (any_removed)
      post_message(Severity::warn, std::string(kAction_unavailable_removed),
                   Message_options{.source = "lua"});
  }
  // A live modal card must own the keyboard. This covers both a dropped
  // front and a C++ card that survived the exit guard while restore put the
  // baseline state back: without the re-arm it would be drawn but unkeyed.
  if (!popups_.empty() && popup_modal_active() &&
      states_.active_name() != "popup")
    popup_promote_pending_ = true;
  if (popups_.empty() && states_.active_name() == "popup")
    switch_state_back();
}

std::size_t App::selected_action(const Popup &card) {
  if (card.actions.empty())
    return 0;
  return std::min(card.action_selected, card.actions.size() - 1);
}

std::size_t App::popup_selected_action() const {
  if (popups_.empty())
    return 0;
  return selected_action(popups_.front());
}

std::size_t App::popup_action_count() const {
  return popups_.empty() ? 0 : popups_.front().actions.size();
}

bool App::handle_action_card_key(const key::Key &k) {
  // Only the LIVE card owns the keyboard; a deferred card (opened mid-M-x or
  // behind a prompt) must let the character reach that surface instead.
  if (!popup_modal_active() || states_.active_name() != "popup")
    return false;
  if (k.mods != key::mod_none)
    return false;
  // A declared key is a printable (letters lowercase; punctuation may arrive
  // shift-folded). Other keys keep their normal route, so digits never fight
  // the slots.
  if (k.code < 0x21 || k.code > 0x7E)
    return false;
  const Popup &card = popups_.front();
  for (std::size_t i = 0; i < card.actions.size(); ++i) {
    const Popup_action &action = card.actions[i];
    if (!action.key.empty() &&
        static_cast<unsigned char>(action.key.front()) == k.code) {
      // Run first: closing the card switches states, and the switch's
      // sync_text_input would clear a swallow armed before it. Arm after so
      // the key's TEXT_INPUT cannot land in the document it returns to.
      popup_run_action(i);
      arm_swallow(k);
      return true;
    }
  }
  return false;
}

void App::move_action_selection(int delta) {
  if (popups_.empty() || popups_.front().actions.size() <= 1)
    return;
  Popup &card = popups_.front();
  const std::size_t count = card.actions.size();
  const std::size_t current = std::min(card.action_selected, count - 1);
  card.action_selected =
      delta > 0 ? (current + 1) % count : (current + count - 1) % count;
}

void App::promote_queued_popup() {
  // A non-modal front owns no keyboard, so there is nothing to promote and
  // nothing to re-arm: the flag must not pin itself on such a queue.
  if (!popup_modal_active())
    return;
  if (states_.active_name() == "popup")
    return;
  // Another redirect surface (prompt, M-x, a picker) still owns the keyboard
  // — the user may be mid-typing. Switching to the card would run that
  // surface's on_exit (dropping its query) and record it as the state to
  // return to, so answering the card would land in a blank M-x/prompt.
  // Wait for it to close: dispatch_key and the service tick retry this.
  if (echo_active()) {
    popup_promote_pending_ = true;
    return;
  }
  if (auto switched = states_.switch_to("popup"); !switched)
    log_.warning("popup switch failed: " +
                 keymap::state::message(switched.error()));
}

bool App::popup_modal_active() const {
  return !popups_.empty() && popups_.front().modal;
}

App::Popup App::make_card(std::string title, std::string body,
                          Severity severity, bool modal) {
  Popup popup;
  popup.title = std::move(title);
  popup.body = std::move(body);
  popup.severity = severity;
  popup.modal = modal;
  return popup;
}

void App::open_modal_popup(std::string title, std::string body,
                           bool default_yes, std::function<void()> yes,
                           std::function<void()> no, Severity severity) {
  Popup popup = make_card(std::move(title), std::move(body), severity, true);
  // A confirm card keeps the centred default (a destructive question should
  // not jump to a corner); message cards follow the configured anchor.
  popup.anchor = Popup_anchor::top_center;
  popup.default_yes = default_yes;
  popup.yes = std::move(yes);
  popup.no = std::move(no);
  popup.hint = popup_confirm_hint(default_yes);
  open_popup(std::move(popup));
}

void App::open_action_popup(std::string title, std::string body,
                            std::vector<Popup_action> actions,
                            Severity severity) {
  if (actions.size() > kPopupActionSlots) {
    log_.warning("action card truncated from " +
                 std::to_string(actions.size()) + " to " +
                 std::to_string(kPopupActionSlots) + " actions");
    actions.resize(kPopupActionSlots);
  }
  Popup popup = make_card(std::move(title), std::move(body), severity, true);
  popup.anchor = popup_anchor_;
  // Actions require a decision: an action card is always modal and Enter
  // accepts. The accept path runs the HIGHLIGHTED row (action_selected), so
  // `yes` is not set for action cards — y/Enter share one code path.
  popup.default_yes = true;
  popup.defer_while_redirect = true;
  popup.actions = std::move(actions);
  // Only a confirm card keeps the stored hint; an action card derives it
  // per frame from the highlighted row (action_selected moves).
  if (popup.actions.empty())
    popup.hint = popup_confirm_hint(popup.default_yes);
  open_popup(std::move(popup));
}

void App::open_context_menu(std::string title,
                            std::vector<Popup_action> actions) {
  if (actions.empty())
    return;
  Popup popup = make_card(std::move(title), /*body=*/std::string{},
                          Severity::info, /*modal=*/true);
  // The context menu draws at the pointer CAPTURED NOW — the anchor goes on
  // the card, so motion after open never moves it (the drawer reads
  // anchor_x/anchor_y, not the live pointer). Otherwise identical to an
  // action card (modal, Enter runs the highlighted row, defer-while-redirect,
  // dismisses on any press away from its rows).
  popup.anchor = Popup_anchor::pointer;
  popup.anchor_x = pointer_x_;
  popup.anchor_y = pointer_y_;
  popup.dismiss_on_press_away = true;
  popup.default_yes = true;
  popup.defer_while_redirect = true;
  popup.actions = std::move(actions);
  open_popup(std::move(popup));
}

std::uint64_t App::post_lua_action_message(Severity severity, std::string text,
                                           Message_options options,
                                           std::vector<Script_action> actions) {
  std::vector<Popup_action> rows;
  rows.reserve(actions.size());
  for (Script_action &action : actions) {
    Popup_action row;
    row.label = std::move(action.label);
    row.key = std::move(action.key);
    row.lua_ref = action.ref;
    rows.push_back(std::move(row));
  }
  // title = the message text, body = its detail — the same shape the C++
  // Save-failed card uses. Always modal (open_action_popup forces it) and
  // deferring (it must not kill a half-typed prompt).
  open_action_popup(text, options.detail, std::move(rows), severity);
  return notifications_.record(severity, std::move(text), std::move(options));
}

void App::open_nonmodal_popup(std::string title, std::string body,
                              Severity severity) {
  Popup popup = make_card(std::move(title), std::move(body), severity, false);
  popup.anchor = popup_anchor_;
  open_popup(std::move(popup));
}

void App::clear_superseded_redirect(std::string_view target) {
  const std::string &active = states_.active_name();
  if (active.empty() || active == target)
    return;
  // "mx" is a redirect surface too (its echo line owns typing), even though it
  // predates the prompt/popup/fuzzy triad. Only these names are cleared; a
  // mode or plugin state is legitimately something to return to.
  if (active == "mx" || active == "prompt" || active == "popup" ||
      active == "fuzzy" || active == "browser" || active == "references")
    // Return to the state the redirect was opened FROM (normal/visual), not
    // to none: clearing to none would silently turn a modal config into
    // plain insert after the popup closes.
    switch_state_back();
}

render::Color App::separator_color() const {
  // Every 1px chrome edge (panel seams, band tops, overlay frames) shares
  // panel.separator; the legacy kSeparator keeps a theme that omits the name
  // looking as before.
  return ui::resolve_color(&applied_theme_.styles, "panel.separator",
                           kSeparator);
}

// The band's height (the fuzzy popup only — the command line lives in the
// status row), so update_geometry's content pass and draw_band's own
// geometry can never disagree within a frame.
float App::band_height() const {
  if (backend_ == nullptr)
    return 0.0f;
  const float line_h = backend_->line_height();
  // The prompt line renders IN the status row (a command line) and a modal
  // popup owns its own card, so neither reserves a band: the editor keeps
  // its height while they are up.
  if (fuzzy_) {
    const std::size_t rows = std::min(fuzzy_->results.size(), std::size_t{10});
    const std::size_t band_rows = rows == 0 ? 2 : rows + 1;
    return static_cast<float>(band_rows) * line_h + 10.0f;
  }
  if (references_band_) {
    const std::size_t rows =
        std::min(references_band_->refs.size(), std::size_t{12});
    const float extra = references_band_->pending ? 2.0f : 1.0f;
    return (static_cast<float>(rows) + extra) * line_h + 10.0f;
  }
  return 0.0f;
}

float App::draw_band(float height) {
  const float win_w = static_cast<float>(window_->size().first);
  // A full-width band immediately above the status bar: these surfaces are
  // their own strip, never a floating card that could cover the tree. The
  // clamp keeps a tall band (the fuzzy rows) on screen in a short window.
  const float y = std::max(0.0f, layout_.status_top - height);
  backend_->draw_rect(0.0f, y, win_w, height, kPanelBg);
  backend_->draw_rect(0.0f, y, win_w, 1.0f, separator_color());
  return y;
}

void App::draw_edit_line(float x, float y, float line_h,
                         std::string_view prefix, std::string_view text,
                         std::size_t caret) {
  // The IME composition renders between the caret's neighbours, like the
  // editor does; without it a CJK input is invisible until the commit arrives.
  const std::size_t caret_in_preedit =
      std::min(preedit_cursor_, preedit_.size());
  const std::string before(text.substr(0, caret));
  const std::string after(text.substr(caret));
  const std::string composed = std::string(prefix) + before + preedit_ + after;
  const std::size_t caret_at = prefix.size() + caret + caret_in_preedit;
  // A query longer than the row scrolls horizontally: keep the caret at the
  // right edge instead of letting the line (and the caret anchor) run past
  // the window. The leading "..." marks the hidden prefix.
  const float right = static_cast<float>(window_->size().first) - kMargin;
  const float avail = right - x;
  std::size_t start = 0;
  bool scrolled = false;
  if (avail > 0.0f && backend_->measure_text(composed) > avail) {
    const float ellipsis_w = backend_->measure_text("...");
    start = ui::text_fit::scroll_window_start(
        composed, caret_at, avail, ellipsis_w,
        [&](std::string_view text) { return backend_->measure_text(text); });
    scrolled = true;
  }
  const std::string shown =
      (scrolled ? std::string("...") : std::string{}) + composed.substr(start);
  backend_->draw_text(x, y, shown, kNoticeFg);
  // The caret bar sits at the byte offset, never just at the end; the same
  // prefix measure also anchors the IME candidates.
  const float caret_x =
      (scrolled ? backend_->measure_text("...") : 0.0f) +
      backend_->measure_text(
          std::string_view(composed).substr(start, caret_at - start));
  backend_->draw_rect(x + caret_x, y, 2.0f, line_h, {235, 235, 120, 255});
  window_->set_text_input_area(static_cast<int>(x + caret_x),
                               static_cast<int>(y), 2,
                               static_cast<int>(backend_->text_ascent()));
}

// -- fuzzy file finder --------------------------------------------------------

void App::open_fuzzy() {
  const std::filesystem::path root = file_tree_.root();
  if (root.empty()) {
    show_status_notice("Fuzzy find: no file tree root");
    return;
  }
  // Supersede an open dialog the same way open_prompt/open_popup do: route
  // the outgoing cancel/no once, then switch states (whose on_exit no longer
  // sees the storage).
  if (prompt_) {
    Prompt outgoing = std::move(*prompt_);
    prompt_.reset();
    if (outgoing.cancel)
      outgoing.cancel();
  }
  discard_popups();
  // An LSP popup is consulted BEFORE the redirect layer in dispatch_key and
  // would steal Esc/Up/Down/Enter; the finder owns the keyboard now.
  close_lsp_panels();
  cancel_pending();
  clear_preedit();

  Fuzzy_popup popup;
  popup.root = root;
  fuzzy_ = std::move(popup);
  // Rebuild when the root changed, no index exists yet, or a published index
  // is empty (an empty tree that later gains files must not stay stale until
  // restart). A rebuild while the popup is open is safe: the finder publishes
  // an immutable snapshot under a generation guard, and service_timers
  // refilters when the new generation lands. Skip while one is in flight so a
  // second open does not cancel a scan that is already running.
  if (!fuzzy_finder_.has_index() || fuzzy_finder_.root() != root ||
      (!fuzzy_finder_.building() && fuzzy_finder_.index_size() == 0))
    fuzzy_finder_.rebuild_index(root);
  fuzzy_->index_seen = fuzzy_finder_.index_ready();
  fuzzy_refilter();
  // Same supersede rule as the dialogs: an open prompt/popup/M-x was reset
  // above, so clear its state before switching (otherwise switch_back would
  // return into the emptied surface). A mode state is left as the return.
  clear_superseded_redirect("fuzzy");
  if (auto switched = states_.switch_to("fuzzy"); !switched) {
    log_.warning("fuzzy switch failed: " +
                 keymap::state::message(switched.error()));
    fuzzy_.reset(); // never leave storage with no state to dismiss it
  } else {
    // Capture the state to return to now, while it is still well defined.
    fuzzy_->return_state = states_.previous_mode();
  }
}

void App::fuzzy_refilter() {
  if (!fuzzy_)
    return;
  // search() copies the published snapshot under its own mutex and scores
  // outside it, so this stays synchronous and never blocks a rebuild. The
  // popup renders plain paths, so it skips the offset pass.
  fuzzy_->results = fuzzy_finder_.search(fuzzy_->query, 50, false);
  fuzzy_->selected = 0;
}

void App::fuzzy_accept_selected() {
  if (!fuzzy_ || fuzzy_->selected >= fuzzy_->results.size())
    return;
  const std::filesystem::path absolute =
      fuzzy_->root /
      std::filesystem::path(fuzzy_->results[fuzzy_->selected].path);
  // Capture the exit target and path BEFORE load_file: its mode/open hooks may
  // switch states, and the fuzzy state's on_exit clears fuzzy_ on the way out.
  const std::string return_to = fuzzy_->return_state;
  std::string narrow;
  try {
    narrow = absolute.string();
  } catch (const std::system_error &) {
    show_status_notice("Cannot open: unrepresentable path");
    return;
  }
  // The existing load_file guard applies verbatim: dirty/saving/unreadable
  // buffers refuse and leave their own notice, and the popup stays open so
  // the user can pick another path.
  if (!load_file(narrow))
    return;
  // Mirror mx_confirm's exit rule: leave the finder deterministically. Only
  // unwind when it still owns the keyboard (a hook may already have moved to
  // another state), and go to the state captured at open — switch_back()'s
  // target could now be this emptied "fuzzy" surface.
  fuzzy_.reset();
  if (states_.active_name() == "fuzzy") {
    if (return_to.empty()) {
      switch_state_off();
    } else if (auto switched = states_.switch_to(return_to); !switched) {
      log_.warning("fuzzy return failed: " +
                   keymap::state::message(switched.error()));
      switch_state_off();
    }
  }
  if (Editor_pane *editor = focused_editor_pane())
    focus_manager_.set_focus(editor->container->id());
}

void App::draw_fuzzy(float line_h) {
  if (!fuzzy_)
    return;
  const float win_w = static_cast<float>(window_->size().first);
  // One query line plus up to ten result rows, in the same full-width band
  // above the status bar. With no results the "indexing.../no matches" line
  // still needs a row of its own.
  const std::size_t rows = std::min(fuzzy_->results.size(), std::size_t{10});
  const std::size_t band_rows = rows == 0 ? 2 : rows + 1;
  const float y = draw_band(static_cast<float>(band_rows) * line_h + 10.0f);

  // Query line: "Find in <root>: <before><preedit><after>". The root label is
  // fitted so a deep root can never push the caret (and the IME anchor) off
  // screen.
  std::string root_label;
  try {
    root_label = fuzzy_->root.filename().string();
    if (root_label.empty())
      root_label = fuzzy_->root.generic_string();
  } catch (const std::system_error &) {
    root_label = "<unrepresentable root>";
  }
  const std::string label =
      fit_status_text(*backend_, "Find in " + root_label + ": ", win_w * 0.5f);
  const float text_y = y + 5.0f;
  draw_edit_line(kMargin, text_y, line_h, label, fuzzy_->query, fuzzy_->caret);

  if (rows == 0) {
    // Distinguish a scan still running from a finished, empty answer.
    const std::string message =
        fuzzy_finder_.building() ? "indexing..." : "no matches";
    backend_->draw_text(kMargin, text_y + line_h + 2.0f, message, kStatusFg);
    return;
  }
  // Keep the selection inside the visible window (the list_view reveal rule).
  const std::size_t selected = fuzzy_->selected;
  const std::size_t first_row = selected >= rows ? selected - rows + 1 : 0;
  for (std::size_t i = 0; i < rows; ++i) {
    const std::size_t index = first_row + i;
    const float row_y = text_y + static_cast<float>(i + 1) * line_h + 2.0f;
    if (index == selected)
      backend_->draw_rect(0.0f, row_y, win_w, line_h, kCurrentLineBg);
    backend_->draw_text(kMargin, row_y,
                        fit_status_text(*backend_, fuzzy_->results[index].path,
                                        win_w - 2.0f * kMargin),
                        index == selected ? kLineNoCurFg : kStatusFg);
  }
  if (fuzzy_->results.size() > rows) {
    const std::string more =
        "+" + std::to_string(fuzzy_->results.size() - rows) + " more";
    const float more_w = backend_->measure_text(more);
    backend_->draw_text(win_w - kMargin - more_w, text_y, more, kStatusFg);
  }
}

// -- references band (grr) ---------------------------------------------------

namespace {

// "relpath:line  <snippet>" for one hit. The snippet comes from the target
// document when it is open in a tab (unopened files would need a whole line
// index for one line — not worth it); the label stays readable either way.
} // namespace

void App::enter_references_band(Refs_band band) {
  // Supersede any open dialog the same way open_fuzzy does: route the
  // outgoing cancel once, then leave the surface state (its on_exit drops
  // the storage).
  if (prompt_) {
    Prompt outgoing = std::move(*prompt_);
    prompt_.reset();
    if (outgoing.cancel)
      outgoing.cancel();
  }
  discard_popups();
  close_lsp_panels();
  cancel_pending();
  clear_preedit();
  const std::string active = states_.active_name();
  if (active == "fuzzy" || active == "browser" || active == "references")
    switch_state_back();
  fuzzy_.reset();
  browser_.reset();

  const bool pending = band.pending;
  if (!pending) {
    // A fresh surface supersedes any in-flight grr: bump the generation so
    // the late response drops, and cancel the request itself. (A pending
    // open is the grr path that owns the generation — never bump here.)
    ++references_pending_gen_;
    if (lsp::LspClient *client = lsp_.client_for(tab().doc);
        client != nullptr && references_request_ != 0) {
      client->cancel(references_request_);
      references_request_ = 0;
    }
  }
  references_band_ = std::move(band);
  if (!pending)
    rebuild_refs_rows();
  clear_superseded_redirect("references");
  if (pending) {
    // A pending band is a status strip, not a picker: the keyboard stays
    // with the editor (typing must not freeze behind the server roundtrip).
    // The references state enters when the results land.
    lsp_ui_dirty_ = true;
    return;
  }
  if (auto switched = states_.switch_to("references"); !switched) {
    log_.warning("references switch failed: " +
                 keymap::state::message(switched.error()));
    references_band_.reset();
    return;
  }
  refresh_references_peek();
  lsp_ui_dirty_ = true;
}

void App::open_references_band(std::vector<lsp::Ref_location> refs,
                               std::string request_uri, bool pending) {
  if (refs.empty() && !pending)
    return;
  Refs_band band;
  band.refs = std::move(refs);
  band.request_uri = std::move(request_uri);
  band.revision = tab().doc.revision();
  band.pending = pending;
  enter_references_band(std::move(band));
}

void App::rebuild_refs_rows() {
  if (!references_band_)
    return;
  Refs_band &band = *references_band_;
  band.rows.clear();
  band.rows.reserve(band.refs.size());
  band.row_styles.clear();
  band.row_styles.reserve(band.refs.size());
  band.enrich_cursor = 0;
  std::filesystem::path base;
  try {
    base = std::filesystem::current_path();
  } catch (const std::system_error &) {
    base.clear();
  }
  // Cheap rows only: path:line. Snippets and their syntax colors arrive a
  // couple per service tick (enrich_ref_rows), so no frame ever reads disk
  // or parses for the whole list at once.
  for (const lsp::Ref_location &ref : band.refs) {
    const std::filesystem::path path = platform::uri_to_path(ref.uri);
    std::string label;
    try {
      std::filesystem::path shown = path;
      if (!base.empty() && !path.empty()) {
        std::error_code ec;
        const std::filesystem::path rel =
            std::filesystem::relative(path, base, ec);
        if (!ec && !rel.empty() && !rel.string().starts_with(".."))
          shown = rel;
      }
      label = shown.string();
    } catch (const std::system_error &) {
      label = "<unrepresentable path>";
    }
    label += ':' + std::to_string(ref.start.line + 1) + ':' +
             std::to_string(ref.start.character + 1);
    band.rows.push_back(std::move(label));
    band.row_styles.emplace_back();
  }
}

void App::enrich_ref_rows(std::size_t budget) {
  if (!references_band_)
    return;
  Refs_band &band = *references_band_;
  while (budget-- > 0 && band.enrich_cursor < band.refs.size()) {
    const std::size_t index = band.enrich_cursor++;
    if (index >= band.rows.size() || index >= band.row_styles.size())
      continue;
    Refs_band::Row_style &style = band.row_styles[index];
    if (style.snippet_at != 0)
      continue; // already enriched (or attempted)
    std::vector<std::string> window;
    std::size_t highlight = 0;
    if (!build_ref_window(band.refs[index], window, highlight) ||
        highlight >= window.size())
      continue;
    // Rename mode: the row's snippet shows the line as it will read.
    if (band.mode == Refs_band::Mode::rename)
      splice_rename_line(window[highlight], band.refs[index], band.rename_to);
    band.rows[index] += "  ";
    style.snippet_at = band.rows[index].size();
    band.rows[index] += window[highlight];
    // The same scratch parse colors the tail: the window around the hit is
    // what the grammar needs for a sane parse.
    std::string text;
    for (std::size_t i = 0; i < window.size(); ++i) {
      if (i == highlight)
        style.from = text.size();
      text += window[i];
      text += '\n';
    }
    style.to = style.from + window[highlight].size();
    style.segments = syntax_segments(
        text, syntax::language_for_path(
                  platform::uri_to_path(band.refs[index].uri).string()));
    // The peek mirrors the selected row's label: keep its title current as
    // the row gains its snippet.
    if (index == band.selected && references_peek_)
      references_peek_->title = band.rows[index];
  }
  lsp_ui_dirty_ = true;
}

void App::fill_references_band(std::vector<lsp::Ref_location> refs,
                               std::string request_uri) {
  if (references_band_ && references_band_->pending) {
    // The pending band takes its rows: no state churn, the user watches
    // the same surface fill in.
    Refs_band &band = *references_band_;
    band.refs = std::move(refs);
    band.request_uri = std::move(request_uri);
    band.revision = tab().doc.revision();
    band.selected = 0;
    band.pending = false;
    rebuild_refs_rows(); // cheap path:line labels; snippets enrich per tick
    clear_superseded_redirect("references");
    if (auto switched = states_.switch_to("references"); !switched) {
      log_.warning("references switch failed: " +
                   keymap::state::message(switched.error()));
      references_band_.reset();
      return;
    }
    refresh_references_peek();
    lsp_ui_dirty_ = true;
    return;
  }
  open_references_band(std::move(refs), std::move(request_uri));
}

void App::references_move(int delta) {
  if (!references_band_ || references_band_->refs.empty())
    return;
  auto &band = *references_band_;
  const std::size_t count = band.refs.size();
  if (delta >= 0)
    band.selected = (band.selected + static_cast<std::size_t>(delta)) % count;
  else
    band.selected =
        (band.selected + count - (static_cast<std::size_t>(-delta) % count)) %
        count;
  refresh_references_peek();
  lsp_ui_dirty_ = true;
}

void App::references_click() {
  if (!references_band_ || references_band_->pending || backend_ == nullptr)
    return;
  const float line_h = backend_->line_height();
  if (line_h <= 0.0f)
    return;
  const float band_top = layout_.status_top - band_height();
  const float rows_top = band_top + 5.0f + line_h + 2.0f; // below the header
  if (pointer_y_ < rows_top)
    return; // the header row carries no selection
  const std::size_t visible =
      std::min(references_band_->refs.size(), std::size_t{12});
  if (visible == 0)
    return;
  const auto row = static_cast<std::size_t>((pointer_y_ - rows_top) / line_h);
  if (row >= visible)
    return;
  const std::size_t first = references_band_->selected >= visible
                                ? references_band_->selected - visible + 1
                                : 0;
  const std::size_t index = first + row;
  if (index >= references_band_->refs.size())
    return;
  references_band_->selected = index;
  refresh_references_peek();
  lsp_ui_dirty_ = true;
}

void App::references_accept() {
  if (!references_band_ || references_band_->refs.empty())
    return;
  if (references_band_->mode == Refs_band::Mode::rename) {
    rename_apply();
    return;
  }
  // Revision drift: the requesting document moved since the list opened,
  // so every range in it may be stale — drop the band instead of jumping
  // to bytes that no longer mean anything.
  const std::filesystem::path request_path =
      platform::uri_to_path(references_band_->request_uri);
  if (!request_path.empty()) {
    if (Tab *t = find_tab_by_path(request_path.string());
        t != nullptr && t->doc.revision() != references_band_->revision) {
      references_close();
      status_notice_ = "References list is stale";
      return;
    }
  }
  const lsp::Ref_location ref =
      references_band_->refs[references_band_->selected];
  const std::string request_uri = references_band_->request_uri;
  // A jump dismisses the list: capture everything first, then close (the
  // close resets the storage and leaves the redirect state), then queue
  // the jump for the service tick.
  references_close();
  jump_to_lsp_location(request_uri, ref.uri, ref.start, ref.end);
}

void App::references_close() {
  const bool was_pending = references_band_ && references_band_->pending;
  references_band_.reset();
  references_peek_.reset();
  if (was_pending) {
    // The in-flight response must not land into a dismissed band: bump
    // the generation (the landing drops on mismatch) and cancel.
    ++references_pending_gen_;
    if (lsp::LspClient *client = lsp_.client_for(tab().doc);
        client != nullptr && references_request_ != 0) {
      client->cancel(references_request_);
      references_request_ = 0;
    }
  }
  if (states_.active_name() == "references")
    switch_state_back();
}

void App::draw_references_band(float line_h) {
  if (!references_band_)
    return;
  const float win_w = static_cast<float>(window_->size().first);
  // Header + rows must fit above the status bar (a short window shrinks the
  // list instead of painting its top off-screen).
  const std::size_t height_rows = std::max<std::size_t>(
      1, static_cast<std::size_t>(std::max(0.0f, layout_.status_top - 10.0f) /
                                  line_h) -
             1);
  const std::size_t rows =
      std::min({references_band_->refs.size(), std::size_t{12}, height_rows});
  const std::size_t band_rows = rows + 1;
  const float y = draw_band(static_cast<float>(band_rows) * line_h + 10.0f);
  const float text_y = y + 5.0f;
  std::string header;
  if (references_band_->mode == Refs_band::Mode::rename) {
    header = "Rename → \"" + references_band_->rename_to + "\" (" +
             std::to_string(references_band_->refs.size()) + " in " +
             std::to_string(references_band_->file_count) +
             " files) — Enter applies, Esc cancels";
  } else if (references_band_->pending) {
    header = "References (searching…)";
  } else {
    header =
        "References (" + std::to_string(references_band_->refs.size()) + ")";
  }
  backend_->draw_text(
      kMargin, text_y,
      fit_status_text(*backend_, header, win_w - 2.0f * kMargin), kStatusFg);
  backend_->set_clip(0.0f, y, win_w,
                     static_cast<float>(band_rows) * line_h + 10.0f);
  if (references_band_->pending) {
    backend_->clear_clip();
    return;
  }
  const std::size_t selected = references_band_->selected;
  const std::size_t first_row = selected >= rows ? selected - rows + 1 : 0;
  for (std::size_t i = 0; i < rows; ++i) {
    const std::size_t index = first_row + i;
    const float row_y = text_y + static_cast<float>(i + 1) * line_h + 2.0f;
    if (index == selected)
      backend_->draw_rect(0.0f, row_y, win_w, line_h, kCurrentLineBg);
    const render::Color base = index == selected ? kLineNoCurFg : kStatusFg;
    const Refs_band::Row_style *style =
        index < references_band_->row_styles.size()
            ? &references_band_->row_styles[index]
            : nullptr;
    if (style == nullptr || style->segments.empty() ||
        style->snippet_at >= references_band_->rows[index].size()) {
      backend_->draw_text(kMargin, row_y, references_band_->rows[index], base);
      continue;
    }
    const std::string prefix =
        references_band_->rows[index].substr(0, style->snippet_at);
    backend_->draw_text(kMargin, row_y, prefix, base);
    draw_segments(kMargin + backend_->measure_text(prefix), row_y,
                  style->segments, style->from, style->to, base);
  }
  backend_->clear_clip();
}

std::vector<render::Segment> App::syntax_segments(std::string_view text,
                                                  std::string_view lang) {
  std::vector<render::Segment> out;
  if (text.empty() || lang.empty())
    return out;
  // A throwaway document + engine over just this window: preview text has
  // no tab and no parse, and a 9-line scratch parse is cheap enough to run
  // once per band open / selection move.
  document::Document scratch;
  scratch.insert(0, text);
  syntax::Syntax_engine engine;
  if (!engine.open(lang, scratch))
    return out;
  document::PropertyIntervalTree props;
  for (const syntax::Span &span : engine.highlight_spans(0, text.size())) {
    document::PropertySpan prop;
    prop.start_byte = span.start_byte;
    prop.end_byte = span.end_byte;
    prop.source = "tree-sitter";
    prop.priority = 10;
    prop.props.emplace("face",
                       render::capture_style(applied_theme_, span.scope));
    props.insert(std::move(prop));
  }
  out = render::build_segments(text, 0, props.query(0, text.size()),
                               &applied_theme_.styles);
  return out;
}

float App::draw_segments(float x, float y,
                         const std::vector<render::Segment> &segments,
                         std::size_t from, std::size_t to, render::Color base) {
  for (const render::Segment &segment : segments) {
    const std::size_t seg_start = segment.doc_offset;
    const std::size_t seg_end = seg_start + segment.text.size();
    const std::size_t start = std::max(seg_start, from);
    const std::size_t stop = std::min(seg_end, to);
    if (stop <= start)
      continue;
    const std::string_view part(segment.text.data() + (start - seg_start),
                                stop - start);
    render::Color color = base;
    if (segment.style_id != 0) {
      const render::Style &style = applied_theme_.styles.get(segment.style_id);
      color = render::Color{style.r, style.g, style.b, style.a};
    }
    backend_->draw_text(x, y, part, color);
    x += backend_->measure_text(part);
  }
  return x;
}

bool App::build_ref_window(const lsp::Ref_location &ref,
                           std::vector<std::string> &lines,
                           std::size_t &highlight) {
  lines.clear();
  const std::size_t line = ref.start.line;
  const std::size_t begin = line > 4 ? line - 4 : 0;
  highlight = line - begin;
  const std::filesystem::path path = platform::uri_to_path(ref.uri);
  const Tab *target = path.empty() ? nullptr : find_tab_by_path(path.string());
  bool sliced = false;
  if (target != nullptr) {
    // Open tab: one bounded slice (the rope throws on an out-of-range
    // line, and a stale hit can point past EOF): the byte cap keeps the
    // window honest for normal lines, and any throw falls back to disk.
    try {
      const std::size_t from = target->doc.line_col_to_offset(begin, 0);
      const std::size_t to =
          std::min(target->doc.byte_length(), from + (8u << 10));
      const std::string text = target->doc.text_in_range(from, to);
      std::size_t at = 0;
      while (lines.size() < line + 5 - begin) {
        const std::size_t nl = text.find('\n', at);
        if (nl == std::string::npos) {
          if (at < text.size())
            lines.push_back(text.substr(at)); // the final partial line
          break;
        }
        lines.push_back(text.substr(at, nl - at));
        at = nl + 1;
      }
      sliced = true;
    } catch (const std::exception &) {
      sliced = false;
    }
  }
  if (!sliced && !path.empty()) {
    std::ifstream in(path, std::ios::binary);
    std::string text;
    std::size_t i = 0;
    while (i <= line + 4 && std::getline(in, text)) {
      if (i >= begin)
        lines.push_back(text);
      ++i;
    }
    for (std::string &l : lines)
      if (!l.empty() && l.back() == '\r')
        l.pop_back();
  }
  return !lines.empty();
}

void App::refresh_references_peek() {
  references_peek_.reset();
  if (!references_band_ || references_band_->refs.empty())
    return;
  const lsp::Ref_location &ref =
      references_band_->refs[references_band_->selected];
  Refs_peek peek;
  peek.title = references_band_->rows[references_band_->selected];
  if (!build_ref_window(ref, peek.lines, peek.highlight))
    return;
  if (peek.highlight >= peek.lines.size())
    return;
  if (references_band_->mode == Refs_band::Mode::rename) {
    // Show the new name where it will land: the hit line carries the
    // spliced text, and the recorded byte span is drawn green.
    const auto [begin, end] = splice_rename_line(
        peek.lines[peek.highlight], ref, references_band_->rename_to);
    peek.has_hit = true;
    peek.hit_from = begin;
    peek.hit_to = end;
  }
  const std::filesystem::path path = platform::uri_to_path(ref.uri);
  // One scratch parse colors the whole window; the per-line byte ranges
  // carve it for the row draws.
  std::string window;
  for (const std::string &l : peek.lines) {
    peek.line_ranges.emplace_back(window.size(), window.size() + l.size());
    window += l;
    window += '\n';
  }
  peek.segments =
      syntax_segments(window, syntax::language_for_path(path.string()));
  references_peek_ = std::move(peek);
}

void App::draw_references_peek(float line_h) {
  if (!references_peek_ || references_peek_->lines.empty())
    return;
  const float win_w = static_cast<float>(window_->size().first);
  const float width = std::min(win_w - 2.0f * kMargin, win_w * 0.62f);
  const float height =
      (static_cast<float>(references_peek_->lines.size()) + 1.0f) * line_h +
      10.0f;
  const float band_top = layout_.status_top - band_height();
  const float y = std::max(0.0f, band_top - height - 4.0f);
  backend_->draw_rect(kMargin, y, width, height, kPanelBg);
  backend_->draw_rect(kMargin, y, width, 1.0f, separator_color());
  const std::string title = fit_status_text(*backend_, references_peek_->title,
                                            width - 2.0f * kMargin);
  backend_->draw_text(kMargin * 2.0f, y + 5.0f, title, kStatusFg);
  backend_->set_clip(kMargin, y, width, height);
  for (std::size_t i = 0; i < references_peek_->lines.size(); ++i) {
    const float row_y = y + 5.0f + static_cast<float>(i + 1) * line_h + 2.0f;
    if (i == references_peek_->highlight)
      backend_->draw_rect(kMargin, row_y, width, line_h, kCurrentLineBg);
    const render::Color base =
        i == references_peek_->highlight ? kLineNoCurFg : kStatusFg;
    if (references_peek_->segments.empty() ||
        i >= references_peek_->line_ranges.size()) {
      backend_->draw_text(kMargin * 2.0f, row_y, references_peek_->lines[i],
                          base);
      continue;
    }
    const auto [from, to] = references_peek_->line_ranges[i];
    if (i == references_peek_->highlight && references_peek_->has_hit) {
      // The new name stands out in green: where on the line the change lands.
      const std::size_t line_bytes = references_peek_->lines[i].size();
      const std::size_t hit_begin =
          from + std::min(references_peek_->hit_from, line_bytes);
      const std::size_t hit_end =
          from + std::min(references_peek_->hit_to, line_bytes);
      float x = draw_segments(kMargin * 2.0f, row_y, references_peek_->segments,
                              from, hit_begin, base);
      const std::string_view hit(references_peek_->lines[i].data() +
                                     (hit_begin - from),
                                 hit_end - hit_begin);
      // Themed like the editor's match highlight (§3.4): the fallback is
      // only for a theme that omits the style.
      backend_->draw_text(x, row_y, hit,
                          ui::resolve_color(&applied_theme_.styles,
                                            "search.match", kRenameHitFg));
      x += backend_->measure_text(hit);
      draw_segments(x, row_y, references_peek_->segments, hit_end, to, base);
      continue;
    }
    draw_segments(kMargin * 2.0f, row_y, references_peek_->segments, from, to,
                  base);
  }
  backend_->clear_clip();
}

// -- internal file manager (C-x C-f / C-x C-d / workspace switch) ------------

namespace {

// One filtered candidate. `score` is 0 when no filter is active, so the
// stable sort keeps the model's own order (directories first, then names).
struct Browser_hit {
  const file::Browser_entry *entry;
  int score;
};

// The filter is edited like the fuzzy query: byte offsets never split a UTF-8
// sequence. `continuation(c)` is the keymap's lead-byte test.
void erase_before_caret(std::string &text, std::size_t &caret,
                        const auto &continuation) {
  if (caret == 0 || caret > text.size())
    return;
  std::size_t b = caret - 1;
  while (b > 0 && continuation(text[b]))
    --b;
  text.erase(b, caret - b);
  caret = b;
}

void erase_at_caret(std::string &text, std::size_t &caret,
                    const auto &continuation) {
  if (caret >= text.size())
    return;
  std::size_t e = caret + 1;
  while (e < text.size() && continuation(text[e]))
    ++e;
  text.erase(caret, e - caret);
}

} // namespace

void App::open_browser(const std::filesystem::path &dir, Browser_mode mode) {
  // One redirect surface at a time: route the outgoing cancel/no exactly like
  // open_fuzzy/open_prompt do, then switch states.
  if (prompt_) {
    Prompt outgoing = std::move(*prompt_);
    prompt_.reset();
    if (outgoing.cancel)
      outgoing.cancel();
  }
  discard_popups();
  if (fuzzy_) {
    fuzzy_.reset();
  }
  close_lsp_panels();
  cancel_pending();
  clear_preedit();

  Browser_popup popup;
  popup.mode = mode;
  if (!popup.model.set_dir(dir)) {
    show_status_notice("Cannot open " +
                       path_string(dir).value_or("<unrepresentable path>"));
    return;
  }
  browser_ = std::move(popup);
  browser_refilter();
  clear_superseded_redirect("browser");
  if (auto switched = states_.switch_to("browser"); !switched) {
    log_.warning("browser switch failed: " +
                 keymap::state::message(switched.error()));
    browser_.reset();
  } else {
    browser_->return_state = states_.previous_mode();
  }
}

void App::browser_refilter() {
  if (!browser_)
    return;
  browser_->visible.clear();
  const bool filtering = !browser_->filter.empty();
  const bool dirs_only = browser_->mode != Browser_mode::open_file;
  std::vector<Browser_hit> hits;
  std::vector<const file::Browser_entry *> parents;
  for (const file::Browser_entry &entry : browser_->model.entries()) {
    if (entry.name == "..") {
      // Unfiltered, ".." keeps its place at the top of the listing. While a
      // filter is active it moves to the END, so selection 0 is the first
      // real match and "type a name, Enter" acts on that entry instead of
      // silently climbing out of the directory.
      if (filtering)
        parents.push_back(&entry);
      else
        browser_->visible.push_back(&entry);
      continue;
    }
    // The directory modes list only what they act on: "open a directory" and
    // the workspace chooser never offer files.
    if (dirs_only && !entry.is_dir)
      continue;
    int score = 0;
    if (filtering &&
        !file::score_name(entry.name, browser_->filter, nullptr, &score))
      continue;
    hits.push_back({&entry, score});
  }
  // Directories first (they are the navigation), then the fuzzy ranking;
  // a stable sort preserves the model's case-insensitive name order on ties
  // and, with no filter, its entire order (every score is 0).
  std::stable_sort(hits.begin(), hits.end(),
                   [](const Browser_hit &a, const Browser_hit &b) {
                     if (a.entry->is_dir != b.entry->is_dir)
                       return a.entry->is_dir;
                     return a.score > b.score;
                   });
  for (const Browser_hit &hit : hits)
    browser_->visible.push_back(hit.entry);
  browser_->visible.insert(browser_->visible.end(), parents.begin(),
                           parents.end());
  // Any filter change re-anchors the selection on the first match; the typed
  // character is the intent, not where the selection happened to be.
  browser_->selected = 0;
}

void App::browser_enter() {
  if (!browser_ || browser_->visible.empty() ||
      browser_->selected >= browser_->visible.size())
    return;
  const file::Browser_entry entry = *browser_->visible[browser_->selected];
  if (entry.is_dir) {
    if (!browser_->model.set_dir(entry.path)) {
      show_status_notice("Cannot open " +
                         path_string(entry.path).value_or(entry.name));
      return;
    }
    browser_->filter.clear();
    browser_->caret = 0;
    browser_refilter();
    return;
  }
  // Files only exist in the open-file listing; the directory modes never
  // offer one (defensive: an entry list built before a mode change cannot
  // open a file by accident).
  if (browser_->mode != Browser_mode::open_file)
    return;
  // Capture the exit target and path BEFORE load_file: its mode/open hooks may
  // switch states, and the browser state's on_exit clears browser_ on the way
  // out. The popup stays open when the load is refused (dirty/saving/IO), so
  // the user can pick another path.
  const std::string return_to = browser_->return_state;
  const std::optional<std::string> narrow = path_string(entry.path);
  if (!narrow) {
    show_status_notice("Cannot open: unrepresentable path");
    return;
  }
  if (!load_file(*narrow))
    return;
  browser_.reset();
  if (states_.active_name() == "browser") {
    if (return_to.empty()) {
      switch_state_off();
    } else if (auto switched = states_.switch_to(return_to); !switched) {
      log_.warning("browser return failed: " +
                   keymap::state::message(switched.error()));
      switch_state_off();
    }
  }
  if (Editor_pane *editor = focused_editor_pane())
    focus_manager_.set_focus(editor->container->id());
}

void App::browser_choose() {
  if (!browser_ || browser_->mode != Browser_mode::choose_workspace)
    return;
  // The directory being VIEWED becomes the workspace: browsing is Enter, the
  // explicit "use this one" is Ctrl-Enter.
  const std::filesystem::path dir = browser_->model.dir();
  const std::string return_to = browser_->return_state;
  browser_.reset();
  if (states_.active_name() == "browser") {
    if (return_to.empty()) {
      switch_state_off();
    } else if (auto switched = states_.switch_to(return_to); !switched) {
      log_.warning("browser return failed: " +
                   keymap::state::message(switched.error()));
      switch_state_off();
    }
  }
  if (set_workspace(dir)) {
    show_status_notice("Workspace: " +
                       (workspace_root_string().empty()
                            ? std::string("<unrepresentable path>")
                            : workspace_root_string()));
  } else {
    show_status_notice("Cannot use " +
                       path_string(dir).value_or("<unrepresentable path>") +
                       " as the workspace");
  }
  if (Editor_pane *editor = focused_editor_pane())
    focus_manager_.set_focus(editor->container->id());
}

void App::browser_up() {
  if (!browser_)
    return;
  if (!browser_->model.up()) {
    show_status_notice("Already at the filesystem root");
    return;
  }
  browser_->filter.clear();
  browser_->caret = 0;
  browser_refilter();
}

void App::browser_backspace() {
  if (!browser_)
    return;
  if (browser_->filter.empty()) {
    // Nothing to erase: Backspace is the "climb out" key, so an empty
    // directory is never a dead end.
    browser_up();
    return;
  }
  const auto continuation = [](char c) {
    return (static_cast<unsigned char>(c) & 0xC0) == 0x80;
  };
  erase_before_caret(browser_->filter, browser_->caret, continuation);
  browser_refilter();
}

std::string App::browser_dir() const {
  if (!browser_)
    return {};
  return path_string(browser_->model.dir()).value_or("");
}

std::string App::browser_selected() const {
  if (!browser_ || browser_->selected >= browser_->visible.size())
    return {};
  return browser_->visible[browser_->selected]->name;
}

std::size_t App::browser_visible_size() const {
  return browser_ ? browser_->visible.size() : 0;
}

void App::draw_browser(float line_h) {
  if (!browser_)
    return;
  const float win_w = static_cast<float>(window_->size().first);
  const std::size_t rows = std::min(browser_->visible.size(), std::size_t{12});
  const std::size_t band_rows = rows == 0 ? 2 : rows + 1;
  const float y = draw_band(static_cast<float>(band_rows) * line_h + 10.0f);

  // Directory line: "<mode> <path>: <filter>" with the caret in the filter.
  const char *prefix = "Open ";
  if (browser_->mode == Browser_mode::open_directory)
    prefix = "Directory ";
  else if (browser_->mode == Browser_mode::choose_workspace)
    prefix = "Workspace ";
  const std::string dir_label =
      fit_status_text(*backend_, prefix + browser_dir() + ": ", win_w * 0.6f);
  const float text_y = y + 5.0f;
  draw_edit_line(kMargin, text_y, line_h, dir_label, browser_->filter,
                 browser_->caret);
  if (browser_->mode == Browser_mode::choose_workspace) {
    // The confirmation key is the only non-obvious part of the chooser.
    const std::string hint = "ctrl-enter: use this directory";
    const float hint_w = backend_->measure_text(hint);
    backend_->draw_text(win_w - kMargin - hint_w, text_y, hint, kStatusFg);
  }

  if (rows == 0) {
    backend_->draw_text(kMargin, text_y + line_h + 2.0f,
                        browser_->model.entries().empty() ? "empty directory"
                                                          : "no matches",
                        kStatusFg);
    return;
  }
  const std::size_t selected = browser_->selected;
  const std::size_t first_row = selected >= rows ? selected - rows + 1 : 0;
  for (std::size_t i = 0; i < rows; ++i) {
    const std::size_t index = first_row + i;
    const file::Browser_entry &entry = *browser_->visible[index];
    const float row_y = text_y + static_cast<float>(i + 1) * line_h + 2.0f;
    if (index == selected)
      backend_->draw_rect(0.0f, row_y, win_w, line_h, kCurrentLineBg);
    std::string label = entry.name;
    if (entry.is_dir)
      label += "/";
    backend_->draw_text(
        kMargin, row_y,
        fit_status_text(*backend_, label, win_w - 2.0f * kMargin),
        index == selected ? kLineNoCurFg : kStatusFg);
  }
  if (browser_->visible.size() > rows) {
    const std::string more =
        "+" + std::to_string(browser_->visible.size() - rows) + " more";
    const float more_w = backend_->measure_text(more);
    backend_->draw_text(win_w - kMargin - more_w, text_y, more, kStatusFg);
  }
}

// -- file operations ---------------------------------------------------------

std::optional<std::filesystem::path> App::file_selection() const {
  // A focused sidebar OWNS the target: with nothing selected it has no answer
  // and must not silently fall back to the open document (`d` would delete a
  // file the user never picked).
  if (focused_file_tree() != nullptr) {
    if (file_tree_.selected().empty())
      return std::nullopt;
    return absolute_path(file_tree_.selected());
  }
  if (tab().session.has_path()) {
    try {
      // Absolute so file_base_dir and resolve_typed_path() join onto one base
      // even when the document was opened with a relative path.
      return absolute_path(std::filesystem::path(tab().session.path()));
    } catch (const std::exception &) {
      return std::nullopt;
    }
  }
  return std::nullopt;
}

std::optional<std::filesystem::path> App::file_base_dir() const {
  std::error_code ec;
  if (const auto selection = file_selection()) {
    // A selected directory is its own base; a selected file's parent is.
    if (std::filesystem::is_directory(*selection, ec) && !ec)
      return *selection;
    return selection->parent_path();
  }
  // No selection and no document: fall back to the tree root itself, but only
  // when a valid root exists (an empty root must surface as a notice).
  if (file_tree_.root_node() != nullptr && !file_tree_.root().empty())
    return absolute_path(file_tree_.root());
  return std::nullopt;
}

std::optional<std::filesystem::path>
App::resolve_typed_path(const std::filesystem::path &base,
                        const std::string &typed) {
  if (typed.empty())
    return std::nullopt;
  std::filesystem::path path(typed);
  // A prefill carries the absolute base, so most submits are already
  // absolute; a bare name typed over it resolves inside the base directory.
  if (path.is_relative())
    path = base / path;
  return path.lexically_normal();
}

void App::refresh_tree_after_operation(const std::filesystem::path &select) {
  // Whole-tree refresh: create/rename/delete can touch any expanded node, and
  // this model's refresh preserves the expanded set and the selection.
  file_tree_.refresh();
  if (!select.empty())
    static_cast<void>(file_tree_.select_path(select));
}

bool App::apply_file_new(const std::filesystem::path &target, bool directory) {
  const auto text = path_string(target);
  if (!text) {
    status_notice_ = "Cannot use this path";
    return false;
  }
  const file::Result<void> created =
      directory ? file::create_directory(*text) : file::create_file(*text);
  if (!created) {
    status_notice_ = file::message(created.error());
    return false;
  }
  refresh_tree_after_operation(target);
  post_message(Severity::success,
               (directory ? "Created directory " : "Created file ") + *text);
  return true;
}

bool App::rename_on_disk(const std::filesystem::path &from,
                         const std::filesystem::path &to, const char *verb) {
  const auto from_text = path_string(from);
  const auto to_text = path_string(to);
  if (!from_text || !to_text) {
    status_notice_ = "Cannot use this path";
    return false;
  }
  // Which tabs hold the file is decided BEFORE the operation: the identity
  // compare needs both paths to still exist.
  const auto holders = tabs_holding(from);
  if (auto renamed = file::rename(*from_text, *to_text); !renamed) {
    status_notice_ = file::message(renamed.error());
    return false;
  }
  // An open document must move its tab(s) with it: otherwise a later save
  // writes the OLD name and the buffer is orphaned from the tree.
  if (tabs_follow_rename(holders, from, *to_text))
    update_title();
  refresh_tree_after_operation(to);
  post_message(Severity::success, std::string(verb) + " to " + *to_text);
  return true;
}

bool App::apply_file_rename(const std::filesystem::path &old_path,
                            const std::filesystem::path &new_path) {
  return rename_on_disk(old_path, new_path, "Renamed");
}

bool App::apply_file_delete(const std::filesystem::path &target) {
  const auto text = path_string(target);
  if (!text) {
    status_notice_ = "Cannot use this path";
    return false;
  }
  // Which tabs hold the file is decided BEFORE removing it: the identity
  // compare needs the file to exist.
  const auto holders = tabs_holding(target);
  // symlink_status, not is_directory: is_directory follows the link and would
  // send a symlink-to-directory to remove_directory, which rejects it as
  // not_a_directory. A link is removed as the link (remove_file).
  std::error_code ec;
  const auto status = std::filesystem::symlink_status(target, ec);
  const bool is_dir =
      !ec && status.type() == std::filesystem::file_type::directory;
  // Empty-directory-only by design: remove_directory refuses a populated
  // directory and the notice says why.
  const file::Result<void> removed =
      is_dir ? file::remove_directory(*text) : file::remove_file(*text);
  if (!removed) {
    status_notice_ = file::message(removed.error());
    return false;
  }
  // Deleting an open document leaves a live buffer naming a missing path;
  // drop the name (in every tab holding it) so a later save prompts for a
  // name instead of silently recreating the file just deleted.
  if (!holders.empty()) {
    // The registration was made under the tab's own spelling of the name
    // and under the operation's; both go. A background tab's notice waits
    // for its switch-in.
    const Tab *active = &tab();
    bool active_affected = false;
    for (Tab *holder : holders) {
      forget_path(*holder);
      if (holder != active)
        holder->external_change = Tab::External_change::deleted;
      active_affected |= holder == active;
    }
    unwatch_key(watch_key(target));
    if (active_affected)
      update_title();
  }
  refresh_tree_after_operation({});
  post_message(Severity::success, "Deleted " + *text);
  return true;
}

bool App::apply_file_copy(const std::filesystem::path &source,
                          const std::filesystem::path &destination) {
  const auto source_text = path_string(source);
  const auto destination_text = path_string(destination);
  if (!source_text || !destination_text) {
    status_notice_ = "Cannot use this path";
    return false;
  }
  if (auto copied = file::copy_file(*source_text, *destination_text); !copied) {
    status_notice_ = file::message(copied.error());
    return false;
  }
  // A copy leaves the original as the document's path.
  refresh_tree_after_operation(destination);
  post_message(Severity::success, "Copied to " + *destination_text);
  return true;
}

bool App::apply_file_move(const std::filesystem::path &source,
                          const std::filesystem::path &destination) {
  return rename_on_disk(source, destination, "Moved");
}

void App::start_file_new(bool directory) {
  const auto base = file_base_dir();
  if (!base) {
    status_notice_ = "No directory to create in";
    return;
  }
  const auto base_text = path_string(*base);
  if (!base_text) {
    status_notice_ = "Cannot use this path";
    return;
  }
  // Prefill with the base directory plus a separator: the user types the
  // name straight after it, and an absolute typed path still overrides it.
  std::filesystem::path prefill = *base;
  if (base_text->empty() ||
      (base_text->back() != '/' && base_text->back() != '\\'))
    prefill += std::filesystem::path::preferred_separator;
  const auto prefill_text = path_string(prefill);

  Prompt prompt;
  prompt.title = directory ? "New directory: " : "New file: ";
  prompt.buffer = prefill_text.value_or(*base_text);
  prompt.caret = prompt.buffer.size();
  prompt.cancel = [] {};
  const bool as_directory = directory;
  prompt.submit = [this, base = *base, as_directory](const std::string &typed) {
    const auto target = resolve_typed_path(base, typed);
    if (!target) {
      status_notice_ = "No path given";
      return;
    }
    static_cast<void>(apply_file_new(*target, as_directory));
  };
  open_prompt(std::move(prompt));
}

void App::start_file_rename() {
  const auto selection = file_selection();
  if (!selection) {
    status_notice_ = "No file selected";
    return;
  }
  const auto name = path_string(selection->filename());
  if (!name) {
    status_notice_ = "Cannot use this path";
    return;
  }
  Prompt prompt;
  prompt.title = "Rename to: ";
  prompt.buffer = *name;
  prompt.caret = prompt.buffer.size();
  prompt.cancel = [] {};
  prompt.submit = [this, old_path = *selection,
                   base = selection->parent_path()](const std::string &typed) {
    const auto target = resolve_typed_path(base, typed);
    if (!target) {
      status_notice_ = "No path given";
      return;
    }
    static_cast<void>(apply_file_rename(old_path, *target));
  };
  open_prompt(std::move(prompt));
}

void App::start_file_delete() {
  const auto selection = file_selection();
  if (!selection) {
    status_notice_ = "No file selected";
    return;
  }
  const auto text = path_string(*selection);
  if (!text) {
    status_notice_ = "Cannot use this path";
    return;
  }
  // The card appends its own " [y/N]" hint (the default is no), so the
  // confirmation reads "Delete <path>?" with Enter declining.
  open_modal_popup(
      "Delete", "Delete " + *text + "?", /*default_yes=*/false,
      [this, path = *selection] { static_cast<void>(apply_file_delete(path)); },
      [] {}, Severity::warn);
}

void App::start_file_copy(bool move) {
  const auto selection = file_selection();
  if (!selection) {
    status_notice_ = "No file selected";
    return;
  }
  const auto source_text = path_string(*selection);
  if (!source_text) {
    status_notice_ = "Cannot use this path";
    return;
  }
  Prompt prompt;
  prompt.title = move ? "Move to: " : "Copy to: ";
  prompt.buffer = *source_text;
  prompt.caret = prompt.buffer.size();
  prompt.cancel = [] {};
  prompt.submit = [this, source = *selection, base = selection->parent_path(),
                   move](const std::string &typed) {
    const auto target = resolve_typed_path(base, typed);
    if (!target) {
      status_notice_ = "No path given";
      return;
    }
    static_cast<void>(move ? apply_file_move(source, *target)
                           : apply_file_copy(source, *target));
  };
  open_prompt(std::move(prompt));
}

bool App::start_save(const std::string &path, bool save_as) {
  if (save_)
    return false;
  // Two tabs must never name one file: the watch registration, the disk
  // watcher's owner routing and the open-or-switch lookup all key by it.
  if (save_as) {
    if (Tab *other = find_tab_by_path(path);
        other != nullptr && other != &tab()) {
      status_notice_ = "That file is open in another tab";
      return false;
    }
  }
  // (B2) The veto hook: any callback returning boolean false abandons
  // this save with a status notice — the write (and the typing-run seal
  // below it) never happens.
  if (emit_script_hook(*this, "on_before_save", path)) {
    status_notice_ = "save canceled by hook";
    return false;
  }
  // Seal the open typing burst first: the snapshot seq must name a journal
  // node, and the saved bytes include that burst.
  tab().editor.end_typing_run();
  // (B3, ruling 8) format-before-save: the slot's replacement batch
  // applies as ONE undo group before the snapshot, so the saved bytes are
  // the formatted ones (and one undo step brings the user back). Any
  // failure — no slot, nil, an error, an empty or malformed batch — skips
  // formatting and saves as-is. This runs after the veto hook, on both
  // the save and save-as paths (they share start_save).
  if (script_ != nullptr) {
    if (auto edits = script_->format_before_save(tab().doc)) {
      std::vector<editor::Text_replacement> rows;
      rows.reserve(edits->size());
      for (script::Format_edit &edit : *edits)
        rows.push_back(editor::Text_replacement{edit.start, edit.finish,
                                                std::move(edit.text)});
      tab().editor.apply_replacements(std::move(rows), "format-before-save");
    }
  }
  const std::optional<std::uint64_t> token = tab().editor.save_point();
  document::Document_snapshot snapshot = tab().doc.snapshot();

  auto job = std::make_unique<Save_job>();
  job->owner = &tab(); // the completion routes back to this tab
  job->total = snapshot.byte_length;
  job->path = path;
  job->save_as = save_as;
  job->token = token;
  job->revision = snapshot.revision;

  // The worker touches only the immutable snapshot: no Document, no rope,
  // no Editor. The buffer stays editable while the write runs.
  Save_job *raw = job.get();
  job->thread = std::jthread([raw, snap = std::move(snapshot),
                              path](std::stop_token stop) {
    constexpr std::size_t kChunk = 1024 * 1024;
    history::Block_hash_builder blocks;
    file::Error error{file::Error_code::write_failed, path, 0,
                      "save cancelled"};
    auto written = file::write_atomic_stream(
        path, [&](const file::Sink &sink) -> file::Result<void> {
          const auto emit = [&](std::string_view chunk) {
            if (stop.stop_requested())
              return false;
            blocks.update(chunk);
            if (auto put = sink(chunk); !put) {
              error = put.error();
              return false;
            }
            raw->progress.fetch_add(chunk.size(), std::memory_order_relaxed);
            return true;
          };
          for (const auto &span : snap.spans) {
            bool ok = true;
            if (span.mapping) {
              for (std::uint64_t off = 0; off < span.length; off += kChunk) {
                const std::uint64_t n =
                    std::min<std::uint64_t>(kChunk, span.length - off);
                if (!emit(span.mapping->view(span.file_offset + off, n))) {
                  ok = false;
                  break;
                }
                // pages just copied out are not needed again this pass
                span.mapping->drop_cache(span.file_offset + off, n);
              }
            } else {
              const std::string_view text = span.text;
              for (std::size_t off = 0; off < text.size(); off += kChunk) {
                if (!emit(text.substr(off, kChunk))) {
                  ok = false;
                  break;
                }
              }
            }
            if (!ok)
              return std::unexpected(error);
          }
          return {};
        });
    Save_outcome outcome;
    if (written)
      outcome.blocks = blocks.finish();
    outcome.written = std::move(written);
    std::lock_guard<std::mutex> lock(raw->mutex);
    raw->outcome = std::move(outcome);
  });
  save_ = std::move(job);
  return true;
}

void App::trim_heap() { platform::trim_heap(); }

void App::debug_memory_dump(const char *when) const {
  if (std::getenv("OTTER_DEBUG_MEM") == nullptr)
    return;
  std::size_t rss_kb = 0;
  if (FILE *f = fopen("/proc/self/statm", "r")) {
    long total_pages = 0;
    long resident = 0;
    if (fscanf(f, "%ld %ld", &total_pages, &resident) == 2)
      rss_kb = static_cast<std::size_t>(resident) * 4; // 4 KiB pages
    fclose(f);
  }
  const platform::Allocator_stats alloc = platform::allocator_stats();
  if (alloc.known)
    fprintf(stderr,
            "[mem] %s rss=%.1fMiB inuse=%.1fMiB arena=%.1fMiB mmap=%.1fMiB "
            "%s\n",
            when, rss_kb / 1024.0, alloc.in_use / 1048576.0,
            alloc.arena / 1048576.0, alloc.mmapped / 1048576.0,
            tab().editor.debug_memory().c_str());
  else
    fprintf(stderr, "[mem] %s rss=%.1fMiB allocator=n/a %s\n", when,
            rss_kb / 1024.0, tab().editor.debug_memory().c_str());
}

std::vector<std::string> App::sample_progress() const {
  Progress_readings readings;
  readings.saving = save_ != nullptr;
  readings.save_percent = save_percent();
  readings.cutting = tab().editor.has_pending_edit_job();
  readings.cut_percent = tab().editor.pending_edit_percent();
  readings.replaying = tab().editor.history_replay_active();
  readings.replay_redo = tab().editor.history_replay_redo();
  readings.replay_percent = tab().editor.history_replay_percent();
  readings.pasting = tab().editor.paste_active();
  readings.paste_percent = tab().editor.paste_percent();
  readings.paste_pending = tab().editor.paste_pending();
  return otter::app::progress_badges(readings);
}

void App::sample_completions() {
  for (const auto &t : tabs_) {
    const editor::Editor &editor = t->editor;
    if (const auto done = t->paste_tracker.sample(editor.paste_active(),
                                                  editor.paste_total())) {
      // The badge vanishing is the signal for a small paste; a large one gets
      // the positive toast the docs promise (docs/notifications.md §3c).
      if (done->bytes >= kProgressive_paste_min)
        post_message(Severity::success, "Pasted " + format_size(done->bytes));
    }

    const std::optional<editor::Editor::Pending_edit_info> cut =
        editor.pending_edit_info();
    if (const auto done = t->cut_tracker.sample(cut && cut->completes_as_cut,
                                                cut ? cut->total : 0)) {
      if (done->bytes >= kCut_toast_min)
        post_message(Severity::success, "Cut " + format_size(done->bytes));
    }

    if (const auto done = t->replay_tracker.sample(
            editor.history_replay_active(), editor.history_replay_bytes(),
            editor.history_replay_redo())) {
      // A metadata-only chain would read "0 KiB": stay silent. A quick replay
      // is already its own feedback through the content change.
      const auto elapsed = std::chrono::steady_clock::now() - done->started;
      if (elapsed >= kReplay_toast_min && done->bytes > 0)
        post_message(Severity::success, (done->redo ? "Redid " : "Undid ") +
                                            format_size(done->bytes));
    }
  }
}

bool App::service_save() {
  if (!save_)
    return false;
  std::optional<Save_outcome> outcome;
  {
    std::lock_guard<std::mutex> lock(save_->mutex);
    if (!save_->outcome)
      return false;
    outcome = std::move(*save_->outcome);
    save_->outcome.reset();
  }
  save_->thread.join();

  const std::string path = save_->path;
  const bool save_as = save_->save_as;
  const std::optional<std::uint64_t> token = save_->token;
  const std::uint64_t revision = save_->revision;
  // The tab the snapshot came from. It is still open: close_tab refuses a
  // tab whose save is in flight. It may no longer be the active one (the
  // user switched tabs mid-save), so every buffer write below goes to it
  // by address, never through tab().
  Tab *owner = save_->owner;
  save_.reset(); // the worker is joined
  // One read, before anything below can close `owner`: every drift check
  // compares against the revision the worker snapshotted, and the quit gate
  // must not touch `owner` after a latch close tore it down.
  const bool at_saved_revision = owner->doc.revision() == revision;
  // The close intent, read before the save hooks run: a hook that executes
  // a command (e.g. tab_close) can tear `owner` down mid-completion, so the
  // latch below must not read the flag through `owner` afterwards. The id is
  // hoisted with it (and while `owner` is provably live) for the same
  // reason: the retry card and the close branch outlive this frame's
  // liveness proof and must re-locate the tab by identity, never by a
  // possibly-freed pointer.
  const bool wants_close = owner->close_after_save;
  const std::uint64_t owner_id = owner->id;

  if (!outcome->written) {
    const std::string why = file::message(outcome->written.error());
    log_.error("save failed for " + path + ": " + why);
    // Keep the sticky error (the failure must not vanish on its own) and
    // offer the retry on a modal card. The action must be non-throwing, like
    // every command handler. Retry dismisses the failure it answers and
    // re-runs the same save; Esc leaves the message alone.
    const std::uint64_t message_id =
        post_message(Severity::error, "Save failed — " + why);
    open_action_popup(
        "Save failed", why,
        {Popup_action{"Retry save",
                      [this, path, save_as, owner_id, message_id] {
                        // The retry saves the SAME buffer: its
                        // tab must still exist (it can have
                        // been closed after this job ended).
                        // Re-locate by the hoisted monotonic id
                        // — the captured pointer may be dead.
                        // The dead-tab case keeps its own
                        // dismissal here; everything else is
                        // the shared activate-before-save
                        // validation.
                        if (!index_of_tab(owner_id)) {
                          notifications_.dismiss(message_id);
                          return;
                        }
                        if (!activate_for_save_by_id(owner_id))
                          return; // refused: the error stays up
                        // Only a retry that actually started
                        // consumes the failure it answers; a
                        // refused start (another save in
                        // flight) leaves the sticky error up.
                        if (start_save(path, save_as))
                          notifications_.dismiss(message_id);
                      }}},
        Severity::error);
  } else {
    bool history_warned = false;
    if (!outcome->written->empty())
      deferred_unlink_ = *outcome->written; // Windows: old file moved aside
    if (save_as) {
      const std::string old_path = owner->session.path();
      owner->session.adopt(path);
      // The buffer changed identity: watch the new name, not the old one.
      // Do this before the suppression note so the fresh registration is
      // what the note applies to.
      rewatch_path(old_path, path);
      // The row's path changed identity: the throttled session write must
      // know.
      note_session_change();
    }
    // Our own temp+rename save lands as events; suppress them for a short
    // window so a subsequent external change is not lost behind them.
    note_save_for_watch(path, history::now_ms());
    history::Save_anchor anchor;
    anchor.blocks = std::move(outcome->blocks);
    if (auto meta = platform::file_metadata(path); meta)
      anchor.meta = *meta;
    // Edits made while the worker wrote are not in the file: keep dirty.
    if (at_saved_revision)
      owner->doc.mark_clean();
    // The notice lane belongs to the ACTIVE tab: a background owner's
    // completion leaves whatever the user is looking at alone.
    if (owner == &tab())
      status_notice_.clear();
    if (save_as) {
      // the buffer changed identity: carry its history to the new path's
      // journal (an untitled or streamed RAM history migrates here)
      const std::string undo_dir = history::undo_dir_for(path);
      if (!undo_dir.empty()) {
        if (auto moved =
                owner->editor.relocate_history(undo_dir, anchor, token);
            !moved) {
          // the bytes are saved; the old path's history stays behind (a
          // live instance owns the target, or the target is not writable)
          log_.warning("save-as: " + history::message(moved.error()));
          post_message(Severity::warn,
                       "Saved — undo history did not move to the new path");
          history_warned = true;
          owner->history_deferred_dir = undo_dir; // retry on the next save
        } else {
          owner->history_deferred_dir.clear();
        }
      } else {
        owner->editor.mark_saved(anchor,
                                 token); // no usable data dir: RAM anchor
        owner->history_deferred_dir.clear();
      }
    } else {
      history_warned = finish_save_history(*owner, anchor, token);
    }
    // Completion signal: a plain save's badge vanishing is otherwise the
    // only feedback, so success names the outcome. The undo-history warning
    // (if the same completion posted one) already says the bytes landed, so
    // it stands alone.
    if (!history_warned)
      post_message(Severity::success, "Saved");
    update_title();
    // (B2) The save hooks (path argument), once the write landed and the
    // history anchor settled — save and save-as both pass here. They fire
    // for a background owner too (the file WAS saved): the hooks get the
    // path, while otter.buffer still names the ACTIVE tab.
    static_cast<void>(emit_script_hook(*this, "on_save", path));
    static_cast<void>(emit_script_hook(*this, "on_after_save", path));
    debug_memory_dump("save");
    trim_heap();
  }
  // A close the user confirmed with Save. The intent lives ON the owner tab
  // (Tab::close_after_save), so this completion can only ever act on the
  // tab it wrote: a different tab's save cannot close a tab it does not
  // own, and a failed write leaves the intent for that tab's next save.
  // Consume it after the outcome branch (mark_clean, the notice lane and
  // the history anchor settled) and BEFORE the quit gate: a confirmed close
  // of the last tab appends a fresh untitled whose clean state is what lets
  // the quit gate run. The intent and the id were hoisted before the hooks
  // ran, and a hook may have closed this very tab since (a command tears
  // `owner` down): re-locate by id before the first dereference — the
  // captured pointer itself may be dead. A gone tab has nothing left to
  // close, so only a live one reaches the branches below; the quit gate
  // reads only hoisted values either way.
  if (wants_close && outcome->written) {
    if (const auto index = index_of_tab(owner_id)) {
      Tab &owner_tab = *tabs_[*index];
      if (!at_saved_revision) {
        owner_tab.close_after_save = false;
        post_message(Severity::warn,
                     "Buffer changed while saving — close again to confirm");
      } else if (unsaved(owner_tab)) {
        // Defensive: mark_clean ran above on the same condition, so only a
        // hook that edited the buffer mid-completion reaches this. Name the
        // state instead of silently dropping the confirmed close.
        owner_tab.close_after_save = false;
        post_message(Severity::warn, std::string(kUnsaved_close_notice));
      } else if (owner_tab.editor.has_pending_edit_job() ||
                 save_in_flight_for(owner_tab)) {
        // A cut job still writes the owner after the save: keep the tab
        // until it drains.
        owner_tab.close_after_save = false;
        post_message(Severity::warn, std::string(kBusy_close_notice));
      } else {
        static_cast<void>(teardown_tab(owner_id));
      }
    }
  }
  // The revision and the discard below name the buffer the worker wrote
  // (the owner's); the quit gates wait for every tab's cut job and the
  // active tab's streaming edit.
  if (quit_after_save_ && !save_ && !any_tab_busy() &&
      !active_streaming_edit()) {
    quit_after_save_ = false;
    if (quit_forget_after_save_) {
      quit_forget_after_save_ = false;
      // quit_forget named the snapshot the worker is writing, not the edits
      // that landed after it (or a failed write, which saved nothing).
      // Discarding now would lose those silently, so re-ask through the
      // normal unsaved guard.
      if (!outcome->written || !at_saved_revision) {
        request_quit();
      } else {
        // The anchor (if the write succeeded) is the new base: discarding
        // now moves the journal to the saved bytes, not their predecessor.
        discard_all_unsaved();
        quit_requested_ = true;
      }
    } else {
      request_quit();
    }
  }
  return true;
}

void App::stop_save() {
  if (!save_)
    return;
  save_->thread.request_stop();
  save_->thread.join();
  save_.reset();
}

int App::save_percent() const {
  if (!save_ || save_->total == 0)
    return 100;
  const std::size_t done =
      std::min(save_->progress.load(std::memory_order_relaxed), save_->total);
  return static_cast<int>(done * 100 / save_->total);
}

bool App::finish_save_history(Tab &owner, const history::Save_anchor &anchor,
                              std::optional<std::uint64_t> token) {
  if (!owner.history_deferred_dir.empty()) {
    if (auto attached = owner.editor.relocate_history(
            owner.history_deferred_dir, anchor, token);
        !attached) {
      log_.warning("history attach failed: " +
                   history::message(attached.error()));
      post_message(Severity::warn,
                   "Saved — undo history did not attach to this path");
      return true; // retried on the next save
    }
    owner.history_deferred_dir.clear();
    return false;
  }
  owner.editor.mark_saved(anchor, token);
  return false;
}

void App::note_history_error(const std::optional<history::Error> &error) {
  if (!error)
    return;
  // editing still works, only persistence is lost
  log_.warning("undo history unavailable: " + history::message(*error));
  status_notice_ = error->code == history::Error_code::locked
                       ? "Undo history in use by another instance"
                       : "Undo history unavailable — see log";
}

void App::try_remove_aside() {
  if (deferred_unlink_.empty())
    return;
  std::error_code ec;
  std::filesystem::remove(deferred_unlink_, ec);
  if (!ec || !std::filesystem::exists(deferred_unlink_, ec))
    deferred_unlink_.clear();
}

void App::update_title() {
  if (!window_)
    return; // pre-run loads: run() titles the window once it exists
  std::string title = "Otter — " + tab().session.display_name();
  if (doc_dirty())
    title += " •";
  window_->set_title(title);
  title_dirty_ = doc_dirty();
}

void App::apply_theme() {
  render::apply_theme(theme_, applied_theme_);
  // The terminal resolves its foreground/background/cursor/selection from
  // the same table; the engine is told the palette at (re)creation too.
  if (terminal_view_ != nullptr)
    terminal_view_->apply_palette(applied_theme_.styles);
  // (B2) The theme hook: after the style table rebuilt. Null-safe — the
  // constructor's first application has no engine yet, so Lua hears the
  // startup theme through run()'s post-load_all re-application.
  static_cast<void>(emit_script_hook(*this, "on_theme_changed"));
}

void App::arm_swallow(const key::Key &k) {
  swallow_next_text_ = text_producing(k);
  swallow_composed_ =
      swallow_next_text_ && sdl::composes_alt() && (k.mods & key::mod_alt) != 0;
}

void App::sync_text_input() {
  if (!window_)
    return;
  const keymap::state::State *active = states_.active();
  // insert (no state) and redirect-with-a-line (M-x, a prompt) want text/IME
  // input; swallow (NORMAL/VISUAL) must keep the IME from stealing the
  // alphabet. A redirect state with NO text hook is a yes/no popup: it has
  // no field to compose into, and an active IME would otherwise swallow y/n
  // before the keymap saw them. A non-editor panel focus stops input
  // regardless — UNLESS its widget asks for text (the terminal: composed
  // characters and IME commits are program input).
  const bool panel_wants_text =
      panel_owns_keyboard() && keyboard_panel()->wants_text_input();
  const bool wants_text =
      active == nullptr ||
      active->text_input_policy == keymap::state::Text_input_policy::insert ||
      (active->text_input_policy ==
           keymap::state::Text_input_policy::redirect &&
       active->on_text_input);
  const bool want = panel_wants_text || (!panel_owns_keyboard() && wants_text);
  if (want == text_input_on_)
    return;
  text_input_on_ = want;
  // A consumed printable arms the one-shot swallow guard for its paired
  // text event. Turning text input OFF means that event never arrives, so
  // drop the guard with the transition. Turning it ON keeps it ONLY for a
  // macOS composed Option chord: that transition is usually caused by the
  // very key that produced the text (opening M-x from a text-less NORMAL
  // state would otherwise leak "≈" into the prompt, so the typed command
  // became "≈quit_forget" and nothing ran). Any other guard must go: the
  // first IME commit after entering insert mode is real text.
  if (!want || !swallow_composed_) {
    swallow_next_text_ = false;
    swallow_composed_ = false;
  }
  if (want)
    window_->start_text_input();
  else
    window_->stop_text_input();
}

void App::set_preedit(std::string_view text, std::size_t start,
                      std::size_t length) {
  preedit_.assign(text);
  if (preedit_.empty()) {
    clear_preedit();
    return;
  }
  preedit_cursor_ = utf8_byte_at(preedit_, start);
  preedit_sel_end_ = utf8_byte_at(preedit_, start + length);
  if (preedit_sel_end_ < preedit_cursor_)
    std::swap(preedit_sel_end_, preedit_cursor_);
}

void App::clear_preedit() {
  preedit_.clear();
  preedit_cursor_ = 0;
  preedit_sel_end_ = 0;
}

void App::draw() {
  // Render-phase latch: the draw loops hold raw pane/tab pointers, so any
  // close landing inside a render-phase Lua ask (tabbar.render, visible
  // rules) would free them mid-frame. Closes funnel through the two seams
  // below, which refuse while the latch is set.
  struct Render_phase_guard {
    bool &flag;
    explicit Render_phase_guard(bool &f) : flag(f) { f = true; }
    ~Render_phase_guard() { flag = false; }
  } render_phase_guard{render_phase_};
  // Incremental composition: while a frame target exists the whole frame is
  // painted into it and copies back once at the end. `terminal_only` (set by
  // the run loop when the only dirty source was terminal output) narrows the
  // pass to the terminal's rect; everything outside it keeps last frame's
  // pixels. Without a target — or when binding fails — the direct-to-window
  // path runs exactly as before.
  // A terminal opened before run() (the benchmark and Lua both do) cannot
  // create the target yet — no window/backend exist. Create it lazily on the
  // first frame that actually shows the terminal.
  if (frame_target_ == nullptr && terminal_container_ != nullptr &&
      terminal_container_->visible())
    static_cast<void>(ensure_frame_target());
  bool use_target = frame_target_ != nullptr;
  const bool terminal_only = use_target && frame_terminal_only_;
  if (render_stats_enabled() && terminal_only)
    ++g_render_stats.terminal_only_frames;
  frame_terminal_only_ = false;
  if (use_target) {
    static_cast<void>(ensure_frame_target());
    use_target =
        frame_target_ != nullptr && backend_->bind_target(frame_target_.get());
  }
  const bool render_stats = render_stats_enabled();
  const auto stats_begin = render_stats
                               ? std::chrono::steady_clock::now()
                               : std::chrono::steady_clock::time_point{};
  const float line_h = backend_->line_height();
  // The editor body reports the document-line span it draws. Visual rows are
  // the scroll unit, so a wrapped window must not feed a row count into the
  // property pass or the visible-range edge below (wrapping would inflate
  // the range, not shrink it). Split panes each draw their own window: the
  // property pass covers every visible pane, while the script edge and the
  // status readouts follow the FOCUSED pane.
  struct Pane_span {
    Editor_pane *pane = nullptr;
    std::size_t first_line = 0;
    std::size_t last_line = 0;
    std::size_t visible = 0;
    std::size_t first_byte = 0;
    std::size_t last_byte = 0;
  };
  const auto span_of = [this](Editor_pane &pane) {
    Pane_span span;
    span.pane = &pane;
    span.first_line = pane.view->first_line();
    span.last_line = pane.view->last_visible_line();
    span.visible = span.last_line >= span.first_line
                       ? span.last_line - span.first_line + 1
                       : 0;
    span.first_byte = pane.view->viewport().line_offset(span.first_line);
    if (pane.tab() == nullptr)
      return span; // zero span: an emptied pane must not deref a null tab
    const std::size_t vis_last = span.first_line + span.visible;
    const document::Document &doc = pane.tab()->doc;
    span.last_byte = doc.line_exists(vis_last)
                         ? doc.byte_offset_of_line(vis_last)
                         : doc.byte_length();
    return span;
  };
  std::vector<Pane_span> pane_spans;
  for (const auto &pane : editor_panes_) {
    if (pane->container == nullptr || !pane->container->visible() ||
        pane->container->rect().empty() || pane->tab() == nullptr)
      continue;
    pane_spans.push_back(span_of(*pane));
  }
  // The focused window (or the primary body when the focus sits elsewhere)
  // drives the script range edge and the stats line.
  const Pane_span focus_span = [&] {
    if (Editor_pane *focused = focused_editor_pane())
      if (focused->tab() != nullptr)
        return span_of(*focused);
    return span_of(primary_pane());
  }();
  const std::size_t first_line = focus_span.first_line;
  const std::size_t last_line = focus_span.last_line;
  const std::size_t visible = focus_span.visible;
  const bool echo_mode = echo_active();

  // The render chain lives here (ruling 15): on_before_render fires at
  // draw entry along the focused document's canonical mode stack.
  std::vector<std::string> mode_stack = script_ != nullptr
                                            ? script_->focused_mode_stack()
                                            : std::vector<std::string>{};
  if (script_ != nullptr)
    static_cast<void>(script_->emit_hook(
        "on_before_render", std::span<const std::string>(mode_stack)));

  // Mergeable render edges (ruling 4): the visible window's (first line,
  // document-line count) pair queues on_visible_range_changed on change.
  if (const std::pair<std::size_t, std::size_t> range{first_line, visible};
      range != last_visible_range_) {
    last_visible_range_ = range;
    queue_script_hook("on_visible_range_changed");
  }

  // Render properties are per pane: every visible pane gets its own
  // window's syntax/Lua/LSP spans from its own buffer. The single
  // Syntax_engine is switched between the distinct visible buffers (parked
  // trees resume) and left on the focused tab afterwards.
  const auto load_syntax = [this](Tab &t) {
    if (syntax_tab_ == &t)
      return;
    if (syntax_tab_ != nullptr)
      syntax_.park(syntax_tab_->id, syntax_tab_->doc);
    syntax_tab_ = &t;
    if (!t.session.has_path())
      return;
    const auto lang = syntax::language_for_path(t.session.path());
    if (lang.empty())
      return;
    if (!syntax_.resume(t.id, t.doc, lang)) {
      if (auto opened = syntax_.open(lang, t.doc); !opened)
        log_.warning("syntax highlighting unavailable: " +
                     syntax::message(opened.error()));
    }
  };
  std::unordered_map<Editor_pane *, document::PropertyIntervalTree>
      pane_properties;
  // Sub-phase timing for the prep stage (OTTER_RENDER_STATS): the syntax
  // query, the per-span property build and the Lua rule pass are the three
  // candidates when `prep` dominates a frame.
  const auto prep_mark = [render_stats] {
    return render_stats ? std::chrono::steady_clock::now()
                        : std::chrono::steady_clock::time_point{};
  };
  const auto prep_syntax_begin = prep_mark();
  auto span_build_begin = prep_syntax_begin;
  const auto collect_syntax = [&](Tab &t, std::size_t from, std::size_t to,
                                  std::vector<syntax::Span> &out) {
    // Windowed parsing: only a streamed document needs this (heap documents
    // were parsed whole at open); it is a no-op inside the current window.
    const auto window_begin = render_stats
                                  ? std::chrono::steady_clock::now()
                                  : std::chrono::steady_clock::time_point{};
    syntax_.ensure_window(from, to, t.doc);
    if (render_stats)
      g_render_stats.window_ns += static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(
              std::chrono::steady_clock::now() - window_begin)
              .count());
    const auto query_begin = render_stats
                                 ? std::chrono::steady_clock::now()
                                 : std::chrono::steady_clock::time_point{};
    std::vector<syntax::Span> spans = syntax_.highlight_spans(from, to);
    if (render_stats)
      g_render_stats.syntax_query_ns += static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(
              std::chrono::steady_clock::now() - query_begin)
              .count());
    if (render_stats)
      g_render_stats.spans_built += spans.size();
    out.insert(out.end(), std::make_move_iterator(spans.begin()),
               std::make_move_iterator(spans.end()));
  };
  for (const Pane_span &span : pane_spans) {
    Tab *pane_tab = span.pane->tab();
    if (pane_tab == nullptr)
      continue;
    document::PropertyIntervalTree &properties = pane_properties[span.pane];
    const std::size_t visible_rows = span.visible;
    const std::uint64_t revision = pane_tab->doc.revision();
    const Syntax_cache_key cache_key{span.pane->pane_no, pane_tab->id};
    auto cache_it = syntax_cache_.find(cache_key);
    const bool cache_hit = cache_it != syntax_cache_.end() &&
                           cache_it->second.revision == revision &&
                           cache_it->second.first_byte == span.first_byte &&
                           cache_it->second.last_byte == span.last_byte &&
                           cache_it->second.visible_rows == visible_rows;
    const std::vector<syntax::Span> *pane_syntax = nullptr;
    if (cache_hit) {
      pane_syntax = &cache_it->second.spans;
    } else {
      load_syntax(*pane_tab);
      std::vector<syntax::Span> fresh;
      if (span.last_byte <= span.first_byte ||
          span.last_byte - span.first_byte <= kLineDrawBytes * visible_rows) {
        collect_syntax(*pane_tab, span.first_byte, span.last_byte, fresh);
      } else {
        // A line drawn whole extends the run through its '\n'; a truncated
        // line closes the run before its skipped middle, and the next whole
        // line opens a new one.
        std::size_t run_from = span.first_byte;
        bool run_open = true;
        for (std::size_t i = 0; i < visible_rows; ++i) {
          const std::size_t line = span.first_line + i;
          const std::size_t ls = span.pane->view->viewport().line_offset(line);
          const std::size_t line_bytes =
              span.pane->view->viewport().line_text(line).size();
          if (line_bytes <= kLineDrawBytes) {
            if (!run_open) {
              run_from = ls;
              run_open = true;
            }
            continue;
          }
          if (!run_open)
            run_from = ls;
          collect_syntax(*pane_tab, run_from, ls + kLineDrawBytes, fresh);
          run_open = false;
        }
        if (run_open)
          collect_syntax(*pane_tab, run_from, span.last_byte, fresh);
      }
      Syntax_window_cache entry;
      entry.revision = revision;
      entry.first_byte = span.first_byte;
      entry.last_byte = span.last_byte;
      entry.visible_rows = visible_rows;
      entry.spans = std::move(fresh);
      Syntax_window_cache &slot = syntax_cache_[cache_key];
      slot = std::move(entry);
      pane_syntax = &slot.spans;
    }
    span_build_begin = prep_mark();
    for (const syntax::Span &syntax_span : *pane_syntax) {
      document::PropertySpan prop;
      prop.start_byte = syntax_span.start_byte;
      prop.end_byte = syntax_span.end_byte;
      prop.source = "tree-sitter";
      prop.priority = 10;
      prop.props.emplace(
          "face", render::capture_style(applied_theme_, syntax_span.scope));
      properties.append(std::move(prop));
    }
    if (render_stats &&
        span_build_begin != std::chrono::steady_clock::time_point{}) {
      g_render_stats.span_build_ns += static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(
              std::chrono::steady_clock::now() - span_build_begin)
              .count());
    }
    // Script rules (rulings 2/3) join between syntax and diagnostics: one
    // budgeted pass per pane; failures log rate-limited and never break the
    // frame.
    const auto prep_rules_begin = prep_mark();
    if (script_ != nullptr)
      script_->run_visible_rules(pane_tab->doc, span.first_byte, span.last_byte,
                                 properties);
    if (render_stats &&
        prep_rules_begin != std::chrono::steady_clock::time_point{}) {
      g_render_stats.rules_ns += static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(
              std::chrono::steady_clock::now() - prep_rules_begin)
              .count());
    }
    // LSP diagnostics (priority 100) paint over syntax colors. A zero-width
    // range (e.g. "expected ;") gets one byte so it stays visible.
    const std::string lsp_uri = lsp_.uri_for(pane_tab->doc);
    if (!lsp_uri.empty()) {
      for (const lsp::Diagnostic *diagnostic :
           lsp_.diagnostics().query(lsp_uri, span.first_byte, span.last_byte)) {
        document::PropertySpan prop;
        prop.start_byte = diagnostic->start_byte;
        prop.end_byte =
            std::max(diagnostic->end_byte, diagnostic->start_byte + 1);
        prop.source = "lsp:diag";
        prop.priority = 100;
        prop.props.emplace("face",
                           diagnostic_face(applied_theme_, *diagnostic));
        properties.append(std::move(prop));
      }
    }
  }
  if (render_stats &&
      prep_syntax_begin != std::chrono::steady_clock::time_point{}) {
    g_render_stats.syntax_ns += static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - prep_syntax_begin)
            .count());
  }
  // Leave the engine on the focused buffer for commands and the next frame.
  if (syntax_tab_ != &tab())
    load_syntax(tab());
  // Every selection paints its own range in the panel; the caret block may
  // be scrolled out of view while a selection is not. The signature edge
  // below only needs the integer fields.
  const auto selections = tab().editor.selections();
  // Selection edge (ruling 4): an integer-only signature (no rope walks)
  // detects change between frames; a difference queues the mergeable
  // on_selection_change.
  std::vector<Selection_sig> selection_sig;
  selection_sig.reserve(selections.size());
  for (const editor::Selection &sel : selections)
    selection_sig.push_back(
        {sel.anchor.byte(), sel.caret.byte(), sel.linewise, sel.selecting});
  if (selection_sig != last_selection_sig_) {
    last_selection_sig_ = selection_sig;
    queue_script_hook("on_selection_change");
  }

  if (use_target && terminal_only && terminal_container_ != nullptr) {
    const ui::Rect &r = terminal_container_->rect();
    backend_->set_clip(r.x, r.y, r.w, r.h);
    backend_->draw_rect(r.x, r.y, r.w, r.h, {30, 30, 30, 255});
    backend_->clear_clip();
  } else {
    backend_->clear({30, 30, 30, 255});
  }
  const auto phase_prep = std::chrono::steady_clock::now();

  // Panels paint in the layout's PRE-ORDER (first painted first, so the
  // last entry is topmost). Every panel forwards to its content widget; the
  // editor body paints itself (gutter, band, wrapped rows, selections, IME
  // preedit and carets), and App supplies only the per-frame state it owns
  // (theme, property tree, composition, echo) through Chrome. Hidden leaves
  // are absent from the list entirely, so nothing paints outside its slot.
  for (const auto &pane : editor_panes_)
    pane->view->set_frame(
        {echo_mode, preedit_, preedit_cursor_, preedit_sel_end_});
  // Highlights are viewport-scoped: a scroll invalidates them even when the
  // query and the document did not change. Every pane tracks its own first
  // painted line.
  if (search_query_) {
    for (const auto &pane : editor_panes_) {
      if (pane->container == nullptr || !pane->container->visible())
        continue;
      if (pane->view->first_line() != pane->search_highlight_first_line)
        search_highlights_dirty_ = true;
    }
  }
  if (search_highlights_dirty_)
    refresh_search_highlights();
  const ui::Chrome chrome{&applied_theme_.styles, &applied_theme_};
  // A copy: a render slot can destroy the panel being painted, and the
  // destroy rebuilds layout_.panels mid-loop (the remove_leaf recompute), so
  // the range-for would read destroyed elements for the rest of the frame —
  // iterate the snapshot instead and let find() skip the departed id. (Same
  // shape as the rollback sweep's created-list copy.)
  const std::vector<ui::Panel_rect> paint_order = layout_.panels;
  for (const ui::Panel_rect &entry : paint_order) {
    ui::Panel *panel = focus_manager_.find(entry.id);
    if (panel == nullptr)
      continue;
    // A terminal-only frame leaves every other panel's pixels untouched.
    if (terminal_only && panel != terminal_container_)
      continue;
    // Paint from the panel's own rect (the single geometry source), not the
    // ordered list's copy: the editor's byte mapping and scrollbar math read
    // that rect anyway. The body starts BELOW the tab strip: render and
    // update_metrics get the same shrunk rect (editor_body_rect), so the
    // cached row origin and the byte mapping stay one frame in step.
    if (Editor_pane *pane = pane_for_panel(panel)) {
      // Each pane renders from its own buffer's property tree (built above).
      const document::PropertyIntervalTree *props = nullptr;
      if (auto it = pane_properties.find(pane); it != pane_properties.end())
        props = &it->second;
      pane->view->render(*backend_, editor_body_rect(*pane), chrome, props);
    } else {
      panel->render(*backend_, panel->rect(), chrome);
    }
  }
  const auto phase_paint = std::chrono::steady_clock::now();
  // The tab strip paints after the panels (it covers the body's first rows)
  // and before the seams/overlays: rebuilt from the live tabs_ every frame,
  // the same on-demand geometry the press handler hit-tests.
  if (!terminal_only) {
    // The strip's colors resolve through the shared chrome convention —
    // editor_view resolves its keys the same way — so a theme can override
    // the strip; none of the keys has a default entry, so an old theme
    // keeps today's pixels.
    const ui::Tab_bar_palette strip_palette{
        ui::resolve_color(&applied_theme_.styles, "tab.strip.bg", ui::kPanelBg),
        ui::resolve_color(&applied_theme_.styles, "tab.active.bg",
                          ui::kCurrentLineBg),
        ui::resolve_color(&applied_theme_.styles, "panel.focus",
                          ui::kPanelFocusAccent),
        ui::resolve_color(&applied_theme_.styles, "tab.title", ui::kLineNoFg),
        ui::resolve_color(&applied_theme_.styles, "tab.title.active",
                          ui::kLineNoCurFg),
        ui::resolve_color(&applied_theme_.styles, "message.warn", kNoticeFg),
    };
    // Every visible pane draws its OWN strip from its own tab list.
    for (const auto &pane : editor_panes_) {
      if (pane->container == nullptr || !pane->container->visible() ||
          pane->container->rect().empty())
        continue;
      const std::vector<ui::Tab_bar_item> items = tab_bar_items(*pane);
      ui::draw_tab_bar(*backend_,
                       ui::compute_tab_bar(pane->container->rect(), items),
                       items, strip_palette);
    }
  }
  if (search_highlights_dirty_)
    refresh_search_highlights();
  const auto phase_tabs = std::chrono::steady_clock::now();
  // The focused non-editor panel paints a 2px accent on its top edge: the
  // visible half of click-to-focus (the keyboard follows it too).
  if (ui::Panel *focused = focus_manager_.focus();
      focused != nullptr && pane_for_panel(focused) == nullptr &&
      focused->visible() && !focused->rect().empty()) {
    const ui::Rect &rect = focused->rect();
    backend_->draw_rect(rect.x, rect.y, rect.w, 2.0f,
                        ui::resolve_color(&applied_theme_.styles, "panel.focus",
                                          ui::kPanelFocusAccent));
  }
  // Panel seams paint AFTER the panels (so no panel overpaints them) and
  // BEFORE the status bar and overlays (which stay on top). The colour is
  // `panel.border` (falling back to panel.separator's old meaning) and the
  // thickness is the `panel.border.width` metric: 0 removes the seams, 2..4
  // grow them inward from the seam's leading edge (the layout still reserves
  // the same space, so content never shifts).
  const render::Color seam_color = render::chrome_color(
      &applied_theme_.styles, "panel", {}, "border", separator_color());
  const float seam_width = std::clamp(
      render::chrome_metric(applied_theme_, "panel", {}, "border.width", 1.0f),
      0.0f, 4.0f);
  for (const ui::Rect &seam : layout_.separators) {
    if (seam_width <= 0.0f)
      break;
    const float grow = seam_width - 1.0f;
    const bool vertical = seam.w <= seam.h;
    backend_->draw_rect(seam.x, seam.y, vertical ? seam.w + grow : seam.w,
                        vertical ? seam.h : seam.h + grow, seam_color);
  }
  // A live tab drag paints its landing preview above the panels/seams.
  if (tab_drag_.dragging)
    draw_tab_drop_preview(*backend_);
  // A seam sits on the FOLLOWING child's leading pixel, so it would clip the
  // editor's own scrollbar corner; repaint the overlay bars above the seams.
  for (const auto &pane : editor_panes_) {
    if (pane->container != nullptr && pane->container->visible())
      pane->view->render_overlay(*backend_);
  }
  if (!echo_mode) {
    ui::Editor_view &caret_view = active_editor_view();
    // The mergeable cursor hook rides the panel's caret-cache edge.
    if (caret_view.caret_moved())
      queue_script_hook("on_cursor_move");
    // IME candidates anchor at the rect's bottom edge (SDL maps the area to
    // the XIM spot at y + h); ending the rect at the text baseline removes
    // the descent + line-gap offset.
    if (const auto &caret = caret_view.caret_rect(); caret.has_value())
      window_->set_text_input_area(static_cast<int>(caret->x),
                                   static_cast<int>(caret->y), 2,
                                   static_cast<int>(backend_->text_ascent()));
  }

  // status bar: the statusline slot owns the whole line while it answers
  // (ruling 9); otherwise the built-ins draw. The progress badges and the
  // notice ALWAYS overlay, no matter which segment drew the left side.
  backend_->draw_rect(0.0f, layout_.status_top,
                      static_cast<float>(window_->size().first), kStatusHeight,
                      kPanelBg);
  const editor::Editor_state st = tab().editor.state();
  const float status_y = layout_.status_top + (kStatusHeight - line_h) / 2.0f;
  const float window_width = static_cast<float>(window_->size().first);
  // The slot's whole-line string (empty = the built-in segments below).
  // The material carries everything ruling 9 listed; sol stays here.
  std::string statusline;
  if (script_ != nullptr) {
    script::Statusline_material material;
    material.mode_badge = states_.active() != nullptr
                              ? states_.active()->display_name
                              : std::string{};
    material.line = st.cursor_line + 1;
    material.col = st.cursor_char_col + 1;
    material.line_count = st.line_count;
    material.path =
        tab().session.has_path() ? tab().session.path() : std::string{};
    material.dirty = doc_dirty();
    statusline = script_->statusline_text(material);
  }
  const std::string total = std::to_string(st.line_count) +
                            (st.line_count_complete ? " lines" : "+ lines");
  float left = kMargin;
  float total_w = 0.0f;
  float right_reserve = 0.0f;
  // Draw one left-aligned status segment and advance past it: the built-in
  // segments and the job badges share this spacing. Each segment is fitted
  // to the lane that is actually free (window edge minus the right-aligned
  // line count), so a long tab name or mode badge ellipsizes instead of
  // painting under the count or off-window.
  const auto segment = [&](std::string_view text, render::Color colour) {
    const float room = window_width - kMargin - right_reserve - left - 24.0f;
    const std::string fitted =
        room > 0.0f ? fit_status_text(*backend_, text, room) : std::string{};
    if (!fitted.empty())
      backend_->draw_text(left, status_y, fitted, colour);
    left += backend_->measure_text(fitted) + 24.0f;
  };
  constexpr float kNoticePadding = 16.0f;
  // Live job progress (save, cut, replay, paste): one sampler owns the
  // strings and their order; the lane and the slot's width reservation both
  // read this vector so the two cannot drift apart.
  const std::vector<std::string> badges = sample_progress();
  const render::Color progress_fg =
      ui::resolve_color(&applied_theme_.styles, "message.progress", kStatusFg);
  if (!statusline.empty()) {
    // The slot owns the line, but the mandatory overlays keep their room
    // (ruling 9): a whole-window Lua bar must not push the progress badges
    // or the notice off-window. Fit the string to the space the overlays
    // reserve (the text drawn this frame plus the gaps they travel with);
    // nothing surviving the fit falls back to the built-in segments, the
    // same single-frame fallback an errored slot takes.
    float reserved = 0.0f;
    for (const std::string &badge : badges)
      reserved += backend_->measure_text(badge) + 24.0f;
    if (!status_notice().empty())
      reserved += 2.0f * kNoticePadding + backend_->measure_text("...") + 24.0f;
    statusline = fit_status_text(
        *backend_, statusline,
        std::max(0.0f, window_width - 2.0f * kMargin - reserved));
  }
  if (!statusline.empty()) {
    // the whole line belongs to the slot: it replaces the built-in left
    // segment and the right-aligned line count (both are in the material)
    segment(statusline, kStatusFg);
    drawn_statusline_ = statusline;
  } else {
    drawn_statusline_.clear();
    const std::string total_shown =
        fit_status_text(*backend_, total, window_width - 2.0f * kMargin);
    total_w = backend_->measure_text(total_shown);
    right_reserve = total_w;
    const std::string pos = "Ln " + std::to_string(st.cursor_line + 1) +
                            ", Col " + std::to_string(st.cursor_char_col + 1);
    segment(pos, kStatusFg);
    // mode indicator: whatever state is active names itself here — plugin
    // modes get the badge for free (nothing shows in the pure-Emacs shape).
    // A focused terminal panel names itself TERM: the keyboard is the
    // program's, not any keymap state's.
    const bool terminal_focus =
        focus_manager_.focus() != nullptr &&
        focus_manager_.focus()->kind() == ui::Widget_kind::terminal;
    if (terminal_focus) {
      segment("TERM", kLineNoCurFg);
    } else if (const auto *active = states_.active();
               active != nullptr && !active->display_name.empty()) {
      // The gR confirm rides the references state; its surface name is the
      // mode's, not the state's.
      const bool rename_band =
          references_band_ && references_band_->mode == Refs_band::Mode::rename;
      segment(rename_band ? std::string_view{"RENAME"}
                          : std::string_view(active->display_name),
              kLineNoCurFg);
    }
    // Macro recording badge: a persistent state, so it rides the passive
    // segment lane next to the mode name instead of the one-shot notice.
    if (macro_book_.recording())
      segment("REC", kNoticeFg);
    // tab segment (stage 14 F3): the active tab's name, its dirty bullet
    // and the 1-based position. Passive: it advances `left` like the mode
    // badge, and the notice lane's gap math below ellipsizes around it. The
    // Lua statusline slot owns the whole line when live (ruling 9), so the
    // built-in segment is drawn only in this branch.
    segment(tab_status_text(), kLineNoCurFg);
    total_w = backend_->measure_text(total_shown);
    backend_->draw_text(window_width - kMargin - total_w, status_y, total_shown,
                        kStatusFg);
  }
  // The job badges, in the sampler's order (save, cut, replay, paste): a
  // background save owns no dialog, a huge cut/delete streams through the
  // same slot, and a replay names its direction.
  for (const std::string &badge : badges)
    segment(badge, progress_fg);
  // The message lane: a toast (one-off event, with its severity marker and
  // dedup count) owns the free span while it is visible; otherwise the live
  // status text draws there. Both are ellipsized instead of colliding with
  // the position/mode text or the line count.
  toast_rect_ = {};
  const Message *toast = notifications_.current();
  const std::string lane =
      toast != nullptr ? message_label(*toast) : status_notice_;
  const render::Color lane_color =
      toast != nullptr ? message_color(toast->severity) : kNoticeFg;
  if (!lane.empty()) {
    const float gap =
        window_width - kMargin - total_w - left - 2.0f * kNoticePadding;
    if (gap > 0.0f) {
      const std::string notice = fit_status_text(*backend_, lane, gap);
      if (!notice.empty()) {
        const float notice_w = backend_->measure_text(notice);
        backend_->draw_text(left + kNoticePadding + (gap - notice_w) / 2.0f,
                            status_y, notice, lane_color);
        // Only a real toast is clickable: a plain status notice has no
        // detail surface to open.
        if (toast != nullptr)
          toast_rect_ = {left, status_y, gap, line_h};
      }
    }
  }

  // The command line (vim's `/` and `:` row): an open prompt owns the
  // status row itself. Painting it here, after the segments, is what lets
  // it replace them without a second row. A modal popup does NOT live here:
  // it owns its own card (draw_popup).
  if (prompt_) {
    backend_->draw_rect(0.0f, layout_.status_top, window_width, kStatusHeight,
                        kPanelBg);
    draw_edit_line(kMargin, status_y, line_h, prompt_->title, prompt_->buffer,
                   prompt_->caret);
    // The command line paints over the toast lane: the toast is not on
    // screen, so it must not keep a clickable rect from earlier in the frame.
    toast_rect_ = {};
  }

  const auto phase_status = std::chrono::steady_clock::now();
  // -- floating panels above the status bar ---------------------------------
  // Surfaces that REPLACE the editor (the command palette, the pickers) dim
  // the body: the interface has switched. The command line does not — `/`
  // still searches the document it sits under.
  const std::string &active_name = states_.active_name();
  const bool dim_surface =
      active_name == "mx" || active_name == "fuzzy" || active_name == "browser";
  if (dim_surface)
    backend_->draw_rect(0.0f, 0.0f, static_cast<float>(window_->size().first),
                        layout_.status_top, {0, 0, 0, 130});
  // Hit rects are per-frame: the card branch re-arms it below.
  popup_rect_ = {};
  // A modal card whose keyboard is still deferred to another redirect
  // surface (only a background card queues that way) stays hidden: showing
  // its keys while the prompt/M-x owns typing would promise a decision the
  // keys cannot make. It appears when promotion happens.
  const bool modal_card_waiting =
      popup_modal_active() && popups_.front().defer_while_redirect &&
      echo_active() && states_.active_name() != "popup";
  if (popup_modal_active() && !modal_card_waiting)
    draw_popup(line_h);
  else if (references_band_) {
    draw_references_peek(line_h);
    draw_references_band(line_h);
  } else if (fuzzy_)
    draw_fuzzy(line_h);
  else if (browser_)
    draw_browser(line_h);
  // The palette is the M-x surface ONLY: the prompt shares its redirect text
  // policy, so echo_active() would leak the palette into `/`.
  else if (active_name == "mx")
    draw_mx_panel(line_h);
  else if (which_key_visible_)
    draw_which_key(line_h);
  else
    draw_lsp_panels(line_h);
  // A non-modal card draws on top but owns nothing: no dim, no band, no
  // state, no keyboard. It yields to a redirect surface (M-x, a picker, the
  // command line) — the card's top-centre frame would cover the palette the
  // user is typing into — and appears once that surface closes. A focused
  // tree/panel is not a conflict: the card stays readable beside it. Only
  // the front card is ever drawn.
  if (!popup_modal_active() && !popups_.empty() && !echo_active())
    draw_popup(line_h);

  // the title tracks the modified flag's edges only (setting it every
  // frame can make the window system flicker)
  if (doc_dirty() != title_dirty_) {
    if (!doc_dirty())
      status_notice_.clear(); // the warning dies with the dirty state
    update_title();
  }
  if (script_ != nullptr)
    static_cast<void>(script_->emit_hook(
        "on_after_render", std::span<const std::string>(mode_stack)));
  if (use_target) {
    backend_->bind_target(nullptr);
    backend_->draw_target(*frame_target_, 0.0f, 0.0f);
  }
  backend_->present();
  const auto phase_present = std::chrono::steady_clock::now();
  if (render_stats) {
    ++g_render_stats.frames;
    const auto ns = [](auto from, auto to) {
      return static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(to - from)
              .count());
    };
    const std::uint64_t frame_ns = ns(stats_begin, phase_present);
    g_render_stats.draw_ns += frame_ns;
    g_render_stats.max_draw_ns = std::max(g_render_stats.max_draw_ns, frame_ns);
    {
      const std::uint64_t bucket = frame_ns / 100'000; // 0.1 ms
      if (bucket < Render_stats::kFrameHistBuckets)
        ++g_render_stats.frame_hist[bucket];
      else
        ++g_render_stats.frame_hist_overflow;
    }
    g_render_stats.prep_ns += ns(stats_begin, phase_prep);
    g_render_stats.paint_ns += ns(phase_prep, phase_paint);
    g_render_stats.tabs_ns += ns(phase_paint, phase_tabs);
    g_render_stats.status_ns += ns(phase_tabs, phase_status);
    g_render_stats.present_ns += ns(phase_status, phase_present);
    // A frame past the 120 Hz budget is a visible hitch: name the phase that
    // caused it and the window it happened over, so a jank report is
    // actionable instead of a single max number.
    if (frame_ns > 8'000'000) {
      const auto ms = [&](std::uint64_t v) {
        return static_cast<double>(v) / 1e6;
      };
      fprintf(stderr,
              "[slow] total=%.1f prep=%.1f paint=%.1f tabs=%.1f status=%.1f "
              "present=%.1f first_line=%zu rows=%zu\n",
              ms(frame_ns), ms(ns(stats_begin, phase_prep)),
              ms(ns(phase_prep, phase_paint)), ms(ns(phase_paint, phase_tabs)),
              ms(ns(phase_tabs, phase_status)),
              ms(ns(phase_status, phase_present)), first_line, visible);
    }
  }
}

void App::queue_script_hook(std::string_view name) {
  if (script_ != nullptr)
    script_->hooks().queue(name);
}

// -- floating panels ---------------------------------------------------------

std::size_t App::completion_prefix_start() const {
  const editor::Cursor &cur = tab().editor.cursor();
  const std::size_t caret = cur.byte();
  const std::size_t line_no = cur.line(tab().doc);
  const std::string text = tab().doc.line_at(line_no);
  const std::size_t line_start = tab().doc.byte_offset_of_line(line_no);
  std::size_t col = caret > line_start ? caret - line_start : 0;
  col = std::min(col, text.size());
  while (col > 0) {
    const auto c = static_cast<unsigned char>(text[col - 1]);
    if (std::isalnum(c) == 0 && c != '_')
      break;
    --col;
  }
  return line_start + col;
}

// -- per-tab LSP landing -----------------------------------------------------
//
// The feature requests (hover, completion, definition) capture the
// requesting tab's identity + revision when they leave, and each response
// lands only on that tab with those exact bytes: directly through the
// landing bodies when it is still the active tab, otherwise as a
// Tab::Lsp_latch that switch-in promotes. This replaces the old
// App-level document_generation_ counter, which silently dropped every
// response that completed after the user switched tabs mid-request.

App::Lsp_stamp App::lsp_stamp() const {
  return {tab().id, tab().doc.revision()};
}

// The stamp names a live tab that still holds the exact bytes the request
// was made on; a closed tab (id lookup fails) or any edit/reload since
// (revision moved) makes the response unlandable.
Tab *App::lsp_stamp_tab(const Lsp_stamp &s) const {
  Tab *t = find_tab_by_id(s.tab_id);
  if (t == nullptr || t->doc.revision() != s.revision)
    return nullptr;
  return t;
}

// Route a parsed response to its requesting tab. Invariant: a latch and an
// in-flight duplicate for the same tab/kind cannot coexist — latches are
// written only for BACKGROUND tabs and requests only leave the ACTIVE tab,
// so a tab holds at most one latch and only while it is in the background.
void App::land_lsp_response(Tab::Lsp_latch latch, const Lsp_stamp &stamp) {
  Tab *const t = lsp_stamp_tab(stamp);
  if (t == nullptr)
    return;
  // Completion and signature help re-check their request-time caret at
  // every landing moment: arrows move the caret without bumping the
  // revision, and the switch-in promotion (promote_lsp_landing) runs the
  // same rule. A mismatch drops the response — the prefix it would replace
  // no longer matches, or the signature belongs to another argument slot.
  if ((latch.kind == Tab::Lsp_latch::Kind::completion ||
       latch.kind == Tab::Lsp_latch::Kind::signature) &&
      t->editor.cursor().byte() != latch.caret)
    return;
  if (t != &tab()) {
    // The active path ignores the latch's revision field (the stamp judge
    // just verified it); the background path stamps it for the switch-in
    // judge in promote_lsp_landing.
    latch.revision = stamp.revision;
    t->lsp_latch = std::move(latch);
    return;
  }
  run_lsp_landing(latch);
}

// A background tab's latched response, promoting at switch-in. Contract:
// t is tab() (activate_tab runs it after the surfaces rebind — the landing
// bodies write App's active-buffer panels). Exactly once: the latch clears
// before anything runs, so a landing that itself swaps the buffer cannot
// re-enter.
void App::promote_lsp_landing(Tab &t) {
  if (!t.lsp_latch)
    return;
  Tab::Lsp_latch latch = std::move(*t.lsp_latch);
  t.lsp_latch.reset();
  // Judged post-resolve: resolve_external_change ran before this point in
  // activate_tab, so a watcher reload already bumped the revision and the
  // stale latch drops instead of landing on the reloaded bytes.
  if (t.doc.revision() != latch.revision)
    return;
  // Completion and signature help also re-check the caret
  // (land_lsp_response's rule): a caret that moved while the tab sat in the
  // background drops the latch.
  if ((latch.kind == Tab::Lsp_latch::Kind::completion ||
       latch.kind == Tab::Lsp_latch::Kind::signature) &&
      t.editor.cursor().byte() != latch.caret)
    return;
  run_lsp_landing(latch);
}

// The three landing bodies, moved verbatim from the old generation-gated
// callbacks. Active-tab only: tab() is the landing target on both routes
// (land checked it; promote runs after activate_tab rebound the surfaces).
void App::run_lsp_landing(const Tab::Lsp_latch &latch) {
  switch (latch.kind) {
  case Tab::Lsp_latch::Kind::hover: {
    const std::string text = latch.text;
    const float x = latch.x;
    const float y = latch.y;
    if (text.empty()) {
      if (x < 0.0f)
        status_notice_ = "No hover information";
      return;
    }
    hover_panel_ = make_hover_panel(text, x, y);
    lsp_ui_dirty_ = true;
    return;
  }
  case Tab::Lsp_latch::Kind::completion: {
    if (latch.items.empty()) {
      status_notice_ = "No completions";
      lsp_ui_dirty_ = true;
      return;
    }
    completion_panel_ = Lsp_completion_panel{latch.items, 0, latch.anchor};
    lsp_ui_dirty_ = true;
    return;
  }
  case Tab::Lsp_latch::Kind::definition: {
    if (latch.target_uri.empty()) {
      status_notice_ = "No definition found";
      return;
    }
    jump_to_lsp_location(latch.request_uri, latch.target_uri,
                         latch.target_start, latch.target_end);
    return;
  }
  case Tab::Lsp_latch::Kind::references: {
    // A response whose generation moved (Esc cancelled the pending band, a
    // newer grr superseded it) lands nowhere.
    if (latch.request_gen != 0 && latch.request_gen != references_pending_gen_)
      return;
    if (latch.refs.empty()) {
      if (references_band_ && references_band_->pending)
        references_close();
      status_notice_ = "No references found";
      return;
    }
    if (latch.refs.size() == 1) {
      // grep-style: a lone hit jumps straight there (the pending band
      // closes first).
      if (references_band_ && references_band_->pending)
        references_close();
      jump_to_lsp_location(latch.request_uri, latch.refs.front().uri,
                           latch.refs.front().start, latch.refs.front().end);
      return;
    }
    fill_references_band(latch.refs, latch.request_uri);
    return;
  }
  case Tab::Lsp_latch::Kind::rename: {
    if (latch.workspace_edits.empty()) {
      status_notice_ = "Nothing to rename";
      return;
    }
    open_rename_confirm(latch.workspace_edits, latch.rename_to,
                        latch.rename_from, latch.revision);
    return;
  }
  case Tab::Lsp_latch::Kind::format: {
    if (latch.workspace_edits.empty() ||
        latch.workspace_edits.front().edits.empty()) {
      status_notice_ = "Already formatted";
      lsp_ui_dirty_ = true;
      return;
    }
    // TextEdit[] positions are UTF-16 against the request-time bytes. The
    // landing judge already pinned the tab to that revision, so converting
    // against the live doc is safe.
    std::vector<editor::Text_replacement> rows;
    rows.reserve(latch.workspace_edits.front().edits.size());
    for (const lsp::File_edits::Edit &edit :
         latch.workspace_edits.front().edits) {
      std::size_t begin = lsp::from_lsp_position(tab().doc, edit.start);
      std::size_t end = lsp::from_lsp_position(tab().doc, edit.end);
      if (end < begin)
        std::swap(begin, end);
      rows.push_back(editor::Text_replacement{begin, end, edit.new_text});
    }
    if (tab().editor.apply_replacements(std::move(rows), "lsp-format"))
      status_notice_ = "Formatted";
    else
      status_notice_ = "Format failed (stale or overlapping edits)";
    lsp_ui_dirty_ = true;
    return;
  }
  case Tab::Lsp_latch::Kind::code_action: {
    if (latch.code_actions.empty()) {
      status_notice_ = "No code actions";
      lsp_ui_dirty_ = true;
      return;
    }
    Code_action_panel panel;
    panel.items = latch.code_actions;
    panel.revision = latch.revision;
    code_action_panel_ = std::move(panel);
    lsp_ui_dirty_ = true;
    return;
  }
  case Tab::Lsp_latch::Kind::signature: {
    if (latch.signature_text.empty())
      signature_panel_.reset();
    else
      signature_panel_ = Signature_panel{latch.signature_text};
    lsp_ui_dirty_ = true;
    return;
  }
  }
}

void App::lsp_request_completion() {
  lsp::LspClient *client = lsp_.client_for(tab().doc);
  if (client == nullptr ||
      client->state() != lsp::LspClient::State::initialized ||
      !client->capabilities().completion) {
    status_notice_ = "No completion available for this file";
    return;
  }
  const std::string uri = lsp_.uri_for(tab().doc);
  if (uri.empty())
    return;
  const std::size_t caret = tab().editor.cursor().byte();
  const lsp::Position pos = lsp::to_lsp_position(tab().doc, caret);
  const std::size_t start = completion_prefix_start();
  if (completion_request_ != 0)
    client->cancel(completion_request_);
  const nlohmann::json params = {
      {"textDocument", {{"uri", uri}}},
      {"position", {{"line", pos.line}, {"character", pos.character}}},
      {"context", {{"triggerKind", 1}}},
  };
  const Lsp_stamp stamp = lsp_stamp();
  completion_request_ = client->request(
      "textDocument/completion", params,
      [this, start, caret, stamp](const nlohmann::json &result) {
        // The landing judge owns staleness (identity, revision, and for
        // completion the caret). The id names the active tab's in-flight
        // request: a background landing must not cancel it, so only a
        // response naming the active tab clears completion_request_.
        if (stamp.tab_id == tab().id)
          completion_request_ = 0;
        Tab::Lsp_latch latch;
        latch.kind = Tab::Lsp_latch::Kind::completion;
        latch.items = lsp::parse_completion_items(result);
        latch.anchor = start;
        latch.caret = caret;
        land_lsp_response(std::move(latch), stamp);
      },
      std::chrono::seconds(5));
}

void App::lsp_confirm_completion() {
  if (!completion_panel_) {
    return;
  }
  if (completion_panel_->items.empty()) {
    completion_panel_.reset();
    return;
  }
  const lsp::CompletionItem item =
      completion_panel_->items[completion_panel_->selected];
  const std::size_t anchor = completion_panel_->anchor;
  completion_panel_.reset();
  // Replace the typed prefix with the item's text as one undo step.
  tab().editor.select_range(anchor, tab().editor.cursor().byte());
  tab().editor.paste(item.insert_text);
}

// The one jump body behind definition and references: nav recording,
// canonical same-file detection against the ACTIVE tab, and the deferred
// cross-file jump.
void App::jump_to_lsp_location(const std::string &request_uri,
                               const std::string &target_uri,
                               lsp::Position start, lsp::Position end) {
  (void)request_uri; // the active tab is the jump origin on every route
  // Remember where the jump started so alt-left can come back and the
  // forward step can follow.
  record_nav_point();
  // Servers may spell the same file's URI differently (Windows 8.3 vs long
  // paths): compare canonical files, not strings, so a same-file jump never
  // reloads the buffer through load_file. URI equality stays a valid
  // same-file answer on its own (the landing judge already pinned the
  // active tab to the requesting document).
  bool same_file = target_uri == request_uri;
  if (!same_file && tab().session.has_path()) {
    std::error_code ec;
    same_file = std::filesystem::equivalent(platform::uri_to_path(target_uri),
                                            tab().session.path(), ec) &&
                !ec;
  }
  if (same_file) {
    tab().editor.select_range(lsp::from_lsp_position(tab().doc, start),
                              lsp::from_lsp_position(tab().doc, end));
    // Landings run outside the command path (the response handler ticks
    // inside service_timers): without this pull a same-file jump moves the
    // caret off-screen and only shows on the next keypress.
    active_editor_view().ensure_caret_visible();
    record_nav_point();
    lsp_ui_dirty_ = true;
    return;
  }
  const std::filesystem::path path = platform::uri_to_path(target_uri);
  if (path.empty()) {
    status_notice_ = "No local file for this location";
    return;
  }
  pending_jump_ = Pending_jump{path.string(), start};
}

void App::lsp_find_references() {
  lsp::LspClient *client = lsp_.client_for(tab().doc);
  if (client == nullptr ||
      client->state() != lsp::LspClient::State::initialized ||
      !client->capabilities().references) {
    status_notice_ = "No references support for this file";
    return;
  }
  const std::string uri = lsp_.uri_for(tab().doc);
  if (uri.empty())
    return;
  const lsp::Position pos =
      lsp::to_lsp_position(tab().doc, tab().editor.cursor().byte());
  const nlohmann::json params = {
      {"textDocument", {{"uri", uri}}},
      {"position", {{"line", pos.line}, {"character", pos.character}}},
      {"context", {{"includeDeclaration", true}}},
  };
  if (references_request_ != 0)
    client->cancel(references_request_);
  const std::uint64_t gen = ++references_pending_gen_;
  // The band opens NOW in pending form: the server roundtrip can take a
  // while on a cold index and an input that shows nothing reads as broken.
  open_references_band({}, uri, /*pending=*/true);
  const Lsp_stamp stamp = lsp_stamp();
  references_request_ = client->request(
      "textDocument/references", params,
      [this, uri, stamp, gen](const nlohmann::json &result) {
        if (stamp.tab_id == tab().id)
          references_request_ = 0;
        Tab::Lsp_latch latch;
        latch.kind = Tab::Lsp_latch::Kind::references;
        latch.request_uri = uri;
        latch.request_gen = gen;
        latch.refs = lsp::parse_references(result);
        land_lsp_response(std::move(latch), stamp);
      },
      std::chrono::seconds(5));
}

void App::lsp_rename(std::string new_name, std::string old_name) {
  if (new_name.empty())
    return;
  lsp::LspClient *client = lsp_.client_for(tab().doc);
  if (client == nullptr ||
      client->state() != lsp::LspClient::State::initialized ||
      !client->capabilities().rename) {
    status_notice_ = "No rename support for this file";
    return;
  }
  const std::string uri = lsp_.uri_for(tab().doc);
  if (uri.empty())
    return;
  const lsp::Position pos =
      lsp::to_lsp_position(tab().doc, tab().editor.cursor().byte());
  const nlohmann::json params = {
      {"textDocument", {{"uri", uri}}},
      {"position", {{"line", pos.line}, {"character", pos.character}}},
      {"newName", new_name},
  };
  if (rename_request_ != 0)
    client->cancel(rename_request_);
  const Lsp_stamp stamp = lsp_stamp();
  rename_request_ = client->request(
      "textDocument/rename", params,
      [this, stamp, new_name, old_name](const nlohmann::json &result) {
        if (stamp.tab_id == tab().id)
          rename_request_ = 0;
        Tab::Lsp_latch latch;
        latch.kind = Tab::Lsp_latch::Kind::rename;
        latch.revision = stamp.revision;
        latch.rename_to = new_name;
        latch.rename_from = old_name;
        latch.workspace_edits = lsp::parse_workspace_edit(result);
        land_lsp_response(std::move(latch), stamp);
      },
      std::chrono::seconds(5));
}

void App::request_rename_prompt() {
  lsp::LspClient *client = lsp_.client_for(tab().doc);
  if (client == nullptr ||
      client->state() != lsp::LspClient::State::initialized ||
      !client->capabilities().rename) {
    status_notice_ = "No rename support for this file";
    return;
  }
  Prompt prompt;
  prompt.title = "Rename to: ";
  const std::string old_name =
      tab().editor.word_at(tab().editor.cursor().byte());
  prompt.buffer = old_name;
  prompt.caret = prompt.buffer.size();
  prompt.submit = [this, old_name](const std::string &text) {
    if (!text.empty())
      lsp_rename(text, old_name);
  };
  open_prompt(std::move(prompt));
}

void App::lsp_rename_named(std::string new_name) {
  if (new_name.empty())
    return;
  const std::string old_name =
      tab().editor.word_at(tab().editor.cursor().byte());
  lsp_rename(std::move(new_name), old_name);
}

void App::lsp_format_selection_or_document() { lsp_request_format(); }

void App::lsp_code_actions() { lsp_request_code_actions(); }

void App::lsp_signature_help() { lsp_request_signature_help(true); }

void App::lsp_request_format() {
  lsp::LspClient *client = lsp_.client_for(tab().doc);
  if (client == nullptr ||
      client->state() != lsp::LspClient::State::initialized ||
      (!client->capabilities().formatting &&
       !client->capabilities().formatting_range)) {
    status_notice_ = "No formatting support for this file";
    return;
  }
  const std::string uri = lsp_.uri_for(tab().doc);
  if (uri.empty())
    return;
  // A selection narrows the request when the server has rangeFormatting;
  // otherwise a full-document server formats everything. A range-only server
  // with no selection has nothing it can do.
  const bool range =
      tab().editor.has_selection() && client->capabilities().formatting_range;
  if (!range && !client->capabilities().formatting) {
    status_notice_ = "Select a range to format";
    return;
  }
  nlohmann::json params = {
      {"textDocument", {{"uri", uri}}},
      {"options",
       {{"tabSize", editor_panel().tab_width()}, {"insertSpaces", true}}},
  };
  if (range) {
    const auto [first, second] = tab().editor.selection_range();
    const lsp::Position start = lsp::to_lsp_position(tab().doc, first);
    const lsp::Position end = lsp::to_lsp_position(tab().doc, second);
    params["range"] = {
        {"start", {{"line", start.line}, {"character", start.character}}},
        {"end", {{"line", end.line}, {"character", end.character}}},
    };
  }
  if (format_request_ != 0)
    client->cancel(format_request_);
  const Lsp_stamp stamp = lsp_stamp();
  const char *method =
      range ? "textDocument/rangeFormatting" : "textDocument/formatting";
  format_request_ = client->request(
      method, params,
      [this, uri, stamp](const nlohmann::json &result) {
        if (stamp.tab_id == tab().id)
          format_request_ = 0;
        Tab::Lsp_latch latch;
        latch.kind = Tab::Lsp_latch::Kind::format;
        latch.request_uri = uri;
        lsp::File_edits file;
        file.uri = uri;
        file.edits = lsp::parse_text_edits(result);
        latch.workspace_edits.push_back(std::move(file));
        land_lsp_response(std::move(latch), stamp);
      },
      std::chrono::seconds(5));
}

void App::lsp_request_code_actions() {
  lsp::LspClient *client = lsp_.client_for(tab().doc);
  if (client == nullptr ||
      client->state() != lsp::LspClient::State::initialized ||
      !client->capabilities().code_action) {
    status_notice_ = "No code actions for this file";
    return;
  }
  const std::string uri = lsp_.uri_for(tab().doc);
  if (uri.empty())
    return;
  std::size_t begin = tab().editor.cursor().byte();
  std::size_t end = begin;
  if (tab().editor.has_selection())
    std::tie(begin, end) = tab().editor.selection_range();
  const lsp::Position start = lsp::to_lsp_position(tab().doc, begin);
  const lsp::Position finish = lsp::to_lsp_position(tab().doc, end);
  // Diagnostics overlapping the range ride the context: quickfixes are
  // resolved against these, not against the server's own stale copy.
  nlohmann::json diagnostics = nlohmann::json::array();
  for (const lsp::Diagnostic *diagnostic :
       lsp_.diagnostics().query(uri, begin, end)) {
    const lsp::Position diagnostic_start = lsp::to_lsp_position(
        tab().doc, std::min(diagnostic->start_byte, tab().doc.byte_length()));
    const lsp::Position diagnostic_end = lsp::to_lsp_position(
        tab().doc, std::min(diagnostic->end_byte, tab().doc.byte_length()));
    nlohmann::json row = {
        {"range",
         {{"start",
           {{"line", diagnostic_start.line},
            {"character", diagnostic_start.character}}},
          {"end",
           {{"line", diagnostic_end.line},
            {"character", diagnostic_end.character}}}}},
        {"severity", static_cast<int>(diagnostic->severity)},
        {"message", diagnostic->message},
        {"source", diagnostic->source},
    };
    if (!diagnostic->code.empty())
      row["code"] = diagnostic->code;
    diagnostics.push_back(std::move(row));
  }
  const nlohmann::json params = {
      {"textDocument", {{"uri", uri}}},
      {"range",
       {{"start", {{"line", start.line}, {"character", start.character}}},
        {"end", {{"line", finish.line}, {"character", finish.character}}}}},
      {"context",
       {{"triggerKind", 1}, {"diagnostics", std::move(diagnostics)}}},
  };
  if (code_action_request_ != 0)
    client->cancel(code_action_request_);
  const Lsp_stamp stamp = lsp_stamp();
  code_action_request_ = client->request(
      "textDocument/codeAction", params,
      [this, uri, stamp](const nlohmann::json &result) {
        if (stamp.tab_id == tab().id)
          code_action_request_ = 0;
        Tab::Lsp_latch latch;
        latch.kind = Tab::Lsp_latch::Kind::code_action;
        latch.request_uri = uri;
        latch.revision = stamp.revision;
        latch.code_actions = lsp::parse_code_actions(result);
        land_lsp_response(std::move(latch), stamp);
      },
      std::chrono::seconds(5));
}

void App::lsp_request_signature_help(bool announce) {
  lsp::LspClient *client = lsp_.client_for(tab().doc);
  if (client == nullptr ||
      client->state() != lsp::LspClient::State::initialized ||
      !client->capabilities().signature_help) {
    if (announce)
      status_notice_ = "No signature help for this file";
    return;
  }
  const std::string uri = lsp_.uri_for(tab().doc);
  if (uri.empty())
    return;
  const std::size_t caret = tab().editor.cursor().byte();
  const lsp::Position pos = lsp::to_lsp_position(tab().doc, caret);
  const nlohmann::json params = {
      {"textDocument", {{"uri", uri}}},
      {"position", {{"line", pos.line}, {"character", pos.character}}},
  };
  if (signature_request_ != 0)
    client->cancel(signature_request_);
  const Lsp_stamp stamp = lsp_stamp();
  signature_request_ = client->request(
      "textDocument/signatureHelp", params,
      [this, caret, stamp](const nlohmann::json &result) {
        if (stamp.tab_id == tab().id)
          signature_request_ = 0;
        Tab::Lsp_latch latch;
        latch.kind = Tab::Lsp_latch::Kind::signature;
        latch.caret = caret;
        latch.signature_text = lsp::signature_help_text(result);
        land_lsp_response(std::move(latch), stamp);
      },
      std::chrono::seconds(5));
}

void App::lsp_confirm_code_action() {
  if (!code_action_panel_)
    return;
  const Code_action_panel panel = std::move(*code_action_panel_);
  code_action_panel_.reset();
  if (panel.selected >= panel.items.size())
    return;
  // The edits were resolved against the opening revision; anything typed
  // since makes every range suspect.
  if (tab().doc.revision() != panel.revision) {
    status_notice_ = "Code action is stale — try again";
    return;
  }
  apply_code_action(panel.items[panel.selected]);
}

void App::apply_code_action(const lsp::Code_action &action) {
  // An edit batch that applied nothing (drifted/overlapping) must not run
  // the server command on top of a partially expected change.
  if (!action.edit.empty() &&
      !apply_workspace_edits(action.edit, /*old_name=*/{},
                             /*code_action=*/true))
    return;
  if (action.command.empty())
    return;
  lsp::LspClient *client = lsp_.client_for(tab().doc);
  if (client == nullptr ||
      client->state() != lsp::LspClient::State::initialized)
    return;
  nlohmann::json arguments = nlohmann::json::array();
  if (!action.arguments.empty()) {
    auto parsed = nlohmann::json::parse(action.arguments, nullptr, false);
    if (parsed.is_array())
      arguments = std::move(parsed);
  }
  // Fire-and-forget: the server runs the command (clangd's applyFix edits
  // usually arrive as this command's response through workspace/applyEdit,
  // which this client does not implement — the literal `edit` path above
  // already covered those).
  client->request(
      "workspace/executeCommand",
      {{"command", action.command}, {"arguments", std::move(arguments)}},
      [](const nlohmann::json &) {}, std::chrono::seconds(5));
}

void App::macro_record_key(const key::Key &k) {
  if (!macro_playing_)
    macro_book_.record_key(k);
}

void App::macro_record_text(const std::string &text) {
  if (!macro_playing_)
    macro_book_.record_text(text);
}

void App::macro_toggle_recording() {
  if (macro_book_.recording()) {
    const std::string name = macro_book_.recording_name();
    macro_book_.stop();
    status_notice_ = macro_book_.find(name) != nullptr
                         ? "Macro '" + name + "' recorded"
                         : "Macro discarded (no input)";
    return;
  }
  macro_book_.start("default");
  status_notice_ = "Recording macro 'default' — q stops";
}

void App::macro_start_recording(std::string name) {
  macro_book_.start(std::move(name));
  status_notice_ = "Recording macro '" + macro_book_.recording_name() + "'";
}

void App::macro_stop_recording() {
  if (macro_book_.recording())
    macro_book_.stop();
  else
    status_notice_ = "Not recording";
}

bool App::macro_play(std::string name, std::size_t repeat) {
  if (macro_book_.recording()) {
    status_notice_ = "Stop recording first";
    return false;
  }
  // A macro replayed from inside a macro (its own events contain @) must
  // not replace the live playback: that is an unbounded self-replay, not a
  // second macro.
  if (macro_playing_) {
    status_notice_ = "A macro is already playing";
    return false;
  }
  if (name.empty())
    name = macro_book_.last();
  const std::vector<Macro_event> *events = macro_book_.find(name);
  if (events == nullptr || events->empty()) {
    status_notice_ =
        name.empty() ? "No macro to play" : "No macro named '" + name + "'";
    return false;
  }
  macro_playback_ = *events;
  macro_playback_index_ = 0;
  macro_playback_repeat_ = std::max<std::size_t>(repeat, 1);
  macro_playback_name_ = std::move(name);
  macro_book_.set_last(macro_playback_name_);
  macro_playing_ = true;
  status_notice_ = "Playing macro '" + macro_playback_name_ + "'";
  return true;
}

void App::macro_play_last() { static_cast<void>(macro_play({}, 1)); }

void App::macro_repeat_last() {
  static_cast<void>(macro_play(macro_playback_name_, 1));
}

void App::macro_stop_playback() {
  macro_playing_ = false;
  macro_playback_.clear();
  macro_playback_index_ = 0;
  macro_playback_repeat_ = 0;
}

bool App::macro_tick() {
  if (!macro_playing_ || macro_playback_.empty())
    return false;
  std::size_t budget = kMacro_tick_events;
  while (budget-- > 0 && macro_playing_) {
    if (macro_playback_index_ >= macro_playback_.size()) {
      if (macro_playback_repeat_ > 1) {
        --macro_playback_repeat_;
        macro_playback_index_ = 0;
      } else {
        macro_stop_playback();
        break;
      }
    }
    const Macro_event event = macro_playback_[macro_playback_index_++];
    if (event.kind == Macro_event::Kind::key)
      dispatch_key(event.key);
    else
      handle_text_input(event.text);
    if (quit_requested_)
      macro_stop_playback();
  }
  return true;
}

std::vector<std::string> App::macro_names() const {
  return macro_book_.names();
}

void App::macro_clear() { macro_book_.clear(); }

bool App::macro_recording() const { return macro_book_.recording(); }

// gR: LSP rename when the buffer has a rename-capable server, the search
// replace flow otherwise (the pre-edit "replace" behavior, unchanged).
void App::replace_smart() {
  lsp::LspClient *client = lsp_.client_for(tab().doc);
  if (client != nullptr &&
      client->state() == lsp::LspClient::State::initialized &&
      client->capabilities().rename) {
    request_rename_prompt();
    return;
  }
  open_replace_prompt(false);
}

void App::open_rename_confirm(std::vector<lsp::File_edits> edits,
                              std::string new_name, std::string old_name,
                              std::uint64_t revision) {
  // gR reuses the references surface: the rows ARE every occurrence the
  // WorkspaceEdit rewrites, so the list, the peek and the pointer behave
  // exactly like grr; Enter applies instead of jumping.
  Refs_band band;
  band.mode = Refs_band::Mode::rename;
  band.rename_to = std::move(new_name);
  band.rename_from = std::move(old_name);
  band.revision = revision;
  band.request_uri = lsp_.uri_for(tab().doc);
  for (const lsp::File_edits &file : edits) {
    if (file.edits.empty())
      continue;
    ++band.file_count;
    for (const lsp::File_edits::Edit &edit : file.edits)
      band.refs.push_back(lsp::Ref_location{file.uri, edit.start, edit.end});
  }
  if (band.refs.empty())
    return;
  band.edits = std::move(edits);
  enter_references_band(std::move(band));
}

void App::rename_apply() {
  if (!references_band_ || references_band_->mode != Refs_band::Mode::rename)
    return;
  // The edits were resolved against the requesting document when gR was
  // pressed; an edit since then makes every range suspect, so drop the
  // list instead of rewriting stale offsets. Revision 0 is a real value
  // (a freshly opened, never-edited buffer), so the check is unconditional
  // — same rule as the references jump guard.
  const std::filesystem::path request_path =
      platform::uri_to_path(references_band_->request_uri);
  if (!request_path.empty()) {
    if (Tab *t = find_tab_by_path(request_path.string());
        t != nullptr && t->doc.revision() != references_band_->revision) {
      references_close();
      status_notice_ = "Rename is stale — try again";
      return;
    }
  }
  std::vector<lsp::File_edits> edits = std::move(references_band_->edits);
  const std::string old_name = references_band_->rename_from;
  references_close();
  apply_workspace_edits(edits, old_name);
}

void App::rename_cancel() { references_close(); }

bool App::apply_workspace_edits(const std::vector<lsp::File_edits> &files,
                                std::string_view old_name, bool code_action) {
  std::size_t renamed = 0;
  std::size_t failed = 0;
  // The complete record of this rename: one plain undo/redo reverts or
  // re-applies every file (consume_rename_txn), not just the focused tab's.
  Rename_txn txn;
  for (const lsp::File_edits &file : files) {
    if (file.edits.empty())
      continue;
    const std::filesystem::path path = platform::uri_to_path(file.uri);
    Tab *target = path.empty() ? nullptr : find_tab_by_path(path.string());
    if (target == nullptr) {
      // No tab holds the file: rename it on disk. The edits are pre-edit
      // UTF-16 positions, applied bottom-up so earlier offsets stay valid,
      // and the write goes through the same atomic temp+rename as saves.
      std::string content;
      {
        std::ifstream in(path, std::ios::binary);
        if (!in) {
          ++failed;
          continue;
        }
        std::ostringstream buffer;
        buffer << in.rdbuf();
        content = buffer.str();
      }
      if (content.size() > (32u << 20)) { // the LSP sync cap, same guard
        ++failed;
        continue;
      }
      // Every range must still hold the identifier being renamed: a file
      // that drifted since the server looked at it is skipped, never half
      // rewritten at stale offsets.
      if (!old_name.empty()) {
        bool matches = true;
        for (const lsp::File_edits::Edit &edit : file.edits) {
          std::size_t begin = lsp::from_lsp_position(content, edit.start);
          std::size_t end = lsp::from_lsp_position(content, edit.end);
          if (end < begin)
            std::swap(begin, end);
          begin = std::min(begin, content.size());
          end = std::min(end, content.size());
          if (std::string_view(content).substr(begin, end - begin) !=
              old_name) {
            matches = false;
            break;
          }
        }
        if (!matches) {
          ++failed;
          continue;
        }
      }
      struct Splice {
        std::size_t begin;
        std::size_t end;
        std::string text;
      };
      std::vector<Splice> splices;
      splices.reserve(file.edits.size());
      for (const lsp::File_edits::Edit &edit : file.edits) {
        std::size_t begin = lsp::from_lsp_position(content, edit.start);
        std::size_t end = lsp::from_lsp_position(content, edit.end);
        if (end < begin)
          std::swap(begin, end);
        begin = std::min(begin, content.size());
        end = std::min(end, content.size());
        splices.push_back(Splice{begin, end, edit.new_text});
      }
      std::sort(
          splices.begin(), splices.end(),
          [](const Splice &a, const Splice &b) { return a.begin > b.begin; });
      for (const Splice &splice : splices)
        content.replace(splice.begin, splice.end - splice.begin, splice.text);
      const std::string pre = [&] {
        std::ifstream in2(path, std::ios::binary);
        std::ostringstream buffer;
        buffer << in2.rdbuf();
        return buffer.str();
      }();
      if (auto written = file::write_atomic(path.string(), content); !written) {
        ++failed;
        continue;
      }
      txn.parts.push_back(
          Rename_txn::Part{path.string(), false, 0, 0, pre, content});
      ++renamed;
      continue;
    }
    // A rename carries one identical text everywhere; the ranges are
    // pre-edit, so convert them all against the current doc and apply
    // bottom-up as ONE undo record per file. Ranges whose current text no
    // longer holds the old name mean the buffer drifted: skip the file
    // instead of a silently partial rewrite.
    if (!old_name.empty()) {
      bool matches = true;
      for (const lsp::File_edits::Edit &edit : file.edits) {
        std::size_t begin = lsp::from_lsp_position(target->doc, edit.start);
        std::size_t end = lsp::from_lsp_position(target->doc, edit.end);
        if (end < begin)
          std::swap(begin, end);
        begin = std::min(begin, target->doc.byte_length());
        end = std::min(end, target->doc.byte_length());
        if (target->doc.text_in_range(begin, end) != old_name) {
          matches = false;
          break;
        }
      }
      if (!matches) {
        ++failed;
        continue;
      }
    }
    // A rename carries one identical text everywhere, but a general
    // WorkspaceEdit (a code action) carries one text per edit: the batch
    // replacement API handles both in ONE undo record per file. Ranges are
    // pre-edit; a drifted buffer was refused above.
    std::vector<editor::Text_replacement> rows;
    rows.reserve(file.edits.size());
    for (const lsp::File_edits::Edit &edit : file.edits) {
      std::size_t begin = lsp::from_lsp_position(target->doc, edit.start);
      std::size_t end = lsp::from_lsp_position(target->doc, edit.end);
      if (end < begin)
        std::swap(begin, end);
      rows.push_back(editor::Text_replacement{begin, end, edit.new_text});
    }
    if (!target->editor.apply_replacements(
            std::move(rows), old_name.empty() ? "lsp-edit" : "rename")) {
      // Overlapping or out-of-bounds rows: the batch was dropped whole.
      ++failed;
      continue;
    }
    txn.parts.push_back(Rename_txn::Part{
        path.string(), true, target->id, target->doc.revision(), {}, {}});
    ++renamed;
    if (target == &tab())
      lsp_ui_dirty_ = true;
  }
  if (renamed == 0) {
    if (code_action)
      status_notice_ = failed > 0 ? "Code action failed" : "Nothing to apply";
    else
      status_notice_ =
          failed > 0 ? "Rename failed" : "Rename found nothing to change";
    return false;
  }
  // The record stack is LIFO and bounded; the oldest record beyond the cap
  // loses only its one-key undo (its open tabs keep their own journals).
  constexpr std::size_t kRename_txn_cap = 8;
  if (rename_txns_.size() >= kRename_txn_cap)
    rename_txns_.pop_front();
  rename_txns_.push_back(std::move(txn));
  status_notice_ =
      code_action
          ? "Applied code action to " + std::to_string(renamed) + " file(s)"
          : "Renamed " + std::to_string(renamed) + " file(s)";
  if (failed > 0)
    status_notice_ += " (" + std::to_string(failed) + " failed)";
  lsp_ui_dirty_ = true;
  return true;
}

bool App::consume_rename_txn(bool forward) {
  if (rename_txns_.empty())
    return false;
  Rename_txn &txn = rename_txns_.back();
  // LIFO: only the newest record can be consumed, and only from the side
  // it describes (undo wants an applied rename, redo a reverted one). The
  // undo also requires EVERY part to still hold the recorded state (any
  // edit, undo or external write invalidates the transaction).
  if (forward == txn.applied)
    return false;
  for (const Rename_txn::Part &part : txn.parts) {
    if (part.open_tab) {
      Tab *t = find_tab_by_id(part.tab_id);
      if (t == nullptr || t->doc.revision() != part.revision)
        return false;
      continue;
    }
    std::ifstream in(part.path, std::ios::binary);
    if (!in)
      return false;
    std::ostringstream buffer;
    buffer << in.rdbuf();
    if (buffer.str() != (txn.applied ? part.post_content : part.pre_content))
      return false;
  }
  // Apply: open tabs pop (undo) or re-push (redo) their own rename group —
  // the revisions were just verified, so that group is the top entry —
  // and tabless files swap their full recorded content.
  std::size_t failed = 0;
  for (Rename_txn::Part &part : txn.parts) {
    if (part.open_tab) {
      Tab *t = find_tab_by_id(part.tab_id);
      if (t == nullptr)
        return false; // unreachable: validated above
      if (txn.applied)
        static_cast<void>(t->editor.undo());
      else
        static_cast<void>(t->editor.redo());
      part.revision = t->doc.revision();
      continue;
    }
    const std::string &target_content =
        txn.applied ? part.pre_content : part.post_content;
    // A failed disk write leaves that file on the other side: count it and
    // say so rather than reporting a clean revert/re-apply.
    if (auto written = file::write_atomic(part.path, target_content); !written)
      ++failed;
  }
  txn.applied = !txn.applied;
  // The record is the rename's own: the notice names how many files it
  // holds, so an undo is visibly the whole rename, not one tab's edit.
  status_notice_ = txn.applied ? "Rename re-applied" : "Rename reverted";
  status_notice_ += " (" + std::to_string(txn.parts.size()) + " file(s))";
  if (failed > 0)
    status_notice_ += " (" + std::to_string(failed) + " failed)";
  lsp_ui_dirty_ = true;
  return true;
}

void App::lsp_goto_definition() {
  lsp::LspClient *client = lsp_.client_for(tab().doc);
  if (client == nullptr ||
      client->state() != lsp::LspClient::State::initialized ||
      !client->capabilities().definition) {
    status_notice_ = "No definition support for this file";
    return;
  }
  const std::string uri = lsp_.uri_for(tab().doc);
  if (uri.empty())
    return;
  const lsp::Position pos =
      lsp::to_lsp_position(tab().doc, tab().editor.cursor().byte());
  const nlohmann::json params = {
      {"textDocument", {{"uri", uri}}},
      {"position", {{"line", pos.line}, {"character", pos.character}}},
  };
  const Lsp_stamp stamp = lsp_stamp();
  client->request(
      "textDocument/definition", params,
      [this, uri, stamp](const nlohmann::json &result) {
        Tab::Lsp_latch latch;
        latch.kind = Tab::Lsp_latch::Kind::definition;
        latch.request_uri = uri;
        // Parsed here, judged at the landing site: the latch never carries
        // the raw response json. A failed parse clears the target so the
        // landing body runs its "No definition found" notice.
        lsp::Position start;
        lsp::Position end;
        if (!lsp::first_location(result, latch.target_uri, start, end))
          latch.target_uri.clear();
        latch.target_start = start;
        latch.target_end = end;
        land_lsp_response(std::move(latch), stamp);
      },
      std::chrono::seconds(5));
}

void App::apply_nav_point(const history::NavEntry &point, bool via_nav) {
  const lsp::Position position{point.line, point.character};
  if (tab().session.has_path() && point.path == tab().session.path()) {
    const std::size_t byte = lsp::from_lsp_position(tab().doc, position);
    tab().editor.select_range(byte, byte);
    return;
  }
  pending_jump_ = Pending_jump{point.path, position, via_nav};
}

void App::nav_back() {
  const history::NavEntry *point = nav_.back();
  if (point == nullptr) {
    status_notice_ = "No earlier jump position";
    return;
  }
  apply_nav_point(*point, /*via_nav=*/true);
  linear_history_throttle_.mark();
}

void App::nav_forward() {
  const history::NavEntry *point = nav_.forward();
  if (point == nullptr) {
    status_notice_ = "No later jump position";
    return;
  }
  apply_nav_point(*point, /*via_nav=*/true);
  linear_history_throttle_.mark();
}

void App::notify_prompt_change() {
  if (prompt_ && prompt_->change)
    prompt_->change(prompt_->buffer);
}

void App::record_nav_point() {
  record_nav_point_at(tab().editor.cursor().byte());
}

void App::record_nav_point_at(std::size_t byte) {
  if (!tab().session.has_path())
    return;
  const lsp::Position from = lsp::to_lsp_position(tab().doc, byte);
  nav_.push(history::NavEntry{tab().session.path(), from.line, from.character});
  linear_history_throttle_.mark();
}

// The shared tail of every search command: surface any engine problem, then
// land the selection on the match nearest `from` (wrapping). Returns false
// when nothing was selected — the caller decides its own fallback notice.
// `record_jump` writes the nav-timeline pair for a fresh '/' jump; incremental
// typing and n/N are plain motion and leave the timeline alone.
bool App::locate_and_select_match(std::size_t from, bool forward,
                                  bool record_jump) {
  const std::vector<editor::Search_match> &matches = search_matches();
  if (note_search_problem())
    return false;
  if (matches.empty()) {
    status_notice_ = "No matches: " + *search_query_;
    return false;
  }
  const std::optional<std::size_t> index =
      editor::next_match_index(matches, from, forward);
  if (!index)
    return false;
  if (record_jump)
    record_nav_point_at(from); // '/' is a jump entry; n/N are plain motion
  select_search_match(matches[*index]);
  if (record_jump)
    record_nav_point(); // the landing point closes the pair
  note_search_result(*index, matches.size());
  return true;
}

void App::restart_search_scan() {
  cancel_search_nav();
  reset_scan_state(); // the query stays: this is a restart, not a drop
  if (!search_query_)
    return;
  editor::Search_query job;
  job.text = *search_query_;
  job.regex = search_regex_;
  // Smart case: an all-lowercase query folds, an upper-case letter searches
  // exactly (the literal path's rule, now the only rule).
  job.case_sensitive = editor::has_upper_ascii(job.text);
  job.whole_word = search_whole_word_;
  job.origin = std::min(tab().editor.cursor().byte(), tab().doc.byte_length());
  search_origin_ = job.origin;
  search_engine_.start(job, tab().doc.byte_length());
  // Publish the fresh (empty) snapshot at once so the previous query's
  // highlights disappear this frame, not one scan-tick later.
  editor::Search_engine::Snapshot fresh;
  static_cast<void>(search_engine_.poll(fresh));
  search_scan_ = std::move(fresh);
  search_feed_ = 0;
  search_highlights_dirty_ = true;
  if (!search_scan_.error.empty())
    static_cast<void>(note_search_problem());
  // Feed + scan + publish now when the job is small enough to scan
  // inline: the query's first results (nearest the caret) land on the
  // SAME event, like the old synchronous path. Bigger jobs leave the
  // feeding to the service tick.
  service_search();
}

void App::service_search_debounce() {
  if (!search_debounce_due_)
    return;
  if (!prompt_) {
    // The prompt closed (submit/cancel/superseded): the deadline is moot.
    // Clearing it matters — a stale deadline keeps the loop in the fast
    // job cadence forever.
    search_debounce_due_.reset();
    return;
  }
  if (std::chrono::steady_clock::now() < *search_debounce_due_)
    return;
  search_debounce_due_.reset();
  // The DRAFT is the query: it runs from the prompt-open origin and selects
  // the nearest match. An emptied draft clears the search.
  if (prompt_->buffer.empty()) {
    // Drop the query and the stale/deadline state. A streaming replace-all
    // self-cancels on its next service tick (it checks for a missing query);
    // an n/N sweep is reset when the next search starts.
    drop_search_results();
    refresh_search_highlights();
    const std::size_t origin =
        std::min(search_origin_, tab().doc.byte_length());
    tab().editor.select_range(origin, origin);
    return;
  }
  search_query_ = prompt_->buffer;
  search_jump_pending_ = true;
  search_jump_record_ = false; // typing is motion, not a jump
  restart_search_scan();
}

void App::service_search() {
  if (!search_query_)
    return;
  // Idle rescan of the results an edit invalidated: one full pass after the
  // typing stops, not one per keystroke.
  if (search_rescan_due_ && !replace_all_active() &&
      std::chrono::steady_clock::now() >= *search_rescan_due_) {
    restart_search_scan(); // the restart's own service call feeds this tick
    return;
  }
  // Feeding below stops while the results are stale: the idle deadline will
  // discard this snapshot anyway, so its remaining windows are wasted rope
  // materialization plus PCRE2 work.
  if (search_engine_.running() && !search_rescan_due_) {
    // Feed windowed chunks within a per-frame budget: materializing 4 MiB
    // of rope costs under a millisecond, so 16 MiB per frame keeps the UI
    // at its full cadence while the scan drains about a gigabyte per
    // second of feeding.
    constexpr std::size_t kFeed_budget = 16u << 20;
    std::size_t budget = kFeed_budget;
    const std::size_t total = search_engine_.total();
    const std::size_t chunks = search_engine_.chunk_count();
    const std::size_t origin_chunk =
        total == 0 ? 0
                   : std::min(search_origin_, total - 1) /
                         editor::Search_engine::kChunk_bytes;
    // Tiny documents scan on this thread so results publish on the SAME
    // event as the keystroke; bigger jobs go through the pool.
    const bool inline_scan =
        search_engine_.total() <= 2 * editor::Search_engine::kChunk_bytes;
    while (search_feed_ < chunks && budget > 0) {
      // Schedule: forward from the origin's chunk, then the wrapped
      // remainder — the matches nearest the caret land first (vim's
      // "search from here outward").
      const std::size_t chunk = origin_chunk + search_feed_ < chunks
                                    ? origin_chunk + search_feed_
                                    : (origin_chunk + search_feed_) - chunks;
      ++search_feed_;
      const std::size_t start = chunk * editor::Search_engine::kChunk_bytes;
      const std::size_t end = search_engine_.chunk_end(chunk);
      const std::size_t overlap = search_engine_.overlap();
      const std::size_t window_start = start > overlap ? start - overlap : 0;
      const std::size_t window_end = std::min(end + overlap, total);
      std::string bytes = tab().doc.text_in_range(window_start, window_end);
      budget = bytes.size() >= budget ? 0 : budget - bytes.size();
      search_engine_.feed(std::move(bytes), start, end, window_start, chunk,
                          inline_scan);
    }
  }
  editor::Search_engine::Snapshot snapshot;
  if (search_engine_.poll(snapshot)) {
    search_scan_ = std::move(snapshot);
    search_highlights_dirty_ = true;
    refresh_search_highlights();
    // Surface scan progress; a pending jump selects the nearest partial.
    if (search_scan_.error.empty() && !search_scan_.timed_out) {
      if (search_scan_.running) {
        const int percent = search_scan_.total == 0
                                ? 100
                                : static_cast<int>(search_scan_.scanned * 100 /
                                                   search_scan_.total);
        status_notice_ = "Searching... " + std::to_string(search_scan_.count) +
                         " hits (" + std::to_string(percent) + "%)";
      } else if (search_scan_.count != 0) {
        status_notice_ = std::to_string(search_scan_.count) + " hits";
        if (search_scan_.count > search_scan_.matches.size()) {
          status_notice_ +=
              " (" +
              std::to_string(search_scan_.count - search_scan_.matches.size()) +
              " more not listed)";
        }
      }
    }
  }
  // A queued replace-all runs as soon as the scan completes (the matches
  // it will use are the full, capped list).
  if (pending_replace_all_ && !search_scan_.running &&
      search_scan_.error.empty()) {
    const std::string text = std::move(*pending_replace_all_);
    pending_replace_all_.reset();
    replace_current(true, text);
    return;
  }
  // A pending jump lands on partial results; a scan that finished with
  // nothing must still say so ("No matches: ...") instead of leaving the
  // last notice up. Runs on EVERY call: submitting the query the prompt
  // already scanned publishes nothing new but must still land the jump
  // (and record its nav pair).
  if (search_jump_pending_ &&
      (!search_scan_.matches.empty() || !search_scan_.running)) {
    search_jump_pending_ = false;
    locate_and_select_match(std::min(search_origin_, tab().doc.byte_length()),
                            /*forward=*/true, search_jump_record_);
  }
}

void App::select_search_match(const editor::Search_match &match) {
  tab().editor.select_range(match.start, match.end);
}

void App::refresh_search_highlights() {
  search_highlights_dirty_ = false;
  if (editor_panes_.empty())
    return;
  const std::size_t length = tab().doc.byte_length();
  // Compile the highlight program once for every pane's window.
  if (search_query_ && length != 0) {
    if (!highlight_program_.valid() ||
        highlight_program_query_ != *search_query_ ||
        highlight_program_regex_ != search_regex_) {
      std::string error;
      highlight_program_ = editor::compile_regex(
          *search_query_, editor::has_upper_ascii(*search_query_),
          /*literal=*/!search_regex_, error);
      highlight_program_query_ = *search_query_;
      highlight_program_regex_ = search_regex_;
    }
  }
  for (const auto &pane : editor_panes_) {
    std::vector<ui::Editor_view::Search_range> ranges;
    Tab *pane_tab = pane->tab();
    const std::size_t pane_length =
        pane_tab != nullptr ? pane_tab->doc.byte_length() : 0;
    const bool painted =
        search_query_ && pane_length != 0 && pane->container != nullptr &&
        pane->container->visible() && !pane->container->rect().empty();
    if (painted) {
      // Only the visible window is painted — a few KiB of text per pane per
      // refresh. Each pane reads its OWN buffer (panes may show different
      // tabs); the stored match list is irrelevant here, so highlights stay
      // correct in files whose match count runs past kMatch_cap.
      const document::Document &doc = pane_tab->doc;
      editor::Viewport &vp = pane->view->viewport();
      const std::size_t first_line = pane->view->first_line();
      const std::size_t last_line = pane->view->last_visible_line();
      const std::size_t known = doc.known_line_count();
      const std::size_t first = vp.line_offset(first_line);
      const std::size_t last =
          last_line + 1 < known ? vp.line_offset(last_line + 1) : pane_length;
      const std::size_t margin =
          std::max<std::size_t>(search_query_->size(), 1);
      const std::size_t lo = first > margin ? first - margin : 0;
      const std::size_t hi = std::min(pane_length, last + margin);
      const std::string slice = doc.text_in_range(lo, hi);
      std::vector<editor::Search_match> found;
      if (highlight_program_.valid()) {
        editor::Regex_window_result window = editor::scan_regex_window(
            highlight_program_, slice, search_whole_word_, /*bol=*/lo == 0,
            /*eol=*/hi >= pane_length,
            std::chrono::milliseconds(search_timeout_ms_));
        found = std::move(window.matches);
      }
      constexpr std::size_t kMaxHighlights = 10000;
      for (const editor::Search_match &match : found) {
        const std::size_t start = lo + match.start;
        if (start < first || start >= last)
          continue; // a match starting in the view is the view's to paint
        ranges.push_back({start, lo + match.end});
        if (ranges.size() >= kMaxHighlights)
          break;
      }
    }
    pane->view->set_search_highlights(std::move(ranges));
    pane->search_highlight_first_line =
        painted ? pane->view->first_line() : static_cast<std::size_t>(-1);
  }
}

namespace {
// Streaming replace-all bounds: one window per tick, and a batch is capped
// by count AND by deleted bytes so a single undo record stays far below the
// journal's 256 MiB record cap.
constexpr std::size_t kReplace_window = 4u << 20;
constexpr std::size_t kReplace_batch_max = 2000;
constexpr std::uint64_t kReplace_batch_bytes = 64u << 20;
} // namespace

void App::note_search_result(std::size_t index, std::size_t count) {
  status_notice_ = std::to_string(index + 1) + "/" + std::to_string(count) +
                   ": " + *search_query_;
}

void App::start_replace_all(std::string replacement) {
  cancel_replace_all();
  replace_all_job_.replacement = std::move(replacement);
  replace_all_job_.regex = search_regex_;
  replace_all_job_.whole_word = search_whole_word_;
  replace_all_job_.expandable = false;
  replace_all_job_.program = editor::Regex_program{};
  std::string error;
  replace_all_job_.program = editor::compile_regex(
      *search_query_, editor::has_upper_ascii(*search_query_),
      /*literal=*/!replace_all_job_.regex, error);
  if (!replace_all_job_.program.valid()) {
    status_notice_ = error;
    return;
  }
  replace_all_job_.expandable =
      replace_all_job_.regex && replace_all_job_.program.group_count() > 0;
  replace_all_job_.active = true;
  replace_all_job_.cursor = 0;
  replace_all_job_.replaced = 0;
  replace_all_job_.batches = 0;
  // Small documents finish on this event (the inline-scan policy); bigger
  // ones replace one window per service tick.
  if (tab().doc.byte_length() <= 2 * editor::Search_engine::kChunk_bytes) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(20);
    while (replace_all_job_.active &&
           std::chrono::steady_clock::now() < deadline)
      service_replace_all();
  } else {
    service_replace_all();
  }
}

void App::cancel_replace_all() {
  // A QUEUED replace-all belongs to the query that queued it: a new query,
  // a cancel or Esc must not let it fire against different matches later.
  pending_replace_all_.reset();
  if (!replace_all_job_.active)
    return;
  replace_all_job_.active = false;
  replace_all_job_.program = editor::Regex_program{};
}

void App::service_replace_all() {
  if (!replace_all_job_.active)
    return;
  if (!search_query_) {
    cancel_replace_all();
    return;
  }
  const std::size_t length = tab().doc.byte_length();
  const std::size_t margin =
      replace_all_job_.regex ? editor::Search_engine::kRegex_overlap
                             : std::max<std::size_t>(search_query_->size(), 1);
  const std::size_t w0 = replace_all_job_.cursor;
  if (w0 >= length) {
    status_notice_ = "Replaced " + std::to_string(replace_all_job_.replaced) +
                     " occurrences (" +
                     std::to_string(replace_all_job_.batches) + " undo steps)";
    cancel_replace_all();
    return;
  }
  const std::size_t w1 = std::min(w0 + kReplace_window, length);
  const std::size_t lo = w0 > margin ? w0 - margin : 0;
  const std::size_t hi = std::min(length, w1 + margin);
  const std::string slice = tab().doc.text_in_range(lo, hi);
  std::vector<editor::Search_match> found;
  std::vector<editor::Regex_captures> capturers;
  editor::Regex_window_result window = editor::scan_regex_window(
      replace_all_job_.program, slice, replace_all_job_.whole_word,
      /*bol=*/lo == 0,
      /*eol=*/hi >= length, std::chrono::milliseconds(search_timeout_ms_));
  found = std::move(window.matches);
  capturers = std::move(window.captures);
  // The window's own matches, in ascending order: attribute by START,
  // exactly like the background engine.
  // Nearby matches merge into one replacement row: a dense window then
  // costs ONE document edit instead of thousands (each edit on a streamed
  // document pays ~1.5 ms in line-index/rope work), while a sparse window
  // still pays one edit per hit.
  constexpr std::size_t kRun_gap = 64u << 10;
  std::vector<editor::Text_replacement> rows;
  std::size_t last_end = w0;
  std::ptrdiff_t delta = 0;
  std::uint64_t deleted_bytes = 0;
  std::size_t replaced_matches = 0;
  std::size_t run_start = 0;
  std::size_t run_end = 0;
  std::string run_text;
  bool have_run = false;
  const auto flush_run = [&] {
    if (!have_run)
      return;
    rows.push_back({run_start, run_end, std::move(run_text)});
    delta += static_cast<std::ptrdiff_t>(run_text.size()) -
             static_cast<std::ptrdiff_t>(run_end - run_start);
    last_end = run_end;
    have_run = false;
    run_text.clear();
  };
  for (std::size_t i = 0; i < found.size(); ++i) {
    const std::size_t start = lo + found[i].start;
    if (start < w0 || start >= w1)
      continue;
    const std::size_t end = lo + found[i].end;
    const std::string text =
        replace_all_job_.expandable && i < capturers.size()
            ? expand_replacement(&capturers[i], replace_all_job_.replacement)
            : replace_all_job_.replacement;
    const bool extend = have_run && start - run_end <= kRun_gap;
    if (extend) {
      run_text.append(slice, run_end - lo, start - run_end);
    } else {
      flush_run();
      run_start = start;
      run_text.clear();
    }
    run_text += text;
    run_end = end;
    have_run = true;
    ++replaced_matches;
    deleted_bytes += end - start;
    if (replaced_matches >= kReplace_batch_max ||
        deleted_bytes >= kReplace_batch_bytes)
      break; // the rest of the window is re-found next tick
  }
  flush_run();
  if (rows.empty()) {
    replace_all_job_.cursor = w1;
    status_notice_ = "Replacing... " +
                     std::to_string(length == 0 ? 100 : w1 * 100 / length) +
                     "%";
    return;
  }
  const std::size_t replaced_now = replaced_matches;
  if (!tab().editor.apply_replacements(std::move(rows), "replace-all")) {
    cancel_replace_all();
    status_notice_ = "Replace failed after " +
                     std::to_string(replace_all_job_.replaced) + " occurrences";
    return;
  }
  replace_all_job_.replaced += replaced_now;
  ++replace_all_job_.batches;
  // Each batch edits at a moving boundary; the rope splices those edits as
  // siblings, so the spine grows one level per batch. Left alone, a long
  // streamed replace builds a many-hundred-level caterpillar and overflows
  // the stack in a recursive descent (MSVC's default 1 MiB stack dies well
  // before Linux's 8 MiB one did). maintain_shape probes the depth (capped
  // at 64) and rebuilds from the leaves when it is too deep.
  tab().doc.maintain_shape();
  replace_all_job_.cursor =
      static_cast<std::size_t>(static_cast<std::ptrdiff_t>(last_end) + delta);
  const std::size_t now = tab().doc.byte_length();
  if (replace_all_job_.cursor >= now) {
    status_notice_ = "Replaced " + std::to_string(replace_all_job_.replaced) +
                     " occurrences (" +
                     std::to_string(replace_all_job_.batches) + " undo steps)";
    cancel_replace_all();
    return;
  }
  status_notice_ = "Replacing... " +
                   std::to_string(replace_all_job_.cursor * 100 / now) + "%";
}

const std::vector<editor::Search_match> &App::search_matches() const {
  static const std::vector<editor::Search_match> kEmpty;
  if (!search_query_)
    return kEmpty;
  // The engine's published snapshot is the only match source now: no
  // synchronous scan ever runs on the UI thread.
  search_error_ = search_scan_.error;
  search_timed_out_ = search_scan_.timed_out;
  return search_scan_.matches;
}

const std::vector<editor::Regex_captures> &App::search_captures() const {
  static const std::vector<editor::Regex_captures> kEmpty;
  if (!search_query_)
    return kEmpty;
  return search_scan_.captures;
}

bool App::note_search_problem() {
  if (!search_error_.empty()) {
    status_notice_ = search_error_;
    return true;
  }
  if (search_timed_out_) {
    status_notice_ =
        "Search timed out after " + std::to_string(search_timeout_ms_) + " ms";
    return true;
  }
  return false;
}

void App::toggle_whole_word_search() {
  search_whole_word_ = !search_whole_word_;
  if (!search_query_) {
    status_notice_ =
        search_whole_word_ ? "Whole-word search: on" : "Whole-word search: off";
    return;
  }
  // A replace-all belongs to the previous boundary rule, whether it is
  // already streaming or still queued behind the scan: it must not keep
  // replacing (or fire later) against matches the toggled rule changed.
  cancel_replace_all();
  // Re-run the active query from the caret with the new boundary rule; this
  // is a view refresh, not a new history entry.
  search_jump_pending_ = true;
  search_jump_record_ = false;
  restart_search_scan();
}

void App::reset_scan_state() {
  search_rescan_due_.reset();
  search_engine_.stop();
  search_scan_ = {};
  search_feed_ = 0;
}

void App::drop_search_results() {
  search_query_.reset();
  reset_scan_state();
  search_jump_pending_ = false;
}

void App::clear_search() {
  cancel_search_nav();
  cancel_replace_all();
  drop_search_results();
  refresh_search_highlights();
}

void App::toggle_regex_search() {
  search_regex_ = !search_regex_;
  // Always say what the mode is now: with an active query the re-run used to
  // swallow the notice and the toggle looked like it did nothing.
  status_notice_ = search_regex_ ? "Regex search: on" : "Regex search: off";
  if (!search_query_)
    return;
  // A replace-all belongs to the previous engine (literal vs PCRE2): cancel
  // it so a streaming or queued job cannot continue against new matches.
  cancel_replace_all();
  // Re-run the active query with the new engine from the caret.
  search_jump_pending_ = true;
  search_jump_record_ = false;
  restart_search_scan();
}

void App::apply_search(std::string query) {
  search_highlights_dirty_ = true;
  last_search_query_ = query;
  if (query.empty()) {
    drop_search_results();
    refresh_search_highlights();
    return;
  }
  cancel_replace_all();         // a new query needs the document to stand still
  search_debounce_due_.reset(); // the submit replaces the pending tick
  search_query_ = query;
  search_history_.touch(query);
  linear_history_throttle_.mark();
  // The jump pair goes into the nav timeline around the selection.
  search_jump_pending_ = true;
  search_jump_record_ = true;
  // Submitting the text the prompt already scanned does not restart the
  // job; the inline publish then lands the jump on the same event either
  // way (restart publishes it, or this direct tick does).
  if (search_engine_.query().text != *search_query_ ||
      search_engine_.query().regex != search_regex_ ||
      search_engine_.query().whole_word != search_whole_word_ ||
      search_rescan_due_)
    restart_search_scan();
  else
    service_search();
}

std::string App::search_prompt_title(std::string_view base) const {
  // The sticky search modes are otherwise silent: a leftover "on" filters
  // every later query with no hint why.
  std::string badges;
  if (search_regex_)
    badges = "regex";
  if (search_whole_word_)
    badges += badges.empty() ? "whole word" : ", whole word";
  if (badges.empty())
    return std::string(base);
  return std::string(base) + " (" + badges + ")";
}

void App::open_search_prompt() {
  cancel_replace_all(); // a new query needs the document to stand still
  Prompt prompt;
  prompt.title = search_prompt_title("Search:");
  for (const std::string *entry : search_history_.recent(50))
    prompt.history.push_back(*entry);
  prompt.buffer = last_search_query_;
  prompt.caret = prompt.buffer.size();
  search_origin_ =
      std::min(tab().editor.cursor().byte(), tab().doc.byte_length());
  // Typing edits the draft and arms the debounce (default 150 ms): the
  // scan runs from the service tick when it expires, so a fast burst of
  // keystrokes starts at most one scan. Enter flushes immediately; Esc
  // drops the draft and the pending deadline.
  prompt.change = [this](const std::string &) {
    search_debounce_due_ = std::chrono::steady_clock::now() +
                           std::chrono::milliseconds(search_debounce_ms_);
    // A zero debounce runs on this very edit (tests/config); the default
    // 150 ms waits for the service tick.
    service_search_debounce();
  };
  prompt.cancel = [this] {
    search_debounce_due_.reset();
    const std::size_t origin =
        std::min(search_origin_, tab().doc.byte_length());
    tab().editor.select_range(origin, origin);
    // Persistent highlights (vim's hlsearch): cancelling discards the DRAFT,
    // not the last submitted pattern. The highlights stay until
    // search_clear.
    search_jump_pending_ = false;
    // (set BEFORE the restart below; the restart's publish must not jump)
    if (last_search_query_.empty()) {
      clear_search();
    } else {
      if (!search_query_ || *search_query_ != last_search_query_) {
        search_query_ = last_search_query_;
        restart_search_scan();
      }
      search_highlights_dirty_ = true;
      refresh_search_highlights();
    }
  };
  prompt.submit = [this](const std::string &text) { apply_search(text); };
  open_prompt(std::move(prompt));
}

void App::search_move(bool forward) {
  if (!search_query_) {
    status_notice_ = "No active search";
    return;
  }
  const auto [first, second] =
      tab().editor.selections().front().range(tab().doc);
  // The stored offsets are unusable — an edit invalidated them, or the match
  // count outgrew kMatch_cap — so find the next hit with the windowed sweep
  // from the caret. A full rescan would re-materialize the whole document
  // (and publish an empty snapshot first on a large file); the idle deadline
  // still refreshes the stored list in the background.
  if (search_rescan_due_ ||
      (!search_scan_.running &&
       search_scan_.count > search_scan_.matches.size())) {
    cancel_search_nav();
    nav_job_.active = true;
    nav_job_.forward = forward;
    nav_job_.wrapped = false;
    nav_job_.from = forward ? second : first;
    nav_job_.swept = 0;
    nav_job_.whole_word = search_whole_word_;
    nav_job_.cursor = forward
                          ? nav_job_.from
                          : std::min(nav_job_.from, tab().doc.byte_length());
    nav_job_.program = {};
    {
      std::string error;
      nav_job_.program = editor::compile_regex(
          *search_query_, editor::has_upper_ascii(*search_query_),
          /*literal=*/!search_regex_, error);
      if (!nav_job_.program.valid()) {
        nav_job_.active = false;
        status_notice_ = error;
        return;
      }
    }
    status_notice_ = kSearching_notice;
    // A small document finds it on this frame: one window is the whole
    // thing, same policy as the inline scan.
    if (tab().doc.byte_length() <= 2 * editor::Search_engine::kChunk_bytes)
      service_search_nav();
    return;
  }
  // Forward starts after the current match (or caret); backward starts at
  // its beginning, so a repeated press always advances.
  locate_and_select_match(forward ? second : first, forward);
}

void App::cancel_search_nav() {
  if (!nav_job_.active)
    return;
  nav_job_.active = false;
  nav_job_.program = {};
}

void App::service_search_nav() {
  if (!nav_job_.active)
    return;
  if (!search_query_) {
    cancel_search_nav();
    return;
  }
  constexpr std::size_t kWindow = 4u << 20;
  const std::size_t length = tab().doc.byte_length();
  if (length == 0) {
    cancel_search_nav();
    status_notice_ = "No matches: " + *search_query_;
    return;
  }
  // One window per tick: forward walks up, backward walks down, each wraps
  // once at its edge (a wrapped sweep looks for ANY match — the first/last
  // one in the document).
  const bool forward = nav_job_.forward;
  std::size_t w0 =
      forward ? nav_job_.cursor
              : (nav_job_.cursor > kWindow ? nav_job_.cursor - kWindow : 0);
  std::size_t w1 = forward ? std::min(w0 + kWindow, length) : nav_job_.cursor;
  if (w1 <= w0) { // past the end: wrap once and start over from the far edge
    if (nav_job_.wrapped) {
      cancel_search_nav();
      status_notice_ = "No matches: " + *search_query_;
      return;
    }
    nav_job_.wrapped = true;
    nav_job_.cursor = forward ? 0 : length;
    w0 = forward ? 0 : (length > kWindow ? length - kWindow : 0);
    w1 = forward ? std::min(kWindow, length) : length;
  }
  const std::size_t margin = std::max<std::size_t>(search_query_->size(), 1);
  const std::size_t lo = w0 > margin ? w0 - margin : 0;
  const std::size_t hi = std::min(length, w1 + margin);
  const std::string slice = tab().doc.text_in_range(lo, hi);
  // One engine for both modes: the compiled program covers literal queries
  // (PCRE2_LITERAL) as well as regexes.
  std::vector<editor::Search_match> found;
  if (!nav_job_.program.valid()) {
    cancel_search_nav();
    return;
  }
  editor::Regex_window_result window = editor::scan_regex_window(
      nav_job_.program, slice, nav_job_.whole_word, /*bol=*/lo == 0,
      /*eol=*/hi >= length, std::chrono::milliseconds(search_timeout_ms_));
  found = std::move(window.matches);
  std::optional<editor::Search_match> best;
  for (const editor::Search_match &match : found) {
    const editor::Search_match absolute{lo + match.start, lo + match.end};
    if (absolute.start < w0 || absolute.start >= w1)
      continue; // attributed to another window
    if (forward) {
      if (!nav_job_.wrapped && absolute.start < nav_job_.from)
        continue; // the pre-wrap sweep starts at the caret
      if (!best || absolute.start < best->start)
        best = absolute;
    } else {
      if (!nav_job_.wrapped && absolute.end > nav_job_.from)
        continue;
      if (!best || absolute.end > best->end)
        best = absolute;
    }
  }
  if (best) {
    cancel_search_nav();
    select_search_match(*best);
    status_notice_ = std::to_string(search_scan_.count) + " hits (position " +
                     std::to_string(best->start) + ")";
    return;
  }
  nav_job_.cursor = forward ? w1 : w0;
  nav_job_.swept += w1 - w0;
  if (nav_job_.swept >= length + 1) { // the whole document plus the wrap step
    cancel_search_nav();
    status_notice_ = "No matches: " + *search_query_;
    return;
  }
  const int percent = static_cast<int>(
      std::min<std::size_t>(nav_job_.swept, length) * 100 / length);
  status_notice_ =
      std::string(kSearching_notice) + " " + std::to_string(percent) + "%";
}

void App::search_select_all() {
  if (!search_query_) {
    status_notice_ = "No active search";
    return;
  }
  const std::vector<editor::Search_match> matches = search_matches();
  if (note_search_problem())
    return;
  if (matches.empty()) {
    status_notice_ = "No matches: " + *search_query_;
    return;
  }
  // A pathological query (a single letter in a huge file) must not build
  // an unbounded selection set; the cap keeps the edit model usable.
  constexpr std::size_t kMaxSelections = 10000;
  std::vector<std::pair<std::size_t, std::size_t>> ranges;
  ranges.reserve(std::min(matches.size(), kMaxSelections));
  for (std::size_t i = 0; i < matches.size() && i < kMaxSelections; ++i)
    ranges.emplace_back(matches[i].start, matches[i].end);
  const bool selected = tab().editor.select_ranges(ranges);
  if (!selected) {
    // Every range was dropped (zero-length regex matches select nothing).
    status_notice_ = "Matches have zero length — nothing to select";
    return;
  }
  if (matches.size() > kMaxSelections)
    status_notice_ = "Selected " + std::to_string(kMaxSelections) + " of " +
                     std::to_string(matches.size()) + " matches";
  else
    status_notice_ = std::to_string(matches.size()) + " matches selected";
}

void App::open_replace_prompt(bool all) {
  if (!search_query_) {
    status_notice_ = "No active search";
    return;
  }
  Prompt prompt;
  prompt.title = search_prompt_title(all ? "Replace all:" : "Replace:");
  for (const history::ReplacePair *pair : replace_history_.recent(50))
    prompt.history.push_back(pair->replace);
  prompt.buffer = last_replace_text_;
  prompt.caret = prompt.buffer.size();
  prompt.submit = [this, all](const std::string &text) {
    last_replace_text_ = text;
    if (search_query_) {
      replace_history_.touch(history::ReplacePair{*search_query_, text});
      linear_history_throttle_.mark();
    }
    // Replace-all on a scan that is still streaming would silently cover
    // only the matches known so far. Queue it instead: "all" means all.
    if (all && search_engine_.running()) {
      pending_replace_all_ = text;
      status_notice_ = "Waiting for search to finish before replacing all";
      return;
    }
    replace_current(all, text);
  };
  open_prompt(std::move(prompt));
}

std::string App::expand_replacement(const editor::Regex_captures *captures,
                                    const std::string &template_text) const {
  std::string out;
  out.reserve(template_text.size());
  for (std::size_t i = 0; i < template_text.size();) {
    if (template_text[i] != '\\' || i + 1 >= template_text.size()) {
      out += template_text[i++];
      continue;
    }
    const char next = template_text[i + 1];
    if (next == '\\') {
      out += '\\';
      i += 2;
      continue;
    }
    if (next < '0' || next > '9') {
      out += template_text[i]; // unknown escape: keep both characters
      out += template_text[i + 1];
      i += 2;
      continue;
    }
    const std::size_t slot = static_cast<std::size_t>(next - '0');
    const bool have = captures != nullptr && slot < captures->span.size() &&
                      captures->span[slot].first != editor::k_no_group;
    if (have)
      out += tab().doc.text_in_range(captures->span[slot].first,
                                     captures->span[slot].second);
    // A slot the pattern never filled stays empty (an unset group), and a
    // backreference with no captures at all keeps its literal text.
    i += 2;
  }
  return out;
}

void App::replace_current(bool all, std::string replacement) {
  if (!search_query_)
    return;
  // Copy: apply_replacements fires the change listener, which resets the
  // cache this vector lives in.
  const std::vector<editor::Search_match> matches = search_matches();
  if (note_search_problem())
    return;
  if (matches.empty()) {
    status_notice_ = "No matches: " + *search_query_;
    return;
  }
  const std::vector<editor::Regex_captures> &captures = search_captures();
  const bool expandable = search_regex_ && !captures.empty();

  if (all) {
    // A single batch is fine for a small document with a complete list;
    // the moment either bound breaks, stream the windows instead (the
    // streamed job re-finds its own matches, so kMatch_cap cannot limit
    // its coverage).
    if (tab().doc.byte_length() > 2 * editor::Search_engine::kChunk_bytes ||
        search_scan_.count > matches.size() ||
        matches.size() > kReplace_batch_max) {
      start_replace_all(std::move(replacement));
      return;
    }
    std::vector<editor::Text_replacement> rows;
    rows.reserve(matches.size());
    for (std::size_t i = 0; i < matches.size(); ++i) {
      const std::string text =
          expandable ? expand_replacement(&captures[i], replacement)
                     : replacement;
      rows.push_back({matches[i].start, matches[i].end, text});
    }
    if (!tab().editor.apply_replacements(std::move(rows), "replace-all")) {
      status_notice_ = "Replace failed";
      return;
    }
    std::string notice =
        "Replaced " + std::to_string(matches.size()) + " occurrences";
    if (search_scan_.count > matches.size()) {
      notice += " (cap reached: " +
                std::to_string(search_scan_.count - matches.size()) +
                " more not replaced)";
    }
    status_notice_ = std::move(notice);
    return;
  }

  const auto [first, second] =
      tab().editor.selections().front().range(tab().doc);
  const std::optional<std::size_t> index =
      editor::current_match_index(matches, first, second);
  if (!index)
    return;
  const editor::Search_match match = matches[*index];
  const std::string text =
      expandable ? expand_replacement(&captures[*index], replacement)
                 : replacement;
  if (!tab().editor.apply_replacements({{match.start, match.end, text}},
                                       "replace")) {
    status_notice_ = "Replace failed";
    return;
  }
  // Advance through the KNOWN list instead of waiting for a rescan: the
  // document change restarts the scan, and on a big file the fresh results
  // arrive ticks later (the old code showed "No matches" meanwhile). The
  // replaced match is gone; everything after it shifted by the edit delta.
  const std::ptrdiff_t delta =
      static_cast<std::ptrdiff_t>(text.size()) -
      static_cast<std::ptrdiff_t>(match.end - match.start);
  auto &known = search_scan_.matches;
  if (*index < known.size() && known[*index].start == match.start &&
      known[*index].end == match.end)
    known.erase(known.begin() + static_cast<std::ptrdiff_t>(*index));
  for (std::size_t i = *index; i < known.size(); ++i) {
    known[i].start = static_cast<std::size_t>(
        static_cast<std::ptrdiff_t>(known[i].start) + delta);
    known[i].end = static_cast<std::size_t>(
        static_cast<std::ptrdiff_t>(known[i].end) + delta);
  }
  auto &known_captures = search_scan_.captures;
  if (*index < known_captures.size())
    known_captures.erase(known_captures.begin() +
                         static_cast<std::ptrdiff_t>(*index));
  for (editor::Regex_captures &captures_row : known_captures) {
    for (auto &[first, second] : captures_row.span) {
      if (first == editor::k_no_group)
        continue;
      first =
          static_cast<std::size_t>(static_cast<std::ptrdiff_t>(first) + delta);
      second =
          static_cast<std::size_t>(static_cast<std::ptrdiff_t>(second) + delta);
    }
  }
  if (*index < known.size()) {
    select_search_match(known[*index]);
    note_search_result(*index, known.size());
  } else {
    status_notice_ = "No matches: " + *search_query_;
  }
}

void App::flush_linear_history() {
  linear_history_throttle_.commit(history::now_ms());
  history::save_navigation(nav_, history::navigation_path());
  history::save_recency(recent_, history::recent_path());
  history::save_recency(command_history_, history::command_path());
  history::save_recency(search_history_, history::search_path());
  history::save_recency(replace_history_, history::replace_path());
}

void App::load_linear_history() {
  if (linear_history_loaded_)
    return;
  linear_history_loaded_ = true;
  // Merge, not replace: load_file for the startup document runs BEFORE this
  // (its recency touch is in memory but, with debounced writes, not yet on
  // disk). Disk entries are the older half; in-memory entries are re-touched
  // on top in order, so the session's own opens stay the newest.
  const auto merge_recency = [](auto &live, const std::string &path) {
    using Log = std::decay_t<decltype(live)>;
    using Item = typename Log::value_type;
    Log disk;
    history::load_recency(disk, path);
    for (const Item &item : live.items())
      disk.touch(item);
    live.restore(disk.items());
  };
  merge_recency(recent_, history::recent_path());
  merge_recency(command_history_, history::command_path());
  merge_recency(search_history_, history::search_path());
  merge_recency(replace_history_, history::replace_path());

  // The navigation timeline is session state, not a recency list: only the
  // persisted one exists at startup, so a restore (not a merge) is right.
  history::load_navigation(nav_, history::navigation_path());
}

// The session file is small (one row per open tab), so the close/quit-time
// write is sync on the UI thread (a close must not lose its row if the
// process dies before the next 1 s tick); the throttle keeps the churn
// paths (open/switch) off the hot path.
bool App::save_session() {
  if (!session_enabled_)
    return false;
  const bool written = write_session_file(history::now_ms());
  // The saved hook rides the IMMEDIATE saves only: the service tick's
  // throttled flush calls write_session_file silently, so a one-second
  // save does not run scripts once per flush.
  if (written)
    static_cast<void>(
        emit_script_hook(*this, "on_session_saved", session_file_path()));
  return written;
}

// The one write body. `now_ms` is both the throttle's commit stamp and the
// only clock this write sees: re-reading the wall clock inside the service
// seam would let a preempted tick record a LATER stamp than the gate was
// evaluated against, and the next due() would wait an extra window for
// nothing.
namespace {
Session_layout session_layout_of(const ui::Layout_node &node) {
  Session_layout out;
  out.weight = node.weight();
  if (node.is_leaf()) {
    out.kind = Session_layout::Kind::leaf;
    out.panel_id = node.panel_id();
    return out;
  }
  out.kind = Session_layout::Kind::split;
  out.direction =
      node.direction() == ui::Split_direction::row ? "row" : "column";
  for (const ui::Layout_node &child : node.children())
    out.children.push_back(session_layout_of(child));
  return out;
}
} // namespace

bool App::write_session_file(std::uint64_t now_ms) {
  Session_data data;
  data.workspace_root = workspace_root_string();
  data.focused_pane =
      focused_editor_pane() != nullptr ? focused_editor_pane()->id : "editor";
  data.layout = session_layout_of(panel_layout_);
  for (const auto &pane : editor_panes_) {
    Session_pane saved;
    saved.id = pane->id;
    saved.active_tab = pane->active_tab;
    for (Tab *t : pane->tabs) {
      Session_tab entry;
      entry.path = t->session.path(); // empty = untitled (restored fresh)
      const editor::Cursor &caret = t->editor.cursor(pane->view_slot);
      entry.cursor.byte_offset = caret.byte();
      entry.cursor.line = static_cast<std::uint32_t>(caret.line(t->doc));
      entry.cursor.char_col =
          static_cast<std::uint32_t>(caret.char_col(t->doc));
      const auto selections = t->editor.selections(pane->view_slot);
      if (!selections.empty() && !selections.front().empty(t->doc)) {
        entry.has_selection = true;
        const auto [first, second] = selections.front().range(t->doc);
        entry.sel_start = first;
        entry.sel_end = second;
      }
      // The live anchor for the pane's shown tab; a background tab in this
      // pane has its parked anchor in scroll_by_tab.
      if (pane->tab() == t) {
        entry.scroll_line = pane->view->scroll_anchor().line;
      } else if (auto it = pane->scroll_by_tab.find(t->id);
                 it != pane->scroll_by_tab.end()) {
        entry.scroll_line = it->second.line;
      }
      saved.tabs.push_back(std::move(entry));
    }
    data.panes.push_back(std::move(saved));
  }
  const std::string file = session_file_path();
  if (file.empty()) {
    log_.warning("session: nowhere to write (no config dir)");
    return false;
  }
  if (auto written = file::write_state_file(file, serialize_session(data));
      !written) {
    log_.warning("session: cannot save: " + file::message(written.error()));
    return false;
  }
  session_throttle_.commit(now_ms);
  return true;
}

// Pass 1 opens only; pass 2 applies cursor/selection/scroll. The split is
// the park hazard: every open parks the previously active tab and the park
// writes the view's fresh anchor into its Tab::scroll, so no per-tab value
// survives an earlier application — apply only after all opens have run.
// Restore is called from main() right after construction (why not the
// constructor: see the constructor comment); missing files are skipped
// (with a log); per-tab values are clamped, never trusted. Returns the
// restored tab count (0 on every early return and when no row produced a
// tab — see app.h).
std::size_t App::restore_session() {
  if (render_phase_) {
    status_notice_ = "Cannot restore a session while the frame is drawing";
    return 0;
  }
  if (render_phase_) {
    status_notice_ = "Cannot restore a session while the frame is drawing";
    return 0;
  }
  if (render_phase_) {
    status_notice_ = "Cannot restore a session while the frame is drawing";
    return 0;
  }
  if (render_phase_) {
    status_notice_ = "Cannot restore a session while the frame is drawing";
    return 0;
  }
  if (render_phase_) {
    status_notice_ = "Cannot restore a session while the frame is drawing";
    return 0;
  }
  if (render_phase_) {
    status_notice_ = "Cannot restore a session while the frame is drawing";
    return 0;
  }
  if (render_phase_) {
    status_notice_ = "Cannot restore a session while the frame is drawing";
    return 0;
  }
  if (render_phase_) {
    status_notice_ = "Cannot restore a session while the frame is drawing";
    return 0;
  }
  if (render_phase_) {
    status_notice_ = "Cannot restore a session while the frame is drawing";
    return 0;
  }
  if (render_phase_) {
    status_notice_ = "Cannot restore a session while the frame is drawing";
    return 0;
  }
  if (!session_enabled_)
    return 0;
  const std::string file = session_file_path();
  if (file.empty())
    return 0;
  auto text = file::read_all(file);
  if (!text)
    return 0; // no session yet: a quiet fresh start
  const auto data = parse_session(*text);
  if (!data) {
    log_.warning("session: corrupt or truncated; starting fresh");
    return 0;
  }
  if (data->version == 3) {
    restoring_session_ = true;
    // 1. Validate the saved layout BEFORE recreating any pane: every leaf
    // must name the primary or an editor- pane the file lists. An invalid
    // tree degrades to a single-pane restore (every row lands in the
    // primary) instead of leaving invisible, unplaceable leftovers.
    std::unordered_map<std::string, Editor_pane *> pane_by_id;
    pane_by_id[primary_pane().id] = &primary_pane();
    std::unordered_set<std::string> placeable{primary_pane().id};
    for (const Session_pane &saved : data->panes)
      if (!saved.id.empty() && saved.id.rfind("editor-", 0) == 0)
        placeable.insert(saved.id);
    const std::function<bool(const Session_layout &)> valid_layout =
        [&](const Session_layout &node) {
          if (node.kind == Session_layout::Kind::leaf)
            // Built-in panels (files/terminal/output) already exist in the
            // fresh app; editor- panes are validated against the file's
            // own list.
            return !node.panel_id.empty() &&
                   (placeable.count(node.panel_id) != 0 ||
                    focus_manager_.find(node.panel_id) != nullptr);
          if (node.children.size() < 2)
            return false;
          for (const Session_layout &child : node.children)
            if (!valid_layout(child))
              return false;
          return true;
        };
    const bool layout_ok = valid_layout(data->layout);
    std::uint32_t max_serial = 1;
    if (layout_ok) {
      // 2. Recreate the extra editor panes (slots from the free list; at
      // startup it is empty, so the ids are the fresh sequential ones).
      for (const Session_pane &saved : data->panes) {
        if (saved.id.empty() || pane_by_id.count(saved.id) != 0)
          continue;
        if (saved.id.rfind("editor-", 0) != 0)
          continue;
        if (Editor_pane *created =
                create_editor_pane(saved.id, allocate_pane_view_slot()))
          pane_by_id[saved.id] = created;
        try {
          max_serial = std::max(
              max_serial,
              static_cast<std::uint32_t>(std::stoul(saved.id.substr(7))));
        } catch (const std::exception &) {
        }
      }
    }
    next_editor_pane_serial_ =
        std::max(next_editor_pane_serial_, max_serial + 1);

    // 2b. Apply the panel layout (validated above; every leaf names a pane
    // that now exists).
    if (layout_ok) {
      const std::function<ui::Layout_node(const Session_layout &)> convert =
          [&](const Session_layout &node) {
            if (node.kind == Session_layout::Kind::leaf)
              return ui::Layout_node::leaf(node.panel_id, node.weight);
            std::vector<ui::Layout_node> children;
            children.reserve(node.children.size());
            for (const Session_layout &child : node.children)
              children.push_back(convert(child));
            ui::Layout_node out = ui::Layout_node::split(
                node.direction == "column" ? ui::Split_direction::column
                                           : ui::Split_direction::row,
                std::move(children));
            out.set_weight(node.weight);
            return out;
          };
      panel_layout_ = convert(data->layout);
      layout_dirty_ = true;
      recompute_layout_rects();
    }

    // 3. Open each pane's tabs. A clean untitled seed is kept so open_tab's
    // placeholder rule can replace it; an unused seed is dropped afterwards
    // (a first path already open in another pane appends a second view and
    // leaves the seed behind).
    std::unordered_set<std::string> consumed_rows;
    for (const Session_pane &saved : data->panes) {
      if (saved.id.empty() || !consumed_rows.insert(saved.id).second)
        continue; // duplicate id in the file: the first row wins
      auto found = pane_by_id.find(saved.id);
      // A pane the layout could not host restores into the primary pane:
      // its tabs must be visible, not silent invisible leftovers.
      Editor_pane *pane =
          found != pane_by_id.end() ? found->second : &primary_pane();
      focus_manager_.set_focus(pane->id);
      if (pane->tabs.empty())
        open_fresh_tab(Tab_origin::restore);
      Tab *seed = pane->tabs.empty() ? nullptr : pane->tabs.front();
      if (seed == nullptr || seed->session.has_path()) {
        open_fresh_tab(Tab_origin::restore);
        seed = pane->tabs.back();
      }
      bool seed_consumed = false;
      for (const Session_tab &row : saved.tabs) {
        if (row.path.empty()) {
          if (!seed_consumed && seed != nullptr && !seed->session.has_path()) {
            seed->restored_placeholder = true; // the seed IS this row
            seed_consumed = true;
          } else {
            open_fresh_tab(Tab_origin::restore);
            if (!pane->tabs.empty())
              pane->tabs.back()->restored_placeholder = true;
          }
          continue;
        }
        std::error_code ec;
        if (!std::filesystem::exists(std::filesystem::path(row.path), ec)) {
          log_.info("session: missing, skipped: " + row.path);
          continue;
        }
        if (!load_file(row.path))
          continue;
        if (seed != nullptr && seed->session.has_path())
          seed_consumed = true; // open_tab replaced the clean placeholder
      }
      if (seed != nullptr && !seed_consumed && !seed->session.has_path() &&
          pane->tabs.size() > 1 && !unsaved(*seed)) {
        for (std::size_t i = 0; i < pane->tabs.size(); ++i) {
          if (pane->tabs[i] != seed)
            continue;
          pane->tabs.erase(pane->tabs.begin() + static_cast<std::ptrdiff_t>(i));
          break;
        }
        // Drop the synthetic placeholder this pane no longer needs;
        // destroy_tab_entry carries the full close-side cleanup (parse
        // cache, LSP document state, syntax anchors, parked anchors).
        destroy_tab_entry(*seed, /*record_recently_closed=*/false,
                          /*close_live_parse=*/true, /*remove_registry=*/true);
      }
      // The saved index names the session's tab list, which never contains
      // the synthetic seed: apply it AFTER the drop.
      if (!pane->tabs.empty())
        pane->active_tab = std::min(saved.active_tab, pane->tabs.size() - 1);
    }

    // 4. Per-pane cursor/selection/scroll (byte authority; clamp everything).
    // Degraded layouts: rows whose saved pane was never created land on
    // the primary pane (where pass 3 put their buffers) instead of being
    // skipped; a duplicated saved id applies once.
    std::vector<std::string> degraded_applied;
    for (const Session_pane &saved : data->panes) {
      auto found = pane_by_id.find(saved.id);
      Editor_pane *pane = nullptr;
      if (found != pane_by_id.end()) {
        pane = found->second;
      } else {
        if (std::find(degraded_applied.begin(), degraded_applied.end(),
                      saved.id) != degraded_applied.end())
          continue;
        degraded_applied.push_back(saved.id);
        pane = &primary_pane();
      }
      std::size_t cursor_index = 0;
      for (const Session_tab &row : saved.tabs) {
        Tab *match = nullptr;
        for (std::size_t i = cursor_index; i < pane->tabs.size(); ++i) {
          Tab *candidate = pane->tabs[i];
          if (candidate->session.path() == row.path) {
            match = candidate;
            cursor_index = i + 1;
            break;
          }
        }
        if (match == nullptr)
          continue;
        match->editor.ensure_view(pane->view_slot);
        match->editor.set_active_view(pane->view_slot);
        const std::size_t length = match->doc.byte_length();
        const std::size_t byte = static_cast<std::size_t>(std::min(
            row.cursor.byte_offset, static_cast<std::uint64_t>(length)));
        static_cast<void>(match->editor.select_range(byte, byte));
        if (row.has_selection) {
          const std::size_t start = static_cast<std::size_t>(
              std::min(row.sel_start, static_cast<std::uint64_t>(length)));
          const std::size_t end = static_cast<std::size_t>(
              std::min(row.sel_end, static_cast<std::uint64_t>(length)));
          if (start <= end)
            static_cast<void>(match->editor.select_range(start, end));
        }
        const std::size_t line = static_cast<std::size_t>(std::min(
            row.scroll_line,
            static_cast<std::uint64_t>(match->doc.known_line_count() - 1)));
        pane->scroll_by_tab[match->id] = editor::Visual_row{line, 0};
        if (pane->view_slot == 0)
          match->scroll.line = line;
      }
    }

    // 5. Focus and rebind. Restore-only placeholder protection ends here.
    for (const auto &tab : tabs_)
      tab->restored_placeholder = false;
    Editor_pane *focus = nullptr;
    if (auto it = pane_by_id.find(data->focused_pane); it != pane_by_id.end())
      focus = it->second;
    if (focus == nullptr)
      focus = &primary_pane();
    focus_manager_.set_focus(focus->id);
    restoring_session_ = false;
    // Restored anchors must land even though the passes above already
    // attached every pane (is_bound_to would otherwise skip the rebind
    // and keep the pre-restore scroll).
    rebind_editor_panes(/*force=*/true);
    rebind_active_surfaces();
    session_throttle_ = {};
    static_cast<void>(
        emit_script_hook(*this, "on_session_restored", tabs_.size()));
    return tabs_.size();
  }

  // Pass 1. stored row index -> position in tabs_, recorded per PATH row;
  // an untitled row (hand-edited or older files may carry them) appends a
  // fresh untitled tab and maps through the surviving pathless tabs below.
  // Missing files are skipped entirely.
  std::vector<std::pair<std::size_t, std::size_t>> opened;
  std::vector<std::size_t> untitled_rows;
  restoring_session_ = true;
  for (std::size_t i = 0; i < data->tabs.size(); ++i) {
    const Session_tab &entry = data->tabs[i];
    if (entry.path.empty()) {
      // A hand-edited file's untitled row: a fresh tab, in place. The
      // restore origin keeps the per-tab opened hook quiet (the batch hook
      // covers it).
      open_fresh_tab(Tab_origin::restore);
      untitled_rows.push_back(i);
    } else {
      std::error_code ec;
      if (!std::filesystem::exists(std::filesystem::path(entry.path), ec)) {
        log_.info("session: missing, skipped: " + entry.path);
        continue;
      }
      if (!open_tab(entry.path))
        continue; // the open already announced its failure
      opened.push_back({i, tabs_.size() - 1});
    }
  }
  restoring_session_ = false;
  if (opened.empty() && untitled_rows.empty())
    return 0; // nothing restored: the constructor's untitled placeholder stands
  // Pass 2. Byte authority: line/char_col are informational. The clamp IS
  // the guard for a file truncated since the save ...
  for (const auto [stored, position] : opened) {
    const Session_tab &entry = data->tabs[stored];
    Tab &t = *tabs_[position];
    const std::size_t length = t.doc.byte_length();
    const std::size_t byte = static_cast<std::size_t>(
        std::min(entry.cursor.byte_offset, static_cast<std::uint64_t>(length)));
    static_cast<void>(t.editor.select_range(byte, byte));
    if (entry.has_selection) {
      const std::size_t start = static_cast<std::size_t>(
          std::min(entry.sel_start, static_cast<std::uint64_t>(length)));
      const std::size_t end = static_cast<std::size_t>(
          std::min(entry.sel_end, static_cast<std::uint64_t>(length)));
      if (start <= end)
        static_cast<void>(t.editor.select_range(start, end));
    }
    // Clamp through the sparse index: line_count() scans a streamed
    // document to EOF (seconds on a multi-GiB file), while
    // known_line_count() reads only the index already built — at least 1,
    // so the -1 is safe.
    t.scroll.line = static_cast<std::size_t>(
        std::min(entry.scroll_line,
                 static_cast<std::uint64_t>(t.doc.known_line_count() - 1)));
  }
  // Untitled rows map to the surviving pathless tabs in tab order: an
  // appended one can have been replaced by a later path row's open (the
  // clean-untitled placeholder rule), and the fresh-start tab itself can
  // play the session's untitled slot — what must survive is the COUNT and
  // the tab order, not which object plays the role.
  std::vector<std::size_t> untitled_positions;
  for (std::size_t p = 0; p < tabs_.size(); ++p)
    if (!tabs_[p]->session.has_path())
      untitled_positions.push_back(p);
  // Exact remap over every row that produced a tab (path rows and untitled
  // rows alike); a stored index that named a skipped row keeps the last
  // opened tab active (it already is after pass 1).
  const std::size_t want =
      std::min(data->last_active_tab, data->tabs.size() - 1);
  bool matched = false;
  for (const auto [stored, position] : opened) {
    if (stored == want) {
      if (const auto pane_index = pane_index_of_tab(tabs_[position]->id)) {
        park_active_tab();
        activate_tab(*pane_index);
      }
      matched = true;
      break;
    }
  }
  if (!matched) {
    // `want` names an untitled row: the k-th untitled row takes the k-th
    // surviving pathless tab. A hand-edited file can name more untitled
    // rows than survived (open_tab replaces clean placeholders), so an
    // unserved row keeps the last opened tab active — same as a skipped row.
    for (std::size_t r = 0; r < untitled_rows.size(); ++r) {
      if (untitled_rows[r] == want && r < untitled_positions.size()) {
        if (const auto pane_index =
                pane_index_of_tab(tabs_[untitled_positions[r]]->id)) {
          park_active_tab();
          activate_tab(*pane_index);
        }
        break;
      }
    }
  }
  // The restore's own opens marked the session dirty through the normal
  // open path; clear it so the first service tick does not rewrite what
  // was just read (a redundant write ~1 s after every startup).
  session_throttle_ = {};
  // The restored hook lands once, after the final active tab is in place —
  // the count it reports is the tab list a handler will see.
  static_cast<void>(
      emit_script_hook(*this, "on_session_restored", tabs_.size()));
  // The restored count: every session row that produced a tab (path rows
  // via open_tab, untitled rows via a fresh tab) — what otter.session.
  // restore's `restored > 0` reports on.
  return opened.size() + untitled_rows.size();
}
// A named seam rather than a bare flag write at every call site: the
// per-tab state stage (F5) hooks the same dirty mark, so each site stays
// one call instead of one inline flag assignment.
void App::note_session_change() { session_throttle_.mark(); }

// The clock comes in as a parameter so tests drive the throttle without
// sleeps; the stamp the flush commits is the same injected value (see
// write_session_file).
bool App::service_session_save(std::uint64_t now_ms) {
  if (!session_throttle_.due(now_ms, 1000))
    return false;
  return write_session_file(now_ms);
}

std::string App::session_file_path() const {
  // workspace_start() falls back to the cwd when the constructor left the
  // workspace unset, so the key is never an accidental empty string.
  return session_file_for_root(path_string(workspace_start()).value_or(""));
}

bool App::clear_session() {
  // Gated like every session entry point: with the feature off there is
  // no file anywhere, so there is nothing to clear and nothing to report.
  if (!session_enabled_)
    return false;
  const std::string file = session_file_path();
  if (file.empty())
    return false;
  std::error_code ec;
  std::filesystem::remove(file, ec);
  // "Gone" includes "never existed": remove() of a missing file is not an
  // error, and the caller only needs the post-condition.
  return !ec;
}

std::string App::canon_path_or_same(const std::string &path) {
  try {
    return platform::canon_or_same(std::filesystem::path(path)).string();
  } catch (const std::system_error &) {
    return path; // keep the raw spelling; the history is best-effort
  }
}

void App::note_recent_file(const std::string &path) {
  // The restore's opens are not user activity: without this, every launch
  // floods recent.json (and its recency order) with the restored files.
  if (restoring_session_)
    return;
  std::string stored = canon_path_or_same(path);
  const std::int64_t now = static_cast<std::int64_t>(history::now_ms() / 1000);
  recent_.touch(history::RecentFile{std::move(stored), now});
  linear_history_throttle_.mark();
}

void App::clear_navigation_history() {
  nav_.clear();
  linear_history_throttle_.mark();
}

void App::clear_recent_files() {
  recent_.clear();
  linear_history_throttle_.mark();
}

void App::clear_command_history() {
  command_history_.clear();
  linear_history_throttle_.mark();
}

void App::set_navigation_max_size(std::size_t size) {
  nav_.set_max_size(size);
  linear_history_throttle_.mark();
}

void App::set_recent_max_size(std::size_t size) {
  recent_.set_max_size(size);
  linear_history_throttle_.mark();
}

void App::set_command_max_size(std::size_t size) {
  command_history_.set_max_size(size);
  linear_history_throttle_.mark();
}

void App::set_search_timeout_ms(std::uint32_t milliseconds) {
  search_timeout_ms_ = std::clamp<std::uint32_t>(milliseconds, 1, 10000);
}

void App::set_regex_search(bool enabled) {
  if (search_regex_ == enabled)
    return;
  search_regex_ = enabled;
  if (search_query_) {
    cancel_replace_all(); // a queued/streaming job used the old engine
    restart_search_scan();
    search_jump_pending_ = true;
  }
}

void App::clear_search_history() {
  search_history_.clear();
  linear_history_throttle_.mark();
}

void App::clear_replace_history() {
  replace_history_.clear();
  linear_history_throttle_.mark();
}

void App::set_search_max_size(std::size_t size) {
  search_history_.set_max_size(size);
  linear_history_throttle_.mark();
}

void App::set_replace_max_size(std::size_t size) {
  replace_history_.set_max_size(size);
  linear_history_throttle_.mark();
}

bool App::open_recent(std::size_t index) {
  const history::RecentFile *entry = recent_.from_end(index);
  return entry != nullptr && open_path(entry->path);
}

void App::lsp_request_hover() {
  request_hover_at(tab().editor.cursor().byte(), -1.0f, -1.0f);
}

void App::lsp_hover_or_diagnostic() {
  const std::string uri = lsp_.uri_for(tab().doc);
  std::vector<const lsp::Diagnostic *> diagnostics;
  if (!uri.empty()) {
    const std::size_t caret = tab().editor.cursor().byte();
    diagnostics = lsp_.diagnostics().query(uri, caret, caret + 1);
    if (diagnostics.empty()) {
      // K anywhere on an error line explains it, not only on the exact
      // red range (clangd often points at one punctuation byte).
      const std::size_t line = tab().editor.state().cursor_line;
      const std::size_t start = tab().doc.byte_offset_of_line(line);
      const std::size_t end = start + tab().doc.line_at(line).size() + 1;
      diagnostics = lsp_.diagnostics().query(uri, start, end);
    }
  }
  if (diagnostics.empty()) {
    lsp_request_hover();
    return;
  }
  std::string text;
  constexpr std::size_t kMaxShown = 6;
  const std::size_t shown = std::min(diagnostics.size(), kMaxShown);
  for (std::size_t i = 0; i < shown; ++i) {
    const lsp::Diagnostic &diagnostic = *diagnostics[i];
    if (!text.empty())
      text += "\n\n";
    text.append(diagnostic_severity_name(diagnostic.severity));
    text += ": ";
    text += diagnostic.message.empty() ? std::string("(no message)")
                                       : diagnostic.message;
    if (!diagnostic.code.empty())
      text += " [" + diagnostic.code + "]";
    if (!diagnostic.source.empty())
      text += " (" + diagnostic.source + ")";
  }
  if (diagnostics.size() > shown)
    text += "\n\n+ " + std::to_string(diagnostics.size() - shown) + " more";
  hover_panel_ = make_hover_panel(std::move(text), -1.0f, -1.0f);
  lsp_ui_dirty_ = true;
}

void App::request_hover_at(std::size_t byte, float x, float y) {
  // (B3, ruling 13) the hover.content slot answers first: its string
  // takes the existing Hover_panel path (the same panel, coordinates and
  // dismissal flow as LSP hovers). nil / error / non-string falls through
  // to the LSP pipeline below, which behaves exactly as before.
  if (script_ != nullptr) {
    if (auto content = script_->hover_content(tab().doc, byte)) {
      hover_panel_ = make_hover_panel(std::move(*content), x, y);
      lsp_ui_dirty_ = true;
      return;
    }
  }
  lsp::LspClient *client = lsp_.client_for(tab().doc);
  if (client == nullptr ||
      client->state() != lsp::LspClient::State::initialized ||
      !client->capabilities().hover) {
    if (x < 0.0f)
      status_notice_ = "No hover support for this file";
    return;
  }
  const std::string uri = lsp_.uri_for(tab().doc);
  if (uri.empty())
    return;
  const lsp::Position pos = lsp::to_lsp_position(tab().doc, byte);
  const nlohmann::json params = {
      {"textDocument", {{"uri", uri}}},
      {"position", {{"line", pos.line}, {"character", pos.character}}},
  };
  if (hover_request_ != 0)
    client->cancel(hover_request_);
  const Lsp_stamp stamp = lsp_stamp();
  hover_request_ = client->request(
      "textDocument/hover", params,
      [this, x, y, stamp](const nlohmann::json &result) {
        // The landing judge owns staleness (identity, revision). The id
        // names the active tab's in-flight request: a background landing
        // must not cancel it, so only a response naming the active tab
        // clears hover_request_.
        if (stamp.tab_id == tab().id)
          hover_request_ = 0;
        Tab::Lsp_latch latch;
        latch.kind = Tab::Lsp_latch::Kind::hover;
        const auto contents = result.find("contents");
        latch.text = contents == result.end() ? std::string{}
                                              : lsp::hover_text(*contents);
        latch.x = x;
        latch.y = y;
        land_lsp_response(std::move(latch), stamp);
      },
      std::chrono::seconds(5));
}

bool App::completion_has_item(std::string_view text) const {
  if (!completion_panel_)
    return false;
  for (const lsp::CompletionItem &item : completion_panel_->items) {
    if (item.label == text || item.insert_text == text)
      return true;
  }
  return false;
}

void App::close_lsp_panels() {
  completion_panel_.reset();
  hover_panel_.reset();
  signature_panel_.reset();
  code_action_panel_.reset();
}

bool App::handle_lsp_popup_key(const key::Key &k) {
  if (hover_panel_) {
    const bool escape = k.code == key::kEsc && k.mods == key::mod_none;
    hover_panel_.reset(); // any key dismisses the tooltip
    if (escape)
      return true;
  }
  // Signature help survives typing (it refreshes on trigger characters);
  // only Esc closes it.
  if (signature_panel_ && k.code == key::kEsc && k.mods == key::mod_none) {
    signature_panel_.reset();
    return true;
  }
  if (code_action_panel_) {
    if (k.code == key::kEsc && k.mods == key::mod_none) {
      code_action_panel_.reset();
      return true;
    }
    const bool ctrl = (k.mods & key::mod_ctrl) != 0;
    const std::size_t count = code_action_panel_->items.size();
    if (count == 0) {
      code_action_panel_.reset();
      return false;
    }
    if (k.code == key::kUp || (ctrl && k.code == 'p')) {
      code_action_panel_->selected =
          (code_action_panel_->selected + count - 1) % count;
      return true;
    }
    if (k.code == key::kDown || (ctrl && k.code == 'n')) {
      code_action_panel_->selected = (code_action_panel_->selected + 1) % count;
      return true;
    }
    if (k.code == key::kRet) {
      lsp_confirm_code_action();
      return true;
    }
    // Any other key dismisses the list and keeps its normal meaning.
    code_action_panel_.reset();
    return false;
  }
  if (!completion_panel_)
    return false;
  const bool ctrl = (k.mods & key::mod_ctrl) != 0;
  if (k.code == key::kEsc && k.mods == key::mod_none) {
    completion_panel_.reset();
    return true;
  }
  const std::size_t count = completion_panel_->items.size();
  if (count == 0) {
    completion_panel_.reset();
    return false;
  }
  if (k.code == key::kUp || (ctrl && k.code == 'p')) {
    completion_panel_->selected =
        (completion_panel_->selected + count - 1) % count;
    return true;
  }
  if (k.code == key::kDown || (ctrl && k.code == 'n')) {
    completion_panel_->selected = (completion_panel_->selected + 1) % count;
    return true;
  }
  if (k.code == key::kRet || k.code == key::kTab) {
    lsp_confirm_completion();
    return true;
  }
  // Any other key dismisses the list and keeps its normal meaning.
  completion_panel_.reset();
  return false;
}

void App::service_pending_jump() {
  if (!pending_jump_)
    return;
  const Pending_jump jump = std::move(*pending_jump_);
  pending_jump_.reset();
  if (!load_file(jump.path))
    return; // load_file has set the status notice
  const std::size_t byte = lsp::from_lsp_position(tab().doc, jump.position);
  tab().editor.select_range(byte, byte);
  // This landing runs outside the command path (execute's caret pull never
  // sees it): without the pull the file opens at its top and a target
  // below the fold reads as "the jump did not happen".
  active_editor_view().ensure_caret_visible();
  if (!jump.via_nav)
    record_nav_point(); // walking the timeline must not add new entries
}

void App::draw_lsp_panels(float line_h) {
  const float win_w = static_cast<float>(window_->size().first);
  const float max_w = win_w - 2.0f * kMargin;
  // Hover and completion share the themed chrome edge instead of the raw
  // kSeparator constant, so a theme that overrides panel.separator recolours
  // them too.
  const render::Color frame = separator_color();
  // The popup anchors at the caret body's bottom edge; a caret scrolled out
  // of view falls back to the top margin exactly like the old cache did.
  float caret_y = kMargin;
  if (const auto &caret = active_editor_view().caret_rect(); caret.has_value())
    caret_y = caret->y + caret->h;

  const auto draw_tooltip =
      [&](const std::string &text,
          const std::vector<render::Markdown_line> *markdown, float anchor_x,
          float anchor_y) {
        std::vector<std::string> plain_lines;
        std::size_t rows = 0;
        float text_w = 0.0f;
        if (markdown != nullptr) {
          rows = std::min(markdown->size(), std::size_t{12});
          for (std::size_t i = 0; i < rows; ++i) {
            float line_w = 0.0f;
            for (const render::Markdown_run &run : (*markdown)[i].runs)
              line_w +=
                  backend_->measure_text_styled(run.text, run.bold, run.italic);
            text_w = std::max(text_w, line_w);
          }
        } else {
          std::size_t start = 0;
          while (start <= text.size()) {
            const std::size_t end = text.find('\n', start);
            plain_lines.push_back(text.substr(start, end == std::string::npos
                                                         ? std::string::npos
                                                         : end - start));
            if (end == std::string::npos)
              break;
            start = end + 1;
          }
          rows = std::min(plain_lines.size(), std::size_t{12});
          for (std::size_t i = 0; i < rows; ++i)
            text_w = std::max(text_w, backend_->measure_text(plain_lines[i]));
        }
        const float panel_w = std::min(max_w, text_w + 24.0f);
        const float panel_h = static_cast<float>(rows) * line_h + 12.0f;
        float y = caret_y;
        float x = active_editor_view().text_left();
        if (anchor_x >= 0.0f) {
          x = anchor_x + 14.0f;
          y = anchor_y + 18.0f;
        }
        if (y + panel_h > layout_.status_top)
          y = std::max(kMargin, caret_y - panel_h - line_h);
        y = std::min(y, std::max(kMargin, layout_.status_top - panel_h));
        x = std::min(std::max(kMargin, x), win_w - panel_w - kMargin);
        backend_->draw_rect(x, y, panel_w, panel_h, frame);
        backend_->draw_rect(x + 1.0f, y + 1.0f, panel_w - 2.0f, panel_h - 2.0f,
                            kPanelBg);
        // Backstop: a line that still measures wide (a fallback glyph, a fit
        // race) is clipped to the card instead of painting over the editor.
        backend_->set_clip(x, y, panel_w, panel_h);
        if (markdown != nullptr) {
          for (std::size_t i = 0; i < rows; ++i) {
            draw_markdown_line(*backend_, &applied_theme_.styles, x + 12.0f,
                               y + 6.0f + static_cast<float>(i) * line_h,
                               line_h, panel_w - 24.0f, (*markdown)[i]);
          }
        } else {
          for (std::size_t i = 0; i < rows; ++i)
            backend_->draw_text(
                x + 12.0f, y + 6.0f + static_cast<float>(i) * line_h,
                fit_status_text(*backend_, plain_lines[i], panel_w - 24.0f),
                kStatusFg);
        }
        backend_->clear_clip();
      };

  if (hover_panel_)
    draw_tooltip(hover_panel_->text, &hover_panel_->markdown, hover_panel_->x,
                 hover_panel_->y);
  if (signature_panel_)
    draw_tooltip(signature_panel_->text, nullptr, -1.0f, -1.0f);

  if (completion_panel_) {
    const auto &items = completion_panel_->items;
    const std::size_t rows = std::min(items.size(), std::size_t{8});
    const std::size_t selected = completion_panel_->selected;
    const std::size_t first_item = selected >= rows ? selected - rows + 1 : 0;
    float list_w = 0.0f;
    for (std::size_t i = 0; i < rows; ++i) {
      const auto &item = items[first_item + i];
      float w = backend_->measure_text(item.label);
      if (!item.detail.empty())
        w += 16.0f + backend_->measure_text(item.detail);
      list_w = std::max(list_w, w);
    }
    const float panel_w = std::min(560.0f, std::max(220.0f, list_w + 24.0f));
    const float panel_h = static_cast<float>(rows) * line_h + 8.0f;
    float y = caret_y;
    if (y + panel_h > layout_.status_top)
      y = std::max(kMargin, caret_y - panel_h - line_h);
    const float x =
        std::min(std::max(kMargin, active_editor_view().text_left() +
                                       active_editor_view().caret_width()),
                 win_w - panel_w - kMargin);
    backend_->draw_rect(x, y, panel_w, panel_h, frame);
    backend_->draw_rect(x + 1.0f, y + 1.0f, panel_w - 2.0f, panel_h - 2.0f,
                        kPanelBg);
    backend_->set_clip(x, y, panel_w, panel_h);
    for (std::size_t i = 0; i < rows; ++i) {
      const std::size_t index = first_item + i;
      const auto &item = items[index];
      const float row_y = y + 4.0f + static_cast<float>(i) * line_h;
      if (index == selected)
        backend_->draw_rect(x + 1.0f, row_y, panel_w - 2.0f, line_h,
                            kCurrentLineBg);
      const std::string label =
          fit_status_text(*backend_, item.label, panel_w - 24.0f);
      const float label_w = backend_->measure_text(label);
      backend_->draw_text(x + 12.0f, row_y, label,
                          index == selected ? kLineNoCurFg : kStatusFg);
      const float detail_room = panel_w - 24.0f - label_w - 16.0f;
      if (!item.detail.empty() && detail_room > 0.0f)
        backend_->draw_text(
            x + 12.0f + label_w + 16.0f, row_y,
            fit_status_text(*backend_, item.detail, detail_room), kLineNoFg);
    }
    backend_->clear_clip();
  }

  if (code_action_panel_) {
    const auto &items = code_action_panel_->items;
    const std::size_t rows = std::min(items.size(), std::size_t{8});
    const std::size_t selected = code_action_panel_->selected;
    const std::size_t first_item = selected >= rows ? selected - rows + 1 : 0;
    float list_w = 0.0f;
    for (std::size_t i = 0; i < rows; ++i) {
      const auto &item = items[first_item + i];
      float w = backend_->measure_text(item.title);
      if (!item.kind.empty())
        w += 16.0f + backend_->measure_text(item.kind);
      list_w = std::max(list_w, w);
    }
    const float panel_w = std::min(560.0f, std::max(240.0f, list_w + 24.0f));
    const float panel_h = static_cast<float>(rows) * line_h + 8.0f;
    float y = caret_y;
    if (y + panel_h > layout_.status_top)
      y = std::max(kMargin, caret_y - panel_h - line_h);
    const float x =
        std::min(std::max(kMargin, active_editor_view().text_left() +
                                       active_editor_view().caret_width()),
                 win_w - panel_w - kMargin);
    backend_->draw_rect(x, y, panel_w, panel_h, frame);
    backend_->draw_rect(x + 1.0f, y + 1.0f, panel_w - 2.0f, panel_h - 2.0f,
                        kPanelBg);
    backend_->set_clip(x, y, panel_w, panel_h);
    for (std::size_t i = 0; i < rows; ++i) {
      const std::size_t index = first_item + i;
      const auto &item = items[index];
      const float row_y = y + 4.0f + static_cast<float>(i) * line_h;
      if (index == selected)
        backend_->draw_rect(x + 1.0f, row_y, panel_w - 2.0f, line_h,
                            kCurrentLineBg);
      const std::string kind =
          fit_status_text(*backend_, item.kind, panel_w - 24.0f);
      const float kind_w = backend_->measure_text(kind);
      const float title_room =
          panel_w - 24.0f - (kind.empty() ? 0.0f : kind_w + 16.0f);
      const std::string title =
          fit_status_text(*backend_, item.title, title_room);
      const float label_w = backend_->measure_text(title);
      backend_->draw_text(x + 12.0f, row_y, title,
                          index == selected ? kLineNoCurFg : kStatusFg);
      if (!kind.empty())
        backend_->draw_text(x + 12.0f + label_w + 16.0f, row_y, kind,
                            kLineNoFg);
    }
    backend_->clear_clip();
  }
}

void App::draw_popup(float line_h) {
  popup_rect_ = {};
  if (popups_.empty())
    return;
  const Popup &popup = popups_.front();
  // The card's width is the palette's cap; its origin comes from the
  // configured anchor (all popup cards share the one geometry helper).
  const float win_w = static_cast<float>(window_->size().first);
  const float panel_w = std::min(kOverlayWidth, win_w - 2.0f * kMargin);

  // The body was parsed once at open_popup; an empty body still parses to
  // one blank line, so a title-only card keeps its reserved row.
  const std::size_t body_count = popup.markdown.size();
  // The card must stay on screen: cap the body rows to what fits above the
  // status bar (a long body is clipped, not spilled over the editor). A
  // modal card also reserves its action rows and hint row; a non-modal one
  // does not. The action window is derived per frame: the highlight moves.
  // The cap goes through the shared clip helper (popup_row_at mirrors the
  // identical computation).
  const Action_window window =
      popup_action_window(popup.actions, popup.action_selected);
  const float extra_rows =
      (popup.modal ? 2.0f : 1.0f) + static_cast<float>(window.rows.size());
  const auto max_rows = static_cast<std::size_t>(popup_drawn_body_lines(
      body_count, popup.modal, window, line_h, layout_.status_top));
  const std::size_t shown_body = std::min(body_count, max_rows);
  const float panel_h =
      (static_cast<float>(shown_body) + extra_rows) * line_h + 14.0f;
  // The pointer anchor draws around the CAPTURED anchor (the context menu's
  // anchor_x/anchor_y — the pointer at open; motion since never moves the
  // card): clamp the card inside the content band like popup_origin_at
  // does, so a right-click near an edge keeps the card fully visible. The
  // pure helper is untouched (its signature has no pointer), so the nine
  // configured anchors keep their pinned geometry.
  Popup_origin origin;
  if (popup.anchor == Popup_anchor::pointer) {
    origin.x = std::clamp(popup.anchor_x, kMargin,
                          std::max(kMargin, win_w - panel_w - kMargin));
    origin.y =
        std::clamp(popup.anchor_y, kOverlayTop,
                   std::max(kOverlayTop, layout_.status_top - panel_h - 4.0f));
  } else {
    origin = popup_origin_at(popup.anchor, win_w, layout_.status_top, panel_w,
                             panel_h);
  }
  const float panel_x = origin.x;
  const float panel_y = origin.y;
  const float text_x = panel_x + kOverlayPad;
  // Store the drawn card: a non-modal card closes on a press inside it.
  popup_rect_ = {panel_x, panel_y, panel_w, panel_h};
  // The message-centre theme keys (docs/notifications.md §6): a theme that
  // omits them keeps the palette's exact pixels.
  const render::Color frame = ui::resolve_color(
      &applied_theme_.styles, "message.popup.border", separator_color());
  const render::Color background =
      ui::resolve_color(&applied_theme_.styles, "message.popup.bg", kPanelBg);

  // 1px frame from two nested rects (as draw_mx_panel).
  backend_->draw_rect(panel_x, panel_y, panel_w, panel_h, frame);
  backend_->draw_rect(panel_x + 1.0f, panel_y + 1.0f, panel_w - 2.0f,
                      panel_h - 2.0f, background);

  // TextRenderer does not clip: fit each line to the card's inner width so a
  // long path or body line is ellipsized instead of painted over the editor.
  const float text_w = panel_w - 2.0f * kOverlayPad;
  const float title_y = panel_y + 6.0f;
  backend_->draw_text(text_x, title_y,
                      fit_status_text(*backend_, popup.title, text_w),
                      message_color(popup.severity));
  // A hairline under the title separates it from the body (the palette's
  // input separator).
  backend_->draw_rect(panel_x + 1.0f, title_y + line_h + 1.0f, panel_w - 2.0f,
                      1.0f, frame);
  const float body_y = title_y + line_h + 4.0f;
  for (std::size_t i = 0; i < shown_body; ++i)
    draw_markdown_line(*backend_, &applied_theme_.styles, text_x,
                       body_y + static_cast<float>(i) * line_h, line_h, text_w,
                       popup.markdown[i]);
  // Action window: optional "↑ more", the visible action rows (numbered by
  // their ABSOLUTE slot), optional "↓ more", then the hint. The selected row
  // mirrors the mx-panel style (kCurrentLineBg across the card's inner
  // width). It sits between the body and the hint so a long body is clipped,
  // never the choices.
  const std::size_t selected = selected_action(popup);
  float row_y = body_y + static_cast<float>(shown_body) * line_h + 2.0f;
  std::size_t row = 0;
  if (window.more_above) {
    backend_->draw_text(text_x, row_y,
                        fit_status_text(*backend_, window.rows[row++], text_w),
                        kLineNoFg);
    row_y += line_h;
  }
  for (std::size_t i = 0; i < window.visible; ++i) {
    const bool is_selected = window.scroll + i == selected;
    if (is_selected)
      backend_->draw_rect(panel_x + 1.0f, row_y, panel_w - 2.0f, line_h,
                          kCurrentLineBg);
    backend_->draw_text(text_x, row_y,
                        fit_status_text(*backend_, window.rows[row++], text_w),
                        is_selected ? kLineNoCurFg : kStatusFg);
    row_y += line_h;
  }
  if (window.more_below) {
    backend_->draw_text(text_x, row_y,
                        fit_status_text(*backend_, window.rows[row++], text_w),
                        kLineNoFg);
    row_y += line_h;
  }
  // The hint names the visible default ([Y/n] vs [y/N]) and the universal
  // exit, or the highlighted Enter action plus the navigation hint when the
  // card has more than one. A non-modal card has no answer keys; it closes
  // on Esc or a click.
  if (popup.modal) {
    const std::string hint =
        popup.actions.empty() ? popup.hint
                              : popup_action_hint(popup.actions[selected].label,
                                                  popup.actions.size());
    backend_->draw_text(text_x, row_y, fit_status_text(*backend_, hint, text_w),
                        kLineNoFg);
  }
}

void App::draw_mx_panel(float line_h) {
  const float win_w = static_cast<float>(window_->size().first);
  const float panel_w = std::min(kOverlayWidth, win_w - 2.0f * kMargin);
  const float panel_x = (win_w - panel_w) / 2.0f;
  const float panel_y = kOverlayTop;
  const std::size_t rows = std::min(mx_.filtered.size(), mx_max_visible_);
  const float panel_h = (static_cast<float>(rows) + 1.0f) * line_h + 10.0f;
  const float text_x = panel_x + kOverlayPad;
  // The palette's frame and input hairline share the themed chrome edge.
  const render::Color frame = separator_color();

  // 1px frame from two nested rects
  backend_->draw_rect(panel_x, panel_y, panel_w, panel_h, frame);
  backend_->draw_rect(panel_x + 1.0f, panel_y + 1.0f, panel_w - 2.0f,
                      panel_h - 2.0f, kPanelBg);
  backend_->set_clip(panel_x, panel_y, panel_w, panel_h);

  // Compose the query with the IME preedit at the caret (same as the prompt
  // and the editor) so a CJK composition is visible before it commits.
  // draw_edit_line also scrolls a query longer than the card horizontally,
  // keeping the caret (and the IME anchor) in view.
  const float query_y = panel_y + 6.0f;
  draw_edit_line(text_x, query_y, line_h, "M-x ", mx_.query, mx_.caret);
  // a hairline under the query separates input from the candidates
  backend_->draw_rect(panel_x + 1.0f, query_y + line_h + 1.0f, panel_w - 2.0f,
                      1.0f, frame);

  for (std::size_t i = 0; i < rows; ++i) {
    const float y = query_y + static_cast<float>(i + 1) * line_h + 2.0f;
    // Widths are measured at refilter; the command resolves by id so a
    // candidate unregistered while the palette is open renders inert
    // instead of dereferencing a dangling pointer.
    const command::Command *cmd = commands_.get(mx_.filtered[i].id);
    if (cmd == nullptr)
      continue;
    if (i == mx_.selected)
      backend_->draw_rect(panel_x + 1.0f, y, panel_w - 2.0f, line_h,
                          kCurrentLineBg);
    const float name_room = panel_w - 2.0f * kOverlayPad - 16.0f;
    const std::string name = fit_status_text(*backend_, cmd->name, name_room);
    const float name_w = backend_->measure_text(name);
    backend_->draw_text(text_x, y, name,
                        i == mx_.selected ? kLineNoCurFg : kStatusFg);
    const float desc_x = text_x + name_w + 16.0f;
    const float desc_room = panel_x + panel_w - kOverlayPad - desc_x;
    if (desc_room <= 0.0f)
      continue;
    const std::string desc =
        "  " + (cmd->description.empty() ? cmd->name : cmd->description);
    backend_->draw_text(desc_x, y, fit_status_text(*backend_, desc, desc_room),
                        kLineNoFg);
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
  backend_->clear_clip();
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
  // Cap the card to the rows that fit between the top edge and the status
  // bar: a prefix with dozens of candidates must not start above the window.
  const std::size_t max_rows = std::max<std::size_t>(
      1, static_cast<std::size_t>(
             std::max(0.0f, layout_.status_top - 4.0f - kMargin) / line_h));
  const std::size_t shown = std::min(cands.size(), max_rows);
  const float panel_h = static_cast<float>(shown) * line_h + 8.0f;
  const float panel_y = layout_.status_top - panel_h - 4.0f;
  const float win_w = static_cast<float>(window_->size().first);
  const float panel_w = std::min(380.0f, win_w - 2.0f * kMargin);
  // The candidate card's top hairline uses the themed chrome edge.
  const render::Color edge = separator_color();
  backend_->draw_rect(kMargin - 8.0f, panel_y, panel_w, panel_h, kPanelBg);
  backend_->draw_rect(kMargin - 8.0f, panel_y, panel_w, 1.0f, edge);
  backend_->set_clip(kMargin - 8.0f, panel_y, panel_w, panel_h);
  for (std::size_t i = 0; i < shown; ++i) {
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
    const float label_room = panel_w - key_w - 16.0f - 8.0f;
    if (label_room > 0.0f)
      backend_->draw_text(kMargin + key_w + 16.0f, y,
                          fit_status_text(*backend_, label, label_room),
                          kStatusFg);
  }
  backend_->clear_clip();
}

void App::handle_event(const sdl::Event &event) {
  last_event_ms_ = sdl::ticks_ms();
  switch (event.type) {
  case sdl::Event_type::quit:
    // window X: same guarded path as the quit command
    request_quit();
    return;
  case sdl::Event_type::key_down: {
    // a bare key means the IME no longer owns the keyboard: any composition
    // it was showing is stale (the IME consumes composing keys itself)
    clear_preedit();
    const key::Key k{event.key_code, event.key_mods};
    // Esc while a macro plays is the user interrupting it, not part of the
    // macro; the key still dispatches afterwards (it may cancel a pending
    // sequence as usual).
    if (macro_playing_ && k.code == key::kEsc && k.mods == key::mod_none)
      macro_stop_playback();
    macro_record_key(k);
    dispatch_key(k);
    return;
  }
  case sdl::Event_type::text_editing: {
    // A focused panel that wants text (the terminal) keeps the composition
    // state so its key events can be suppressed while the IME owns the
    // keyboard. No composition text is drawn for a panel.
    if (ui::Panel *owner = keyboard_panel();
        owner != nullptr && owner->wants_text_input()) {
      set_preedit(event.text, event.text_start, event.text_length);
      return;
    }
    // A focused non-editor panel owns the keyboard: no IME composition is
    // drawn or recorded for it.
    if (panel_owns_keyboard())
      return;
    // composition update: draw only, never part of the document
    const auto *st = states_.active();
    const auto policy =
        st ? st->text_input_policy : keymap::state::Text_input_policy::insert;
    // The editor inserts, and a redirect line (M-x, prompt) composes into its
    // buffer; a popup has no text field and draws no composition.
    const bool edits_line =
        policy == keymap::state::Text_input_policy::insert ||
        (policy == keymap::state::Text_input_policy::redirect &&
         st->on_text_input);
    if (edits_line)
      set_preedit(event.text, event.text_start, event.text_length);
    return;
  }
  case sdl::Event_type::text_input: {
    // Raw user text, recorded even when the dispatcher later swallows it:
    // playback reproduces the same state, so the same text dies again.
    macro_record_text(event.text);
    if (std::getenv("OTTER_DEBUG_INPUT") != nullptr)
      fprintf(stderr, "[tevent] '%s' pending=%d swallow=%d composed=%d\n",
              event.text.c_str(), static_cast<int>(pending_keymap() != nullptr),
              static_cast<int>(swallow_next_text_),
              static_cast<int>(swallow_composed_));
    // a commit always ends the composition, even if its text is swallowed
    clear_preedit();
    // a half-typed sequence swallows the text its keys would produce
    if (pending_keymap() != nullptr)
      return; // a half-typed sequence swallows the text its keys would produce
    // ...and so does a key that just completed or died in one: the key
    // died with the sequence, its text dies too (one event, one clear)
    if (swallow_next_text_) {
      swallow_next_text_ = false;
      swallow_composed_ = false;
      return;
    }
    // A focused non-editor panel never inserts: a printable key and its
    // text die at the panel instead of reaching the document. A panel that
    // wants text (the terminal) receives the commit instead.
    if (panel_owns_keyboard()) {
      if (ui::Panel *owner = keyboard_panel())
        static_cast<void>(owner->on_text_input(event.text));
      return;
    }
    handle_text_input(event.text);
    return;
  }
  case sdl::Event_type::mouse_wheel: {
    // The focused panel owns the wheel too: it becomes a panel-layer key
    // (<wheel-up>/<wheel-down> -> the list commands) and never scrolls the
    // body behind it. Enter and the echo line page one unit per notch; the
    // body scrolls its usual three lines.
    const bool panel_scroll = panel_owns_keyboard();
    // Accumulate fractional motion (trackpads); scroll whole notches only.
    // wheel_y > 0 = view earlier content. Each notch is a keymap event:
    // <wheel-up>/<wheel-down> (and ctrl-/alt- variants) are rebindable,
    // and the mx state binds them to its own pagers.
    constexpr float kLinesPerUnit = 3.0f;
    const float scale = (echo_active() || panel_scroll) ? 1.0f : kLinesPerUnit;
    pending_scroll_ += event.wheel_y * scale;
    const int whole = static_cast<int>(pending_scroll_);
    if (whole == 0)
      return;
    pending_scroll_ -= static_cast<float>(whole);
    const std::uint32_t code =
        whole > 0 ? key::kMouseWheelUp : key::kMouseWheelDown;
    const int steps = whole > 0 ? whole : -whole;
    for (int i = 0; i < steps; ++i)
      dispatch_key(key::Key{code, event.key_mods});
    return;
  }
  case sdl::Event_type::mouse_button: {
    pointer_x_ = event.mouse_x;
    pointer_y_ = event.mouse_y;
    if (!event.mouse_down) {
      // Right release: no key and no drag state touch — the menu opened on
      // the press, and the release must neither close it nor end a left
      // drag the right button never owned (it branches BEFORE the block
      // drag's commit point).
      if (event.mouse_button == sdl::Mouse_button::right)
        return;
      // Tab drag release: resolve the drop (reorder/move/edge split) and
      // consume the release. A motionless press already switched on the
      // press and falls through to the normal release path.
      if (tab_drag_.armed) {
        const bool dragged = tab_drag_.dragging;
        if (dragged)
          drop_tab_drag(event.mouse_x, event.mouse_y);
        tab_drag_ = Tab_drag{};
        if (dragged)
          return;
      }
      // A focused panel's widget may have captured the press (a terminal
      // selection drag); the release ends it before the body's drag state is
      // touched.
      if (ui::Panel *owner = keyboard_panel())
        static_cast<void>(owner->on_mouse_release(
            event.mouse_x - owner->rect().x, event.mouse_y - owner->rect().y));
      // The release is the block drag's commit point; it ends the drag
      // whatever surface the pointer is over (a panel taking the keyboard
      // below must not strand an armed drag). The keymap's <mouse-release>
      // still runs below.
      end_block_drag(true);
      if (seam_dragging_) {
        end_seam_drag();
        return;
      }
      // Release: a scrollbar drag ends (no hit test — the press owned the
      // axis), otherwise the gesture layer hears <mouse-release>. The bound
      // command (scrollbar_release) clears the panel's active axis. A
      // focused non-editor panel owns the pointer, so the body hears no
      // gesture — but clear any drag armed before the focus move so a later
      // body drag cannot inherit it.
      if (panel_owns_keyboard()) {
        end_scrollbar_drag();
        return;
      }
      dispatch_key(key::Key{key::kMouseRelease, key::mod_none});
      return;
    }
    // Right press: the context-menu gesture. A live context menu consumes
    // the press first (a row runs, away dismisses); otherwise the press
    // moves focus to the panel UNDER THE POINTER (the editor included — the
    // shared focus_hit_panel move, so <mouse-right> always reaches the key
    // layer of the surface the user aimed at, never a stale focused panel)
    // and dispatches the pseudo-key. The per-button differences stay: no
    // caret mapping, no drag arming, no scrollbar/tab-strip hit tests, and
    // a seam press is consumed silently (resize is a left-drag affair).
    if (event.mouse_button == sdl::Mouse_button::right) {
      if (consume_press_away_card(event.mouse_x, event.mouse_y))
        return;
      if (event.mouse_y < 0.0f || event.mouse_y >= layout_.status_top)
        return;
      if (ui::Layout_node::Seam_hit seam;
          panel_layout_.seam_at(layout_bounds_, visible_panels(), event.mouse_x,
                                event.mouse_y, 3.0f, seam))
        return;
      ui::Panel *hit = hit_panel(event.mouse_x, event.mouse_y);
      if (hit == nullptr)
        return; // layout gap: nothing to focus, nothing to dispatch
      focus_hit_panel(hit);
      dispatch_key(key::Key{key::kMouseRight, event.key_mods});
      return;
    }
    // A new left press ends any previous tab-drag state.
    tab_drag_ = Tab_drag{};
    // The left press consumes a live context menu too (run a row, or click
    // away to dismiss) — before the drag-arming machinery, so the dismissal
    // press never starts a gesture.
    if (consume_press_away_card(event.mouse_x, event.mouse_y))
      return;
    // Record the press's shift intent up front: some presses are consumed
    // before on_click (popup, toast, status bar, a non-editor panel), yet a
    // drag that follows still has to know whether it extends or starts over.
    press_extend_ = event.key_shift;
    clear_preedit();    // clicking cancels an IME composition
    close_lsp_panels(); // a click leaves any LSP panel

    // A non-modal card closes on any press inside it (the pointer is its
    // second dismissal, beside Esc; it owns no keyboard, so there is no
    // other way to answer it). The rect comes from the last draw; a live
    // redirect hides the card, so its stale rect must not dismiss it.
    if (!echo_active() && !popups_.empty() && !popups_.front().modal &&
        popup_rect_.contains(event.mouse_x, event.mouse_y)) {
      popup_dismiss(false);
      return;
    }
    // Clicking the visible toast opens its detail card (non-modal) and drops
    // the toast; a toast without a detail is simply dismissed. A live
    // redirect (M-x, a picker, the command line) owns the press's intent, and
    // a card raised there would cover the surface being typed into — the
    // toast waits for that surface to close.
    if (const Message *toast = notifications_.current();
        toast != nullptr && !echo_active() &&
        toast_rect_.contains(event.mouse_x, event.mouse_y)) {
      if (!toast->detail.empty())
        open_nonmodal_popup(toast->text, toast->detail, toast->severity);
      notifications_.dismiss_current();
      return;
    }

    // Click-to-focus BEFORE the editor's scrollbar hit test: the topmost
    // visible panel under the pointer owns the press. A press in a
    // non-editor panel only moves focus and returns — it must never reach
    // the body's caret mapping or text input, so the caret stays put.
    //
    // A click outside the content band (the status bar, or above it) is not
    // a body click: without this guard it would fall through to byte_at,
    // whose y clamp lands on the last line and moves the caret.
    if (event.mouse_y < 0.0f || event.mouse_y >= layout_.status_top) {
      return;
    }
    // A surface that BINDS the pointer pseudo-key (the references band
    // rows) owns the press across its whole rect: the band reserves its
    // layout space BELOW the editor panel, so its clicks land in the
    // layout gap and must still reach the state's keymap row.
    const std::uint32_t pointer_code =
        event.mouse_clicks >= 3   ? key::kMouseTriple
        : event.mouse_clicks == 2 ? key::kMouseDouble
                                  : key::kMouseLeft;
    const key::Key pointer_probe{pointer_code, event.key_mods};
    const auto *pointer_state = states_.active();
    const bool surface_owns_pointer =
        pointer_state != nullptr &&
        pointer_state->text_input_policy ==
            keymap::state::Text_input_policy::redirect &&
        pointer_state->keymap
            .lookup(std::span<const key::Key>(&pointer_probe, 1))
            .has_value();

    // Horizontal overflow means "past the end of the line": clamp x to the
    // content edge so the hit test still resolves to the panel owning that
    // row and byte_at keeps its end-of-line mapping.
    // A press on (or within 3px of) a seam resizes the split: the layout
    // owns the pointer for the whole drag, so focus and the caret stay put.
    if (ui::Layout_node::Seam_hit seam;
        panel_layout_.seam_at(layout_bounds_, visible_panels(), event.mouse_x,
                              event.mouse_y, 3.0f, seam)) {
      // A stale armed drag (the release was consumed elsewhere) must not
      // survive into the seam's own drag; the preview drops uncommitted.
      end_scrollbar_drag();
      end_block_drag(false);
      seam_drag_ = seam;
      seam_dragging_ = true;
      return;
    }
    const float hit_x = std::clamp(
        event.mouse_x, 0.0f, static_cast<float>(window_->size().first) - 1.0f);
    ui::Panel *hit = panel_at(hit_x, event.mouse_y);
    if (hit == nullptr) {
      // Inside the content band but in a layout gap between panels: nothing
      // to focus and no caret to move.
      if (surface_owns_pointer) {
        // The band's rows live exactly here (its reserved layout strip):
        // the owning state's keymap row handles the press.
        pointer_x_ = event.mouse_x;
        pointer_y_ = event.mouse_y;
        // The owning state stays active: its keymap row IS the handler.
        dispatch_key(key::Key{pointer_code, event.key_mods});
        return;
      }
      return;
    }
    focus_hit_panel(hit);
    Editor_pane *hit_pane = pane_for_panel(hit);
    mouse_pane_ = hit_pane;
    if (hit_pane == nullptr) {
      // The focused panel now owns the press: hand it RECT-LOCAL coordinates
      // so it can hit-test its own rows without knowing where it sits. The
      // file tree selects the row first and activates it (single click;
      // later clicks of a double/triple are its to ignore). The terminal
      // reads the count to pick character/word/line selection.
      static_cast<void>(hit->on_mouse_press(
          event.mouse_x - hit->rect().x, event.mouse_y - hit->rect().y,
          event.mouse_clicks, event.key_mods));
      return;
    }
    // A press in an editor pane continues below (tab strip, scrollbars, byte
    // mapping, pseudo-key dispatch); focus_hit_panel already handed the
    // keyboard back and sync_editor_focus made this pane's view slot live.

    // The tab strip owns the panel's top kTabBarHeight px; hit-test it
    // before the scrollbars and the caret mapping so a click on chrome
    // never reaches byte_at. The geometry is rebuilt HERE from the live
    // tabs_, not read back from the last draw: a resize or a close landing
    // between draw and press cannot redirect the click to another tab.
    if (hit_pane->container->visible()) {
      // A tabbar.render handler running inside the geometry rebuild can
      // open or close tabs mid-ask; a hit computed against that snapshot
      // would target a shifted list, so a live-size change voids the click.
      const std::size_t listed = hit_pane->tabs.size();
      const ui::Tab_bar_geometry geo = tab_bar_geometry(*hit_pane);
      if (geo.strip.contains(event.mouse_x, event.mouse_y)) {
        // A press inside the strip's band is the strip's — a tab hit acts,
        // the remainder (the "…" zone included) is a deliberate no-op, and
        // either way the press is consumed: it never falls through to the
        // caret mapping.
        if (const std::optional<ui::Tab_bar_hit> hit =
                ui::tab_bar_hit(geo, event.mouse_x, event.mouse_y)) {
          if (echo_active())
            switch_state_back();
          if (hit_pane->tabs.size() != listed) {
            return; // the rebuild mutated the list; the hit is ambiguous
          }
          if (hit->close) {
            static_cast<void>(close_tab(hit->index));
          } else {
            const std::string strip_pane_id = hit_pane->id;
            static_cast<void>(switch_tab(hit->index));
            // The switch ran on_tab_switched (user Lua): a handler may have
            // closed this pane — re-resolve by id before its tab list.
            Editor_pane *armed = nullptr;
            for (const auto &candidate : editor_panes_)
              if (candidate->id == strip_pane_id)
                armed = candidate.get();
            // Arm a drag: a press that moves is a tab drag, a release
            // without motion stays the plain click above.
            if (armed != nullptr && hit->index < armed->tabs.size()) {
              tab_drag_ = Tab_drag{true, false, armed->tabs[hit->index]->id,
                                   event.mouse_x, event.mouse_y};
              tab_drag_.pane_id = strip_pane_id;
            }
          }
        }
        return;
      }
    }

    // Overlay scrollbars are hit-tested FIRST: a bar click dispatches the
    // bar's pseudo key instead of <mouse-left>, so the pointer bindings
    // never see it. The keymap stays the single dispatch path.
    const ui::Scroll_axis axis =
        hit_pane->view->scrollbar_hit(event.mouse_x, event.mouse_y);
    if (axis != ui::Scroll_axis::none && !surface_owns_pointer) {
      if (echo_active())
        switch_state_back();
      const std::uint32_t code = axis == ui::Scroll_axis::vertical
                                     ? key::kScrollbarVertical
                                     : key::kScrollbarHorizontal;
      // Same staleness guard as the seam/panel presses above: a stale armed
      // block drag (its release was consumed elsewhere) must not survive
      // into the bar's own drag; the preview drops uncommitted. The axis
      // itself needs no equivalent disarm — the bar command overwrites it.
      end_block_drag(false);
      // Bar presses are unconditional: key mods must not turn a plain
      // click into an unbound ctrl-<scrollbar-vertical> chord. The bound
      // command (scrollbar_press_*) owns the axis and the pointer jump.
      dispatch_key(key::Key{code, key::mod_none});
      return;
    }
    // A press off the bars ends any stale drag before it becomes a click.
    // The block drag drops uncommitted here: the dispatch below arms a new
    // gesture (plain/extend/cursor/block) that owns the set from now on.
    end_scrollbar_drag();
    end_block_drag(false);

    // A click in the document is focus moving back to the body: an
    // echo-line state (M-x) yields before the caret lands. A surface that
    // BINDS the pointer pseudo-key itself (the references band rows) keeps
    // the press — the keymap row is the owner, and the dispatch below is
    // what selects the clicked row.
    if (echo_active() && !surface_owns_pointer)
      switch_state_back();
    pointer_x_ = event.mouse_x;
    pointer_y_ = event.mouse_y;
    mouse_byte_ = byte_at(event.mouse_x, event.mouse_y);
    // Pointer gestures are pseudo-keys in the same keymap as keyboard
    // chords: <mouse-left>, <mouse-double>, <mouse-triple>. The default
    // table binds ctrl-/alt-<mouse-left> to mouse_add_cursor; a user can
    // rebind any of them from Lua.
    dispatch_key(key::Key{pointer_code, event.key_mods});
    return;
  }
  case sdl::Event_type::mouse_motion:
    pointer_x_ = event.mouse_x;
    pointer_y_ = event.mouse_y;
    // A seam drag reads its own state instead of the motion event's button
    // mask: Wayland motion carries no buttons, and SDL's synthesized mask is
    // not reliable across compositor warps. The press armed the drag; the
    // release clears it.
    if (seam_dragging_) {
      hover_panel_.reset();
      drag_seam(event.mouse_x, event.mouse_y);
      return;
    }
    // A tab drag owns the pointer until release; a click that never moves
    // stays a plain tab click. Motion state is App-owned: Wayland motion
    // carries no reliable button mask (the seam drag's precedent).
    if (tab_drag_.armed) {
      if (!tab_drag_.dragging &&
          (std::abs(event.mouse_x - tab_drag_.press_x) > 4.0f ||
           std::abs(event.mouse_y - tab_drag_.press_y) > 4.0f))
        tab_drag_.dragging = true;
      if (tab_drag_.dragging) {
        hover_panel_.reset();
        return;
      }
    }
    if (event.mouse_down) {
      // drag: the press set the anchor; the caret follows the pointer and
      // extends the selection (the binding is <mouse-drag>) — unless a
      // scrollbar owns the drag, in which case the bar follows instead.
      hover_panel_.reset();
      // A focused non-editor panel owns the pointer: the terminal extends
      // its own selection; a body drag would move a caret the user cannot
      // see (behind the panel).
      if (ui::Panel *owner = keyboard_panel()) {
        static_cast<void>(owner->on_mouse_drag(
            event.mouse_x - owner->rect().x, event.mouse_y - owner->rect().y));
        return;
      }
      if (dragging_axis_ != ui::Scroll_axis::none) {
        dispatch_key(key::Key{key::kScrollbarDrag, key::mod_none});
        return;
      }
      // Block selection: the press armed a rect drag. Motion carries no
      // modifiers, so the armed state is App-owned (the scrollbar axis
      // precedent); each tick re-materializes the rectangle as plain
      // per-line selections (no undo group — select_ranges is not an edit).
      if (block_drag_) {
        block_drag_to(event.mouse_x, event.mouse_y);
        return;
      }
      // Only a text drag needs the byte under the pointer (byte_at fills the
      // row cache and measures glyphs), so it runs after the bar branch.
      mouse_byte_ = byte_at(event.mouse_x, event.mouse_y);
      // Motion carries no modifier bits, so a drag cannot tell a shift
      // continuation from a fresh gesture; the press recorded that intent.
      // A drag begun by a non-extend press starts over with one caret, the
      // drop a press consumed early (popup, status bar — never reaching
      // on_click) would otherwise have made.
      if (!press_extend_)
        tab().editor.clear_extra_cursors();
      dispatch_key(key::Key{key::kMouseDrag, event.key_mods});
      return;
    }
    // Bare motion only feeds hover tracking; service_timers fires the
    // request once the pointer has been still for 300 ms.
    // The pointer is over the focused panel, not the body, so there is no
    // editor hover to track (mouse_byte_ still maps the body).
    if (panel_owns_keyboard()) {
      mouse_present_ = false;
      hover_panel_.reset();
      return;
    }
    mouse_present_ = true;
    hover_x_ = event.mouse_x;
    hover_y_ = event.mouse_y;
    last_mouse_move_ms_ = sdl::ticks_ms();
    hover_panel_.reset();
    return;
  case sdl::Event_type::mouse_leave:
    mouse_present_ = false;
    hover_panel_.reset();
    tab_drag_ = Tab_drag{};
    end_seam_drag();
    // A release outside the window never arrives; drop the drag so the
    // next press starts clean. The block drag commits: whatever the rect
    // materialized stays, like a release that did arrive.
    end_scrollbar_drag();
    end_block_drag(true);
    return;
  case sdl::Event_type::window:
    // A resize/display change may have moved the window to a panel with a
    // different refresh rate: re-adopt it (an explicit OTTER_FRAME_HZ wins).
    if (!frame_hz_explicit_ && window_) {
      const int refresh = window_->display_refresh_hz();
      if (refresh > 0)
        frame_hz_ = static_cast<unsigned>(std::clamp(refresh, 30, 240));
    }
    return;
  case sdl::Event_type::wakeup: // terminal output: the loop redraws
  case sdl::Event_type::other:
    return;
  }
}

ui::Output_view &App::output_panel() { return *output_view_; }

// -- terminal ----------------------------------------------------------------

bool App::ensure_frame_target() {
  if (backend_ == nullptr || window_ == nullptr)
    return false;
  // A/B switch (benchmarks and bug reports): force the direct-to-window path.
  if (std::getenv("OTTER_NO_FRAME_TARGET") != nullptr)
    return false;
  // The app draws in WINDOW coordinates (update_geometry uses size()), so the
  // frame target must match that space exactly — an output-size target would
  // mismatch when the renderer's pixel ratio differs from the window size.
  const int width = window_->size().first;
  const int height = window_->size().second;
  if (frame_target_ && frame_target_w_ == width && frame_target_h_ == height)
    return true;
  frame_target_ = backend_->create_target(width, height);
  frame_target_w_ = frame_target_ ? width : 0;
  frame_target_h_ = frame_target_ ? height : 0;
  if (frame_target_)
    log_.info("frame target: " + std::to_string(width) + "x" +
              std::to_string(height));
  else
    log_.info("frame target unsupported; drawing direct to the window");
  return frame_target_ != nullptr;
}

bool App::terminal_open() {
  if (terminal_container_ == nullptr || terminal_view_ == nullptr)
    return false;
  if (!set_panel_visible(terminal_container_->id(), true))
    return false;
  focus_manager_.set_focus(terminal_container_->id());
  // The visible terminal is the one layout whose frames are frequently
  // region-small (a chunk of output changes nothing else): compose through
  // an offscreen target so such a frame repaints only the terminal rect.
  // Backends without target support simply keep the direct path.
  static_cast<void>(ensure_frame_target());
  // A hidden panel may hold a DEAD surface (the shell exited while hidden):
  // running() polls librio's close latch, so the open path restarts it.
  if (!terminal_view_->running()) {
    terminal_view_->stop();
    if (!terminal_view_->start(workspace_root_string())) {
      if (!terminal_view_->last_error().empty())
        show_status_notice(terminal_view_->last_error());
      return false;
    }
  }
  return true;
}

bool App::terminal_close() {
  if (terminal_container_ == nullptr || terminal_view_ == nullptr)
    return false;
  const bool was_focused = focus_manager_.focus() == terminal_container_ &&
                           terminal_container_->visible();
  terminal_view_->stop();
  const bool hidden = set_panel_visible(terminal_container_->id(), false);
  // No visible terminal, no small-region frames: drop the target so the
  // normal direct-to-window path (and its zero copy cost) resumes.
  frame_target_.reset();
  frame_target_w_ = 0;
  frame_target_h_ = 0;
  // A closed terminal hands the keyboard back to the editor, not to the
  // next visible panel in registration order (which is the sidebar).
  if (was_focused) {
    if (Editor_pane *editor = focused_editor_pane())
      focus_manager_.set_focus(editor->container->id());
  }
  return hidden;
}

bool App::terminal_running() {
  return terminal_view_ != nullptr && terminal_view_->running();
}

bool App::terminal_send(std::string_view text) {
  if (!terminal_running())
    return false;
  terminal_view_->send_text(text);
  return true;
}

bool App::terminal_spawn(const std::string &shell,
                         const std::string &working_dir) {
  if (terminal_container_ == nullptr || terminal_view_ == nullptr)
    return false;
  terminal_view_->stop();
  terminal_view_->set_shell(shell);
  if (!set_panel_visible(terminal_container_->id(), true))
    return false;
  focus_manager_.set_focus(terminal_container_->id());
  const std::string cwd =
      working_dir.empty() ? workspace_root_string() : working_dir;
  if (!terminal_view_->start(cwd)) {
    if (!terminal_view_->last_error().empty())
      show_status_notice(terminal_view_->last_error());
    return false;
  }
  return true;
}

void App::append_output(std::string line) {
  if (output_view_ == nullptr)
    return;
  output_view_->append(std::move(line));
  // The FIRST line of output reveals a log that has never been shown, but
  // never focuses it: set_panel_visible(show) only flags the layout, so the
  // keyboard stays where it was. The latch makes it one-shot -- otherwise the
  // next line would un-hide a panel the user deliberately toggled off.
  if (!output_container_->visible() && !output_auto_shown_) {
    output_auto_shown_ = true;
    set_panel_visible(output_container_->id(), true);
  }
}

void App::set_file_tree_root(const std::filesystem::path &path) {
  // set_root clears the selection; the panel re-clamps its scroll offset on
  // its next geometry/render pass, so no stale row index survives the swap.
  file_tree_.set_root(path);
  // The watched set described the old root: drop it (registrations and any
  // queued refreshes). The reconcile re-adds after the new root's first
  // generation bump.
  clear_tree_watches();
}

bool App::set_workspace(const std::filesystem::path &dir) {
  std::error_code ec;
  const std::filesystem::path absolute = std::filesystem::absolute(dir, ec);
  const std::filesystem::path target = ec ? dir : absolute;
  if (!std::filesystem::is_directory(target, ec) || ec)
    return false;
  workspace_root_ = target.lexically_normal();
  // Language servers index the workspace: every server instance is keyed
  // and launched by this root (documents from outside get their own).
  lsp_.set_workspace_root(workspace_root_.string());
  // The file tree is the workspace view: re-root it. A script that wants a
  // DIFFERENT tree root uses otter.filetree.set_root without moving the
  // workspace's notion of "current directory".
  file_tree_.set_root(workspace_root_);
  // The watched set described the old root: drop it, like set_file_tree_root
  // (the reconcile re-adds after the new root's first generation bump).
  clear_tree_watches();
  // A workspace change moves the session file's identity (the hash key),
  // so the change is a session change too.
  note_session_change();
  return true;
}

std::string App::workspace_root_string() const {
  return path_string(workspace_root_).value_or("");
}

void App::workspace_switch() {
  // The chooser starts at the current directory and never leaves the surface
  // on Enter: browsing is Enter, Ctrl-Enter commits the viewed directory.
  open_browser(workspace_start(), Browser_mode::choose_workspace);
}

std::filesystem::path App::workspace_start() const {
  if (!workspace_root_.empty())
    return workspace_root_;
  std::error_code ec;
  const std::filesystem::path cwd = std::filesystem::current_path(ec);
  return ec ? std::filesystem::path("/") : cwd;
}

std::size_t App::byte_at(float x, float y) {
  // A gesture maps through the pane it started in; a bare query (hover)
  // follows the pointer's pane. Never silently fall through to another
  // pane's geometry.
  if (mouse_pane_ != nullptr && mouse_pane_->tab() == &tab())
    return mouse_pane_->view->byte_at(x, y);
  if (Editor_pane *pane = pane_at(x, y))
    return pane->view->byte_at(x, y);
  return active_editor_view().byte_at(x, y);
}

ui::Layout_node::Visible App::visible_panels() {
  return [this](std::string_view id) {
    const ui::Panel *panel = focus_manager_.find(id);
    return panel != nullptr && panel->visible();
  };
}

void App::drag_seam(float x, float y) {
  ui::Layout_node *split = seam_drag_.split;
  if (split == nullptr)
    return;
  const std::span<const ui::Layout_node> children = split->children();
  if (seam_drag_.before_index >= children.size() ||
      seam_drag_.after_index >= children.size())
    return;
  const bool row = split->direction() == ui::Split_direction::row;
  // The pair keeps its combined weight, so its pixel span is constant for
  // the whole drag; measuring against the press-time span cannot drift.
  const float span = row ? seam_drag_.before.w + seam_drag_.after.w
                         : seam_drag_.before.h + seam_drag_.after.h;
  if (span <= 0.0f)
    return;
  const float lead = row ? x - seam_drag_.before.x : y - seam_drag_.before.y;
  const float fraction = std::clamp(lead / span, ui::Layout_node::kMinRatio,
                                    1.0f - ui::Layout_node::kMinRatio);
  const float pair = children[seam_drag_.before_index].weight() +
                     children[seam_drag_.after_index].weight();
  // Compositors deliver motion storms at repeated coordinates: skip the
  // full layout pass when the clamped fraction is a no-op.
  constexpr float kEpsilon = 0.0001f;
  if (std::abs(children[seam_drag_.before_index].weight() - pair * fraction) <
      kEpsilon)
    return;
  if (!split->set_pair_weights(seam_drag_.before_index, seam_drag_.after_index,
                               pair * fraction))
    return;
  layout_dirty_ = true;
  recompute_layout_rects();
}

void App::end_seam_drag() {
  seam_dragging_ = false;
  seam_drag_ = {};
}

// The graveyard's only drain. run() and pump_frame_for_test both call this,
// so the pump-side grave tests pin the run() reap's ordering (a dedicated
// run-loop pin would need a live event loop; presence after run() is
// pinned by the existing run-driven tests).
// The destruction-runs-no-Lua invariant and its future-dtor clause live on
// the panel_graveyard_ member (app.h) — cited here, not restated.
void App::reap_dead_panels() { panel_graveyard_.clear(); }

bool App::open_from_file_tree(const std::filesystem::path &path) {
  tree_click_open_ = true;
  const bool opened = open_path(path);
  tree_click_open_ = false;
  return opened;
}

bool App::create_panel(const std::string &id, const std::string &kind) {
  if (id.empty() || focus_manager_.find(id) != nullptr)
    return false; // bad id or already taken
  std::unique_ptr<ui::Widget> content;
  if (kind == "terminal") {
    return false; // singleton: the built-in panel carries the App wiring
  } else if (kind == "editor") {
    return false; // singleton: the editor panel carries the App's document
  } else if (kind == "output") {
    // singleton: the output sink appends into the one built-in view
    if (focus_manager_.find_by_kind(ui::Widget_kind::output) != nullptr)
      return false;
    content = std::make_unique<ui::Output_view>();
  } else if (kind == "filetree") {
    auto view = std::make_unique<ui::File_tree_view>(file_tree_);
    view->set_activate([this](const std::filesystem::path &path) {
      return open_from_file_tree(path);
    });
    install_filetree_asks(*view);
    view->bind_default_keys(commands_);
    content = std::move(view);
  } else if (kind == "placeholder") {
    content = std::make_unique<ui::Placeholder_view>(id);
  } else {
    log_.warning("otter.panel.create: unknown kind '" + kind + "'");
    return false;
  }
  auto panel = std::make_unique<ui::Panel>(id, std::move(content));
  focus_manager_.register_panel(std::move(panel));
  created_panels_.push_back(id);
  layout_dirty_ = true; // the tree may now name this id
  recompute_layout_rects();
  return true;
}

bool App::destroy_panel(const std::string &id) {
  const auto created =
      std::find(created_panels_.begin(), created_panels_.end(), id);
  if (created == created_panels_.end())
    return false; // built-in panels carry App wiring and are not destroyable
  // A pending sequence owned by the dying panel's layer must not dangle.
  if (ui::Panel *panel = focus_manager_.find(id))
    if (pending_keymap() != nullptr && pending_owner_ == panel->key_layer())
      cancel_pending();
  // The drag's hit points into panel_layout_; remove_leaf can destroy the
  // hit's split node (a single-child collapse), so the drag ends BEFORE the
  // tree mutates — the same unconditional contract set_panel_layout holds,
  // and it covers the rollback sweep's destroy-before-recreate path too.
  end_seam_drag();
  static_cast<void>(panel_layout_.remove_leaf(id));
  layout_dirty_ = true;
  // Ownership moves out of the registry: the object parks in the graveyard
  // (reap_dead_panels clears it at the frame seam) so a Lua callback running
  // on this very panel — the filetree.render ask chain, a hook — finishes
  // on a live object instead of pulling its code out from under itself.
  if (auto grave = focus_manager_.unregister_panel(id))
    panel_graveyard_.push_back(std::move(grave));
  created_panels_.erase(created);
  recompute_layout_rects();
  return true;
}

ui::Panel *App::panel_at(float x, float y) const {
  // Reverse paint order: the last painted panel is topmost, so it wins a
  // point two overlapping panels both contain (none overlap today, but the
  // hit test must match what the user sees as panels start to float).
  for (auto it = layout_.panels.rbegin(); it != layout_.panels.rend(); ++it) {
    ui::Panel *panel = focus_manager_.find(it->id);
    // A visible-but-stale layout entry (a toggle that has not been recomputed
    // yet) must not win a hit; only what is on screen is clickable.
    if (panel != nullptr && panel->visible() && panel->rect().contains(x, y))
      return panel;
  }
  return nullptr;
}

ui::Panel *App::hit_panel(float x, float y) {
  if (y < 0.0f || y >= layout_.status_top)
    return nullptr; // outside the content band: no panel owns the point
  const float hit_x =
      std::clamp(x, 0.0f, static_cast<float>(window_->size().first) - 1.0f);
  return panel_at(hit_x, y);
}

void App::focus_hit_panel(ui::Panel *hit) {
  if (pane_for_panel(hit) != nullptr) {
    // A press in an editor pane hands the keyboard back and lets the caller
    // continue (scrollbar, byte mapping, pseudo-key dispatch). The focus
    // hook syncs that pane's view slot.
    focus_manager_.set_focus(hit->id());
    return;
  }
  if (echo_active())
    switch_state_back();
  focus_manager_.set_focus(hit->id());
  end_scrollbar_drag();
  // Same staleness guard as the seam press: the preview drops uncommitted
  // when another surface takes the press.
  end_block_drag(false);
}

void App::end_scrollbar_drag() {
  dragging_axis_ = ui::Scroll_axis::none;
  if (scrollbar_view_ != nullptr)
    scrollbar_view_->scrollbar_release();
  else
    editor_view_->scrollbar_release();
  scrollbar_view_ = nullptr;
}

void App::block_drag_to(float x, float y) {
  // The rect is re-materialized from scratch every tick: select_ranges
  // replaces the whole set (search select mode's contract), so shrinking
  // the drag shrinks the preview with it.
  const auto ranges = active_editor_view().block_ranges(
      block_anchor_line_, block_anchor_col_, x, y);
  if (ranges.empty()) {
    // Nothing to show: drop any preview (and any selection the user had
    // before the block press) rather than paint a stale rect.
    block_drag_hit_ = false;
    tab().editor.clear_selection();
    return;
  }
  block_drag_hit_ = tab().editor.select_ranges(ranges);
}

void App::end_block_drag(bool commit) {
  if (!block_drag_)
    return; // not armed: plain clicks and releases pass through
  block_drag_ = false;
  const bool hit = block_drag_hit_;
  block_drag_hit_ = false;
  if (!commit) {
    // Esc or a take-over press: the preview drops, carets stay.
    tab().editor.clear_selection();
    return;
  }
  // A zero-size block (a click without a drag) is the alt+click cursor
  // contract: add a caret at the pressed byte.
  if (!hit)
    static_cast<void>(tab().editor.add_cursor_at(block_anchor_byte_));
}

void App::update_geometry() {
  const bool render_stats = render_stats_enabled();
  const auto stats_begin = render_stats
                               ? std::chrono::steady_clock::now()
                               : std::chrono::steady_clock::time_point{};
  layout_.status_top =
      static_cast<float>(window_->size().second) - kStatusHeight;
  layout_width_ = static_cast<float>(window_->size().first);
  // A visible leaf must be a registered, visible panel; everything else is
  // hidden to the layout and reserves no space (hiding "files" hands the
  // editor the full width). Every panel starts with an empty rect so a
  // panel absent from the tree or hidden can never be clicked. The same
  // pass backs the inline layout helpers (otter.layout), so they cannot
  // disagree with a frame.
  recompute_layout_rects();
  // The body owns the gutter width, row count and wrap columns now; App
  // keeps only the text origin its floating overlays align to. A hidden
  // editor has an empty rect — measuring it would derive overlays and byte
  // mapping from a zero-sized body, so leave the last visible metrics in
  // place and let the next visible pass refresh them. The rect is the same
  // shrunk one draw() renders with, so the byte mapping and the painted
  // origin cannot disagree about the strip offset.
  // Panel padding is a theme metric (panel.editor.padding, all four edges);
  // absent, the Editor_view's built-in padding stands. Every pane shares the
  // same view configuration; each derives its own rows/wrap from its rect.
  ui::Editor_padding padding;
  const float all = render::chrome_metric(applied_theme_, "panel", "editor",
                                          "padding", -1.0f);
  if (all >= 0.0f) {
    padding.top = all;
    padding.bottom = all;
    padding.left = all;
    padding.right = all;
  }
  // Per-edge overrides (panel.editor.padding.top, ...); each falls back to
  // the all-edges value above, then to the built-in default.
  padding.top = render::chrome_metric(applied_theme_, "panel", "editor",
                                      "padding.top", padding.top);
  padding.bottom = render::chrome_metric(applied_theme_, "panel", "editor",
                                         "padding.bottom", padding.bottom);
  padding.left = render::chrome_metric(applied_theme_, "panel", "editor",
                                       "padding.left", padding.left);
  padding.right = render::chrome_metric(applied_theme_, "panel", "editor",
                                        "padding.right", padding.right);
  for (const auto &pane : editor_panes_) {
    pane->view->set_padding(padding);
    // A hidden/absent pane has an empty rect — measuring it would derive
    // overlays and byte mapping from a zero-sized body, so leave the last
    // visible metrics in place and let the next visible pass refresh them.
    if (pane->container == nullptr || pane->container->rect().empty())
      continue;
    pane->view->update_metrics(*backend_, editor_body_rect(*pane));
  }
  // The sidebar derives its row count from the same rect pass; a resize is
  // what re-reveals the selection (wheel scrolling must survive redraws).
  if (file_tree_view_ != nullptr && !file_tree_container_->rect().empty())
    file_tree_view_->update_metrics(*backend_, file_tree_container_->rect());
  // The output log derives its viewport row count the same way; a shrink
  // clamps a scrolled-away view, a growth keeps a follower on the tail.
  if (output_view_ != nullptr && !output_container_->rect().empty())
    output_view_->update_metrics(*backend_, output_container_->rect());
  if (render_stats) {
    ++g_render_stats.geometry_calls;
    g_render_stats.geometry_ns += static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - stats_begin)
            .count());
  }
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
    log_.error("command registration failed: " +
               command::message(added.error()));
}

void App::switch_state_back() {
  if (auto switched = states_.switch_back(); !switched)
    log_.warning("state switch failed: " +
                 keymap::state::message(switched.error()));
}

void App::switch_state_off() {
  if (auto left = states_.switch_to_none(); !left)
    log_.warning("state exit failed: " + keymap::state::message(left.error()));
}

void App::setup_keymap() {
  // -- editor primitives ---------------------------------------------------
  const auto motion = [&](const char *name, const char *desc,
                          editor::Key_action action, bool extend) {
    add_command(name, desc, "edit", [this, action, extend] {
      tab().editor.on_key_action(action, extend);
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
              [this] { tab().editor.move_word_forward(); });
  add_command("move_word_backward", "Move to the previous word start", "edit",
              [this] { tab().editor.move_word_backward(); });
  add_command("extend_word_forward", "Extend selection to the next word start",
              "edit",
              [this] { tab().editor.move_word_forward(/*extend=*/true); });
  add_command("extend_word_backward",
              "Extend selection to the previous word start", "edit",
              [this] { tab().editor.move_word_backward(/*extend=*/true); });
  add_command("move_word_end", "Move to the end of the word", "edit",
              [this] { tab().editor.move_word_end(); });
  add_command("extend_word_end", "Extend selection to the word end", "edit",
              [this] { tab().editor.move_word_end(/*extend=*/true); });
  // Vim ce/cw: the selection includes the word's last character.
  add_command("extend_word_end_inclusive",
              "Extend selection through the word's last character", "edit",
              [this] {
                tab().editor.move_word_end(/*extend=*/true, /*inclusive=*/true);
              });
  add_command("move_line_smart_start", "Move to the line's first non-blank",
              "edit", [this] { tab().editor.move_line_smart_start(); });
  add_command("extend_line_smart_start",
              "Extend selection to the line's first non-blank", "edit",
              [this] { tab().editor.move_line_smart_start(/*extend=*/true); });
  add_command("paste_before", "Paste before the caret / a line above",
              "clipboard",
              [this] { tab().editor.paste_before(sdl::clipboard_text()); });
  add_command("join_lines", "Join the next line into this one", "edit",
              [this] { tab().editor.join_lines(); });
  add_command("select_char_backward", "Mark the character before the caret",
              "edit", [this] { tab().editor.select_char_backward(); });
  add_command("move_doc_start", "Move to the start of the document", "edit",
              [this] { tab().editor.move_doc_start(); });
  add_command("move_doc_end", "Move to the end of the document", "edit",
              [this] { tab().editor.move_doc_end(); });
  add_command("extend_doc_start", "Extend selection to the document start",
              "edit", [this] { tab().editor.move_doc_start(/*extend=*/true); });
  add_command("extend_doc_end", "Extend selection to the document end", "edit",
              [this] { tab().editor.move_doc_end(/*extend=*/true); });
  add_command("select_line", "Mark whole lines from the cursor line (V)",
              "edit", [this] { tab().editor.select_line(); });
  add_command("select_charwise", "Mark by characters (v)", "edit",
              [this] { tab().editor.select_charwise(); });
  add_command("select_char_forward", "Mark the character at the caret", "edit",
              [this] { tab().editor.select_char_forward(); });
  add_command("select_word_next",
              "Select the word / add its next occurrence (Ctrl+Shift+D)",
              "edit", [this] { tab().editor.select_word_next(); });
  add_command("select_all", "Select the whole document", "edit",
              [this] { tab().editor.select_all(); });
  add_command("lsp_completion", "Language server completion (Ctrl-Space)",
              "lsp", [this] { lsp_request_completion(); });
  add_command("lsp_goto_definition", "Jump to the definition (F12)", "lsp",
              [this] { lsp_goto_definition(); });
  add_command("lsp_find_references", "Find references (grr)", "lsp",
              [this] { lsp_find_references(); });
  add_command("lsp_rename", "Rename the symbol (LSP)", "lsp",
              [this] { request_rename_prompt(); });
  add_command("lsp_hover", "Show hover information", "lsp",
              [this] { lsp_request_hover(); });
  add_command("lsp_hover_or_diagnostic",
              "Show the diagnostic at the cursor, else hover (K)", "lsp",
              [this] { lsp_hover_or_diagnostic(); });
  add_command("lsp_format", "Format the document or the selected range (LSP)",
              "lsp", [this] { lsp_request_format(); });
  add_command("lsp_code_action", "Show the code actions at the cursor (LSP)",
              "lsp", [this] { lsp_request_code_actions(); });
  add_command("lsp_signature_help", "Show signature help (LSP)", "lsp",
              [this] { lsp_request_signature_help(/*announce=*/true); });
  add_command("macro_toggle_recording", "Start or stop recording a macro (q)",
              "macro", [this] { macro_toggle_recording(); });
  add_command("macro_play_last", "Play the last recorded macro (@)", "macro",
              [this] { macro_play_last(); });
  add_command("macro_repeat_last", "Replay the last macro", "macro",
              [this] { macro_repeat_last(); });
  add_command(
      "open_recent", "Switch to the most recent other file", "file", [this] {
        const std::string current = canon_path_or_same(tab().session.path());
        std::error_code exists_ec;
        bool attempted = false;
        for (std::size_t i = 0; i < recent_.size(); ++i) {
          const history::RecentFile *entry = recent_.from_end(i);
          if (!current.empty() && entry->path == current)
            continue;
          if (!std::filesystem::exists(entry->path, exists_ec) || exists_ec)
            continue; // vanished entry: try the next one
          // Copy before opening: a successful open touches the log (moves
          // the entry), which invalidates `entry`.
          const std::string candidate = entry->path;
          attempted = true;
          if (open_path(candidate))
            return;
          // The file exists but load_file refused (unsaved changes,
          // unreadable): its status line explains why — keep it and stop
          // instead of painting "No other recent file" over it.
          break;
        }
        if (!attempted)
          status_notice_ = "No other recent file";
      });
  add_command("search", "Search in the document", "search",
              [this] { open_search_prompt(); });
  add_command("search_next", "Select the next search match", "search",
              [this] { search_move(true); });
  add_command("search_prev", "Select the previous search match", "search",
              [this] { search_move(false); });
  add_command("search_select_all", "Select every search match", "search",
              [this] { search_select_all(); });
  add_command("search_whole_word", "Toggle whole-word search", "search",
              [this] { toggle_whole_word_search(); });
  add_command("search_regex", "Toggle regex (PCRE2) search", "search",
              [this] { toggle_regex_search(); });
  add_command("search_clear", "Clear the active search", "search",
              [this] { clear_search(); });
  add_command("replace", "Replace the current match", "search",
              [this] { open_replace_prompt(false); });
  add_command("replace_all", "Replace every match", "search",
              [this] { open_replace_prompt(true); });
  add_command("replace_smart",
              "Replace: LSP rename when the server supports it", "lsp",
              [this] { replace_smart(); });
  add_command("nav_back", "Return to the previous jump position", "nav",
              [this] { nav_back(); });
  add_command("nav_forward", "Move forward to the next jump position", "nav",
              [this] { nav_forward(); });
  // Kept for configs and docs written against the LSP-only name.
  add_command("lsp_nav_back", "Return to the previous jump position", "lsp",
              [this] { nav_back(); });
  add_command("add_cursor_above", "Add a cursor on the line above", "edit",
              [this] { tab().editor.add_cursor_above(); });
  add_command("add_cursor_below", "Add a cursor on the line below", "edit",
              [this] { tab().editor.add_cursor_below(); });
  add_command("remove_last_cursor", "Retract the most recently added cursor",
              "edit", [this] { tab().editor.remove_last_cursor(); });
  add_command("clear_extra_cursors", "Drop every cursor but the primary",
              "edit", [this] { tab().editor.clear_extra_cursors(); });
  // -- mouse -----------------------------------------------------------------
  // The pointer gesture commands read mouse_byte_ (set by the event
  // handler just before the keymap dispatch), so binding a click is the
  // same mechanism as binding a chord.
  add_command("mouse_click", "Place the caret at the pointer", "mouse",
              [this] { tab().editor.on_click(mouse_byte_); });
  add_command("mouse_extend_selection", "Extend the selection to the pointer",
              "mouse",
              [this] { tab().editor.on_click(mouse_byte_, /*extend=*/true); });
  add_command("mouse_add_cursor", "Add a cursor at the pointer", "mouse",
              [this] { tab().editor.add_cursor_at(mouse_byte_); });
  add_command("mouse_select_word", "Select the word at the pointer", "mouse",
              [this] { tab().editor.on_double_click(mouse_byte_); });
  add_command("mouse_select_line", "Select the line at the pointer", "mouse",
              [this] { tab().editor.on_triple_click(mouse_byte_); });
  add_command("mouse_block_select",
              "Begin a block (rect) selection at the pointer", "mouse", [this] {
                // The press only arms the gesture and records the anchor;
                // the rect materializes on the motion ticks. No editor call
                // at press, so the shift+click extend contract stays
                // untouched and the prior selection survives until the
                // first tick replaces it.
                block_drag_ = true;
                block_drag_hit_ = false;
                block_anchor_byte_ = mouse_byte_;
                const auto [line, col_byte] =
                    document().offset_to_line_col(mouse_byte_);
                block_anchor_line_ = line;
                const std::string_view text =
                    active_editor_view().viewport().line_text(line);
                const std::uint8_t tab = static_cast<std::uint8_t>(
                    std::clamp(editor_panel().tab_width(), 1u, 32u));
                block_anchor_col_ = editor::column_at_byte(
                    text, std::min(col_byte, text.size()), tab);
              });
  add_command(
      "filetree_menu", "Open the context menu for the row under the pointer",
      "mouse", [this] {
        if (script_ == nullptr)
          return; // no engine, no menu (built-ins may be absent)
        auto *panel = focused_file_tree();
        if (panel == nullptr)
          return; // the menu is a panel-layer gesture
        ui::Panel *slot = focus_manager_.focus();
        if (slot == nullptr)
          return;
        // The pointer must be inside the file-tree panel's rect (the panel
        // hit test, not pointer_y_ alone): a stale by-name invocation with
        // the pointer over the editor — or anywhere else — is a silent
        // no-op, and a menu can never open for a row the pointer is not over.
        ui::Panel *hit = hit_panel(pointer_x_, pointer_y_);
        if (hit == nullptr || hit != slot)
          return;
        // The row under the captured pointer (the press put it there); a
        // blank strip is a silent no-op.
        const float local_y = pointer_y_ - slot->rect().y;
        const auto row = panel->row_under(local_y);
        if (!row)
          return;
        const file::TreeNode &node = *file_tree().visible()[*row];
        // Depth reuses the view's own depth_at (the render pass's shared
        // computation, not a re-derived copy); the card build (info table,
        // filtering, the ActionRegistry wrapping, the truncation warning)
        // lives in script/ (ScriptEngine::build_menu) beside the registries.
        const script::Menu_build build = script_->build_menu(
            script::Menu_row{node.path, node.name, node.is_dir, node.is_symlink,
                             node.expanded, panel->depth_at(*row)},
            kPopupActionSlots);
        std::vector<Popup_action> card;
        card.reserve(build.rows.size());
        for (const script::Menu_action &menu : build.rows) {
          Popup_action row_action;
          row_action.label = menu.label;
          row_action.lua_ref = menu.ref;
          card.push_back(std::move(row_action));
        }
        open_context_menu(node.name, std::move(card));
      });
  add_command("switch_back", "Return to the previous mode", "app",
              [this] { switch_state_back(); });
  // -- panel focus ------------------------------------------------------------
  // Category "panel": execute() must not drag the careted body into view
  // while the keyboard belongs to another panel.
  add_command("focus_editor", "Focus the editor body", "panel", [this] {
    if (Editor_pane *panel = focused_editor_pane())
      focus_manager_.set_focus(panel->container->id());
  });
  add_command("focus_next_panel", "Focus the next visible panel", "panel",
              [this] { focus_manager_.focus_next(); });
  add_command("focus_prev_panel", "Focus the previous visible panel", "panel",
              [this] { focus_manager_.focus_prev(); });
  // -- editor panes: vim C-w s / C-w v --------------------------------------
  // s = split the focused pane into stacked halves (vim :split), v = side by
  // side (:vsplit). Every pane shows the active buffer; w cycles panes, q
  // closes the focused one (slot 0 / the last pane is never closed).
  add_command("window_split_right",
              "Split the focused editor pane side by side", "panel",
              [this] { split_editor_pane(ui::Split_direction::row); });
  add_command("window_split_left",
              "Split the focused editor pane, new pane on the left", "panel",
              [this] {
                split_editor_pane(ui::Split_direction::row, /*new_first=*/true);
              });
  add_command("window_split_down", "Split the focused editor pane stacked",
              "panel",
              [this] { split_editor_pane(ui::Split_direction::column); });
  add_command("window_split_up",
              "Split the focused editor pane, new pane above", "panel", [this] {
                split_editor_pane(ui::Split_direction::column,
                                  /*new_first=*/true);
              });
  add_command("window_next", "Focus the next editor pane", "panel",
              [this] { focus_next_editor_pane(); });
  add_command("window_focus_left", "Focus the editor pane to the left", "panel",
              [this] { focus_editor_pane_dir(Pane_focus_dir::left); });
  add_command("window_focus_right", "Focus the editor pane to the right",
              "panel",
              [this] { focus_editor_pane_dir(Pane_focus_dir::right); });
  add_command("window_focus_up", "Focus the editor pane above", "panel",
              [this] { focus_editor_pane_dir(Pane_focus_dir::up); });
  add_command("window_focus_down", "Focus the editor pane below", "panel",
              [this] { focus_editor_pane_dir(Pane_focus_dir::down); });
  add_command("window_close", "Close the focused editor pane", "panel",
              [this] { close_focused_editor_pane(); });
  // -- file tree list -------------------------------------------------------
  // Category "list": like "panel", execute() must not pull the editor caret
  // for a list move (the keyboard belongs to the sidebar). Every list
  // command resolves the FOCUSED panel and no-ops unless it is the tree.
  add_command("list_next", "Select the next file-tree row", "list", [this] {
    if (auto *panel = focused_file_tree())
      panel->list_next();
  });
  add_command("list_prev", "Select the previous file-tree row", "list", [this] {
    if (auto *panel = focused_file_tree())
      panel->list_prev();
  });
  add_command("list_activate", "Open the selected file or toggle a directory",
              "list", [this] {
                if (auto *panel = focused_file_tree())
                  panel->list_activate();
              });
  add_command("list_expand", "Expand the selected directory", "list", [this] {
    if (auto *panel = focused_file_tree())
      panel->list_expand();
  });
  add_command("list_collapse",
              "Collapse the selected directory, or jump to its parent", "list",
              [this] {
                if (auto *panel = focused_file_tree())
                  panel->list_collapse();
              });
  add_command("list_parent", "Select the parent directory", "list", [this] {
    if (auto *panel = focused_file_tree())
      panel->list_parent();
  });
  add_command("list_scroll_up", "Scroll the file tree up one row", "list",
              [this] {
                if (auto *panel = focused_file_tree())
                  panel->list_scroll_up();
              });
  add_command("list_scroll_down", "Scroll the file tree down one row", "list",
              [this] {
                if (auto *panel = focused_file_tree())
                  panel->list_scroll_down();
              });
  // -- file operations --------------------------------------------------------
  // Category "panel": like a focus move, an operation must not drag the body
  // caret into view. Defaults come from the focused tree selection or the
  // open document; a missing target is a notice, never a crash.
  add_command("file_new", "Create a file next to the selection", "panel",
              [this] { start_file_new(/*directory=*/false); });
  add_command("file_new_dir", "Create a directory next to the selection",
              "panel", [this] { start_file_new(/*directory=*/true); });
  add_command("file_rename", "Rename the selected file or directory", "panel",
              [this] { start_file_rename(); });
  add_command("file_delete", "Delete the selected file (with confirmation)",
              "panel", [this] { start_file_delete(); });
  add_command("file_copy", "Copy the selected file", "panel",
              [this] { start_file_copy(/*move=*/false); });
  add_command("file_move", "Move or rename the selected file", "panel",
              [this] { start_file_copy(/*move=*/true); });
  add_command("focus_files", "Focus the file tree", "panel", [this] {
    // The container is cached at construction; its own id is the focus key,
    // so there is no need to look "files" up in the focus manager first.
    if (file_tree_container_ == nullptr)
      return;
    if (set_panel_visible(file_tree_container_->id(), true))
      focus_manager_.set_focus(file_tree_container_->id());
  });
  add_command(
      "toggle_files_panel", "Show or hide the file tree", "panel", [this] {
        if (file_tree_container_ == nullptr)
          return;
        if (file_tree_container_->visible()) {
          set_panel_visible(file_tree_container_->id(), false);
        } else if (set_panel_visible(file_tree_container_->id(), true)) {
          focus_manager_.set_focus(file_tree_container_->id());
        }
      });
  // -- output log -------------------------------------------------------------
  // "panel"/"list" categories keep execute() from pulling the editor caret:
  // scrolling the log must never move the body view. The scroll commands act
  // on the content directly (the log is a singleton, not selection-driven);
  // visibility and the focus key belong to the container.
  add_command("toggle_output_panel", "Show or hide the output panel", "panel",
              [this] {
                if (output_container_ == nullptr)
                  return;
                // Any explicit toggle takes ownership of visibility: a later
                // append must not auto-reveal (and undo) the user's choice.
                output_auto_shown_ = true;
                if (output_container_->visible()) {
                  set_panel_visible(output_container_->id(), false);
                } else if (set_panel_visible(output_container_->id(), true)) {
                  focus_manager_.set_focus(output_container_->id());
                }
              });
  add_command("output_clear", "Clear the output panel", "list", [this] {
    if (output_view_ != nullptr)
      output_view_->clear();
  });
  add_command("output_scroll_up", "Scroll the output panel up one row", "list",
              [this] {
                if (output_view_ != nullptr)
                  output_view_->scroll_rows(-1);
              });
  add_command("output_scroll_down", "Scroll the output panel down one row",
              "list", [this] {
                if (output_view_ != nullptr)
                  output_view_->scroll_rows(1);
              });
  add_command("output_scroll_top", "Scroll the output panel to the top", "list",
              [this] {
                if (output_view_ != nullptr)
                  output_view_->scroll_to_top();
              });
  add_command("output_scroll_bottom", "Scroll the output panel to the tail",
              "list", [this] {
                if (output_view_ != nullptr)
                  output_view_->scroll_to_bottom();
              });
  // -- terminal ---------------------------------------------------------------
  // Lifecycle commands are "panel" (a focus move must not pull the editor
  // caret); view actions are "list" for the same reason. The panel key
  // layer binds the same names from builtin/default_keys.lua, so every one
  // is overridable.
  add_command("toggle_terminal_panel", "Show or hide the terminal panel",
              "panel", [this] {
                if (terminal_container_ == nullptr)
                  return;
                if (terminal_container_->visible())
                  set_panel_visible(terminal_container_->id(), false);
                else
                  static_cast<void>(terminal_open());
              });
  add_command("terminal_open", "Open, focus and start the terminal", "panel",
              [this] { static_cast<void>(terminal_open()); });
  add_command("terminal_close", "Terminate the shell and hide the terminal",
              "panel", [this] { static_cast<void>(terminal_close()); });
  add_command("terminal_restart", "Restart the terminal's shell", "panel",
              [this] {
                if (terminal_view_ != nullptr)
                  static_cast<void>(terminal_view_->restart());
              });
  add_command("terminal_copy", "Copy the terminal selection", "list", [this] {
    if (terminal_view_ != nullptr)
      terminal_view_->copy_selection();
  });
  add_command("terminal_paste", "Paste the clipboard into the terminal", "list",
              [this] {
                if (terminal_view_ != nullptr)
                  terminal_view_->paste_clipboard();
              });
  add_command("terminal_scroll_up", "Scroll the terminal view up", "list",
              [this] {
                if (terminal_view_ != nullptr)
                  terminal_view_->scroll_lines(3);
              });
  add_command("terminal_scroll_down", "Scroll the terminal view down", "list",
              [this] {
                if (terminal_view_ != nullptr)
                  terminal_view_->scroll_lines(-3);
              });
  add_command("terminal_scroll_page_up", "Scroll the terminal view a page up",
              "list", [this] {
                if (terminal_view_ != nullptr)
                  terminal_view_->scroll_page(1);
              });
  add_command("terminal_scroll_page_down",
              "Scroll the terminal view a page down", "list", [this] {
                if (terminal_view_ != nullptr)
                  terminal_view_->scroll_page(-1);
              });
  add_command("scroll_line_up", "Scroll the view up one line", "view", [this] {
    active_editor_view().scroll_rows(-1);
    after_view_scroll();
  });
  add_command("scroll_line_down", "Scroll the view down one line", "view",
              [this] {
                active_editor_view().scroll_rows(1);
                after_view_scroll();
              });
  add_command("scroll_half_up", "Scroll the view half a page up", "view",
              [this] {
                active_editor_view().scroll_rows(
                    -static_cast<int>(active_editor_view().visible_rows() / 2));
                after_view_scroll();
              });
  add_command("scroll_half_down", "Scroll the view half a page down", "view",
              [this] {
                active_editor_view().scroll_rows(
                    static_cast<int>(active_editor_view().visible_rows() / 2));
                after_view_scroll();
              });
  add_command("view_center", "Keep the cursor line centered in the view",
              "view", [this] {
                active_editor_view().center_on_caret();
                after_view_scroll();
              });
  // -- overlay scrollbar (view commands own the scroll position) -------------
  // Both press commands differ only in the axis; the App-owned pointer state
  // they jump to is read here. The bar gesture stays on the body it started
  // in, even if focus moves mid-drag.
  auto press_bar = [this](ui::Scroll_axis axis) {
    dragging_axis_ = axis;
    scrollbar_view_ = &active_editor_view();
    scrollbar_view_->scrollbar_press(axis, pointer_x_, pointer_y_);
    after_view_scroll();
  };
  add_command("scrollbar_press_vertical",
              "Jump the vertical bar thumb to the pointer", "view",
              [press_bar] { press_bar(ui::Scroll_axis::vertical); });
  add_command("scrollbar_press_horizontal",
              "Jump the horizontal bar thumb to the pointer", "view",
              [press_bar] { press_bar(ui::Scroll_axis::horizontal); });
  add_command("scrollbar_drag", "Drag the active scrollbar thumb", "view",
              [this] {
                if (dragging_axis_ == ui::Scroll_axis::none)
                  return;
                ui::Editor_view &view = scrollbar_view_ != nullptr
                                            ? *scrollbar_view_
                                            : active_editor_view();
                view.scrollbar_drag(pointer_x_, pointer_y_);
                after_view_scroll();
              });
  add_command("scrollbar_release", "End a scrollbar drag", "view",
              [this] { end_scrollbar_drag(); });
  // Horizontal keyboard scrolling (wrap off only); no default bindings,
  // but Lua can bind scroll_left/scroll_right/scroll_to_left.
  add_command("scroll_left", "Scroll left one column (no wrap)", "view",
              [this] {
                active_editor_view().scroll_columns(-1);
                after_view_scroll();
              });
  add_command("scroll_right", "Scroll right one column (no wrap)", "view",
              [this] {
                active_editor_view().scroll_columns(1);
                after_view_scroll();
              });
  add_command("scroll_to_left", "Scroll back to column 0 (no wrap)", "view",
              [this] {
                active_editor_view().scroll_columns_to(0);
                after_view_scroll();
              });
  // The horizontal bar only exists with soft wrap off, so this is the
  // reachable way in (M-x / Lua; intentionally no default chord). Setting
  // the flag is enough: update_geometry re-derives the wrap rules next frame
  // and Display_map clamps left_column to 0 when wrapping comes back. The
  // toggle applies to every pane so the split views stay consistent.
  add_command("toggle_wrap", "Toggle soft wrap", "view", [this] {
    const bool enabled = !active_editor_view().wrap_enabled();
    for_each_pane_view(
        [&](ui::Editor_view &view) { view.set_wrap_enabled(enabled); });
  });
  add_command("viewport_sync_toggle",
              "Synchronize scrolling across panes of the same buffer", "view",
              [this] {
                viewport_sync_ = !viewport_sync_;
                status_notice_ = viewport_sync_ ? "Pane scrolling synchronized"
                                                : "Pane scrolling independent";
                if (viewport_sync_)
                  sync_viewport_group();
              });
  add_command("delete_to_line_end",
              "Delete to end of line (join at end of line)", "edit",
              [this] { tab().editor.delete_to_line_end(); });
  add_command("delete_line", "Delete the current line", "edit",
              [this] { tab().editor.delete_line(); });
  add_command("delete_word_forward", "Delete to the next word start", "edit",
              [this] { tab().editor.delete_word_forward(); });

  // -- clipboard -------------------------------------------------------------
  // The editor's registers are the paste source; the system clipboard only
  // mirrors explicit copies/cuts when clipboard_sync is on (default off —
  // a 128 MiB cut once blew up SDL's UTF-16 conversion into a 2.88 GiB
  // footprint). Over the byte cap the sync skips with a notice.
  const auto sync_clipboard = [this](const std::string &text) {
    if (!clipboard_sync_)
      return;
    if (text.size() > clipboard_max_bytes_) {
      status_notice_ = "Clipboard sync skipped: text exceeds the "
                       "clipboard_max_bytes limit";
      return;
    }
    if (auto copied = sdl::set_clipboard_text(text); !copied)
      log_.warning(sdl::message(copied.error()));
  };
  add_command("copy_selection", "Copy the selection to the clipboard",
              "clipboard", [this, sync_clipboard] {
                if (const auto text = tab().editor.yank_selection())
                  sync_clipboard(*text);
              });
  add_command("cut_selection", "Cut the selection to the register", "clipboard",
              [this, sync_clipboard] {
                // The register part and the undo record stream straight
                // into the payload store; materializing is only needed
                // for the clipboard mirror, and only when sync is on.
                if (clipboard_sync_) {
                  if (const auto text = tab().editor.copy_selection())
                    sync_clipboard(*text);
                }
                tab().editor.delete_selection();
              });
  add_command("paste", "Paste the unnamed register at the caret", "clipboard",
              [this] { tab().editor.paste_unnamed(); });
  add_command(
      "yank_line", "Copy the current line to the clipboard", "clipboard",
      [this, sync_clipboard] { sync_clipboard(tab().editor.yank_line()); });
  add_command("paste_after",
              "Paste the unnamed register at/after the caret (line-wise below)",
              "clipboard", [this] { tab().editor.paste_unnamed_after(); });
  add_command("delete_selection", "Delete the selection", "edit",
              [this] { tab().editor.delete_selection(); });
  add_command("clear_selection", "Drop the selection, keep the caret", "edit",
              [this] { tab().editor.clear_selection(); });

  // -- history ----------------------------------------------------------------
  add_command("undo", "Undo the last edit", "history", [this] {
    // A rename is ONE user action across files: the transaction consumes
    // the undo first (and falls back when anything moved since).
    if (!consume_rename_txn(/*forward=*/false))
      tab().editor.undo();
    static_cast<void>(emit_script_hook(*this, "on_undo"));
  });
  add_command("redo", "Redo the undone edit", "history", [this] {
    if (!consume_rename_txn(/*forward=*/true))
      tab().editor.redo();
    static_cast<void>(emit_script_hook(*this, "on_redo"));
  });

  // -- files ------------------------------------------------------------------
  add_command("save_file", "Save the current file", "file",
              [this] { save_file(); });
  add_command("save_session", "Save the session file now", "file",
              [this] { save_session(); });
  add_command("save_file_as", "Save to a chosen path", "file", [this] {
    dialog_intent_ = Dialog_intent::save_as;
    dialog_.show_save(*window_);
  });
  // C-x C-f opens a file from the workspace ("current directory"), C-x C-d
  // opens that directory for browsing (directories only), and C-x C-p
  // switches the workspace. All three are the same redirect surface with a
  // different mode; the listing itself can still walk the whole filesystem.
  // The OS dialog is still reachable as open_file_dialog (M-x), and save-as
  // keeps using it.
  add_command(
      "open_file", "Open a file starting from the workspace", "file",
      [this] { open_browser(workspace_start(), Browser_mode::open_file); });
  add_command("open_directory", "Open the current directory", "file", [this] {
    open_browser(workspace_start(), Browser_mode::open_directory);
  });
  add_command("workspace_switch", "Switch the workspace to another directory",
              "file", [this] { workspace_switch(); });
  add_command("open_file_dialog", "Open a file (system dialog)", "file",
              [this] {
                dialog_intent_ = Dialog_intent::open;
                dialog_.show_open(*window_);
              });

  // -- tabs -------------------------------------------------------------------
  // The commands are the layer the keys and M-x speak; the direct seams
  // (switch_tab/close_tab) stay the authority the tests drive. close_tab's
  // card is built in open_close_confirm; tab_close just carries the ACTIVE
  // index there.
  add_command("tab_next", "Switch to the next tab (wraps)", "tabs",
              [this] { tab_next(); });
  add_command("tab_prev", "Switch to the previous tab (wraps)", "tabs",
              [this] { tab_prev(); });
  add_command("tab_new", "Open a fresh untitled tab", "tabs",
              [this] { tab_new(); });
  add_command("tab_close", "Close the active tab", "tabs",
              [this] { tab_close(); });
  add_command("tab_reopen", "Reopen the most recently closed tab", "tabs",
              [this] { static_cast<void>(tab_reopen()); });
  // ctrl-1..8 pick the exact slot; ctrl-9 is tab_last — beyond the eight
  // slots a keyboard can name, the wrap-around target keeps working at any
  // count.
  for (std::size_t slot = 0; slot < 8; ++slot) {
    add_command("tab_switch:" + std::to_string(slot),
                "Switch to tab " + std::to_string(slot + 1), "tabs",
                [this, slot] { static_cast<void>(switch_tab(slot)); });
  }
  add_command("tab_last", "Switch to the last tab", "tabs",
              [this] { static_cast<void>(switch_tab(tabs_.size() - 1)); });

  // -- app / modes
  // --------------------------------------------------------------
  add_command("quit", "Quit (unsaved changes block)", "app",
              [this] { request_quit(); });
  add_command(
      "quit_forget", "Quit now, discarding unsaved changes", "app", [this] {
        if (any_tab_busy() || active_streaming_edit()) {
          // the streaming edits, a queued paste and every tab's cut job
          // must finish first: discarding now would strand a worker
          // mid-write
          quit_after_save_ = true;
          quit_forget_pending_ = true;
          status_notice_ = "Finishing the edit... will quit when it drains";
          return;
        }
        if (save_) {
          // The discard must land on the snapshot seq (the new
          // base), so it waits for the anchor; then quit.
          quit_after_save_ = true;
          quit_forget_after_save_ = true;
          status_notice_ = "Saving... will quit when it finishes";
          return;
        }
        // quit_forget is the explicit discard-and-quit escape hatch: it
        // deliberately BYPASSES on_before_quit (a veto must never trap the
        // user), so the quit lands regardless of what a script would answer.
        // The deferred branches above end in the same bypass once they drain.
        discard_all_unsaved();
        quit_requested_ = true;
      });
  // Esc's base rung: dismiss inward-out — cursors, selection, notice, a
  // non-modal popup, then the toast. Esc never quits; quitting is C-x C-c
  // (or M-x quit). A MODAL popup never reaches this command: the "popup"
  // redirect state owns Esc (popup_no). A NON-modal card owns Esc through
  // its own focus layer (dismiss_message_card), so this rung only sees the
  // key when no card is up.
  add_command("cancel", "Esc: clear extra cursors, selection or notice", "app",
              [this] {
                if (block_drag_) {
                  // A block drag in flight owns Esc: disarm and drop the
                  // preview marks before the cursor/selection rungs (the
                  // next motion tick would re-materialize them otherwise).
                  end_block_drag(false);
                  return;
                }
                if (tab().editor.clear_extra_cursors())
                  return;
                if (tab().editor.clear_selection())
                  return;
                if (!status_notice_.empty())
                  status_notice_.clear();
                // A non-modal card closes before its toast. Dismissing it may
                // expose a queued modal, which then takes the keyboard.
                if (!popups_.empty() && !popups_.front().modal) {
                  popup_dismiss(false);
                  return;
                }
                notifications_.dismiss_current();
              });
  // A non-modal message card is a focus level with its own minimal key
  // layer: its keys win while it is the front, everything else falls
  // through to the editor/mode. Modal cards own the keyboard through the
  // "popup" redirect state instead.
  add_command("dismiss_message_card", "Message card: close", "app", [this] {
    if (!popups_.empty() && !popups_.front().modal)
      popup_dismiss(false);
  });
  {
    constexpr ui::Binding kCard_bindings[] = {
        {"<esc>", "dismiss_message_card"},
        {"ctrl-g", "dismiss_message_card"},
    };
    ui::bind_defaults(message_card_keymap_, commands_, kCard_bindings);
  }
  add_command("open_mx", "Execute a command by name (M-x)", "app", [this] {
    // Like the prompt/fuzzy openers: the palette REPLACES the popup surface
    // (its on_exit declines the live card), so a queued card must not take
    // the keyboard back and draw over the palette.
    discard_popups();
    // An emptied "popup" state must not be recorded as the palette's return
    // target: Esc would land in a state with nothing to draw or answer.
    clear_superseded_redirect("mx");
    if (states_.find("mx")) {
      if (auto switched = states_.switch_to("mx"); !switched)
        log_.warning("mx switch failed: " +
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
    const command::CommandId id = mx_.filtered[mx_.selected].id;
    if (const command::Command *selected = commands_.get(id)) {
      command_history_.touch(selected->name);
      linear_history_throttle_.mark();
    }
    // exit BEFORE executing: the command may switch modes itself
    switch_state_back();
    execute(id);
  });
  add_command("mx_cancel", "M-x: dismiss without running", "app",
              [this] { switch_state_back(); });

  // -- prompt / popup dialog commands ----------------------------------------
  // Prompt editing mirrors the M-x caret math (UTF-8 aware, byte offsets).
  // Every command guards on prompt_: an overridden binding may fire late.
  add_command("prompt_backspace",
              "Prompt: erase the character before the caret", "app",
              [this, mx_cont] {
                if (!prompt_ || prompt_->caret == 0)
                  return;
                Prompt &p = *prompt_;
                std::size_t b = p.caret;
                while (b > 0 && mx_cont(p.buffer[b - 1]))
                  --b;
                if (b > 0)
                  --b; // the lead byte
                p.buffer.erase(b, p.caret - b);
                p.caret = b;
                notify_prompt_change();
              });
  add_command("prompt_delete", "Prompt: erase the character at the caret",
              "app", [this, mx_cont] {
                if (!prompt_ || prompt_->caret >= prompt_->buffer.size())
                  return;
                Prompt &p = *prompt_;
                std::size_t e = p.caret + 1;
                while (e < p.buffer.size() && mx_cont(p.buffer[e]))
                  ++e;
                p.buffer.erase(p.caret, e - p.caret);
                notify_prompt_change();
              });
  add_command("prompt_left", "Prompt: move the caret left", "app",
              [this, mx_cont] {
                if (!prompt_ || prompt_->caret == 0)
                  return;
                Prompt &p = *prompt_;
                --p.caret;
                while (p.caret > 0 && mx_cont(p.buffer[p.caret]))
                  --p.caret;
              });
  add_command("prompt_right", "Prompt: move the caret right", "app",
              [this, mx_cont] {
                if (!prompt_ || prompt_->caret >= prompt_->buffer.size())
                  return;
                Prompt &p = *prompt_;
                ++p.caret;
                while (p.caret < p.buffer.size() && mx_cont(p.buffer[p.caret]))
                  ++p.caret;
              });
  add_command("prompt_home", "Prompt: caret to start", "app", [this] {
    if (prompt_)
      prompt_->caret = 0;
  });
  add_command("prompt_end", "Prompt: caret to end", "app", [this] {
    if (prompt_)
      prompt_->caret = prompt_->buffer.size();
  });
  add_command("prompt_kill_to_end", "Prompt: erase from the caret to the end",
              "app", [this] {
                if (prompt_) {
                  prompt_->buffer.erase(prompt_->caret);
                  notify_prompt_change();
                }
              });
  add_command("prompt_history_prev", "Prompt: recall the previous entry", "app",
              [this] {
                if (!prompt_ || prompt_->history.empty())
                  return;
                Prompt &p = *prompt_;
                if (p.history_index == 0)
                  p.draft = p.buffer;
                if (p.history_index < p.history.size())
                  ++p.history_index;
                p.buffer = p.history_index == 0
                               ? p.draft
                               : p.history[p.history_index - 1];
                p.caret = p.buffer.size();
                notify_prompt_change();
              });
  add_command(
      "prompt_history_next", "Prompt: recall the next entry", "app", [this] {
        if (!prompt_ || prompt_->history_index == 0)
          return;
        Prompt &p = *prompt_;
        --p.history_index;
        p.buffer =
            p.history_index == 0 ? p.draft : p.history[p.history_index - 1];
        p.caret = p.buffer.size();
        notify_prompt_change();
      });
  add_command("prompt_submit", "Prompt: submit the edited text", "app", [this] {
    if (!prompt_)
      return;
    // Move the data out FIRST: the state's on_exit must not route a cancel
    // for a dialog that is successfully submitting.
    Prompt submitted = std::move(*prompt_);
    prompt_.reset();
    switch_state_back();
    if (submitted.submit)
      submitted.submit(submitted.buffer);
  });
  add_command("prompt_cancel", "Prompt: dismiss without submitting", "app",
              [this] { switch_state_back(); });
  // The popup commands route through popup_dismiss, which moves the live
  // popup out BEFORE leaving the state, so the state's on_exit (Esc/C-g and
  // any other exit) only runs the decline callback exactly once.
  add_command("popup_yes", "Popup: accept", "app",
              [this] { popup_dismiss(true); });
  add_command("popup_no", "Popup: decline", "app",
              [this] { popup_dismiss(false); });
  add_command("popup_accept", "Popup: choose the default answer", "app",
              [this] {
                // Enter takes the visible default ([Y/n] accepts, [y/N]
                // declines), so a destructive default still needs y. On an
                // action card it runs the highlighted row.
                if (!popups_.empty())
                  popup_dismiss(popups_.front().default_yes);
              });
  // Fixed action slots on an action card. A digit with no matching action is
  // a no-op (popup_run_action leaves the card live).
  for (std::size_t slot = 0; slot < kPopupActionSlots; ++slot) {
    const std::string n = std::to_string(slot + 1);
    add_command("popup_action_" + n, "Popup: choose action " + n, "app",
                [this, slot] { popup_run_action(slot); });
  }
  // Selection navigation: a card with at most one action has nothing to
  // move; otherwise the highlight wraps so up/down never wedge.
  add_command("popup_action_next", "Popup: select the next action", "app",
              [this] { move_action_selection(+1); });
  add_command("popup_action_prev", "Popup: select the previous action", "app",
              [this] { move_action_selection(-1); });
  // The history card is a read-only view: one non-modal popup, no key
  // binding of its own (M-x only), so it never competes for the keyboard.
  add_command(
      "messages", "Messages: show the recent message history", "app", [this] {
        Messages_card card = history_card(notifications_.history());
        open_nonmodal_popup(std::move(card.title), std::move(card.body));
      });

  // -- state skeleton: only mx is engine-owned (the echo line mechanism).
  // normal/insert/visual are PLUGIN territory — see
  // src/script/builtin/modal_vim.lua.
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
    log_.error("mx state registration failed: " +
               keymap::state::message(added.error()));

  // -- dialog states: reuse the redirect machinery ---------------------------
  // "prompt" edits a UTF-8 line (text_input redirect), "popup" is the yes/no
  // modal card whose keys live in its keymap. Both are redirect states on
  // purpose: a redirect owns the keyboard ahead of the panel layer, so a
  // prompt stays typable while the file list holds focus.
  keymap::state::State prompt;
  prompt.name = "prompt";
  prompt.display_name = "PROMPT";
  prompt.text_input_policy = keymap::state::Text_input_policy::redirect;
  prompt.on_exit = keymap::state::as_hook([this] {
    if (!prompt_)
      return;
    // Left the state without submitting (Esc, C-g, a focus click): route the
    // cancel callback once and drop the data.
    Prompt open = std::move(*prompt_);
    prompt_.reset();
    if (open.cancel)
      open.cancel();
  });
  prompt.on_text_input =
      keymap::state::as_text_hook([this](std::string_view text) {
        if (!prompt_)
          return;
        prompt_->buffer.insert(prompt_->caret, text);
        prompt_->caret += text.size();
        notify_prompt_change();
      });
  if (auto added = states_.register_state(std::move(prompt)); !added)
    log_.error("prompt state registration failed: " +
               keymap::state::message(added.error()));

  keymap::state::State popup;
  popup.name = "popup";
  popup.display_name = "POPUP";
  popup.text_input_policy = keymap::state::Text_input_policy::redirect;
  popup.on_exit = keymap::state::as_hook([this] {
    // popup_dismiss() leaves the state itself; its data is already out and
    // the flag keeps this hook from declining the next queued popup.
    if (popup_dismissing_)
      return;
    // An exit that is not an accept is a decline: Esc, C-g or a focus click
    // runs the live popup's no callback once.
    dismiss_top_popup();
  });
  if (auto added = states_.register_state(std::move(popup)); !added)
    log_.error("popup state registration failed: " +
               keymap::state::message(added.error()));

  // -- fuzzy finder commands and state ---------------------------------------
  // Category "fuzzy": the popup owns the keyboard (a redirect state), so a
  // command must not drag the body caret into view. Every editing command
  // guards on fuzzy_: an overridden binding may fire after the popup closed.
  add_command("fuzzy_find", "Find a file by fuzzy name (Ctrl-Shift-P)", "fuzzy",
              [this] { open_fuzzy(); });
  add_command("fuzzy_accept", "Fuzzy: open the selected file", "fuzzy",
              [this] { fuzzy_accept_selected(); });
  add_command("fuzzy_cancel", "Fuzzy: dismiss without opening", "fuzzy",
              [this] { switch_state_back(); });
  add_command("fuzzy_next", "Fuzzy: select the next match", "fuzzy", [this] {
    if (fuzzy_ && !fuzzy_->results.empty())
      fuzzy_->selected = (fuzzy_->selected + 1) % fuzzy_->results.size();
  });
  add_command("fuzzy_prev", "Fuzzy: select the previous match", "fuzzy",
              [this] {
                if (!fuzzy_ || fuzzy_->results.empty())
                  return;
                if (fuzzy_->selected > 0)
                  --fuzzy_->selected;
                else
                  fuzzy_->selected = fuzzy_->results.size() - 1;
              });
  add_command("fuzzy_backspace", "Fuzzy: erase the character before the caret",
              "fuzzy", [this, mx_cont] {
                if (!fuzzy_ || fuzzy_->caret == 0)
                  return;
                Fuzzy_popup &p = *fuzzy_;
                std::size_t b = p.caret;
                while (b > 0 && mx_cont(p.query[b - 1]))
                  --b;
                if (b > 0)
                  --b; // the lead byte
                p.query.erase(b, p.caret - b);
                p.caret = b;
                fuzzy_refilter();
              });
  add_command("fuzzy_delete", "Fuzzy: erase the character at the caret",
              "fuzzy", [this, mx_cont] {
                if (!fuzzy_ || fuzzy_->caret >= fuzzy_->query.size())
                  return;
                Fuzzy_popup &p = *fuzzy_;
                std::size_t e = p.caret + 1;
                while (e < p.query.size() && mx_cont(p.query[e]))
                  ++e;
                p.query.erase(p.caret, e - p.caret);
                fuzzy_refilter();
              });
  add_command("fuzzy_left", "Fuzzy: move the query caret left", "fuzzy",
              [this, mx_cont] {
                if (!fuzzy_ || fuzzy_->caret == 0)
                  return;
                Fuzzy_popup &p = *fuzzy_;
                --p.caret;
                while (p.caret > 0 && mx_cont(p.query[p.caret]))
                  --p.caret;
              });
  add_command("fuzzy_right", "Fuzzy: move the query caret right", "fuzzy",
              [this, mx_cont] {
                if (!fuzzy_ || fuzzy_->caret >= fuzzy_->query.size())
                  return;
                Fuzzy_popup &p = *fuzzy_;
                ++p.caret;
                while (p.caret < p.query.size() && mx_cont(p.query[p.caret]))
                  ++p.caret;
              });
  add_command("fuzzy_home", "Fuzzy: query caret to start", "fuzzy", [this] {
    if (fuzzy_)
      fuzzy_->caret = 0;
  });
  add_command("fuzzy_end", "Fuzzy: query caret to end", "fuzzy", [this] {
    if (fuzzy_)
      fuzzy_->caret = fuzzy_->query.size();
  });
  add_command("fuzzy_kill_to_end", "Fuzzy: erase from the caret to the end",
              "fuzzy", [this] {
                if (!fuzzy_)
                  return;
                fuzzy_->query.erase(fuzzy_->caret);
                fuzzy_refilter();
              });

  // The state reuses the redirect machinery: text_input is the single text
  // source, and the popup's storage is App-owned. open_fuzzy() resets and
  // refilters before switching, so on_enter has nothing to do; on_exit drops
  // the storage for Esc/C-g/a focus click.
  keymap::state::State fuzzy;
  fuzzy.name = "fuzzy";
  fuzzy.display_name = "FUZZY";
  fuzzy.text_input_policy = keymap::state::Text_input_policy::redirect;
  fuzzy.on_exit = keymap::state::as_hook([this] { fuzzy_.reset(); });
  fuzzy.on_text_input =
      keymap::state::as_text_hook([this](std::string_view text) {
        if (!fuzzy_)
          return;
        fuzzy_->query.insert(fuzzy_->caret, text);
        fuzzy_->caret += text.size();
        fuzzy_refilter(); // synchronous: snapshot copy + scoring
      });
  if (auto added = states_.register_state(std::move(fuzzy)); !added)
    log_.error("fuzzy state registration failed: " +
               keymap::state::message(added.error()));

  // -- references band (grr) --------------------------------------------------
  add_command("references_next", "References: select the next hit",
              "references", [this] { references_move(1); });
  add_command("references_prev", "References: select the previous hit",
              "references", [this] { references_move(-1); });
  add_command("references_accept",
              "References: open the selected hit (rename mode applies)",
              "references", [this] { references_accept(); });
  add_command("references_click",
              "References: select the row under the pointer", "references",
              [this] { references_click(); });
  add_command("references_cancel", "References: dismiss the list", "references",
              [this] { references_close(); });

  // A redirect state like fuzzy: unbound keys die here and text is inert
  // (the list has no query line). open_references_band switches storage in
  // before the switch; on_exit drops it for Esc/supersede.
  keymap::state::State references;
  references.name = "references";
  references.display_name = "REFERENCES";
  references.text_input_policy = keymap::state::Text_input_policy::redirect;
  references.on_exit = keymap::state::as_hook([this] {
    references_band_.reset();
    references_peek_.reset();
  });
  references.on_text_input =
      keymap::state::as_text_hook([](std::string_view) {});
  if (auto added = states_.register_state(std::move(references)); !added)
    log_.error("references state registration failed: " +
               keymap::state::message(added.error()));

  // -- gR confirm: the same band, in rename mode ------------------------------
  // The list/peek/pointer all come from the references surface; only the
  // accept action differs (Enter applies the recorded edits).
  add_command("rename_apply",
              "Rename: apply the rename to every listed occurrence",
              "references", [this] { rename_apply(); });
  add_command("rename_cancel", "Rename: dismiss without changing anything",
              "references", [this] { rename_cancel(); });

  // -- file manager commands and state ---------------------------------------
  // Same redirect contract as the fuzzy finder: the popup owns the keyboard,
  // and every command guards on browser_ because an overridden binding may
  // fire after the popup closed.
  add_command("browser_accept",
              "File manager: enter the directory / open the file", "browser",
              [this] { browser_enter(); });
  add_command("browser_choose", "Workspace chooser: use the viewed directory",
              "browser", [this] { browser_choose(); });
  add_command("browser_cancel", "File manager: dismiss without opening",
              "browser", [this] { switch_state_back(); });
  add_command("browser_up", "File manager: go to the parent directory",
              "browser", [this] { browser_up(); });
  add_command("browser_backspace", "File manager: erase the filter (or go up)",
              "browser", [this] { browser_backspace(); });
  add_command("browser_next", "File manager: select the next entry", "browser",
              [this] {
                if (browser_ && !browser_->visible.empty())
                  browser_->selected =
                      (browser_->selected + 1) % browser_->visible.size();
              });
  add_command("browser_prev", "File manager: select the previous entry",
              "browser", [this] {
                if (!browser_ || browser_->visible.empty())
                  return;
                if (browser_->selected > 0)
                  --browser_->selected;
                else
                  browser_->selected = browser_->visible.size() - 1;
              });
  add_command("browser_delete",
              "File manager: erase the character at the caret", "browser",
              [this, mx_cont] {
                if (!browser_ || browser_->caret >= browser_->filter.size())
                  return;
                erase_at_caret(browser_->filter, browser_->caret, mx_cont);
                browser_refilter();
              });
  add_command("browser_left", "File manager: move the filter caret left",
              "browser", [this, mx_cont] {
                if (!browser_ || browser_->caret == 0)
                  return;
                std::size_t &caret = browser_->caret;
                --caret;
                while (caret > 0 && mx_cont(browser_->filter[caret]))
                  --caret;
              });
  add_command("browser_right", "File manager: move the filter caret right",
              "browser", [this, mx_cont] {
                if (!browser_ || browser_->caret >= browser_->filter.size())
                  return;
                std::size_t &caret = browser_->caret;
                ++caret;
                while (caret < browser_->filter.size() &&
                       mx_cont(browser_->filter[caret]))
                  ++caret;
              });
  add_command("browser_home", "File manager: filter caret to start", "browser",
              [this] {
                if (browser_)
                  browser_->caret = 0;
              });
  add_command("browser_end", "File manager: filter caret to end", "browser",
              [this] {
                if (browser_)
                  browser_->caret = browser_->filter.size();
              });
  add_command("browser_kill_to_end",
              "File manager: erase from the caret to the end", "browser",
              [this] {
                if (!browser_)
                  return;
                browser_->filter.erase(browser_->caret);
                browser_refilter();
              });

  keymap::state::State browser;
  browser.name = "browser";
  browser.display_name = "FILES";
  browser.text_input_policy = keymap::state::Text_input_policy::redirect;
  browser.on_exit = keymap::state::as_hook([this] { browser_.reset(); });
  browser.on_text_input =
      keymap::state::as_text_hook([this](std::string_view text) {
        if (!browser_)
          return;
        browser_->filter.insert(browser_->caret, text);
        browser_->caret += text.size();
        browser_refilter(); // synchronous: local directory listing
      });
  if (auto added = states_.register_state(std::move(browser)); !added)
    log_.error("browser state registration failed: " +
               keymap::state::message(added.error()));

  // -- default bindings: data, loaded with validation -------------------------
  // Base rows always apply (the essentials). Non-base rows are the
  // OTTER_NO_PLUGIN/barebones fallback: normal runs take those layers from
  // builtin/default_keys.lua, the user-overridable source of truth.
  const bool barebones_keys = platform::env_var("OTTER_NO_PLUGIN").has_value();
  for (const keymap::Default_binding &b : keymap::k_default_bindings) {
    if (b.layer != "base" && !barebones_keys)
      continue;
    keymap::Keymap *km = nullptr;
    if (b.layer == "base") {
      km = &base_keymap_;
    } else if (auto *st = states_.find(std::string(b.layer))) {
      km = &st->keymap;
    }
    const command::Command *cmd = commands_.find_by_name(b.command);
    if (!km || !cmd) {
      log_.error("default binding skipped: layer=" + std::string(b.layer) +
                 " seq=" + std::string(b.seq) +
                 " command=" + std::string(b.command));
      continue;
    }
    auto seq = key::parse_seq(b.seq);
    if (!seq) {
      log_.error("default binding failed: " + std::string(b.seq) + ": " +
                 key::message(seq.error()));
      continue;
    }
    if (auto bound = km->bind(*seq, cmd->id); !bound)
      log_.error("default binding failed: " + std::string(b.seq) + ": " +
                 keymap::message(bound.error()));
  }

  // The panel key layers and the non-base state rows load their defaults
  // ONLY in barebones mode (OTTER_NO_PLUGIN): normal runs take the same rows
  // from builtin/default_keys.lua, which is the user-overridable source of
  // truth (bind after it to override; otter.panel.unbind/state.unbind to
  // remove a row).
  if (barebones_keys) {
    if (file_tree_view_ != nullptr)
      file_tree_view_->bind_default_keys(commands_);
    if (output_view_ != nullptr)
      output_view_->bind_default_keys(commands_);
    if (terminal_view_ != nullptr)
      terminal_view_->bind_default_keys(commands_);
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
    mx_.filtered.push_back({cmd->id, backend_->measure_text(cmd->name)});
  mx_.selected = 0;
}

const keymap::Keymap *App::resolved_pending_owner() const {
  if (pending_owner_ == nullptr)
    return nullptr;
  // A mode owner re-resolves by NAME: a re-registered mode replaces the
  // Keymap object (ModeDef's unique_ptr), so a pointer alone can dangle —
  // the layer the name now resolves to is the sequence's owner.
  if (!pending_owner_mode_.empty()) {
    script::ModeManager *modes =
        script_ != nullptr ? script_->mode_manager() : nullptr;
    if (modes == nullptr ||
        modes->keymap_for_mode(pending_owner_mode_) != pending_owner_)
      return nullptr;
  }
  // A state owner re-resolves by name the same way: otter.state.remove,
  // an overriding re-registration and the reload sweep each destroy the
  // State (its Keymap is a by-value member) — the pointer alone dangles
  // exactly like a mode layer's would.
  if (!pending_owner_state_.empty()) {
    const keymap::state::State *st = states_.find(pending_owner_state_);
    if (st == nullptr || &st->keymap != pending_owner_)
      return nullptr;
  }
  // A panel owner re-resolves by id and re-checks the layer pointer: a
  // recreated panel (or a layer swapped under it) invalidates the memory.
  if (!pending_owner_panel_.empty()) {
    ui::Panel *panel = focus_manager_.find(pending_owner_panel_);
    if (panel == nullptr || panel->key_layer() != pending_owner_)
      return nullptr;
  }
  // The sequence ended (matched/not_found reset the layer's pending; esc
  // or a state switch reset it too): the memory is stale.
  return pending_owner_->has_pending() ? pending_owner_ : nullptr;
}

keymap::Keymap *App::pending_keymap() {
  if (pending_owner_ == nullptr)
    return nullptr;
  if (resolved_pending_owner() == nullptr) {
    // Stale name or ended sequence: drop the whole memory.
    pending_owner_ = nullptr;
    pending_owner_mode_.clear();
    pending_owner_state_.clear();
    pending_owner_panel_.clear();
    return nullptr;
  }
  return pending_owner_;
}

// The test-visible owner accessor: same resolution the which-key panel
// uses (the panel draws the pending's candidates from this keymap).
const keymap::Keymap *App::pending_owner() const {
  return resolved_pending_owner();
}

void App::cancel_pending() {
  // The panel layer is reset while its name still resolves: the panel may
  // no longer be focused (a focus move calls this), but it still owns the
  // residue in its keymap.
  if (!pending_owner_panel_.empty()) {
    if (ui::Panel *owner = focus_manager_.find(pending_owner_panel_)) {
      if (keymap::Keymap *layer = owner->key_layer())
        layer->reset_pending();
    }
  }
  // The memory goes first: layers below reset defensively (a sequence
  // may only ever live in the owner, but a mode re-registration or a
  // rollback could have left residue in a replaced layer object).
  pending_owner_ = nullptr;
  pending_owner_mode_.clear();
  pending_owner_state_.clear();
  pending_owner_panel_.clear();
  base_keymap_.reset_pending();
  if (auto *st = states_.active())
    st->keymap.reset_pending();
  // The mode layers can hold the sequence too (the owner memory made
  // them first-class dispatch layers): they reset along.
  if (script_ != nullptr) {
    if (auto *modes = script_->mode_manager(); modes != nullptr)
      for (const auto &layer : modes->mutable_mode_keymaps(tab().doc))
        layer.second->reset_pending();
  }
}

bool is_paste_live_command(std::string_view name) {
  constexpr std::string_view kLive[] = {"move_", "extend_", "scroll_",
                                        "view_", "focus_",  "nav_"};
  for (const std::string_view prefix : kLive)
    if (name.starts_with(prefix))
      return true;
  return name == "cancel" || name == "clear_selection" ||
         name == "clear_extra_cursors";
}

void App::execute(command::CommandId id) {
  if (std::getenv("OTTER_DEBUG_INPUT") != nullptr) {
    const command::Command *dbg = commands_.get(id);
    fprintf(stderr, "[cmd] %s\n", dbg != nullptr ? dbg->name.c_str() : "?");
  }
  // A progressive paste locks EDITING but leaves motions/view/focus live:
  // the slice inserts land at the recorded paste point and never touch
  // the caret, so moving around is safe while it runs.
  const command::Command *gate_cmd = commands_.get(id);
  const bool paste_class =
      gate_cmd != nullptr &&
      (gate_cmd->name == "paste" || gate_cmd->name == "paste_after");
  // A paste during a streaming cut would read the register's unresolved
  // sentinels (nothing pasted): queue it until the job drains.
  if (tab().editor.has_pending_edit_job() && paste_class) {
    for (const key::Key &k : pending_seq_)
      paste_queue_.push_back(k);
    pending_seq_.clear();
    paste_queue_.push_back(last_key_);
    return;
  }
  if ((tab().editor.paste_active() || tab().editor.history_replay_active() ||
       replace_all_active()) &&
      gate_cmd != nullptr && !is_paste_live_command(gate_cmd->name)) {
    for (const key::Key &k : pending_seq_)
      paste_queue_.push_back(k);
    pending_seq_.clear();
    paste_queue_.push_back(last_key_);
    return;
  }
  if (auto ran = commands_.execute(id); !ran)
    log_.warning("command failed: " + command::message(ran.error()));
  // Motions and edits both end here; keeping the caret in view covers
  // both (a no-op when it never left). View commands own the scroll
  // position themselves — pulling the caret back would undo the scroll
  // (wheel browsing away from the caret is legitimate until it moves).
  // Panel commands are focus moves, not body motions, so they must not
  // pull the caret either. Echo-line commands never drag the body viewport.
  const command::Command *cmd = commands_.get(id);
  const bool no_caret_pull =
      cmd != nullptr && (cmd->category == "view" || cmd->category == "panel" ||
                         cmd->category == "list");
  if (!no_caret_pull && !echo_active())
    active_editor_view().ensure_caret_visible();
  // Highlights are viewport-scoped: a command that moved the caret (and
  // pulled the view) invalidates them with the window they were painted
  // for. The scan is the visible slice only.
  if (search_query_ && !no_caret_pull)
    refresh_search_highlights();
  service_search_debounce();
}

bool App::echo_active() const {
  const auto *st = states_.active();
  return st != nullptr &&
         st->text_input_policy == keymap::state::Text_input_policy::redirect;
}

bool App::text_would_insert() const {
  // A focused non-editor panel owns the keyboard: a printable destroys
  // itself at the panel's layers rather than typing into the document.
  // A redirect state is exempt (keyboard_panel() already returns null for
  // it), so a prompt stays typable while the file list holds focus.
  if (panel_owns_keyboard())
    return false;
  const auto *st = states_.active();
  if (st == nullptr)
    return true;
  // A redirect state with a text hook composes into its own line (M-x, the
  // prompt): its text is consumed there, never in the document. A redirect
  // without one (a yes/no popup) has no text field at all.
  return st->text_input_policy == keymap::state::Text_input_policy::insert ||
         (st->text_input_policy == keymap::state::Text_input_policy::redirect &&
          st->on_text_input);
}

ui::Panel *App::keyboard_panel() const {
  ui::Panel *focused = focus_manager_.focus();
  // The echo line (redirect state) always keeps the keyboard, even when a
  // panel is focused: M-x must remain typable and exitable.
  if (focused == nullptr || focused->kind() == ui::Widget_kind::editor ||
      echo_active())
    return nullptr;
  return focused;
}

bool App::panel_owns_keyboard() const { return keyboard_panel() != nullptr; }

ui::File_tree_view *App::focused_file_tree() const {
  ui::Panel *panel = focus_manager_.focus();
  if (panel == nullptr || panel->kind() != ui::Widget_kind::filetree)
    return nullptr;
  return file_tree_view_;
}

bool App::feed_layer(const key::Key &k, keymap::Keymap &layer,
                     std::string_view owner_mode, std::string_view owner_state,
                     std::string_view owner_panel) {
  const auto r = layer.feed(k);
  if (r.prefix_fired)
    execute(r.prefix_fired);
  if (r.status == keymap::Keymap::Status::matched) {
    // A layer outside the command-unregister sweep (the message-card layer)
    // can hold a dangling id: fall through instead of swallowing the key.
    if (commands_.get(r.command) == nullptr)
      return false;
    // The layer consumed the key: its text dies UNCONDITIONALLY — evaluating
    // the policy here would read the OUTGOING state, while the command may
    // switch to insert and let the text through (the A/i/o bug).
    arm_swallow(k);
    execute(r.command);
    return true;
  }
  if (r.status == keymap::Keymap::Status::pending) {
    pending_owner_ = &layer;
    pending_owner_mode_ = owner_mode;
    pending_owner_state_ = owner_state;
    pending_owner_panel_ = owner_panel;
    pending_since_ = sdl::ticks_ms(); // timeout restarts per key
    return true;
  }
  return false; // not_found: the next layer sees the key
}

void App::handle_text_input(const std::string &text) {
  if (std::getenv("OTTER_DEBUG_INPUT") != nullptr) {
    const auto *dbg_state = states_.active();
    fprintf(stderr, "[text] '%s' policy=%d\n", text.c_str(),
            dbg_state != nullptr
                ? static_cast<int>(dbg_state->text_input_policy)
                : -1);
  }
  // An IME commit while the code-action picker is up means the user is
  // typing, not choosing: close the picker before the text lands (an
  // invisible list over a moving buffer is worse than no list).
  if (code_action_panel_)
    code_action_panel_.reset();
  // A streaming bulk edit (a progressive paste, a history replay) owns the
  // document: typed text queues and replays exactly once after it drains,
  // alongside the key-backed commands execute() already queues. A streaming
  // replace-all rewrites byte ranges window by window: it queues the same
  // way.
  if (replace_all_active() || tab().editor.paste_active() ||
      tab().editor.history_replay_active()) {
    paste_queue_.push_back(text);
    return;
  }
  const auto *st = states_.active();
  const auto policy =
      st ? st->text_input_policy : keymap::state::Text_input_policy::insert;
  switch (policy) {
  case keymap::state::Text_input_policy::insert:
    // Text belongs to the focused pane's view slot (focus changes already
    // sync it; this covers a tab rebind between the focus and the event).
    sync_editor_focus();
    tab().editor.on_text_input(text);
    active_editor_view().ensure_caret_visible();
    // Signature help re-requests on the server's trigger characters
    // ("(" and "," for clangd) after the text has landed.
    if (lsp::LspClient *client = lsp_.client_for(tab().doc);
        client != nullptr && client->capabilities().signature_help) {
      for (const std::string &trigger :
           client->capabilities().signature_triggers) {
        if (!trigger.empty() && text.find(trigger) != std::string::npos) {
          lsp_request_signature_help();
          break;
        }
      }
    }
    return;
  case keymap::state::Text_input_policy::swallow:
    return;
  case keymap::state::Text_input_policy::redirect:
    if (st->on_text_input) {
      if (auto fed = st->on_text_input(text); !fed)
        log_.warning("text input hook failed: " +
                     command::message(fed.error()));
    }
    return;
  }
}

void App::dispatch_key(const key::Key &k, bool evaluate_triggers) {
  // A queued popup promoted by the previous key's exit takes the keyboard
  // BEFORE this key is routed: doing it inside on_exit would switch states
  // mid-transition, and waiting for the service tick would let the next
  // key (Esc) fall through to the editor.
  if (popup_promote_pending_) {
    popup_promote_pending_ = false;
    promote_queued_popup();
  }
  // A queued replace-all is cancelled by Esc before any layer sees it: the
  // waiting window has no prompt of its own.
  if ((pending_replace_all_ || nav_job_.active || replace_all_active()) &&
      k.code == key::kEsc) {
    const bool replacing =
        pending_replace_all_.has_value() || replace_all_active();
    pending_replace_all_.reset();
    cancel_search_nav();
    if (replace_all_active()) {
      const std::size_t done = replace_all_job_.replaced;
      const std::size_t steps = replace_all_job_.batches;
      cancel_replace_all();
      status_notice_ = "Replace cancelled after " + std::to_string(done) +
                       " occurrences (" + std::to_string(steps) +
                       " undo steps)";
    } else {
      status_notice_ = replacing ? "Replace all cancelled" : "Search cancelled";
    }
    return;
  }
  if (std::getenv("OTTER_DEBUG_INPUT") != nullptr) {
    const auto *dbg_state = states_.active();
    fprintf(stderr, "[key] code=%d mods=%d pending=%d policy=%d swallow=%d\n",
            static_cast<int>(k.code), static_cast<int>(k.mods),
            static_cast<int>(pending_keymap() != nullptr),
            dbg_state != nullptr
                ? static_cast<int>(dbg_state->text_input_policy)
                : -1,
            static_cast<int>(swallow_next_text_));
  }
  last_key_ = k;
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
  swallow_composed_ = false;
  // LSP panels own their keys while open (navigation, confirm, dismiss).
  if (handle_lsp_popup_key(k))
    return;
  // Esc cancels a half-typed sequence before anything else — the esc
  // bindings must not fire mid-sequence. The B2 owner memory answers:
  // a pending exists iff pending_keymap() is non-null.
  if (k.code == key::kEsc && k.mods == key::mod_none &&
      pending_keymap() != nullptr) {
    // This return skips the keymap dispatch that would run "cancel", so the
    // block-drag rung there never fires: a drag armed before the chord (the
    // chord started mid-drag) would survive Esc and keep re-materializing on
    // the next motion tick. Disarm first, exactly like that rung.
    end_block_drag(false);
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

  // (B2) The on_key_press hook: any callback returning boolean false
  // swallows the key — it reaches no layer, no policy and no hook.
  if (emit_script_hook(*this, "on_key_press"))
    return;

  // The live modal action card's declared keys run their row. This sits
  // ahead of the pending-sequence layer: a card owns the keyboard, so a
  // printable never starts a chord behind it.
  if (handle_action_card_key(k))
    return;

  // A non-modal card is a focus level with its own minimal key layer: its
  // keys win while it is the front; everything else falls through to the
  // editor/mode below, so typing and j/k keep working. A half-typed chord
  // keeps the pending layer: C-g must not abandon it behind the card.
  if (!popups_.empty() && !popups_.front().modal &&
      pending_keymap() == nullptr && feed_layer(k, message_card_keymap_))
    return;

  // 1. a pending sequence only continues in the keymap it started in
  // (the B2 owner memory): the first key picked the owner, so later keys
  // feed ONLY that layer — lower layers never see the continuation.
  if (keymap::Keymap *km = pending_keymap()) {
    const auto r = km->feed(k);
    const command::Command *pc = commands_.get(r.command);
    if (r.prefix_fired)
      execute(r.prefix_fired);
    if (r.status == keymap::Keymap::Status::matched) {
      // the key died with the sequence; its text dies too (set BEFORE
      // execute: the command may switch states and change the policy)
      arm_swallow(k);
      pending_seq_.clear();
      execute(r.command);
      return;
    }
    if (r.status == keymap::Keymap::Status::pending) {
      pending_since_ = sdl::ticks_ms(); // timeout restarts per key
      pending_seq_.push_back(k);
      return;
    }
    // not_found: the stray key dies with the sequence — and so does the
    // text it would have produced (covers the prefix_fired retry too:
    // its status is the retried key's outcome)
    arm_swallow(k);
    return;
  }

  // 1a. A redirect state (the M-x echo line, a prompt, a popup) owns the
  // keyboard AHEAD of the panel layer. A focused file list must never eat a
  // dialog key first, and an unmatched dialog key dies here rather than
  // falling through to a panel/base binding: text_input is the only text
  // source for a redirect state. (keyboard_panel() also hides the panel while
  // a redirect state is active, but the ordering is stated here so a future
  // panel layer cannot silently regress the dialog.)
  if (auto *st = states_.active();
      st != nullptr &&
      st->text_input_policy == keymap::state::Text_input_policy::redirect) {
    if (feed_layer(k, st->keymap, {}, st->name))
      return;
    return;
  }

  // 1b. a focused non-editor panel owns the keyboard: its own key layer,
  // then base. The active state and every mode layer are skipped — a file
  // list or placeholder must not fall through to Vim bindings, and an
  // unmatched key dies (no text insertion).
  if (ui::Panel *owner = keyboard_panel()) {
    if (keymap::Keymap *layer = owner->key_layer()) {
      if (feed_layer(k, *layer, {}, {}, owner->id()))
        return;
    }
    // The widget's raw-input hook (the terminal's key encoder) runs after
    // its layer and before every fallback: only explicitly bound rows are
    // host commands; everything else belongs to the program.
    if (owner->wants_text_input() && !preedit_.empty())
      return; // an input method owns the keyboard: no raw key escapes
    switch (owner->on_key(k)) {
    case ui::Key_result::consumed:
      // The key's paired text event (if any) dies with it.
      arm_swallow(k);
      return;
    case ui::Key_result::consumed_with_text:
      // The widget waits for the character the platform produced.
      swallow_next_text_ = false;
      return;
    case ui::Key_result::not_consumed:
      break;
    }
    // Base binds the wheel to the body's scroll commands; a focused panel
    // must never scroll the editor behind it, so an unbound wheel notch dies
    // here instead of falling through to base.
    if (k.code == key::kMouseWheelUp || k.code == key::kMouseWheelDown) {
      swallow_next_text_ = false;
      return;
    }
    // The same guard for base EDIT chords: with the file tree focused, a
    // ctrl-d/ctrl-k/ctrl-w fallback would delete text in an editor the user
    // is not looking at. Non-edit base rows (focus cycling, save/quit
    // chords, toggles) still land.
    const std::span<const key::Key> single{&k, 1};
    if (const auto matched = base_keymap_.lookup(single); matched.has_value()) {
      const command::Command *cmd = commands_.get(*matched);
      if (cmd != nullptr && cmd->category == "edit") {
        swallow_next_text_ = false;
        return;
      }
    }
    if (feed_layer(k, base_keymap_))
      return;
    // Nothing handled the key: it dies with the panel focus. No trigger
    // load and no on_key_unhandled hook — the base chain never ran.
    arm_swallow(k);
    return;
  }

  // 2. the active state sees the key first
  if (auto *st = states_.active()) {
    if (feed_layer(k, st->keymap, {}, st->name))
      return;
    // not found in the state: a redirect state OWNS the keyboard — its
    // key path only ever SWALLOWS (text_input is the single text source)
    if (st->text_input_policy == keymap::state::Text_input_policy::redirect)
      return;
    // swallow/insert states fall through to the mode layers and base on
    // purpose: the Emacs chords stay available inside normal/insert
  }

  // 3. the focused document's mode layers (minors first, ruling 5): the
  // first layer that recognizes the key owns any pending it starts —
  // recorded by name so a re-registration invalidates the pointer.
  if (script_ != nullptr) {
    if (auto *modes = script_->mode_manager(); modes != nullptr) {
      for (const auto &[mode, layer] : modes->mutable_mode_keymaps(tab().doc)) {
        if (feed_layer(k, *layer, mode))
          return;
        // not_found: the next layer (or base) sees the key
      }
    }
  }

  // 4. base — a pending it starts makes base the owner (the pointer
  // alone suffices: the base keymap outlives every dispatch).
  if (feed_layer(k, base_keymap_))
    return;

  // 5. every layer missed: the `keys` trigger evaluation point (ruling
  // 16) — first-key only (a pending continuation returned above) and the
  // replay cannot re-enter (evaluate_triggers=false there). A hit loads
  // the plugin now and the same key re-dispatches once, so its fresh
  // binding answers immediately.
  if (evaluate_triggers && script_ != nullptr && script_->loader() != nullptr) {
    if (script_->loader()->note_keys_trigger(k)) {
      script_->loader()->drain();
      // The load can leave a stale owner; the replay starts clean — and
      // the replayed dispatch cannot re-enter the trigger branch.
      pending_owner_ = nullptr;
      pending_owner_mode_.clear();
      pending_owner_state_.clear();
      pending_owner_panel_.clear();
      dispatch_key(k, /*evaluate_triggers=*/false);
      return;
    }
  }

  // 6. nothing handled the key: character production arrives as a
  // text_input event (which applies the policy), so a text-producing key
  // under an insert policy IS handled. Everything else — an unbound <f5>,
  // a printable under a swallow state — is unhandled; the hook fires (it
  // never stops the chain; nothing follows it anyway).
  if (!text_producing(k) || !text_would_insert())
    static_cast<void>(emit_script_hook(*this, "on_key_unhandled"));
}

bool App::service_timers() {
  bool dirty = false;
  // The service paths relocate the caret OUTSIDE the command path (LSP
  // landings, drained jumps), where execute's post-command caret pull
  // never runs. Without a pull at this seam a jump's caret moves off-screen
  // and the jump only becomes visible on the next keypress. One snapshot/
  // compare around the whole service body covers every such path (the
  // user-driven moves between ticks were already pulled by execute).
  const std::uint64_t caret_tab = tab().id;
  const std::size_t caret_byte = tab().editor.cursor().byte();
  // Messages tick every loop iteration: the countdown freezes while a modal
  // popup or the command line owns the keyboard, or a bulk paste/replace/replay
  // owns the editor (including pending line-index work).
  {
    const bool paused =
        prompt_.has_value() || popup_modal_active() ||
        tab().editor.paste_active() || tab().editor.has_pending_edit_job() ||
        tab().editor.history_replay_active() || replace_all_active();
    if (notifications_.tick(std::chrono::steady_clock::now(), paused))
      dirty = true;
  }
  if (popup_promote_pending_) {
    popup_promote_pending_ = false;
    promote_queued_popup();
  }
  // Both persisted-state throttles share the same shape (Throttle, app.h):
  // a 1 s debounce so a service tick is idle time and input events never
  // pay for the fsync+rename.
  if (linear_history_throttle_.due(history::now_ms(), 1000)) {
    flush_linear_history();
    dirty = true;
  }
  if (service_session_save(history::now_ms()))
    dirty = true;
  // A background save reports progress and completion here; the document
  // stays editable throughout. Pending edit jobs (huge cuts streaming to
  // the payload store) ride the same polling cadence.
  if (save_) {
    const int percent = save_percent();
    if (percent != save_->last_percent) {
      save_->last_percent = percent;
      dirty = true;
    }
    if (service_save())
      dirty = true;
  }
  // The debounce runs BEFORE a query exists (the first query is born here),
  // so it cannot live inside the search_query_ gate below.
  service_search_debounce();
  // The search scan feeds/publishes at the same cadence as the other jobs;
  // the on-demand next-match sweep rides it too.
  if (search_query_) {
    service_search();
    service_search_nav();
    if (search_highlights_dirty_ || nav_job_.active)
      dirty = true;
  }
  if (replace_all_active()) {
    service_replace_all();
    dirty = true;
  }
  // A cut streams into its OWN tab's document: service every tab's queue,
  // so a background tab's finished worker assembles its journal record
  // without waiting for the user to switch back.
  for (const auto &t : tabs_) {
    if (!t->editor.has_pending_edit_job())
      continue;
    t->editor.service_pending_edits();
    const bool done = !t->editor.has_pending_edit_job();
    // The badge and the re-assembled record are the ACTIVE tab's to draw; a
    // background job only needs the redraw once it drains (its toast).
    if (t.get() == &tab() || done)
      dirty = true;
    if (done)
      trim_heap(); // a cut frees gigabytes of rope nodes: return the arena
  }
  // A quit (or quit_forget) asked to wait for a streaming edit/paste or a
  // cut job: retry once everything drained.
  if (quit_after_save_ && !save_ && !any_tab_busy() &&
      !active_streaming_edit()) {
    quit_after_save_ = false;
    if (quit_forget_pending_) {
      quit_forget_pending_ = false;
      discard_all_unsaved();
      quit_requested_ = true;
    } else {
      request_quit();
    }
  }

  // Open-document watching. Native backends are drained every iteration
  // (a non-blocking read); the polling backend's stat sweep runs on the
  // 1 s cadence. App owns the cadence so watcher tests never sleep.
  // The tree-watch reconcile runs first: a directory the user just
  // expanded is registered before this frame's poll can deliver events
  // for it, and it creates the backend for browse-only sessions.
  sync_tree_watches();
  if (watcher_) {
    const std::uint64_t watch_now = history::now_ms();
    if (watcher_->native() || watch_now - last_watch_poll_ms_ >= kWatchPollMs) {
      last_watch_poll_ms_ = watch_now;
      for (const auto &event : watcher_->poll())
        handle_watch_event(event, watch_now);
    }
    // First time the watcher admits it lost fidelity (inotify overflow or a
    // polling fallback): re-read the open file once. A dirty buffer takes
    // the "changed on disk" notice instead (the modified policy decides).
    if (watcher_->degraded() && !watch_degraded_seen_) {
      watch_degraded_seen_ = true;
      if (const std::string active_key = watched_path(); !active_key.empty())
        handle_watch_event({file::Watch_kind::modified, active_key}, watch_now);
    }
    if (watch_events_due(watch_now))
      dirty = true;
  }
  // A latched external change on the ACTIVE tab resolves as soon as nothing
  // works on its editor (its own save, an edit job): the switch-in, or the
  // live event, may have found it busy. resolve_external_change keeps the
  // latch while that lasts.
  if (tab().external_change != Tab::External_change::none &&
      resolve_external_change())
    dirty = true;
  // history::now_ms (steady clock), never the SDL tick clock below. Every
  // tab: a background tab's open typing group must reach its WAL too.
  for (const auto &t : tabs_)
    t->editor.flush_idle_history();
  // One honest notice per session: the journal keeps working in memory,
  // but the disk copy stopped at the failure point.
  if (!history_error_noted_ && any_history_broken()) {
    history_error_noted_ = true;
    log_.error("undo history write failed; continuing in memory");
    status_notice_ = "Undo history could not be saved — check disk space";
    dirty = true;
  }
  const std::uint32_t now = sdl::ticks_ms();

  // No timers kill a pending sequence any more: a prefix key has exactly
  // one meaning (binding OR prefix, never both — ruling 4), so there is
  // no ambiguity to resolve by timeout. A pending lives until its next
  // key, an escape, or a mode switch; which-key stays up the whole time.
  (void)now;

  // Background line scan: only after a quiet period and with no multi-key
  // sequence pending (a scan started mid-typing is discarded by the next
  // edit anyway). Merging may discover lines or EOF -> redraw.
  // The scan runs on its own thread and every edit stops it (generation
  // checked merges), so continuous pointer motion must NOT starve it —
  // the old 500 ms-without-events gate meant the index never completed on
  // a busy session and every far jump paid a synchronous full scan.
  const bool idle = pending_keymap() == nullptr && now - last_event_ms_ >= 120;
  for (const auto &t : tabs_)
    if (t->doc.poll_background_scan(idle))
      dirty = true; // a background tab's index builds while the user is away

  // Deferred syntax reparse (see Syntax_engine::kDeferredParseBytes): a large
  // heap document's edit only marks the tree stale, and the one full parse
  // runs when typing pauses. The visible text stays uncolored until then,
  // which is the deliberate trade for keeping a fast typist cheap.
  if (idle && syntax_.stale() && syntax_.service_reparse(tab().doc)) {
    search_highlights_dirty_ = true;
    dirty = true;
  }

  const bool want_panel = which_key_enabled_ && pending_keymap() != nullptr &&
                          now - pending_since_ >= which_key_delay_ms_;
  if (want_panel != which_key_visible_) {
    which_key_visible_ = want_panel;
    dirty = true;
  }
  // An index that lands after the popup opened must repopulate the list
  // (the user may have typed while the scan ran). Comparing the published
  // generation is the only cross-thread signal the finder exposes.
  if (fuzzy_ && fuzzy_finder_.index_ready() != fuzzy_->index_seen) {
    fuzzy_->index_seen = fuzzy_finder_.index_ready();
    fuzzy_refilter();
    dirty = true;
  }
  // Poll language servers: diagnostics arriving (or a crashed server)
  // need the next frame. A cross-file jump requested by a response runs
  // here, outside the manager's client iteration.
  if (lsp_.tick())
    dirty = true;
  // Script engine per-frame tick: the load queue drains, mergeable
  // hooks fire, and (once a second) a memory verdict lands — the first
  // hard one reloads Lua, a second disables it (ruling 10).
  if (script_)
    script_->tick();
  if (lsp_ui_dirty_) {
    lsp_ui_dirty_ = false;
    dirty = true;
  }
  if (pending_jump_) {
    service_pending_jump();
    dirty = true;
  }
  if (references_band_) {
    // Rows enrich a couple per tick (window read + scratch parse each): the
    // list fills in visibly instead of stalling one frame on IO.
    if (!references_band_->pending &&
        references_band_->enrich_cursor < references_band_->refs.size()) {
      enrich_ref_rows(2);
      dirty = true;
    }
    // A pending band dies when its requesting bytes move: the landing will
    // drop (stamp judge), so the strip must not linger.
    if (references_band_->pending &&
        references_band_->revision != tab().doc.revision()) {
      references_close();
      dirty = true;
    }
  }
  // 300 ms of stillness over a new byte asks the server for hover text.
  if (mouse_present_ && !hover_panel_ && !completion_panel_ && !echo_active() &&
      now - last_mouse_move_ms_ >= 300 && mouse_byte_ != last_hover_byte_) {
    last_hover_byte_ = mouse_byte_;
    request_hover_at(mouse_byte_, hover_x_, hover_y_);
  }
  if (tab().id != caret_tab || tab().editor.cursor().byte() != caret_byte) {
    active_editor_view().ensure_caret_visible();
    dirty = true;
  }
  return dirty;
}

script::Result<void> App::load_plugin(const std::string &path) {
  return load_config(path); // the same snapshot/rollback contract
}

script::Result<void> App::load_config(const std::string &path) {
  if (script_ == nullptr || script_->loader() == nullptr)
    return std::unexpected(script::Error{"script engine unavailable", ""});
  auto loaded = script_->loader()->load_file(path);
  if (!loaded)
    log_.warning("config failed, defaults retained: " +
                 script::message(loaded.error()));
  return loaded;
}

void App::request_quit() {
  // A save in flight finishes first; then the normal unsaved guard runs.
  // A pending edit job (huge cut streaming) defers the same way: when it
  // completes, service_timers re-runs request_quit.
  if (save_) {
    quit_after_save_ = true;
    status_notice_ = "Saving... will quit when it finishes";
    return;
  }
  if (any_tab_busy() || active_streaming_edit() || replace_all_active()) {
    quit_after_save_ = true; // reuses the same finish-then-retry hook
    status_notice_ = "Finishing the edit... will quit when it drains";
    return;
  }
  // A script may veto quitting. The hook runs only after the mechanical
  // deferrals above (a half-written buffer is not a policy question) and
  // before the unsaved guard, so a veto is reported even when work is dirty.
  // post_message, not status_notice_: request_quit re-enters from
  // completion paths (service_save/service_timers) where the active tab's
  // status lane may not be the one the user is watching. It intentionally
  // re-fires on those retries — a handler that vetoes again keeps blocking.
  if (emit_script_hook(*this, "on_before_quit")) {
    post_message(Severity::warn, "A script blocked quitting");
    return;
  }
  // data safety first: unsaved work in ANY tab blocks closing until saved
  // (or explicitly discarded via quit_forget; a real Save/Discard/Cancel
  // dialog is a later phase)
  if (any_tab_dirty()) {
    status_notice_ =
        "Unsaved changes — C-x C-s saves; M-x quit_forget discards";
    return;
  }
  quit_requested_ = true;
}

bool App::doc_dirty() {
  // the raw flag says "some edit happened"; the save point says whether
  // undos walked the content back to what is on disk
  return unsaved(tab());
}

Popup_origin popup_origin_at(Popup_anchor anchor, float win_w,
                             float content_bottom, float panel_w,
                             float panel_h) {
  const bool on_left = anchor == Popup_anchor::top_left ||
                       anchor == Popup_anchor::center_left ||
                       anchor == Popup_anchor::bottom_left;
  const bool on_right = anchor == Popup_anchor::top_right ||
                        anchor == Popup_anchor::center_right ||
                        anchor == Popup_anchor::bottom_right;
  const bool on_bottom = anchor == Popup_anchor::bottom_left ||
                         anchor == Popup_anchor::bottom_center ||
                         anchor == Popup_anchor::bottom_right;

  Popup_origin origin;
  origin.x = (win_w - panel_w) / 2.0f; // centred column by default
  if (on_left)
    origin.x = kMargin;
  else if (on_right)
    origin.x = win_w - panel_w - kMargin;
  origin.x = std::clamp(origin.x, kMargin,
                        std::max(kMargin, win_w - panel_w - kMargin));

  origin.y = kOverlayTop; // the palette's historical top offset
  if (anchor == Popup_anchor::center || anchor == Popup_anchor::center_left ||
      anchor == Popup_anchor::center_right)
    origin.y = (content_bottom - panel_h) / 2.0f;
  else if (on_bottom)
    origin.y = content_bottom - panel_h - 4.0f; // just above the status bar
  origin.y = std::max(kOverlayTop, origin.y);
  return origin;
}

} // namespace otter::app

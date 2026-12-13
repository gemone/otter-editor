#pragma once
// Shared file-local helpers lifted out of app.cpp (M0 split).
#include "app/app.h"

#include "platform/path.h"

namespace otter::app::detail {

// Wrap-around list selection shared by the palette, the finder and the
// file manager rows: next wraps from the tail, prev from the head; an
// empty list is a no-op (every refilter resets `selected`, so a stale
// index over an empty list cannot arise).
inline std::size_t selection_next(std::size_t selected, std::size_t count) {
  return count == 0 ? selected : (selected + 1) % count;
}

inline std::size_t selection_prev(std::size_t selected, std::size_t count) {
  if (count == 0)
    return selected;
  return selected > 0 ? selected - 1 : count - 1;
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

// The one table both directions read: name <-> anchor cannot drift.
struct Anchor_name {
  Popup_anchor anchor;
  std::string_view name;
};

inline constexpr Anchor_name kAnchor_names[] = {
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

// Stale action cards post one of these two warnings (bytes pinned by tests).
inline constexpr std::string_view kAction_unavailable_reloaded =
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
inline std::string popup_confirm_hint(bool default_yes) {
  return std::string(default_yes ? "[Y/n]" : "[y/N]") + "  Esc cancels";
}


// Blank space around the text on all sides (draw + row-count math). The
// editor body and the overlays share the ui panel metrics.
inline constexpr float kMargin = ui::kMargin;

// Status bar: a fixed-height strip at the bottom; the content area ends
// a little above it so the last row does not touch it.
inline constexpr float kStatusHeight = kStatusBarHeight;

// Open-document watching timers. Self-writes are our own save temp+rename
// landing as events; the debounce folds that burst (and repeated MODIFY
// events) into the one outcome. The polling backend's stat sweep is cheap
// but not free, so App runs it once a second while native events drain
// every loop iteration.
inline constexpr std::uint64_t kWatchSelfWriteMs = 500;

inline constexpr std::uint64_t kWatchDebounceMs = 150;

inline constexpr std::uint64_t kWatchPollMs = 1000;

// Long-line budget: one pathological line (a 1 GiB log line) must not be
// parsed, laid out or measured whole every frame. A window is far narrower
// than this, and a normal document's whole visible range fits the budget
// (per-line prefix * visible rows), so ordinary lines are unchanged.
inline constexpr std::size_t kLineDrawBytes = editor::kMaxWrapBytes;


// A bare printable press (no modifiers, plain ASCII): real SDL follows
// its key_down with a text_input of the same character. When the keymap
// layer consumes such a key, that text must die with it or the character
// leaks into the document on top of whatever the binding did.
inline bool text_producing(const key::Key &k) {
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


// Rewrites `line` as the rename will: the occurrence's UTF-16 range becomes
// the new name. Returns the byte span the new name occupies (for the green
// "this is what changes" mark); both surfaces of the gR confirm share it.
inline std::pair<std::size_t, std::size_t>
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
inline constexpr render::Color kPanelBg = ui::kPanelBg;

inline constexpr render::Color kCurrentLineBg = ui::kCurrentLineBg;

inline constexpr render::Color kLineNoFg = ui::kLineNoFg;

inline constexpr render::Color kLineNoCurFg = ui::kLineNoCurFg;

inline constexpr render::Color kStatusFg{170, 170, 170, 255};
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

inline std::string_view diagnostic_severity_name(lsp::DiagnosticSeverity severity) {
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
inline std::string fit_status_text(const render::Backend &backend,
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
inline render::Color markup_color(const render::StyleTable *styles,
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
inline void draw_markdown_line(render::Backend &backend,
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


// The internal narrow path string is UTF-8 on every platform
// (platform::path_to_utf8): the file API, git kernel, LSP URIs and Lua
// bindings all speak UTF-8, so an ANSI-code-page spelling here would change
// the bytes between layers on Windows. u8string() can still throw for an
// ill-formed UTF-16 name; every path that reaches a status notice or a file
// operation goes through this guard.
inline std::optional<std::string> path_string(const std::filesystem::path &path) {
  try {
    return platform::path_to_utf8(path);
  } catch (const std::exception &) {
    return std::nullopt;
  }
}


// Absolute form of `path` when it is relative. Every prompt prefill and
// resolve_typed_path() join must agree on ONE stable base: a document opened
// as "src/foo.txt" otherwise looks like a relative base and its own parent is
// appended a second time (src/src/foo.txt). Best-effort — an absolute()
// failure keeps the original path so the operation surfaces the OS error.
inline std::filesystem::path absolute_path(const std::filesystem::path &path) {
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
inline std::string watch_key(const std::filesystem::path &path) {
  return path_string(absolute_path(path).lexically_normal()).value_or("");
}


// True when a tab's buffer differs from what was last saved: the raw
// modified flag AND the editor's undo save point (undoing back to the
// on-disk content clears this, unlike the flag alone). One predicate for
// the status dot, the close guard, the quit guard and the tab info.
inline bool unsaved(const Tab &t) {
  return t.doc.modified() && !t.editor.at_saved_position();
}


inline const otter::log::Logger log_;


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

inline Render_stats g_render_stats;


inline bool render_stats_enabled() {
  static const bool on = std::getenv("OTTER_RENDER_STATS") != nullptr;
  return on;
}


// One filtered candidate. `score` is 0 when no filter is active, so the
// stable sort keeps the model's own order (directories first, then names).
struct Browser_hit {
  const file::Browser_entry *entry;
  int score;
};

// Streaming replace-all bounds: one window per tick, and a batch is capped
// by count AND by deleted bytes so a single undo record stays far below the
// journal's 256 MiB record cap.
inline constexpr std::size_t kReplace_window = 4u << 20;

inline constexpr std::size_t kReplace_batch_max = 2000;

inline constexpr std::uint64_t kReplace_batch_bytes = 64u << 20;

} // namespace otter::app::detail
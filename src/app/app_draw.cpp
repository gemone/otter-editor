#include "app/app.h"
#include "app/progress.h"
#include "app/session.h"
#include "document/property.h"
#include "editor/wrap.h"
#include "file/file.h"
#include "file/operations.h"
#include "git/cache.h"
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
#include "ui/dashboard_view.h"
#include "ui/file_tree_view.h"
#include "ui/git_view.h"
#include "ui/plugin_view.h"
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

#include "app/app_internal.h"

namespace otter::app {
using namespace detail;

namespace {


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

} // namespace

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
  // The window's keyboard focus is SAMPLED per frame (no event plumbing --
  // a mapped focus event ate a drain slot and disturbed the test pump's
  // sentinel choreography): an unfocused window draws its primary caret
  // hollow (the view-side rule).
  const bool window_focused =
      window_ != nullptr && window_->has_keyboard_focus();
  for_each_pane_view([&](ui::Editor_view &view) {
    view.set_window_focused(window_focused);
  });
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
  // Zero prep allocations: the spans live on the stack (the pane cap
  // bounds the count).
  std::array<Pane_span, kMaxEditorPanes> spans;
  std::size_t span_count = 0;
  for (const auto &pane : editor_panes_) {
    if (pane->container == nullptr || !pane->container->visible() ||
        pane->container->rect().empty() || pane->tab() == nullptr)
      continue;
    if (span_count >= kMaxEditorPanes)
      break;
    spans[span_count++] = span_of(*pane);
  }
  // The focused window (or the primary body when the focus sits elsewhere)
  // drives the script range edge and the stats line; reuse the built span
  // when the focused pane is already on screen.
  Pane_span focus_span;
  bool focus_found = false;
  for (std::size_t i = 0; i < span_count; ++i)
    if (spans[i].pane == focused_editor_pane()) {
      focus_span = spans[i];
      focus_found = true;
      break;
    }
  if (!focus_found)
    focus_span = span_of(primary_pane());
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
  for (std::size_t span_index = 0; span_index < span_count; ++span_index) {
    const Pane_span &span = spans[span_index];
    Tab *pane_tab = span.pane->tab();
    if (pane_tab == nullptr)
      continue;
    document::PropertyIntervalTree &properties = property_scratch_[span_index];
    properties.clear_all();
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
      open_syntax_for(*pane_tab, /*park_outgoing=*/true);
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
    // Merge result markers (G-V4): the ACTIVE pane's marker lines get the
    // diagnostic face above the syntax/Lua text faces (diagnostics keep
    // priority 100). The spans are derived from the parsed regions once per
    // revision (the repo must report unmerged rows) through the document's
    // chunk views — no buffer copy at all (the D7 draw invariant) — and are
    // clipped to this pane's visible window.
    if (pane_tab == &tab()) {
      const std::uint64_t install =
          git_cache_ != nullptr ? git_cache_->install_seq() : 0;
      // The install sequence joins the revision: a cold bind/install after
      // the first draw must re-evaluate the unmerged gate, and a cleared
      // snapshot must retire the spans.
      if (pane_tab->merge_marker_revision != revision ||
          pane_tab->merge_marker_install != install) {
        pane_tab->merge_marker_spans.clear();
        // The cap bounds the scan work, not a copy: the scanner walks the
        // document's spans directly.
        constexpr std::uint64_t kMax_marker_scan = 8u * 1024u * 1024u;
        if (merge_tab_conflicted(*pane_tab) &&
            pane_tab->doc.byte_length() <= kMax_marker_scan)
          pane_tab->merge_marker_spans = merge_marker_spans(pane_tab->doc);
        pane_tab->merge_marker_revision = revision;
        pane_tab->merge_marker_install = install;
      }
      for (const document::PropertySpan &prop : pane_tab->merge_marker_spans)
        if (prop.start_byte < span.last_byte && prop.end_byte > span.first_byte)
          properties.append(prop);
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
    open_syntax_for(tab(), /*park_outgoing=*/true);
  // Every selection paints its own range in the panel; the caret block may
  // be scrolled out of view while a selection is not. The signature edge
  // below only needs the integer fields.
  const auto selections = tab().editor.selections();
  // Selection edge (ruling 4): an integer-only signature (no rope walks)
  // detects change between frames; a difference queues the mergeable
  // on_selection_change.
  std::vector<detail::Selection_sig> selection_sig;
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
    backend_->draw_rect(r.x, r.y, r.w, r.h,
                        ui::resolve_color(&applied_theme_.styles,
                                          "terminal.background",
                                          render::Color{30, 30, 30, 255}));
    backend_->clear_clip();
  } else {
    // The text area's own background: panels paint over it, the editor
    // body shows through. Theme-keyed so a light theme can go bright.
    backend_->clear(ui::resolve_color(&applied_theme_.styles,
                                      "window.background",
                                      render::Color{30, 30, 30, 255}));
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
  if (search_.query) {
    for (const auto &pane : editor_panes_) {
      if (pane->container == nullptr || !pane->container->visible())
        continue;
      if (pane->view->first_line() != pane->search_highlight_first_line)
        search_.highlights_dirty = true;
    }
  }
  if (search_.highlights_dirty)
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
      for (std::size_t i = 0; i < span_count; ++i)
        if (spans[i].pane == pane) {
          props = &property_scratch_[i];
          break;
        }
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
                       ui::compute_tab_bar(
                           pane->container->rect(), items,
                           pane->strip_first == 0
                               ? std::nullopt
                               : std::optional<std::size_t>(pane->strip_first)),
                       items, strip_palette);
    }
  }
  if (search_.highlights_dirty)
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

  const render::Color status_fg =
      ui::resolve_color(&applied_theme_.styles, "status.fg", kStatusFg);
  const render::Color status_accent =
      ui::resolve_color(&applied_theme_.styles, "status.accent",
                        kLineNoCurFg);
  // status bar: the statusline slot owns the whole line while it answers
  // (ruling 9); otherwise the built-ins draw. The progress badges and the
  // notice ALWAYS overlay, no matter which segment drew the left side.
  backend_->draw_rect(0.0f, layout_.status_top,
                      static_cast<float>(window_->size().first), kStatusHeight,
                      ui::resolve_color(&applied_theme_.styles, "status.background",
                                        kPanelBg));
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
  std::vector<std::string> badges = sample_progress();
  // A read-only instance names its state permanently: the writer lock is
  // held by another instance, so session and recent files stay untouched.
  if (read_only_)
    badges.push_back("READ-ONLY");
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
    segment(statusline, status_fg);
    drawn_statusline_ = statusline;
    drawn_git_branch_.clear();
  } else {
    drawn_statusline_.clear();
    const std::string total_shown =
        fit_status_text(*backend_, total, window_width - 2.0f * kMargin);
    total_w = backend_->measure_text(total_shown);
    // The git branch rides to the LEFT of the right-aligned line count: it
    // reserves its own width (plus the gap) so the left lane fits around
    // both. It appears only outside the dashboard and only when the left
    // lane keeps its minimum (a narrow window hides it instead of squeezing
    // the position/mode text).
    constexpr float kBranchGap = 24.0f;
    constexpr float kStatusLeftLaneMin = 240.0f;
    const std::string branch = git_branch_text();
    std::string branch_shown;
    float branch_w = 0.0f;
    if (!branch.empty() && !dashboard_active()) {
      const float room = window_width - 2.0f * kMargin - total_w -
                         kBranchGap - kStatusLeftLaneMin;
      if (room > 0.0f)
        branch_shown = fit_status_text(*backend_, branch, room);
    }
    if (!branch_shown.empty()) {
      branch_w = backend_->measure_text(branch_shown);
      right_reserve = total_w + kBranchGap + branch_w;
    } else {
      right_reserve = total_w;
    }
    drawn_git_branch_ = branch_shown;
    const std::string pos = "Ln " + std::to_string(st.cursor_line + 1) +
                            ", Col " + std::to_string(st.cursor_char_col + 1);
    segment(pos, status_fg);
    // mode indicator: whatever state is active names itself here — plugin
    // modes get the badge for free (nothing shows in the pure-Emacs shape).
    // A focused terminal panel names itself TERM: the keyboard is the
    // program's, not any keymap state's.
    const bool terminal_focus =
        focus_manager_.focus() != nullptr &&
        focus_manager_.focus()->kind() == ui::Widget_kind::terminal;
    if (terminal_focus) {
      segment("TERM", status_accent);
    } else if (const auto *active = states_.active();
               active != nullptr && !active->display_name.empty()) {
      // The gR confirm rides the references state; its surface name is the
      // mode's, not the state's.
      const bool rename_band =
          references_band_ && references_band_->mode == detail::Refs_band::Mode::rename;
      segment(rename_band ? std::string_view{"RENAME"}
                          : std::string_view(active->display_name),
              status_accent);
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
    segment(tab_status_text(), status_accent);
    total_w = backend_->measure_text(total_shown);
    // The branch paints between the free left lane and the line count.
    if (!branch_shown.empty())
      backend_->draw_text(window_width - kMargin - total_w - kBranchGap -
                              branch_w,
                          status_y, branch_shown, status_accent);
    backend_->draw_text(window_width - kMargin - total_w, status_y, total_shown,
                        status_fg);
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
    // Bound by the reserved right lane (line count PLUS the branch segment),
    // not total_w: before V1b they were equal, and using total_w would let a
    // wide notice paint over the branch.
    const float gap =
        window_width - kMargin - right_reserve - left - 2.0f * kNoticePadding;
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
    // The command line replaces the status segments, so it paints on the
    // status row's own themed background — not the legacy gray constant.
    backend_->draw_rect(0.0f, layout_.status_top, window_width, kStatusHeight,
                        ui::resolve_color(&applied_theme_.styles,
                                          "status.background", kPanelBg));
    draw_edit_line(kMargin, status_y, line_h, prompt_->title, prompt_->line.buffer,
                   prompt_->line.caret);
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
  const bool dim_surface = active_name == "mx" || active_name == "fuzzy" ||
                           active_name == "browser" ||
                           active_name == "panel";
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
  else if (list_panel_)
    draw_fontsel(line_h);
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
  } else if (kind == "dashboard") {
    // Singleton: the startup shell is one dashboard (like output). The view
    // is App-wired: rows rebuild through the App and activation calls back
    // into it, so the panel itself stays dumb presentation.
    if (focus_manager_.find_by_kind(ui::Widget_kind::dashboard) != nullptr)
      return false;
    auto view = std::make_unique<ui::Dashboard_view>(id);
    view->set_activate([this](const ui::Dashboard_view::Row &row) {
      dashboard_activate_row(row);
    });
    view->bind_default_keys(commands_);
    dashboard_ = view.get();
    content = std::move(view);
  } else if (kind == "git") {
    // Singleton: the git panel is App-wired like the dashboard — rows come
    // from the App's tab model and activation dispatches by the active tab.
    if (focus_manager_.find_by_kind(ui::Widget_kind::git) != nullptr)
      return false;
    auto view = std::make_unique<ui::Git_view>(id);
    // A fresh model: the strip order comes from otter.git.panel (the shipped
    // order without Lua) and the ref lists load when their tab first
    // activates (or on the next install). A recreated panel has no user tab
    // to keep, so default_tab applies again.
    git_panel_tabs_ = Git_panel_tabs{};
    git_panel_default_tab_applied_ = false;
    apply_git_panel_config();
    git_panel_loads_.clear();
    git_pending_commit_oid_.reset();
    git_stash_patch_.reset();
    if (status_notice_ == "Loading commit…")
      status_notice_.clear();
    clear_stash_loading_notice();
    git_panel_generation_ =
        git_cache_ != nullptr ? git_cache_->generation() : 0;
    git_panel_events_ =
        git_cache_ != nullptr ? git_cache_->events() : 0;
    view->set_tabs(git_panel_tabs_.names);
    view->set_active_tab(git_panel_active_slot());
    view->set_activate(
        [this](const ui::Git_view::Row &row) { git_panel_activate(row); });
    view->bind_default_keys(commands_);
    git_panel_ = view.get();
    // A recreate (script rollback, a destroy+create pair) must not show a
    // blank view until the next install paints rows.
    rebuild_git_panel_rows();
    git_panel_seq_ = git_cache_ != nullptr ? git_cache_->install_seq() : 0;
    content = std::move(view);
  } else if (kind == "plugins") {
    // Singleton: the manager is one catalog panel. App-wired like the
    // dashboard — rows rebuild through App and activation dispatches into
    // the registry (toggle) or the trust flow.
    if (focus_manager_.find_by_kind(ui::Widget_kind::plugins) != nullptr)
      return false;
    auto view = std::make_unique<ui::Plugin_view>(id);
    view->set_activate([this](const ui::Plugin_view::Row &row) {
      plugin_activate_row(row);
    });
    view->bind_default_keys(commands_);
    plugin_view_ = view.get();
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
  // The App's view pointer to the panel dies with the panel: dashboard and
  // plugin manager are singletons whose pointers must not dangle after a
  // user close, a Lua destroy or a reload/rollback sweep.
  if (ui::Panel *panel = focus_manager_.find(id); panel != nullptr) {
    if (panel->content_as<ui::Dashboard_view>() == dashboard_) {
      dashboard_ = nullptr;
      dashboard_active_ = false;
    }
    if (panel->content_as<ui::Plugin_view>() == plugin_view_)
      plugin_view_ = nullptr;
  }
  // The App's view pointer to the git panel dies with the panel (the toggle
  // recreates both on the next call; the dock leaf went with the panel, so
  // the placement latch resets too).
  if (ui::Panel *panel = focus_manager_.find(id);
      panel != nullptr && panel->content_as<ui::Git_view>() == git_panel_) {
    git_panel_ = nullptr;
    git_panel_placed_ = false;
    // A recreated panel docks (and resizes) afresh: a stale collapse latch
    // would suppress the next conflict edge or restore into the old split.
    git_panel_conflict_collapsed_ = false;
    git_panel_restore_ratio_ = 0.0f;
    // A detail resolving after the panel closed must not open a buffer, and
    // its "Loading commit…" notice would outlive its tab.
    git_pending_commit_oid_.reset();
    git_stash_patch_.reset();
    if (status_notice_ == "Loading commit…")
      status_notice_.clear();
    clear_stash_loading_notice();
  }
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

// The block-rect gesture's press (D2 lift): arms the gesture and records
// the anchor only. The rect materializes on the motion ticks; no editor
// call at press, so the shift+click extend contract stays untouched and
// the prior selection survives until the first tick replaces it.
void App::begin_block_select() {
  block_drag_ = true;
  block_drag_hit_ = false;
  block_anchor_byte_ = mouse_byte_;
  const auto [line, col_byte] = document().offset_to_line_col(mouse_byte_);
  block_anchor_line_ = line;
  const std::string_view text = active_editor_view().viewport().line_text(line);
  const std::uint8_t tab = static_cast<std::uint8_t>(
      std::clamp(editor_panel().tab_width(), 1u, 32u));
  block_anchor_col_ = editor::column_at_byte(text, std::min(col_byte, text.size()),
                                             tab);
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

} // namespace otter::app
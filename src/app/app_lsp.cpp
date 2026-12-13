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
#include "platform/path.h"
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

#include "app/app_internal.h"

namespace otter::app {
using namespace detail;

namespace {


// Build a hover tooltip with its Markdown runs parsed once (the panel is
// re-drawn for as long as the tooltip lives; parsing per frame would be
// wasted work).
detail::Hover_panel make_hover_panel(std::string text, float x, float y) {
  detail::Hover_panel panel;
  panel.markdown = render::parse_markdown(text);
  panel.text = std::move(text);
  panel.x = x;
  panel.y = y;
  return panel;
}

} // namespace

void App::enter_references_band(detail::Refs_band band) {
  // Supersede any open dialog the same way open_fuzzy does: route the
  // outgoing cancel once, then leave the surface state (its on_exit drops
  // the storage).
  if (prompt_) {
    detail::Prompt outgoing = std::move(*prompt_);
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
    if (lsp::LspClient *client = lsp_.client_for(tab().doc))
      references_request_.retire(client);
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
  detail::Refs_band band;
  band.refs = std::move(refs);
  band.request_uri = std::move(request_uri);
  band.revision = tab().doc.revision();
  band.stamp = detail::Lsp_stamp{tab().id, tab().doc.revision()};
  band.pending = pending;
  enter_references_band(std::move(band));
}

void App::rebuild_refs_rows() {
  if (!references_band_)
    return;
  detail::Refs_band &band = *references_band_;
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
        if (!ec && !rel.empty() && !platform::path_to_utf8(rel).starts_with(".."))
          shown = rel;
      }
      label = platform::path_to_utf8(shown);
    } catch (const std::exception &) {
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
  detail::Refs_band &band = *references_band_;
  while (budget-- > 0 && band.enrich_cursor < band.refs.size()) {
    const std::size_t index = band.enrich_cursor++;
    if (index >= band.rows.size() || index >= band.row_styles.size())
      continue;
    detail::Refs_band::Row_style &style = band.row_styles[index];
    if (style.snippet_at != 0)
      continue; // already enriched (or attempted)
    std::vector<std::string> window;
    std::size_t highlight = 0;
    if (!build_ref_window(band.refs[index], window, highlight) ||
        highlight >= window.size())
      continue;
    // Rename mode: the row's snippet shows the line as it will read.
    if (band.mode == detail::Refs_band::Mode::rename)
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
                  platform::path_to_utf8(
                      platform::uri_to_path(band.refs[index].uri))));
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
    detail::Refs_band &band = *references_band_;
    band.refs = std::move(refs);
    band.request_uri = std::move(request_uri);
    band.revision = tab().doc.revision();
    band.stamp = detail::Lsp_stamp{tab().id, tab().doc.revision()};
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
  if (references_band_->mode == detail::Refs_band::Mode::rename) {
    rename_apply();
    return;
  }
  // Revision drift: the requesting document moved since the list opened,
  // so every range in it may be stale — drop the band instead of jumping
  // to bytes that no longer mean anything.
  // The same stamp judge every other LSP feature uses: the requesting tab
  // is gone, or its document moved since the list opened.
  if (lsp_stamp_tab(references_band_->stamp) == nullptr) {
    references_close();
    status_notice_ = "References list is stale";
    return;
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
    if (lsp::LspClient *client = lsp_.client_for(tab().doc))
      references_request_.retire(client);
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
  if (references_band_->mode == detail::Refs_band::Mode::rename) {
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
      fit_status_text(*backend_, header, win_w - 2.0f * kMargin),
      overlay_chrome("text", kStatusFg));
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
      backend_->draw_rect(0.0f, row_y, win_w, line_h,
                          overlay_chrome("selection", kCurrentLineBg));
    const render::Color base =
        index == selected ? overlay_chrome("text.selected", kLineNoCurFg)
                          : overlay_chrome("text", kStatusFg);
    const detail::Refs_band::Row_style *style =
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
  const Tab *target =
      path.empty() ? nullptr : find_tab_by_path(platform::path_to_utf8(path));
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
  detail::Refs_peek peek;
  peek.title = references_band_->rows[references_band_->selected];
  if (!build_ref_window(ref, peek.lines, peek.highlight))
    return;
  if (peek.highlight >= peek.lines.size())
    return;
  if (references_band_->mode == detail::Refs_band::Mode::rename) {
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
      syntax_segments(window,
                      syntax::language_for_path(platform::path_to_utf8(path)));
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
  backend_->draw_rect(kMargin, y, width, height,
                      overlay_chrome("background", kPanelBg));
  backend_->draw_rect(kMargin, y, width, 1.0f, separator_color());
  const std::string title = fit_status_text(*backend_, references_peek_->title,
                                            width - 2.0f * kMargin);
  backend_->draw_text(kMargin * 2.0f, y + 5.0f, title,
                      overlay_chrome("text", kStatusFg));
  backend_->set_clip(kMargin, y, width, height);
  for (std::size_t i = 0; i < references_peek_->lines.size(); ++i) {
    const float row_y = y + 5.0f + static_cast<float>(i + 1) * line_h + 2.0f;
    if (i == references_peek_->highlight)
      backend_->draw_rect(kMargin, row_y, width, line_h,
                        overlay_chrome("selection", kCurrentLineBg));
    const render::Color base = i == references_peek_->highlight
                                   ? overlay_chrome("text.selected", kLineNoCurFg)
                                   : overlay_chrome("text", kStatusFg);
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

detail::Lsp_stamp App::lsp_stamp() const {
  return {tab().id, tab().doc.revision()};
}

// The stamp names a live tab that still holds the exact bytes the request
// was made on; a closed tab (id lookup fails) or any edit/reload since
// (revision moved) makes the response unlandable.
Tab *App::lsp_stamp_tab(const detail::Lsp_stamp &s) const {
  Tab *t = find_tab_by_id(s.tab_id);
  if (t == nullptr || t->doc.revision() != s.revision)
    return nullptr;
  return t;
}

// Route a parsed response to its requesting tab. Invariant: a latch and an
// in-flight duplicate for the same tab/kind cannot coexist — latches are
// written only for BACKGROUND tabs and requests only leave the ACTIVE tab,
// so a tab holds at most one latch and only while it is in the background.
void App::land_lsp_response(Tab::Lsp_latch latch, const detail::Lsp_stamp &stamp) {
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
    completion_panel_ = detail::Lsp_completion_panel{latch.items, 0, latch.anchor};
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
    detail::Code_action_panel panel;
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
      signature_panel_ = detail::Signature_panel{latch.signature_text};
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
  completion_request_.retire(client);
  const nlohmann::json params = {
      {"textDocument", {{"uri", uri}}},
      {"position", {{"line", pos.line}, {"character", pos.character}}},
      {"context", {{"triggerKind", 1}}},
  };
  const detail::Lsp_stamp stamp = lsp_stamp();
  completion_request_.issue(*client, client->request(
      "textDocument/completion", params,
      [this, start, caret, stamp](const nlohmann::json &result) {
        // The landing judge owns staleness (identity, revision, and for
        // completion the caret). The id names the active tab's in-flight
        // request: a background landing must not cancel it, so only a
        // response naming the active tab clears completion_request_.
        if (stamp.tab_id == tab().id)
          completion_request_.clear();
        Tab::Lsp_latch latch;
        latch.kind = Tab::Lsp_latch::Kind::completion;
        latch.items = lsp::parse_completion_items(result);
        latch.anchor = start;
        latch.caret = caret;
        land_lsp_response(std::move(latch), stamp);
      },
      std::chrono::seconds(5)));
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
  pending_jump_ = detail::Pending_jump{platform::path_to_utf8(path), start};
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
  references_request_.retire(client);
  const std::uint64_t gen = ++references_pending_gen_;
  // The band opens NOW in pending form: the server roundtrip can take a
  // while on a cold index and an input that shows nothing reads as broken.
  open_references_band({}, uri, /*pending=*/true);
  const detail::Lsp_stamp stamp = lsp_stamp();
  references_request_.issue(*client, client->request(
      "textDocument/references", params,
      [this, uri, stamp, gen](const nlohmann::json &result) {
        if (stamp.tab_id == tab().id)
          references_request_.clear();
        Tab::Lsp_latch latch;
        latch.kind = Tab::Lsp_latch::Kind::references;
        latch.request_uri = uri;
        latch.request_gen = gen;
        latch.refs = lsp::parse_references(result);
        land_lsp_response(std::move(latch), stamp);
      },
      std::chrono::seconds(5)));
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
  rename_request_.retire(client);
  const detail::Lsp_stamp stamp = lsp_stamp();
  rename_request_.issue(*client, client->request(
      "textDocument/rename", params,
      [this, stamp, new_name, old_name](const nlohmann::json &result) {
        if (stamp.tab_id == tab().id)
          rename_request_.clear();
        Tab::Lsp_latch latch;
        latch.kind = Tab::Lsp_latch::Kind::rename;
        latch.revision = stamp.revision;
        latch.rename_to = new_name;
        latch.rename_from = old_name;
        latch.workspace_edits = lsp::parse_workspace_edit(result);
        land_lsp_response(std::move(latch), stamp);
      },
      std::chrono::seconds(5)));
}

void App::request_rename_prompt() {
  lsp::LspClient *client = lsp_.client_for(tab().doc);
  if (client == nullptr ||
      client->state() != lsp::LspClient::State::initialized ||
      !client->capabilities().rename) {
    status_notice_ = "No rename support for this file";
    return;
  }
  detail::Prompt prompt;
  prompt.title = "Rename to: ";
  const std::string old_name =
      tab().editor.word_at(tab().editor.cursor().byte());
  prompt.line.buffer = old_name;
  prompt.line.caret = prompt.line.buffer.size();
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
  format_request_.retire(client);
  const detail::Lsp_stamp stamp = lsp_stamp();
  const char *method =
      range ? "textDocument/rangeFormatting" : "textDocument/formatting";
  format_request_.issue(*client, client->request(
      method, params,
      [this, uri, stamp](const nlohmann::json &result) {
        if (stamp.tab_id == tab().id)
          format_request_.clear();
        Tab::Lsp_latch latch;
        latch.kind = Tab::Lsp_latch::Kind::format;
        latch.request_uri = uri;
        lsp::File_edits file;
        file.uri = uri;
        file.edits = lsp::parse_text_edits(result);
        latch.workspace_edits.push_back(std::move(file));
        land_lsp_response(std::move(latch), stamp);
      },
      std::chrono::seconds(5)));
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
  code_action_request_.retire(client);
  const detail::Lsp_stamp stamp = lsp_stamp();
  code_action_request_.issue(*client, client->request(
      "textDocument/codeAction", params,
      [this, uri, stamp](const nlohmann::json &result) {
        if (stamp.tab_id == tab().id)
          code_action_request_.clear();
        Tab::Lsp_latch latch;
        latch.kind = Tab::Lsp_latch::Kind::code_action;
        latch.request_uri = uri;
        latch.revision = stamp.revision;
        latch.code_actions = lsp::parse_code_actions(result);
        land_lsp_response(std::move(latch), stamp);
      },
      std::chrono::seconds(5)));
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
  signature_request_.retire(client);
  const detail::Lsp_stamp stamp = lsp_stamp();
  signature_request_.issue(*client, client->request(
      "textDocument/signatureHelp", params,
      [this, caret, stamp](const nlohmann::json &result) {
        if (stamp.tab_id == tab().id)
          signature_request_.clear();
        Tab::Lsp_latch latch;
        latch.kind = Tab::Lsp_latch::Kind::signature;
        latch.caret = caret;
        latch.signature_text = lsp::signature_help_text(result);
        land_lsp_response(std::move(latch), stamp);
      },
      std::chrono::seconds(5)));
}

void App::lsp_confirm_code_action() {
  if (!code_action_panel_)
    return;
  const detail::Code_action_panel panel = std::move(*code_action_panel_);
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

void App::open_rename_confirm(std::vector<lsp::File_edits> edits,
                              std::string new_name, std::string old_name,
                              std::uint64_t revision) {
  // gR reuses the references surface: the rows ARE every occurrence the
  // WorkspaceEdit rewrites, so the list, the peek and the pointer behave
  // exactly like grr; Enter applies instead of jumping.
  detail::Refs_band band;
  band.mode = detail::Refs_band::Mode::rename;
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
  if (!references_band_ || references_band_->mode != detail::Refs_band::Mode::rename)
    return;
  // The edits were resolved against the requesting document when gR was
  // pressed; an edit since then makes every range suspect, so drop the
  // list instead of rewriting stale offsets. Revision 0 is a real value
  // (a freshly opened, never-edited buffer), so the check is unconditional
  // — same rule as the references jump guard.
  const std::filesystem::path request_path =
      platform::uri_to_path(references_band_->request_uri);
  if (!request_path.empty()) {
    if (Tab *t = find_tab_by_path(platform::path_to_utf8(request_path));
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
  detail::Rename_txn txn;
  for (const lsp::File_edits &file : files) {
    if (file.edits.empty())
      continue;
    const std::filesystem::path path = platform::uri_to_path(file.uri);
    Tab *target =
        path.empty() ? nullptr : find_tab_by_path(platform::path_to_utf8(path));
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
      if (auto written =
              file::write_atomic(platform::path_to_utf8(path), content);
          !written) {
        ++failed;
        continue;
      }
      txn.parts.push_back(
          detail::Rename_txn::Part{platform::path_to_utf8(path), false, 0, 0,
                                   pre, content});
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
    txn.parts.push_back(detail::Rename_txn::Part{
        platform::path_to_utf8(path), true, target->id,
        target->doc.revision(), {}, {}});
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
  detail::Rename_txn &txn = rename_txns_.back();
  // LIFO: only the newest record can be consumed, and only from the side
  // it describes (undo wants an applied rename, redo a reverted one). The
  // undo also requires EVERY part to still hold the recorded state (any
  // edit, undo or external write invalidates the transaction).
  if (forward == txn.applied)
    return false;
  for (const detail::Rename_txn::Part &part : txn.parts) {
    if (part.open_tab) {
      Tab *t = find_tab_by_id(part.tab_id);
      if (t == nullptr || t->doc.revision() != part.revision)
        return false;
      continue;
    }
    std::ifstream in(platform::path_from_utf8(part.path), std::ios::binary);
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
  for (detail::Rename_txn::Part &part : txn.parts) {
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
  const detail::Lsp_stamp stamp = lsp_stamp();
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
  pending_jump_ = detail::Pending_jump{point.path, position, via_nav};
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
  // takes the existing detail::Hover_panel path (the same panel, coordinates and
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
  hover_request_.retire(client);
  const detail::Lsp_stamp stamp = lsp_stamp();
  hover_request_.issue(*client, client->request(
      "textDocument/hover", params,
      [this, x, y, stamp](const nlohmann::json &result) {
        // The landing judge owns staleness (identity, revision). The id
        // names the active tab's in-flight request: a background landing
        // must not cancel it, so only a response naming the active tab
        // clears hover_request_.
        if (stamp.tab_id == tab().id)
          hover_request_.clear();
        Tab::Lsp_latch latch;
        latch.kind = Tab::Lsp_latch::Kind::hover;
        const auto contents = result.find("contents");
        latch.text = contents == result.end() ? std::string{}
                                              : lsp::hover_text(*contents);
        latch.x = x;
        latch.y = y;
        land_lsp_response(std::move(latch), stamp);
      },
      std::chrono::seconds(5)));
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
  const detail::Pending_jump jump = std::move(*pending_jump_);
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
                            overlay_chrome("background", kPanelBg));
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
                overlay_chrome("text", kStatusFg));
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
                        overlay_chrome("background", kPanelBg));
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
                          index == selected
                              ? overlay_chrome("text.selected", kLineNoCurFg)
                              : overlay_chrome("text", kStatusFg));
      const float detail_room = panel_w - 24.0f - label_w - 16.0f;
      if (!item.detail.empty() && detail_room > 0.0f)
        backend_->draw_text(
            x + 12.0f + label_w + 16.0f, row_y,
            fit_status_text(*backend_, item.detail, detail_room),
            overlay_chrome("dim", kLineNoFg));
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
                        overlay_chrome("background", kPanelBg));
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
                          index == selected
                              ? overlay_chrome("text.selected", kLineNoCurFg)
                              : overlay_chrome("text", kStatusFg));
      if (!kind.empty())
        backend_->draw_text(x + 12.0f + label_w + 16.0f, row_y, kind,
                            overlay_chrome("dim", kLineNoFg));
    }
    backend_->clear_clip();
  }
}

} // namespace otter::app
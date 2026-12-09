#include "ui/git_view.h"

#include "render/theme.h"
#include "ui/bind_defaults.h"
#include "ui/list_view.h"
#include "ui/metrics.h"
#include "ui/status_palette.h"
#include "ui/text_fit.h"

#include <algorithm>
#include <cctype>
#include <string_view>
#include <utility>

namespace otter::ui {

namespace {

render::Color dim_color(const render::StyleTable *styles) {
  return resolve_color(styles, "line.number", {120, 120, 120, 255});
}

} // namespace

Git_view::Git_view(std::string id) : id_(std::move(id)) {}

void Git_view::set_tabs(std::vector<std::string> tabs) {
  tabs_ = std::move(tabs);
  if (active_tab_ >= tabs_.size())
    active_tab_ = 0;
}

void Git_view::set_active_tab(std::size_t index) { active_tab_ = index; }

bool Git_view::select_row(std::size_t index) {
  if (index >= rows_.size() || rows_[index].header)
    return false;
  selected_ = index;
  return true;
}

std::string Git_view::active_tab_name() const {
  if (active_tab_ >= tabs_.size())
    return {};
  std::string name = tabs_[active_tab_];
  std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return name;
}

void Git_view::set_rows(std::vector<Row> rows) {
  // The selected row survives a rebuild by its most specific identity: a
  // file path, else a ref name, else the data tabs' id, else the text
  // fallback the ref rows used before ids existed. The viewport offset
  // survives too — a rebuild is not a scroll reset. A vanished row falls
  // back to the first file row; the next paint reveals a changed selection.
  std::string keep_path;
  std::string keep_name;
  std::string keep_id;
  std::string keep_text;
  if (const Row *current = selected_row()) {
    keep_path = current->path;
    keep_name = current->name;
    keep_id = current->id;
    if (keep_path.empty() && keep_name.empty() && keep_id.empty())
      keep_text = current->text;
  }
  rows_ = std::move(rows);
  selected_ = 0;
  const auto find_by = [this](auto pred) -> std::size_t {
    for (std::size_t i = 0; i < rows_.size(); ++i)
      if (!rows_[i].header && pred(rows_[i]))
        return i;
    return rows_.size();
  };
  std::size_t found = rows_.size();
  if (!keep_path.empty())
    found = find_by([&](const Row &r) { return r.path == keep_path; });
  if (found == rows_.size() && !keep_name.empty())
    found = find_by([&](const Row &r) { return r.name == keep_name; });
  if (found == rows_.size() && !keep_id.empty())
    found = find_by([&](const Row &r) { return r.id == keep_id; });
  if (found == rows_.size() && !keep_text.empty())
    found = find_by([&](const Row &r) { return r.text == keep_text; });
  if (found != rows_.size()) {
    selected_ = found;
    return;
  }
  clamp_selection();
}

void Git_view::clamp_selection() {
  if (rows_.empty()) {
    selected_ = 0;
    first_ = 0;
    return;
  }
  if (selected_ >= rows_.size())
    selected_ = rows_.size() - 1;
  // A rebuild may park the selection on a group header: move to the nearest
  // file row (forward first, then backward), or the first row when the list
  // has none.
  if (!rows_[selected_].header)
    return;
  for (std::size_t step = 1; step < rows_.size(); ++step) {
    const std::size_t at = selected_ + step;
    if (at < rows_.size() && !rows_[at].header) {
      selected_ = at;
      return;
    }
  }
  for (std::size_t step = 1; step <= selected_; ++step) {
    const std::size_t at = selected_ - step;
    if (!rows_[at].header) {
      selected_ = at;
      return;
    }
  }
  selected_ = 0;
}

const Git_view::Row *Git_view::selected_row() const {
  if (selected_ >= rows_.size())
    return nullptr;
  const Row &row = rows_[selected_];
  return row.header ? nullptr : &row;
}

void Git_view::list_next() {
  if (rows_.empty())
    return;
  for (std::size_t step = 1; step <= rows_.size(); ++step) {
    const std::size_t at = (selected_ + step) % rows_.size();
    if (!rows_[at].header) {
      selected_ = at;
      return;
    }
  }
}

void Git_view::list_prev() {
  if (rows_.empty())
    return;
  for (std::size_t step = 1; step <= rows_.size(); ++step) {
    const std::size_t at = (selected_ + rows_.size() - step) % rows_.size();
    if (!rows_[at].header) {
      selected_ = at;
      return;
    }
  }
}

void Git_view::list_activate() {
  if (const Row *row = selected_row())
    if (activate_)
      activate_(*row);
}

void Git_view::scroll_up() {
  if (first_ > 0)
    --first_;
}

void Git_view::scroll_down() {
  if (rows_.empty())
    return;
  const std::size_t visible = std::max<std::size_t>(1, viewport_rows_);
  if (first_ + visible < rows_.size())
    ++first_;
}

void Git_view::bind_default_keys(const command::CommandRegistry &commands) {
  static constexpr Binding kDefaults[] = {
      {"j", "list_next"},          {"<down>", "list_next"},
      {"k", "list_prev"},          {"<up>", "list_prev"},
      {"<ret>", "list_activate"},  {"<wheel-up>", "list_scroll_up"},
      {"<wheel-down>", "list_scroll_down"},
      {"<mouse-right>", "git_menu"},
      {"]", "git_panel_next_tab"}, {"[", "git_panel_prev_tab"},
      {"<tab>", "git_panel_next_tab"},
      {"shift-<tab>", "git_panel_prev_tab"},
  };
  bind_defaults(keymap_, commands, kDefaults);
}

std::optional<std::size_t> Git_view::row_under(float local_y) const {
  if (line_h_ <= 0.0f || viewport_rows_ == 0)
    return std::nullopt;
  // Clamp the hit to the rows actually painted: a press in the partial
  // strip below the last full row must not activate an undrawn row.
  const std::size_t remaining =
      first_ < rows_.size() ? rows_.size() - first_ : 0;
  const std::size_t painted = std::min(viewport_rows_, remaining);
  return list_view::row_at(local_y - rows_top_, line_h_, first_,
                           first_ + painted);
}

bool Git_view::on_mouse_press(float /*local_x*/, float local_y, unsigned clicks,
                              std::uint8_t /*mods*/) {
  const auto hit = row_under(local_y);
  if (!hit)
    return false;
  if (rows_[*hit].header)
    return false; // headers select nothing
  selected_ = *hit;
  // The callback sees the origin: a mutating row action may accept the
  // keyboard (0) and the double click, never a single click. The reset is
  // RAII so a throwing callback cannot leave a stale click count behind.
  struct Clicks_reset {
    unsigned &clicks;
    ~Clicks_reset() { clicks = 0; }
  } reset{activate_clicks_};
  activate_clicks_ = clicks;
  list_activate();
  return true;
}

void Git_view::render(render::Backend &backend, const Rect &rect,
                      const Chrome &chrome) {
  const render::Color bg =
      chrome_color(chrome.styles, "panel", "git", "background", kPanelBg);
  backend.draw_rect(rect.x, rect.y, rect.w, rect.h, bg);
  const float line_h = backend.line_height();
  if (line_h <= 0.0f)
    return;
  const float pad = 8.0f;
  const render::Color text =
      chrome_color(chrome.styles, "panel", "git", "text", kLineNoCurFg);
  const render::Color dim = dim_color(chrome.styles);
  const render::Color sel =
      chrome_color(chrome.styles, "panel", "git", "selection", kCurrentLineBg);
  const float dots_w = backend.measure_text("\xe2\x80\xa6");
  // Fit one piece into `room` with an ellipsis. A piece that already fits is
  // returned untouched (no needless truncation at the last pixel); a room
  // narrower than the ellipsis itself draws nothing rather than an ellipsis
  // past the edge.
  const auto fit = [&](const std::string &piece, float room) -> std::string {
    if (room <= 0.0f)
      return {};
    if (backend.measure_text(piece) <= room)
      return piece;
    if (room <= dots_w)
      return {};
    const auto prefix = text_fit::fit_prefix(
        piece, room, dots_w, [&backend](std::string_view part) {
          return backend.measure_text(part);
        });
    return std::string(prefix) + "\xe2\x80\xa6";
  };

  // The tab strip: one row high, the active tab carrying the selection wash
  // so the strip reads as chrome, not content.
  float tab_x = rect.x + pad;
  for (std::size_t i = 0; i < tabs_.size(); ++i) {
    const float width = backend.measure_text(tabs_[i]);
    const bool active = i == active_tab_;
    if (active)
      backend.draw_rect(tab_x - 4.0f, rect.y, width + 8.0f, line_h, sel);
    backend.draw_text(tab_x, rect.y, tabs_[i], active ? text : dim);
    tab_x += width + 18.0f;
  }
  // Stored RECT-LOCAL: the press hit-test subtracts it from a local y.
  rows_top_ = line_h + 4.0f;
  line_h_ = line_h;
  const float rows_y = rect.y + rows_top_;

  if (rows_.empty()) {
    viewport_rows_ = 0;
    if (!empty_text_.empty()) {
      const std::string fitted = fit(empty_text_, rect.w - pad * 2);
      if (!fitted.empty())
        backend.draw_text(rect.x + pad, rows_y, fitted, dim);
    }
    return;
  }

  const float rows_area = rect.h - rows_top_;
  viewport_rows_ =
      rows_area > 0.0f ? static_cast<std::size_t>(rows_area / line_h) : 0;
  const std::size_t count = rows_.size();
  first_ = list_view::clamp_first_row(first_, count, viewport_rows_);
  // Only a CHANGED selection scrolls the window to itself: wheel/viewport
  // scrolling past the selection must survive the next frame.
  if (selected_ != painted_selected_) {
    if (viewport_rows_ > 0 && selected_ < first_)
      first_ = selected_;
    if (viewport_rows_ > 0 && selected_ >= first_ + viewport_rows_)
      first_ = selected_ - viewport_rows_ + 1;
    painted_selected_ = selected_;
  }

  const Mark_palette palette = mark_palette(chrome.styles);
  for (std::size_t i = 0; i < viewport_rows_ && first_ + i < count; ++i) {
    const std::size_t index = first_ + i;
    const Row &row = rows_[index];
    const float y = rows_y + static_cast<float>(i) * line_h;
    if (index == selected_ && !row.header)
      backend.draw_rect(rect.x, y, rect.w, line_h, sel);
    if (row.header) {
      backend.draw_text(rect.x + pad, y, fit(row.text, rect.w - pad * 2), dim);
      continue;
    }
    if (prefix_bytes_ == 0) {
      // Ref rows: the whole line is text (no XY pair to colour or split).
      backend.draw_text(rect.x + pad, y, fit(row.text, rect.w - pad * 2), text);
      continue;
    }
    // The two porcelain letters take the status colour; a conflict row
    // reads as 'U' whichever column carries it (the tree marks agree).
    const std::string prefix =
        row.text.substr(0, std::min<std::size_t>(2, row.text.size()));
    const char mark = row.unmerged
                          ? 'U'
                          : (row.index == 'U' || row.worktree == 'U'
                                 ? 'U'
                                 : (row.index != ' ' ? row.index
                                                     : row.worktree));
    backend.draw_text(rect.x + pad, y, prefix, mark_color(palette, mark));
    if (row.text.size() <= 2)
      continue;
    const float prefix_w = backend.measure_text(prefix);
    const std::string rest = fit(row.text.substr(2),
                                 rect.w - pad * 2 - prefix_w);
    if (!rest.empty())
      backend.draw_text(rect.x + pad + prefix_w, y, rest, text);
  }
}

} // namespace otter::ui

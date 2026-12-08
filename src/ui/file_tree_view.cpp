#include "ui/file_tree_view.h"

#include "render/theme.h"

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <optional>
#include <utility>

#include "render/render.h"
#include "render/style.h"
#include "ui/bind_defaults.h"
#include "ui/list_view.h"
#include "ui/metrics.h"
#include "ui/text_fit.h"

namespace otter::ui {

namespace {

// One text row: [indent][icon cell][gap][name]. The icon cell is a fixed two
// monospace cells wide, so names line up regardless of how wide the glyph a
// font substitution picks turns out to be.
constexpr float kIndent = 12.0f;

// The selection band resolves tree.selection, then the legacy "selection"
// name user themes may still carry, then the shared constant. It is
// deliberately independent of the gutter tint: the tree rows and the editor's
// line numbers used to share one colour, which made the panels blend.
render::Color selection_color(const render::StyleTable *styles) {
  // Inner call supplies the legacy name's colour as the outer tree.selection
  // fallback, so the precedence stays exact with one lookup per name. The
  // per-panel key (panel.files.selection) then wins over both.
  const render::Color legacy = resolve_color(styles, "selection", kSelectionBg);
  return chrome_color(styles, "panel", "files", "selection",
                      resolve_color(styles, "tree.selection", legacy));
}

// Row names resolve tree.text. With no theme the pre-theme row colour keeps
// the tree legible; a theme that omits the name lands on its own default text
// style, never a bare constant.
render::Color row_text_color(const render::StyleTable *styles) {
  if (styles == nullptr)
    return kLineNoCurFg;
  const render::Color theme_default =
      render::color_of(styles->get(render::StyleTable::kDefaultStyleId));
  return chrome_color(styles, "panel", "files", "text",
                      resolve_color(styles, "tree.text", theme_default));
}

// Icons name their style ("icon.source") so a theme switch only changes what
// the name resolves to. An empty name (row text) and any id a theme omits
// resolve to the applied default text style; with no theme at all the plain
// row colour keeps the tree legible.
render::Color icon_color(const render::StyleTable *styles,
                         std::string_view style_name) {
  if (styles == nullptr)
    return kLineNoCurFg;
  const render::Color theme_default =
      render::color_of(styles->get(render::StyleTable::kDefaultStyleId));
  if (style_name.empty())
    return theme_default;
  return resolve_color(styles, style_name, theme_default);
}

// A set_icons key is an extension when it is dot-prefixed or the built-in
// table classifies it as a known extension token ("cpp", "tar.gz"). Every
// other key is an exact file name. This mirrors set_extension's normalisation,
// so "cpp"/".CPP" both land in the extension tier.
bool icon_key_is_extension(std::string_view key) {
  return !key.empty() && (key.front() == '.' ||
                          Icon_map::classify(key) != File_category::unknown);
}

// The status mark colours, resolved once per render pass (the keys are
// frame-invariant). `status.fg` is the shared fallback: a theme that omits a
// message/diagnostic key still marks the row legibly.
struct Mark_palette {
  render::Color error;
  render::Color warn;
  render::Color success;
  render::Color info;
  render::Color base;
};

Mark_palette mark_palette(const render::StyleTable *styles) {
  const render::Color base = resolve_color(styles, "status.fg", kLineNoCurFg);
  return Mark_palette{
      resolve_color(styles, "diag.error", base),
      resolve_color(styles, "message.warn", base),
      resolve_color(styles, "message.success", base),
      resolve_color(styles, "message.info", base),
      base,
  };
}

render::Color mark_color(const Mark_palette &palette, char mark) {
  switch (mark) {
  case 'U':
  case 'D':
    return palette.error;
  case 'M':
    return palette.warn;
  case 'A':
    return palette.success;
  case 'R':
  case 'C':
  case 'T':
    return palette.info;
  default:
    return palette.base; // '?' and anything the provider invents
  }
}

// The style a glyph-only override inherits: the category's built-in style for
// an extension key, the current resolution (exact name or category) for a
// file name. Using the live map means repeated overrides keep accumulating.
std::string icon_default_style(const Icon_map &icons, std::string_view key) {
  if (icon_key_is_extension(key))
    return icons.category_icon(Icon_map::classify(key)).style;
  return icons.lookup(key).style;
}

} // namespace

File_tree_view::File_tree_view(file::Tree &tree) : tree_(tree) {}

void File_tree_view::render(render::Backend &backend, const Rect &rect,
                            const Chrome &chrome) {
  // An empty tree paints only the background: no placeholder text (the
  // status line already says what happened on a failed root).
  backend.draw_rect(rect.x, rect.y, rect.w, rect.h,
                    chrome_color(chrome.styles, "panel", "files", "background",
                                 kPanelBg));
  line_height_ = backend.line_height();
  Measure metrics = measure(rect, line_height_);
  viewport_rows_ = metrics.viewport_rows;
  // Nothing drawn yet: a press must never resolve to a stale row. measure()
  // reports zero drawn rows for a degenerate rect.
  drawn_rows_ = metrics.drawn_rows;
  if (rect.empty() || line_height_ <= 0.0f)
    return;

  const std::optional<std::size_t> selected = tree_.selected_index();
  // A selection moved from outside the list commands (select_path, a refresh
  // snap) is brought into view here; a wheel scroll does not move the
  // selection, so it is left where the user put it.
  reveal_if_selection_changed(selected);
  // The reveal may have moved first_row_; the viewport height is unchanged,
  // but the painted band below the new offset has to be re-measured.
  metrics = measure(rect, line_height_);
  drawn_rows_ = metrics.drawn_rows;
  const auto &rows = tree_.visible();
  if (rows.empty() || metrics.full_rows == 0)
    return;

  const render::Color selection = selection_color(chrome.styles);
  // Row names read tree.text (distinct from the gutter's line.number); it is
  // frame-invariant, so resolve it once here beside the selection colour.
  const render::Color name = row_text_color(chrome.styles);
  // A fixed two-cell icon column plus a one-cell gap: measuring "M" keeps
  // the layout in the font's own advance, and the doubled width reserves room
  // for glyphs a fallback font draws narrower or wider than one cell.
  const float indent_step =
      chrome_metric(chrome.theme, "panel", "files", "indent", kIndent);
  const float cell_width = backend.measure_text("M");
  const float icon_width = 2.0f * cell_width;
  const float gap = cell_width;
  // A mark occupies one fixed cell after the icon plus the same gap, so the
  // name column never shifts as marks appear/disappear. No lookup installed
  // (the common no-git path) keeps the byte-identical [icon][gap][name] row.
  const bool marks_on = static_cast<bool>(marks_);
  const float mark_advance = marks_on ? cell_width + gap : 0.0f;
  const Mark_palette palette = marks_on ? mark_palette(chrome.styles)
                                        : Mark_palette{};
  const std::size_t last = first_row_ + drawn_rows_;
  const float right = rect.x + rect.w;
  // Passed to text_fit per row; hoisted so the truncation search does not
  // build a fresh closure for every row.
  const auto measure_text = [&backend](std::string_view text) {
    return backend.measure_text(text);
  };
  // The root's component count does not change during a pass; hoist it out of
  // the per-row depth computation.
  const std::size_t base = static_cast<std::size_t>(
      std::distance(tree_.root().begin(), tree_.root().end()));
  // The filetree.render asks: arm once per pass — false (no slot, nothing
  // injected) draws byte-identical to the built-in path. A handler may
  // mutate the tree mid-pass (otter.filetree.*), which invalidates both
  // the visible cache (rebuilt in place) and — after a refresh — the node
  // pointers this loop dereferences, so the pass stops rather than keep
  // reading them (tab_bar_items' contract, one list over). Without asks
  // nothing can mutate mid-pass, so the fast path skips the check too.
  const bool asks = ask_begin_ ? ask_begin_() : false;
  const std::uint64_t generation = tree_.generation();
  for (std::size_t i = first_row_; i < last; ++i) {
    if (asks && tree_.generation() != generation) {
      // The pass stops here, so this row never painted: shrink the press
      // window to the rows actually drawn (the drawn_rows_ contract) — a
      // press through the stale full-height window would otherwise resolve
      // to a row the pass never painted.
      drawn_rows_ = i - first_row_;
      break;
    }
    const file::TreeNode &node = *rows[i];
    const float y = rect.y + static_cast<float>(i - first_row_) * line_height_;
    if (selected && *selected == i)
      backend.draw_rect(rect.x, y, rect.w, line_height_, selection);
    const std::size_t depth = depth_of(node.path, base);
    const float indent = rect.x + static_cast<float>(depth) * indent_step;
    // The backend has no clip rect: a row indented past the right edge must
    // not paint over the neighbouring panel. The selection band above is the
    // only visible part of such a row, which is correct.
    if (indent >= right)
      continue;
    // Directories show their open/closed marker as the icon; files show the
    // glyph their name/extension/category resolves to.
    const Icon &icon =
        node.is_dir ? icons_.dir_icon(node.expanded) : icons_.lookup(node.name);
    // Never fit_text the glyph: truncating it would split a multi-byte code
    // point and paint a replacement box. A glyph that does not fit whole —
    // either within its fixed two-cell column (a wide fallback/PUA glyph must
    // not spill into the gap and under the name) or before the panel edge —
    // is simply skipped; the name below still gets its fixed column.
    const float glyph_width = backend.measure_text(icon.glyph);
    if (glyph_width > 0.0f && glyph_width <= icon_width &&
        indent + glyph_width <= right)
      backend.draw_text(indent, y, icon.glyph,
                        icon_color(chrome.styles, icon.style));
    // Resolve the mark before the filetree.render ask: the ask may replace a
    // directory's name mid-pass, but the mark column is built-in.
    const char mark = marks_on ? marks_(node.path, node.is_dir) : 0;
    if (mark != 0) {
      const char text[1] = {mark};
      const std::string_view glyph(text, 1);
      const float mark_left = indent + icon_width + gap;
      if (mark_left + measure_text(glyph) <= right)
        backend.draw_text(mark_left, y, glyph, mark_color(palette, mark));
    }
    const float name_left = indent + icon_width + gap + mark_advance;
    // A directory row with an aggregate mark tints its name too: the icon
    // alone is easy to miss when the row is many levels deep.
    const render::Color name_color =
        node.is_dir && mark != 0 ? mark_color(palette, mark) : name;
    const float available = right - name_left;
    if (available > 0.0f) {
      std::string_view label = node.name;
      // `label` and the ask's locals share this scope on purpose: the
      // drawn view (label, answer, row) must outlive draw_text, and the
      // built-in fallback reads the COPY the row carries (the ask may
      // have freed the node mid-pass).
      Filetree_row row;
      std::optional<std::string> answer;
      if (asks && decorate_) {
        row.index = i;
        row.path = node.path.string();
        row.name = node.name;
        row.is_dir = node.is_dir;
        row.is_symlink = node.is_symlink;
        row.expanded = node.expanded;
        row.selected = selected && *selected == i;
        row.depth = depth;
        answer = decorate_(row);
        if (answer && !answer->empty())
          label = *answer;
        else
          label = row.name; // the ask may have freed the node; use the copy
      }
      const std::string_view ellipsis = "\xe2\x80\xa6";
      const float ellipsis_width = backend.measure_text(ellipsis);
      const auto fitted =
          text_fit::ellipsize(label, available, ellipsis_width, measure_text);
      backend.draw_text(name_left, y, fitted.prefix, name_color);
      if (fitted.truncated)
        backend.draw_text(name_left + measure_text(fitted.prefix), y, ellipsis,
                          name_color);
    }
  }
  if (asks)
    ask_end_();
}

File_tree_view::Measure File_tree_view::measure(const Rect &area,
                                                float line_height) {
  // A degenerate rect has no rows to draw; the scroll window still floors at
  // one row so a selection can be revealed before the first geometry pass.
  const auto &rows = tree_.visible();
  if (!area.empty() && line_height > 0.0f) {
    const std::size_t viewport = std::max<std::size_t>(
        1, static_cast<std::size_t>(area.h / line_height));
    first_row_ = list_view::clamp_first_row(first_row_, rows.size(), viewport);
  }
  return list_view::window(area, line_height, rows.size(), first_row_);
}

void File_tree_view::update_metrics(render::Backend &backend,
                                    const Rect &rect) {
  line_height_ = backend.line_height();
  const std::size_t previous_viewport = viewport_rows_;
  const Measure metrics = measure(rect, line_height_);
  viewport_rows_ = metrics.viewport_rows;
  // Only shrink between passes: render() re-establishes drawn_rows_ for
  // every pass it runs, and raising it back here would make rows an
  // aborted pass never painted clickable until the next render.
  drawn_rows_ = std::min(drawn_rows_, metrics.drawn_rows);
  // Only a geometry change re-reveals the selection unconditionally: doing it
  // every frame would snap the view back after a wheel scroll away from the
  // selection. A selection moved from outside still reveals in render().
  if (metrics.viewport_rows != previous_viewport) {
    ensure_selection_visible();
    revealed_index_ = tree_.selected_index();
  }
}

void File_tree_view::bind_default_keys(
    const command::CommandRegistry &commands) {
  // The list vocabulary every panel shares: vim motions on the left, the
  // arrows as plain aliases, Enter to act, Esc to hand the keyboard back.
  static constexpr Binding kDefaults[] = {
      {"j", "list_next"},
      {"<down>", "list_next"},
      {"k", "list_prev"},
      {"<up>", "list_prev"},
      {"h", "list_collapse"},
      {"<left>", "list_collapse"},
      {"l", "list_expand"},
      {"<right>", "list_expand"},
      {"<ret>", "list_activate"},
      {"<esc>", "focus_editor"},
      {"<wheel-up>", "list_scroll_up"},
      {"<wheel-down>", "list_scroll_down"},
      // File operations on the selected row. They are ordinary panel-layer
      // entries, so otter.panel.bind can override any of them later.
      {"a", "file_new"},
      {"A", "file_new_dir"},
      {"d", "file_delete"},
      {"<f2>", "file_rename"},
      {"c", "file_copy"},
      {"m", "file_move"},
      // The context-menu gesture is an ordinary panel-layer row, so
      // otter.panel.bind can rebind or unbind it like every other row.
      {"<mouse-right>", "filetree_menu"},
  };
  bind_defaults(keymap_, commands, kDefaults);
}

const file::TreeNode *File_tree_view::selected_node() const {
  const std::optional<std::size_t> index = tree_.selected_index();
  if (!index)
    return nullptr;
  return tree_.visible()[*index];
}

void File_tree_view::ensure_selection_visible() {
  const auto &rows = tree_.visible();
  const std::optional<std::size_t> index = tree_.selected_index();
  if (!index) {
    first_row_ =
        list_view::clamp_first_row(first_row_, rows.size(), viewport_rows_);
    return;
  }
  first_row_ = list_view::scroll_to_show(first_row_, *index, rows.size(),
                                         viewport_rows_);
}

void File_tree_view::reveal_if_selection_changed(
    std::optional<std::size_t> index) {
  if (index == revealed_index_)
    return;
  revealed_index_ = index;
  ensure_selection_visible();
}

std::size_t File_tree_view::depth_of(const std::filesystem::path &path,
                                     std::size_t base) const {
  // Both paths are absolute and normalized (the model guarantees it), so the
  // component-count difference is exactly the depth below the root.
  const auto level =
      static_cast<std::size_t>(std::distance(path.begin(), path.end()));
  // Root children sit at level == base + 1 and are the depth-0 rows.
  if (level <= base + 1)
    return 0;
  return level - base - 1;
}

void File_tree_view::list_next() {
  tree_.select_next();
  ensure_selection_visible();
}

void File_tree_view::list_prev() {
  tree_.select_prev();
  ensure_selection_visible();
}

void File_tree_view::list_expand() {
  const file::TreeNode *node = selected_node();
  if (node != nullptr && node->is_dir)
    tree_.expand(node->path);
  ensure_selection_visible();
}

void File_tree_view::list_collapse() {
  const file::TreeNode *node = selected_node();
  if (node != nullptr && node->is_dir && node->expanded) {
    tree_.collapse(node->path);
    ensure_selection_visible();
    return;
  }
  // h/left on an already closed row walks up, the vim tree convention.
  list_parent();
}

void File_tree_view::list_parent() {
  const file::TreeNode *node = selected_node();
  if (node == nullptr)
    return;
  const std::filesystem::path parent = node->path.parent_path();
  for (const file::TreeNode *candidate : tree_.visible()) {
    if (candidate->path == parent) {
      tree_.select(candidate->path);
      break;
    }
  }
  // A top-level row's parent is the hidden root: nothing to select.
  ensure_selection_visible();
}

void File_tree_view::list_activate() {
  const file::TreeNode *node = selected_node();
  if (node == nullptr)
    return;
  if (node->is_dir) {
    tree_.toggle(node->path);
    ensure_selection_visible();
    return;
  }
  if (activate_)
    static_cast<void>(activate_(node->path));
}

void File_tree_view::list_scroll_up() {
  first_row_ = first_row_ == 0 ? 0 : first_row_ - 1;
  first_row_ = list_view::clamp_first_row(first_row_, tree_.visible().size(),
                                          viewport_rows_);
}

void File_tree_view::list_scroll_down() {
  first_row_ = list_view::clamp_first_row(
      first_row_ + 1, tree_.visible().size(), viewport_rows_);
}

bool File_tree_view::on_mouse_press(float local_x, float local_y,
                                    unsigned clicks, std::uint8_t mods) {
  (void)local_x; // the whole row width is the hit target
  (void)mods;
  if (clicks > 1)
    return false; // the first click already acted
  const auto row = row_under(local_y);
  if (!row)
    return false; // below the last row: keep the selection
  // Selection follows the click before it acts (a directory toggle and a
  // file open both keep the clicked row selected).
  tree_.select(tree_.visible()[*row]->path);
  ensure_selection_visible();
  list_activate();
  return true;
}

std::optional<std::size_t> File_tree_view::row_under(float local_y) const {
  const auto &rows = tree_.visible();
  // Only the full rows the last pass drew are clickable; the partial strip
  // below them is blank, so a press there is "no row" (on_mouse_press keeps
  // the selection; the context menu opens nothing).
  const std::size_t row_count = std::min(rows.size(), first_row_ + drawn_rows_);
  return list_view::row_at(local_y, line_height_, first_row_, row_count);
}

std::size_t File_tree_view::depth_at(std::size_t row) const {
  const auto &rows = tree_.visible();
  if (row >= rows.size())
    return 0; // out of range: the render pass's own guard
  // The root's component count does not change during a pass — the same
  // hoist the render pass uses before its per-row depth_of calls.
  const std::size_t base = static_cast<std::size_t>(
      std::distance(tree_.root().begin(), tree_.root().end()));
  return depth_of(rows[row]->path, base);
}

bool File_tree_view::reveal(const std::filesystem::path &path) {
  // select_path loads the directories on the way and opens the ancestors, so
  // a nested path that was never materialized still becomes visible.
  if (!tree_.select_path(path))
    return false;
  ensure_selection_visible();
  return true;
}

bool File_tree_view::expand_path(const std::filesystem::path &path) {
  // Materialize first: Tree::expand only sees nodes that a previous
  // expand/select already loaded.
  if (!tree_.select_path(path))
    return false;
  const bool expanded = tree_.expand(path);
  ensure_selection_visible();
  return expanded;
}

bool File_tree_view::collapse_path(const std::filesystem::path &path) {
  // Tree::collapse happily flips the flag on a file node; the Lua contract
  // says collapse is a directory operation only.
  std::error_code ec;
  if (!std::filesystem::is_directory(path, ec) || ec)
    return false;
  if (!tree_.select_path(path))
    return false;
  const bool collapsed = tree_.collapse(path);
  ensure_selection_visible();
  return collapsed;
}

bool File_tree_view::toggle_path(const std::filesystem::path &path) {
  if (!tree_.select_path(path))
    return false;
  const bool toggled = tree_.toggle(path);
  ensure_selection_visible();
  return toggled;
}

bool File_tree_view::set_icons(const std::vector<Icon_override> &rows,
                               std::string *error) {
  // Validate and resolve every row before touching icons_: a malformed row
  // must reject the whole table, matching the binder's value contract.
  struct Resolved {
    bool extension = false;
    Icon_override row;
  };
  std::vector<Resolved> resolved;
  resolved.reserve(rows.size());
  for (const Icon_override &row : rows) {
    if (row.key.empty()) {
      if (error != nullptr)
        *error = "icon key must not be empty";
      return false;
    }
    // Keys name a file or an extension, never a path: a separator would make
    // the merge target ambiguous.
    if (row.key.find('/') != std::string::npos ||
        row.key.find('\\') != std::string::npos) {
      if (error != nullptr)
        *error = "icon key '" + row.key + "' must be a name or extension";
      return false;
    }
    if (row.icon.glyph.empty()) {
      if (error != nullptr)
        *error = "icon '" + row.key + "' needs a glyph";
      return false;
    }
    Icon_override full = row;
    const bool extension = icon_key_is_extension(row.key);
    if (!full.style_given)
      full.icon.style = icon_default_style(icons_, row.key);
    resolved.push_back(Resolved{extension, std::move(full)});
  }
  // Every row validated: apply in order. Repeated calls accumulate on top of
  // the built-ins and of earlier calls.
  for (Resolved &entry : resolved) {
    if (entry.extension)
      icons_.set_extension(entry.row.key, std::move(entry.row.icon));
    else
      icons_.set_name(entry.row.key, std::move(entry.row.icon));
  }
  return true;
}

} // namespace otter::ui

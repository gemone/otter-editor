// Shared chrome geometry and colors. The editor body and App's overlays
// (status bar, LSP popups, M-x) must agree on the margins, the gutter pad
// and the panel palette, or the chrome will drift apart between panels.

#pragma once

#include <string_view>

#include "render/render.h"

namespace otter::ui {

// Resolve a named theme style to a Color. A null table (headless render) or a
// theme that omits the name yields the caller's fallback, so an old user theme
// keeps today's exact pixels. This is the one lookup every chrome surface
// shares (gutter, tree, separator, scrollbars, overlays).
inline render::Color resolve_color(const render::StyleTable *styles,
                                   std::string_view name,
                                   render::Color fallback) {
  if (styles == nullptr)
    return fallback;
  const std::uint32_t id = styles->find(name);
  if (id == render::StyleTable::kDefaultStyleId)
    return fallback;
  return render::color_of(styles->get(id));
}

// Blank space around the text on all sides (draw + row-count math).
inline constexpr float kMargin = 40.0f;
// The content area ends a little above the status bar so the last row does
// not touch it.
inline constexpr float kBottomPad = 10.0f;
// Line-number gutter: digits right-align at gutter_width - kGutterPad.
inline constexpr float kGutterPad = 8.0f;

// Chrome colors: panels (gutter, status bar) sit slightly darker than the
// text background; the current line gets a solid, slightly brighter band
// (no translucency needed).
inline constexpr render::Color kPanelBg{24, 24, 24, 255};
inline constexpr render::Color kSeparator{52, 52, 52, 255};
inline constexpr render::Color kCurrentLineBg{45, 45, 45, 255};
// Selection band fallback. The file tree resolves tree.selection first (then
// the legacy "selection" name) and keeps this colour when a theme names
// neither, so a selected row stays a distinct, translucent blue unlike the
// gutter's line-number tint.
inline constexpr render::Color kSelectionBg{64, 96, 200, 90};
// Search matches that are not the current selection: SOLID (not
// translucent) so the highlight reads as a mark, not a background wash.
inline constexpr render::Color kSearchMatchBg{122, 100, 36, 255};
// Focused non-editor panels draw this 2px accent on their top edge (theme
// override: panel.focus).
inline constexpr render::Color kPanelFocusAccent{90, 140, 220, 255};
inline constexpr render::Color kLineNoFg{120, 120, 120, 255};
inline constexpr render::Color kLineNoCurFg{208, 208, 208, 255};

// Tab strip (stage 14 F3): the bar sits at the editor panel's top and takes
// layout space (unlike the overlay scrollbars), so the body's origin depends
// on kTabBarHeight staying in one place — here, with the shared chrome
// geometry App's layout maths read. The strip's own widths, pads and colors
// live in tab_bar.h beside the module that uses them.
inline constexpr float kTabBarHeight = 28.0f;

} // namespace otter::ui

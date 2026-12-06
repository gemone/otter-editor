// The tab strip (stage 14 F3): geometry, hit test and paint for the bar of
// open-buffer tabs at the editor panel's top. Mirrors the scrollbar split —
// the maths are pure (ui/layout.h, ui/metrics.h and the constants below),
// the paint takes the Backend interface — but the strip is NOT an overlay:
// it takes layout space, so the editor body's rect is the panel rect minus
// kTabBarHeight everywhere (draw, update_metrics and the byte mapping all
// read the same shrunk rect).

#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "render/render.h"
#include "ui/layout.h"

namespace otter::ui {

// Tab-only constants live beside the module that uses them (the
// scrollbar.h/icons.h precedent), not in metrics.h. kTabBarHeight stays
// there because App's layout maths read it with the shared chrome geometry;
// nothing below the strip touches.
inline constexpr float kTabMinWidth = 80.0f;
inline constexpr float kTabMaxWidth = 200.0f;
inline constexpr float kTabPad = 12.0f;
inline constexpr float kTabCloseZone = 18.0f;
inline constexpr std::size_t kTabMaxVisible = 10;
// The dirty tab's bullet and ×: the notice lane's amber, defined ONCE here —
// app.cpp's kNoticeFg aliases this constant, so the two surfaces cannot
// drift apart.
inline constexpr render::Color kTabDirtyFg{230, 192, 100, 255};

// One tab as the App builds it: the title, its flags and the PRE-MEASURED
// title width (the caller owns text metrics — tests pass constants, App
// measures with the frame's font — so this module needs no Backend to lay
// out).
struct Tab_bar_item {
  std::string name;
  bool modified = false;
  bool active = false;
  float width = 0.0f; // pre-measured title width in px
};

struct Tab_bar_entry {
  std::size_t index = 0; // position in the caller's item list
  Rect tab;              // switch zone (the close zone sits inside it)
  Rect close;            // the × zone: the tab's right kTabCloseZone px
};

struct Tab_bar_geometry {
  Rect strip; // the full bar: {container.x, container.y, w, kTabBarHeight}
  std::vector<Tab_bar_entry> entries;
  // Items hidden on each side. The window follows the ACTIVE tab, so both
  // can be true; each side draws its own "…" marker and `truncated` is just
  // their union (kept for older callers/tests).
  bool overflow_before = false;
  bool overflow_after = false;
  bool truncated = false; // overflow_before || overflow_after
};

// Lay the strip out left to right in `container` (the editor panel's rect;
// the strip sits at its top, never taller than the panel). A tab's width is
// clamp(title + 2*kTabPad + kTabCloseZone, kTabMinWidth, kTabMaxWidth): the
// × zone lives INSIDE the tab, so the whole tab spans [80, 200] px and the
// title gets whatever the × zone leaves. Laying stops at the first tab whose
// right edge would exceed the strip (never overdraw); the cap applies before
// the width stop, so exactly kTabMaxVisible short tabs lay even on a wide
// strip — items beyond either limit sit behind the drawn "…" (geo.truncated).
// `first` pins the window's start for a caller that owns a scroll offset;
// the default keeps the active-follow behavior (the window slides so the
// active tab's row is laid).
Tab_bar_geometry compute_tab_bar(Rect container,
                                 const std::vector<Tab_bar_item> &items,
                                 std::optional<std::size_t> first = std::nullopt);

// What a press at (x, y) means, or nullopt: no tab (the strip's remainder
// and the "…" zone carry no meaning of their own — the App consumes such a
// press so it never falls through to the caret mapping). The × zone is
// hit-tested before the switch zone: it sits inside the tab's rect, so a
// switch check would otherwise swallow it.
struct Tab_bar_hit {
  std::size_t index = 0;
  bool close = false;
};
std::optional<Tab_bar_hit> tab_bar_hit(const Tab_bar_geometry &geo, float x,
                                       float y);

// The strip's palette, resolved by the caller (App) through the shared
// ui::resolve_color convention — the strip never reads the StyleTable
// itself, exactly like editor_view resolves its chrome keys once per frame
// and paints from locals. A theme that names none of these keys keeps the
// fallback constants, so today's pixels survive.
struct Tab_bar_palette {
  render::Color bg;              // the strip band
  render::Color active_bg;       // the active tab's band
  render::Color accent;          // the active tab's bottom 2 px accent
  render::Color title_fg;        // an inactive tab's title and an idle ×
  render::Color active_title_fg; // the active tab's (brighter) title
  render::Color dirty_fg;        // the dirty bullet and a dirty tab's ×
};

// Paint the strip: background, per-tab background/title/bullet/×, the active
// tab's bottom accent and the side ellipses (overflow_before/after). Long
// titles ellipsize to their tab's content width (the Backend has no clip rect;
// an unpainted prefix would overdraw the × zone and the neighbouring tab).
void draw_tab_bar(render::Backend &backend, const Tab_bar_geometry &geo,
                  const std::vector<Tab_bar_item> &items,
                  const Tab_bar_palette &palette);

// The title draw_tab_bar actually paints for `text` within `max_w`: `text`
// itself when it measures in, otherwise the widest UTF-8-safe prefix plus
// "…". Exposed for the tests (text_fit.h precedent), which pin the Backend
// to a deterministic fake instead of a font.
std::string fit_text(const render::Backend &backend, std::string_view text,
                     float max_w);

} // namespace otter::ui

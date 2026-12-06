#include "ui/tab_bar.h"

#include <algorithm>
#include <string_view>

#include "render/render.h"
#include "ui/metrics.h"
#include "ui/text_fit.h"

namespace otter::ui {

Tab_bar_geometry compute_tab_bar(Rect container,
                                 const std::vector<Tab_bar_item> &items,
                                 std::optional<std::size_t> first) {
  Tab_bar_geometry out;
  // min(): a panel shorter than the strip would still get a 28 px strip
  // hanging below it, drawing (and eating clicks) over whatever panel sits
  // under the strip's bottom edge.
  out.strip = Rect{container.x, container.y, container.w,
                   std::min(container.h, kTabBarHeight)};
  if (container.empty() || items.empty())
    return out;

  // The cap applies BEFORE the width stop: with 15 short tabs on a wide
  // strip, exactly kTabMaxVisible lay and the rest stay behind the "…".
  const float right = out.strip.x + out.strip.w;
  // Room a leading "…" takes when the window starts past the first tab.
  constexpr float kOverflowReserve = 18.0f;
  const auto layout_from = [&](std::size_t start) {
    std::vector<Tab_bar_entry> entries;
    entries.reserve(kTabMaxVisible);
    float cursor =
        out.strip.x + kTabPad + (start > 0 ? kOverflowReserve : 0.0f);
    for (std::size_t i = start;
         i < items.size() && entries.size() < kTabMaxVisible; ++i) {
      const Tab_bar_item &item = items[i];
      const float w = std::clamp(item.width + 2.0f * kTabPad + kTabCloseZone,
                                 kTabMinWidth, kTabMaxWidth);
      // Stop at the first tab that does not fully fit: laying a clipped
      // tab would put its × zone outside the strip.
      if (cursor + w > right)
        break;
      Tab_bar_entry entry;
      entry.index = i;
      entry.tab = Rect{cursor, out.strip.y, w, out.strip.h};
      entry.close = Rect{cursor + w - kTabCloseZone, out.strip.y, kTabCloseZone,
                         out.strip.h};
      entries.push_back(entry);
      cursor += w;
    }
    return entries;
  };
  const auto width_of = [&](std::size_t index) {
    return std::clamp(items[index].width + 2.0f * kTabPad + kTabCloseZone,
                      kTabMinWidth, kTabMaxWidth);
  };
  if (first.has_value()) {
    // An explicit window start: lay from there (clamped), no active-follow
    // -- the caller owns the window (the strip's wheel scrolling).
    const std::size_t start =
        std::min(first.value(), items.size() > 0 ? items.size() - 1 : 0);
    out.entries = layout_from(start);
    out.overflow_before = !out.entries.empty() && out.entries.front().index > 0;
    out.overflow_after =
        !out.entries.empty() && out.entries.back().index + 1 < items.size();
    out.truncated = (out.entries.empty() && !items.empty()) ||
                    out.overflow_before || out.overflow_after;
    return out;
  }
  out.entries = layout_from(0);
  // The ACTIVE tab must stay on screen: with more tabs than the strip can
  // show, build the window starting AT the active row, then prepend earlier
  // rows while they still fit. Keyboard switching always reveals its target,
  // and a press can reach it.
  std::size_t active_index = items.size();
  for (std::size_t i = 0; i < items.size(); ++i) {
    if (items[i].active) {
      active_index = i;
      break;
    }
  }
  if (active_index < items.size()) {
    const auto visible = [&] {
      for (const Tab_bar_entry &entry : out.entries)
        if (entry.index == active_index)
          return true;
      return false;
    };
    if (!visible()) {
      out.entries = layout_from(active_index);
      std::size_t start = active_index;
      while (!out.entries.empty() && out.entries.size() < kTabMaxVisible &&
             start > 0) {
        const float previous_w = width_of(start - 1);
        const float base =
            out.strip.x + kTabPad + (start - 1 > 0 ? kOverflowReserve : 0.0f);
        const float shift = base + previous_w - out.entries.front().tab.x;
        const float last_right =
            out.entries.back().tab.x + out.entries.back().tab.w + shift;
        if (last_right > right)
          break;
        for (Tab_bar_entry &entry : out.entries) {
          entry.tab.x += shift;
          entry.close.x += shift;
        }
        Tab_bar_entry previous;
        previous.index = start - 1;
        previous.tab = Rect{base, out.strip.y, previous_w, out.strip.h};
        previous.close = Rect{base + previous_w - kTabCloseZone, out.strip.y,
                              kTabCloseZone, out.strip.h};
        out.entries.insert(out.entries.begin(), previous);
        --start;
      }
    }
  }
  out.overflow_before = !out.entries.empty() && out.entries.front().index > 0;
  out.overflow_after =
      !out.entries.empty() && out.entries.back().index + 1 < items.size();
  // Too narrow for even the active tab: nothing is laid, and neither side
  // gets a marker (there is no stranger tab to point at).
  out.truncated = (out.entries.empty() && !items.empty()) ||
                  out.overflow_before || out.overflow_after;
  return out;
}

std::optional<Tab_bar_hit> tab_bar_hit(const Tab_bar_geometry &geo, float x,
                                       float y) {
  if (!geo.strip.contains(x, y))
    return std::nullopt;
  // Tabs are disjoint, so one pass with the close check leading is exact.
  for (const Tab_bar_entry &entry : geo.entries) {
    if (entry.close.contains(x, y))
      return Tab_bar_hit{entry.index, /*close=*/true};
    if (entry.tab.contains(x, y))
      return Tab_bar_hit{entry.index, /*close=*/false};
  }
  // The strip's remainder and the "…" zone: no tab, so the App consumes the
  // press itself (never byte_at).
  return std::nullopt;
}

std::string fit_text(const render::Backend &backend, std::string_view text,
                     float max_w) {
  constexpr std::string_view kEllipsis = "\xe2\x80\xa6"; // U+2026
  const float ellipsis_w = backend.measure_text(kEllipsis);
  const text_fit::Ellipsized fit =
      text_fit::ellipsize(text, max_w, ellipsis_w, [&](std::string_view s) {
        return backend.measure_text(s);
      });
  if (!fit.truncated)
    return std::string(fit.prefix);
  return std::string(fit.prefix) + std::string(kEllipsis);
}

void draw_tab_bar(render::Backend &backend, const Tab_bar_geometry &geo,
                  const std::vector<Tab_bar_item> &items,
                  const Tab_bar_palette &palette) {
  if (geo.strip.empty())
    return;
  // The panels painted before this call: the strip covers the body's top
  // rows, so it must paint AFTER the panel loop but BEFORE the seams.
  backend.draw_rect(geo.strip.x, geo.strip.y, geo.strip.w, geo.strip.h,
                    palette.bg);
  const float text_y =
      geo.strip.y + (geo.strip.h - backend.line_height()) / 2.0f;
  constexpr std::string_view close_glyph =
      "\xc3\x97"; // U+00D7 MULTIPLICATION SIGN
  constexpr std::string_view bullet = "\xe2\x80\xa2";   // U+2022 BULLET
  constexpr std::string_view ellipsis = "\xe2\x80\xa6"; // U+2026 ELLIPSIS
  const float close_w = backend.measure_text(close_glyph);
  const float bullet_w = backend.measure_text(bullet);
  // A leading "…" marks tabs scrolled out of view on the left (the active
  // tab is always inside the window, so a long tab list follows it).
  if (geo.overflow_before) {
    backend.draw_text(geo.strip.x + kTabPad, text_y, ellipsis,
                      palette.title_fg);
  }
  for (const Tab_bar_entry &entry : geo.entries) {
    const Tab_bar_item &item = items[entry.index];
    // The title's room: the tab minus both pads and the × zone. A dirty tab
    // also reserves room for its bullet, so the bullet can never land
    // outside the tab (it drew past the × zone on clamped tabs before).
    const float content_w = entry.tab.w - 2.0f * kTabPad - kTabCloseZone;
    const float title_room =
        item.modified ? content_w - (4.0f + bullet_w) : content_w;
    const std::string title = fit_text(backend, item.name, title_room);
    // Active tab: slightly brighter background plus a 2px accent on the
    // strip's bottom edge (the same accent geometry the panel focus line
    // uses, so the two read as one system).
    if (item.active) {
      backend.draw_rect(entry.tab.x, entry.tab.y, entry.tab.w, entry.tab.h,
                        palette.active_bg);
      backend.draw_rect(entry.tab.x, entry.tab.y + entry.tab.h - 2.0f,
                        entry.tab.w, 2.0f, palette.accent);
      backend.draw_text(entry.tab.x + kTabPad, text_y, title,
                        palette.active_title_fg);
    } else {
      backend.draw_text(entry.tab.x + kTabPad, text_y, title, palette.title_fg);
    }
    // Dirty marker: a bullet right after the painted title, amber like the
    // notice lane's warning colour, and the × turns amber with it.
    if (item.modified)
      backend.draw_text(entry.tab.x + kTabPad + backend.measure_text(title) +
                            4.0f,
                        text_y, bullet, palette.dirty_fg);
    backend.draw_text(entry.close.x + (kTabCloseZone - close_w) / 2.0f, text_y,
                      close_glyph,
                      item.modified ? palette.dirty_fg : palette.title_fg);
  }
  // Truncation ellipsis: after the last laid tab, only while it fits.
  if (geo.overflow_after) {
    const float ex = geo.entries.empty() ? geo.strip.x + kTabPad
                                         : geo.entries.back().tab.x +
                                               geo.entries.back().tab.w + 4.0f;
    if (ex + backend.measure_text(ellipsis) <= geo.strip.x + geo.strip.w)
      backend.draw_text(ex, text_y, ellipsis, palette.title_fg);
  }
}

} // namespace otter::ui

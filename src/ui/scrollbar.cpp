#include "ui/scrollbar.h"

#include <algorithm>
#include <cmath>

namespace otter::ui {

namespace {

float round_px(float v) { return static_cast<float>(std::lround(v)); }
float axis_origin(const Rect &r, bool vertical) { return vertical ? r.y : r.x; }
float axis_len(const Rect &r, bool vertical) { return vertical ? r.h : r.w; }

// One axis's bar. The thumb length is the page fraction of the track; the
// thumb's offset is the position fraction of the FREE travel (so the last
// page puts the thumb flush against the far end).
Scrollbar_bar make_bar(const Rect &track, const Scrollbar_metrics &metrics,
                       bool allowed, bool vertical) {
  Scrollbar_bar bar;
  bar.track = track;
  if (!allowed || track.empty())
    return bar;

  const float track_len = axis_len(track, vertical);
  if (track_len <= 0.0f)
    return bar;
  const float page = std::clamp(metrics.page, 0.0f, 1.0f);
  if (page >= 1.0f)
    return bar; // the whole content fits: nothing to scroll

  bar.visible = true;
  const float min_thumb = std::min(kScrollbarMinThumb, track_len);
  // Round the thumb length ONCE and derive travel from that same value:
  // scrollbar_fraction reads the length back from bar.thumb, so rounding
  // twice here would let the two functions disagree by a pixel (a bar that
  // looks full could still report travel and snap the view).
  const float thumb_len =
      round_px(std::clamp(page * track_len, min_thumb, track_len));
  const float travel = std::max(0.0f, track_len - thumb_len);
  // Position is clamped to the scrollable range: the thumb never leaves
  // the track even if the caller's fraction is stale after an edit.
  const float position = std::clamp(metrics.position, 0.0f, 1.0f - page);
  const float scroll = position / (1.0f - page); // page < 1 here
  const float track_start = axis_origin(track, vertical);
  // Clamp the near edge first, then round both edges and clamp the far one
  // so a rounded thumb never pokes one pixel past the panel edge.
  const float start = std::clamp(track_start + scroll * travel, track_start,
                                 track_start + track_len - thumb_len);
  const float top = round_px(start);
  const float bottom =
      std::min(round_px(track_start + track_len), round_px(start + thumb_len));
  const float length = std::max(0.0f, bottom - top);

  if (vertical) {
    bar.thumb = Rect{round_px(track.x), top, round_px(track.w), length};
  } else {
    bar.thumb = Rect{top, round_px(track.y), length, round_px(track.h)};
  }
  return bar;
}

} // namespace

Scrollbar_geometry compute_scrollbars(const Scrollbar_input &in) {
  Scrollbar_geometry out;
  if (in.panel.empty())
    return out;
  // A panel narrower/shorter than the nominal strip gets the smaller
  // dimension (never a negative or oversized overlay).
  const float thickness =
      std::min({kScrollbarThickness, in.panel.w, in.panel.h});
  if (thickness <= 0.0f)
    return out;

  const Rect vtrack{in.panel.x + in.panel.w - thickness, in.panel.y, thickness,
                    in.panel.h};
  const Rect htrack{in.panel.x, in.panel.y + in.panel.h - thickness, in.panel.w,
                    thickness};

  out.vertical = make_bar(vtrack, in.vertical, in.vertical_allowed, true);
  out.horizontal =
      make_bar(htrack, in.horizontal, in.horizontal_allowed, false);
  return out;
}

Scroll_axis scrollbar_hit(const Scrollbar_geometry &geo, float x, float y) {
  // Horizontal first: the bottom-right corner belongs to it by design.
  if (geo.horizontal.visible && geo.horizontal.track.contains(x, y))
    return Scroll_axis::horizontal;
  if (geo.vertical.visible && geo.vertical.track.contains(x, y))
    return Scroll_axis::vertical;
  return Scroll_axis::none;
}

float scrollbar_travel(const Scrollbar_bar &bar, Scroll_axis axis) {
  if (!bar.visible)
    return 0.0f;
  const bool vertical = axis == Scroll_axis::vertical;
  return std::max(0.0f, axis_len(bar.track, vertical) -
                            axis_len(bar.thumb, vertical));
}

float scrollbar_fraction(const Scrollbar_bar &bar, Scroll_axis axis,
                         float pointer) {
  if (!bar.visible)
    return 0.0f;
  const bool vertical = axis == Scroll_axis::vertical;
  const float thumb_len = axis_len(bar.thumb, vertical);
  const float travel = scrollbar_travel(bar, axis);
  if (travel <= 0.0f)
    return 0.0f; // a full-length thumb has no travel: nothing to map
  return std::clamp(
      (pointer - axis_origin(bar.track, vertical) - thumb_len / 2.0f) / travel,
      0.0f, 1.0f);
}

} // namespace otter::ui

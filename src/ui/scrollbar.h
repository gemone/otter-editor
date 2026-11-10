// Overlay scrollbar geometry and pointer mapping — pure maths, no Backend,
// no SDL. The panel feeds it per-frame metrics and paints the result; the
// unit suite exercises the same formulas without a window.
//
// Both axes are overlays: they take no layout space and hide themselves
// when there is nothing to scroll (page >= 1). Vertical positions are BYTE
// proportions over the document, not visual-row indices: a streamed file
// has no cheap total row count, and a document line drag must land on the
// same byte regardless of wrapping.

#pragma once

#include <cstdint>

#include "ui/layout.h"

namespace otter::ui {

// Overlay thickness (the hit zone is this strip at the panel's right/bottom
// edge) and the smallest thumb the eye can grab. The minimum matches the
// spec's 24 px so a sparse page stays draggable by hand.
inline constexpr float kScrollbarThickness = 10.0f;
inline constexpr float kScrollbarMinThumb = 24.0f;

enum class Scroll_axis : std::uint8_t { none, vertical, horizontal };

// A bar's scroll state as fractions in [0, 1]: position is the fraction of
// content before the viewport, page is the fraction the viewport shows.
struct Scrollbar_metrics {
  float position = 0.0f;
  float page = 0.0f;
};

// One axis's inputs. The panel builds this from its rect and the current
// anchor; `*_allowed` lets the caller suppress an axis outright (e.g. the
// horizontal bar never exists while soft wrap is on).
struct Scrollbar_input {
  Rect panel;
  Scrollbar_metrics vertical;
  Scrollbar_metrics horizontal;
  bool vertical_allowed = false;
  bool horizontal_allowed = false;
};

struct Scrollbar_bar {
  Rect track; // the full strip (also the hit zone)
  Rect thumb; // the draggable part; zero when hidden
  bool visible = false;
};

struct Scrollbar_geometry {
  Scrollbar_bar vertical;
  Scrollbar_bar horizontal;
};

// Compute both bars. A bar is visible when its axis is allowed and the page
// shows less than all of the content. The thumb shrinks with the page but
// never below kScrollbarMinThumb (or the track, on a tiny panel).
Scrollbar_geometry compute_scrollbars(const Scrollbar_input &in);

// Axis under a pointer position, or none. The corner is shared by both
// strips, so the horizontal bar is tested first — the corner prefers it.
Scroll_axis scrollbar_hit(const Scrollbar_geometry &geo, float x, float y);

// Free travel in pixels (track length minus thumb length); 0 when the bar is
// hidden or its thumb fills the track. Callers use this to treat a drag on a
// visually full bar as a no-op instead of mapping the pointer onto a 0-length
// travel (which would snap the view to the top).
float scrollbar_travel(const Scrollbar_bar &bar, Scroll_axis axis);

// Thumb travel fraction under `pointer` (x for horizontal, y for vertical):
// 0 is the track's near edge, 1 the far one. The pointer is taken to grab
// the thumb's centre, so pressing the thumb itself does not jump.
float scrollbar_fraction(const Scrollbar_bar &bar, Scroll_axis axis,
                         float pointer);

} // namespace otter::ui

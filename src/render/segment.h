// One drawable run of a line: text plus the style id resolved from the
// property spans covering it. Renderers draw segments back to back.

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "document/property.h"
#include "render/style.h"

namespace otter::render {

struct Segment {
  std::string text;
  std::uint32_t style_id = 0;
  bool is_shadow = false; // reserved for stage 13 shadow text
  std::size_t doc_offset = 0;
};

struct LineData {
  std::size_t doc_offset = 0;
  std::vector<Segment> segments;
};

// Splits one line at property boundaries and assigns the highest-priority
// covering property's "face" to each run. A numeric face is a style id
// (syntax, diagnostics); a string face is a style NAME (script rules) and
// resolves through `styles` — null leaves it at the default style.
// Invisible runs are omitted.
std::vector<Segment>
build_segments(std::string_view text, std::size_t line_start_byte,
               const std::vector<document::PropertySpan> &props,
               const StyleTable *styles = nullptr);

} // namespace otter::render

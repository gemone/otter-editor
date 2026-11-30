#include "render/segment.h"

#include <algorithm>

#include "render/render.h"

namespace otter::render {

namespace {

const document::PropertySpan *
best_cover(const std::vector<document::PropertySpan> &props, std::size_t start,
           std::size_t end) {
  const document::PropertySpan *best = nullptr;
  for (const auto &prop : props) {
    if (prop.start_byte > start || prop.end_byte < end)
      continue;
    // Same priority: the later insertion wins.
    if (best == nullptr || prop.priority >= best->priority)
      best = &prop;
  }
  return best;
}

std::uint32_t face_of(const document::PropertySpan *prop,
                      const StyleTable *styles) {
  if (prop == nullptr)
    return 0;
  const auto it = prop->props.find("face");
  if (it == prop->props.end())
    return 0;
  if (const auto *id = std::get_if<std::uint32_t>(&it->second))
    return *id;
  // Script rules name faces ("keyword", "comment"): the caller's style
  // table resolves them, and an unknown name falls back to the default.
  if (styles == nullptr)
    return 0;
  if (const auto *name = std::get_if<std::string>(&it->second))
    return styles->find(*name);
  return 0;
}

bool invisible(const document::PropertySpan *prop) {
  if (prop == nullptr)
    return false;
  const auto it = prop->props.find("invisible");
  if (it == prop->props.end())
    return false;
  if (const auto *flag = std::get_if<bool>(&it->second))
    return *flag;
  return false;
}

} // namespace

std::vector<Segment>
build_segments(std::string_view text, std::size_t line_start_byte,
               const std::vector<document::PropertySpan> &props,
               const StyleTable *styles) {
  std::vector<std::size_t> bounds{0, text.size()};
  bounds.reserve(2 + props.size() * 2);
  for (const auto &prop : props) {
    const std::size_t from = prop.start_byte <= line_start_byte
                                 ? 0
                                 : prop.start_byte - line_start_byte;
    const std::size_t to =
        prop.end_byte <= line_start_byte ? 0 : prop.end_byte - line_start_byte;
    bounds.push_back(std::min(from, text.size()));
    bounds.push_back(std::min(to, text.size()));
  }
  std::sort(bounds.begin(), bounds.end());
  bounds.erase(std::unique(bounds.begin(), bounds.end()), bounds.end());

  std::vector<Segment> out;
  out.reserve(bounds.size());
  for (std::size_t i = 0; i + 1 < bounds.size(); ++i) {
    const std::size_t from = bounds[i];
    const std::size_t to = bounds[i + 1];
    if (from == to)
      continue;
    const document::PropertySpan *prop =
        best_cover(props, line_start_byte + from, line_start_byte + to);
    if (invisible(prop))
      continue;
    const std::uint32_t style_id = face_of(prop, styles);
    // Coalesce with the previous run when the resolved STYLE is the same AND
    // the bytes are contiguous: two adjacent property boundaries that resolve
    // to one face (nested captures, a rule span inside a syntax span) cost
    // one draw call, not two. The contiguity check is load-bearing — an
    // invisible run in between is SKIPPED, and merging across its gap would
    // shift the rest of the line left.
    if (!out.empty() && out.back().style_id == style_id &&
        out.back().doc_offset + out.back().text.size() ==
            line_start_byte + from) {
      out.back().text.append(text.substr(from, to - from));
      note_segment();
      continue;
    }
    Segment segment;
    segment.text = std::string(text.substr(from, to - from));
    segment.style_id = style_id;
    segment.doc_offset = line_start_byte + from;
    note_segment();
    out.push_back(std::move(segment));
  }
  return out;
}

} // namespace otter::render

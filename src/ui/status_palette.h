// The status-mark colours shared by the file tree and the git panel: one
// letter -> one resolved theme colour. `status.fg` is the shared fallback, so
// a theme that omits a message/diagnostic key still marks rows legibly.
#pragma once

#include "ui/metrics.h"

namespace otter::ui {

struct Mark_palette {
  render::Color error;
  render::Color warn;
  render::Color success;
  render::Color info;
  render::Color base;
};

inline Mark_palette mark_palette(const render::StyleTable *styles) {
  const render::Color base = resolve_color(styles, "status.fg", kLineNoCurFg);
  return Mark_palette{
      resolve_color(styles, "diag.error", base),
      resolve_color(styles, "message.warn", base),
      resolve_color(styles, "message.success", base),
      resolve_color(styles, "message.info", base),
      base,
  };
}

inline render::Color mark_color(const Mark_palette &palette, char mark) {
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

} // namespace otter::ui

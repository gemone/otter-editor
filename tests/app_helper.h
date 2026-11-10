// Shared test helper: hide the file sidebar through the public C++ API.
// Production no longer reads an env escape, so a test that assumes a
// full-width editor calls this right after constructing the App. Kept in one
// header so app_test.cpp and config_test.cpp cannot drift.

#pragma once

#include <doctest/doctest.h>

#include "app/app.h"

namespace otter::test {

inline void hide_files_panel(otter::app::App &app) {
  // set_panel_visible is idempotent (true when the panel is already hidden).
  REQUIRE(app.set_panel_visible("files", false));
}

} // namespace otter::test

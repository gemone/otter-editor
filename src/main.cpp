#include "app/app.h"

#include <clocale>

int main(int argc, char **argv) {
  // Adopt the user's locale: X11 title updates and text input need a UTF-8
  // ctype, and SDL's conversion silently fails on non-ASCII titles under C.
  std::setlocale(LC_ALL, "");
  otter::app::App app;
  // The startup dashboard replaces the auto-restore: every launch lands on
  // the explicit resume screen; a startup file skips it straight to the
  // editor. (Why here and not in the constructor: see the constructor
  // comment — the constructor must stay a byte-identical default path.)
  app.enter_dashboard(argc > 1);
  if (argc > 1)
    app.load_file(argv[1]);
  return app.run();
}

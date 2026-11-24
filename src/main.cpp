#include "app/app.h"

#include <clocale>

int main(int argc, char **argv) {
  // Adopt the user's locale: X11 title updates and text input need a UTF-8
  // ctype, and SDL's conversion silently fails on non-ASCII titles under C.
  std::setlocale(LC_ALL, "");
  otter::app::App app;
  // Why here and not inside App's constructor: see the constructor comment.
  app.restore_session();
  if (argc > 1)
    app.load_file(argv[1]);
  return app.run();
}

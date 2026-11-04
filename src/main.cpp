#include "app/app.h"

int main(int argc, char **argv) {
  otter::app::App app;
  if (argc > 1)
    app.load_file(argv[1]);
  return app.run();
}

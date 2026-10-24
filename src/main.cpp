import otter.app;

int main() {
  try {
    otter::app::App app;
    return app.run();
  } catch (...) {
    return 1;
  }
}

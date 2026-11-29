# Otter

A lightweight, streaming-first code editor for Linux, macOS and Windows,
built with C++20 and SDL3.

- **Streaming rope core** — multi-gigabyte files open in milliseconds;
  edits, undo and saves never materialize the whole document.
- **Incremental syntax highlighting** — tree-sitter grammars (compiled or
  shared-library), parked/resumed per tab.
- **Lua scripting** — keymaps, hooks, slots (`statusline.render`,
  `tabbar.render`, `filetree.render`), rules, plugins with manifests
  (`otter.filetree.action`, `otter.message.post`, …), and per-file
  rollback with failure isolation.
- **Crash-safe history** — WAL + block-anchored payload store with
  checkpoints written off the UI thread; a crash never loses an applied
  edit, and power-loss replay is pinned by tests.
- **LSP** (clangd, lua-language-server, rust-analyzer built-ins),
  fuzzy finders, watchers, a project tree with a right-click action
  registry, and a deterministic internal test suite (39 suites).

## Building

Requires [xmake](https://xmake.io) and a C++23 toolchain. The terminal panel
also needs `cargo`/`rustup` on `PATH`: the `librio` terminal core is built
from its pinned upstream sources by xmake's package manager on first
configure (no Zig or checked-in binaries).

```sh
xmake f -y && xmake -y        # build
xmake test -y                 # run the test suite
```

A first-class ASan lane lives in `docs/asan-lane.md`
(`xmake f -o build-asan --asan=y`); platform notes and the full
documentation index are under `docs/`.

## License

GPL-3.0-or-later — see [LICENSE](LICENSE). Bundled fonts carry their own
licenses (JetBrains Mono OFL; Unifont GPL-2.0-or-later with a
font-embedding exception).

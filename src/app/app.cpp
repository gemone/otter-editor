#include "app/app.h"
#include "document/property.h"
#include "history/blake3.h"
#include "history/paths.h"
#include "keymap/default_bindings.h"
#include "log/log.h"
#include "lsp/features.h"
#include "lsp/position.h"
#include "platform/config.h"
#include "platform/mmap.h"
#include "platform/uri.h"
#include "render/render.h"
#include "render/segment.h"
#include "script/loader.h"
#include "script/mode_manager.h"
#include "script/script.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace otter::app {

const otter::log::Logger App::log_;

namespace {

// Blank space around the text on all sides (draw + row-count math).
constexpr float kMargin = 40.0f;
// Status bar: a fixed-height strip at the bottom; the content area ends
// a little above it so the last row does not touch it.
constexpr float kStatusHeight = 24.0f;
constexpr float kBottomPad = 10.0f;
// Line-number gutter: digits right-align at gutter_width - kGutterPad.
constexpr float kGutterPad = 8.0f;
// Long-line budget: one pathological line (a 1 GiB log line) must not be
// parsed, laid out or measured whole every frame. A window is far narrower
// than this, and a normal document's whole visible range fits the budget
// (per-line prefix * visible rows), so ordinary lines are unchanged.
constexpr std::size_t kLineDrawBytes = 4096;

sdl::Result<std::string> default_font_path() {
  auto base = sdl::base_path();
  if (!base)
    return std::unexpected(base.error());
  return *base + OTTER_DEFAULT_FONT;
}

#ifdef OTTER_UNIFONT_FONT
sdl::Result<std::string> fallback_font_path() {
  auto base = sdl::base_path();
  if (!base)
    return std::unexpected(base.error());
  return *base + OTTER_UNIFONT_FONT;
}
#else
sdl::Result<std::string> fallback_font_path() { return std::string(); }
#endif

#ifdef OTTER_UNIFONT_UPPER_FONT
sdl::Result<std::string> upper_font_path() {
  auto base = sdl::base_path();
  if (!base)
    return std::unexpected(base.error());
  return *base + OTTER_UNIFONT_UPPER_FONT;
}
#else
sdl::Result<std::string> upper_font_path() { return std::string(); }
#endif

// Diagnostics paint over syntax (priority 100 in the render property tree).
// Theme style names mirror the LSP severities; an unknown style falls back
// to the default text color.
std::uint32_t diagnostic_face(const render::Applied_theme &theme,
                              const lsp::Diagnostic &diagnostic) {
  switch (diagnostic.severity) {
  case lsp::DiagnosticSeverity::error:
    return theme.styles.find("diag.error");
  case lsp::DiagnosticSeverity::warning:
    return theme.styles.find("diag.warning");
  case lsp::DiagnosticSeverity::information:
    return theme.styles.find("diag.info");
  case lsp::DiagnosticSeverity::hint:
    return theme.styles.find("diag.hint");
  }
  return render::StyleTable::kDefaultStyleId;
}

// A bare printable press (no modifiers, plain ASCII): real SDL follows
// its key_down with a text_input of the same character. When the keymap
// layer consumes such a key, that text must die with it or the character
// leaks into the document on top of whatever the binding did.
bool text_producing(const key::Key &k) {
  if (k.code < 0x20 || k.code >= 0x7F)
    return false;
  // shift only changes the case SDL puts in text_input; ctrl/super/hyper
  // chords produce no character event. Alt is platform-dependent: macOS
  // Option composes (Option+x emits a text_input "≈", which must die
  // with the M-x chord); Linux/Windows alt chords emit nothing.
  const std::uint8_t no_text = key::mod_ctrl | key::mod_super | key::mod_hyper |
                               (sdl::composes_alt() ? 0 : key::mod_alt);
  return (k.mods & no_text) == 0;
}

// IME composing-text offsets arrive in UTF-8 CHARACTERS (SDL3's contract);
// drawing needs byte offsets, so walk the lead bytes and clamp at the end.
std::size_t utf8_byte_at(std::string_view text, std::size_t chars) {
  std::size_t byte = 0;
  for (std::size_t i = 0; i < chars && byte < text.size(); ++i) {
    ++byte;
    while (byte < text.size() &&
           (static_cast<unsigned char>(text[byte]) & 0xC0) == 0x80)
      ++byte;
  }
  return byte;
}

// Chrome colors: panels (gutter, status bar) sit slightly darker than
// the text background; the current line gets a solid, slightly brighter
// band (no translucency needed).
constexpr render::Color kPanelBg{24, 24, 24, 255};
constexpr render::Color kCurrentLineBg{45, 45, 45, 255};
constexpr render::Color kLineNoFg{120, 120, 120, 255};
constexpr render::Color kLineNoCurFg{208, 208, 208, 255};
constexpr render::Color kStatusFg{170, 170, 170, 255};
constexpr render::Color kSeparator{52, 52, 52, 255};
constexpr render::Color kNoticeFg{230, 192, 100, 255}; // warnings, amber

std::string_view diagnostic_severity_name(lsp::DiagnosticSeverity severity) {
  switch (severity) {
  case lsp::DiagnosticSeverity::error:
    return "error";
  case lsp::DiagnosticSeverity::warning:
    return "warning";
  case lsp::DiagnosticSeverity::information:
    return "info";
  case lsp::DiagnosticSeverity::hint:
    return "hint";
  }
  return "diagnostic";
}

// Trim a status-bar notice to the free span between the left and right
// segments, so a narrow window never paints it over "Ln/Col NORMAL" or
// the line count. UTF-8 code points stay intact; "..." is the suffix.
std::string fit_status_text(const render::Backend &backend,
                            std::string_view text, float max_width) {
  if (backend.measure_text(text) <= max_width)
    return std::string(text);
  constexpr std::string_view kEllipsis = "...";
  const float ellipsis_width = backend.measure_text(kEllipsis);
  if (max_width <= ellipsis_width)
    return {};
  std::size_t end = text.size();
  while (end > 0) {
    --end;
    while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80)
      --end;
    const std::string_view prefix = text.substr(0, end);
    if (backend.measure_text(prefix) + ellipsis_width <= max_width)
      return std::string(prefix) + std::string(kEllipsis);
  }
  return {};
}

// LuaLS fallback configuration (the configpath restart): workspace.library
// pinned at the shipped type definitions. The build drops a template next
// to otter.lua; this runtime refresh rewrites it with the absolute path —
// LuaLS resolves relative library entries against the workspace root, not
// the config file's directory, so a relative entry would land on the
// opened file's folder instead of the types dir. Best-effort: on failure
// the restart still passes --configpath at the build-time template.
bool write_luals_config(const std::string &types_dir) {
  std::error_code ec;
  std::filesystem::create_directories(types_dir, ec);
  if (ec)
    return false;
  std::ofstream out(std::filesystem::path(types_dir) / "config.lua",
                    std::ios::binary | std::ios::trunc);
  if (!out)
    return false;
  out << "-- LuaLS fallback configuration: the built-in editor API type\n"
      << "-- definitions (types/otter.lua). Rewritten by the editor\n"
      << "-- at the configpath restart with the runtime path.\n"
      << "return {\n"
      << "    workspace = { library = { '" << types_dir << "' } },\n"
      << "}\n";
  return out.good();
}

} // namespace

App::App() {
  if (auto instance = sdl::Instance::create())
    sdl_ = std::move(*instance);
  else
    sdl_startup_error_ = instance.error();

  // The built-in asset root, resolved once: the Lua language server's
  // --doc pointer and the loader's builtin_dir both derive from it.
  if (auto base = sdl::base_path())
    builtin_base_ = *base;

  // Built-in palette first; an explicit OTTER_THEME wins, otherwise the
  // shipped themes/dark.json. A missing file is fine — defaults stand.
  theme_ = render::default_theme();
  if (auto custom = platform::env_var("OTTER_THEME")) {
    if (!render::load_theme(*custom, theme_))
      log_.warning("theme: cannot read " + *custom);
  } else if (auto dir = platform::executable_dir(); !dir.empty()) {
    const std::string path = (dir / "themes" / "dark.json").string();
    std::error_code ec;
    if (std::filesystem::exists(path, ec) && !render::load_theme(path, theme_))
      log_.warning("theme: cannot read " + path);
  }
  // The one theme application path (see apply_theme); the emission is a
  // no-op here — the script engine does not exist yet — so the startup
  // application notifies Lua through run()'s post-load_all re-application
  // below.
  apply_theme();

  // Built-in language servers. Missing executables are not an error: the
  // matching document simply opens without LSP features. Registered here
  // (not in run()) because main loads the file before the loop starts.
  lsp_.register_server(
      "clangd", "cpp",
      {".c", ".h", ".cc", ".cpp", ".cxx", ".hh", ".hpp", ".hxx"}, "clangd");
  lsp_.register_server("pyright", "python", {".py"}, "pyright-langserver",
                       {"--stdio"});
  lsp_.register_server("rust-analyzer", "rust", {".rs"}, "rust-analyzer");
  // The Lua language server rides on the built-in type definitions:
  // --doc serves types/ (otter.lua completes and type-checks out of the
  // box). A server that cannot start or initialize on --doc gets ONE
  // restart on the generated config file instead. Missing executable:
  // the same "cannot start" warning as the other built-ins. Missing
  // otter.lua: register without --doc and say so once — the server
  // still works, just without the otter.* completions.
  if (!builtin_base_.empty()) {
    const std::filesystem::path types_dir =
        std::filesystem::path(builtin_base_) / "types";
    std::error_code ec;
    if (std::filesystem::exists(types_dir / "otter.lua", ec)) {
      const std::string types = types_dir.generic_string();
      lsp_.register_server(
          "lua-language-server", "lua", {".lua"}, "lua-language-server",
          [types]() -> std::vector<std::string> { return {"--doc=" + types}; },
          [types]() -> std::vector<std::string> {
            (void)write_luals_config(types);
            return {
                "--configpath=" +
                (std::filesystem::path(types) / "config.lua").generic_string()};
          });
    } else {
      log_.warning("lua-language-server: type definitions missing (" +
                   (types_dir / "otter.lua").string() +
                   "); registering without --doc");
      lsp_.register_server("lua-language-server", "lua", {".lua"},
                           "lua-language-server");
    }
  } else {
    lsp_.register_server("lua-language-server", "lua", {".lua"},
                         "lua-language-server");
  }

  setup_keymap();

  // The script engine (batch A1 skeleton): the Lua state exists from
  // startup. A failed build means Lua is absent this session — log and
  // keep the built-in behavior (batch A4 moves config/plugin loading
  // through the engine's loader).
  script_ = std::make_unique<script::ScriptEngine>(this);
  if (!script_->initialize()) {
    log_.warning("script engine: initialize failed; Lua is disabled");
    script_.reset();
  }
  // The buffer is the focused document from the first frame: the
  // otter.buffer sugar, hooks and the rule driver all resolve through
  // it (load_file re-notifies open + focus when a file replaces it).
  if (script_) {
    script_->set_focused_doc(&doc_);
    // otter.ts.spans reads the focused document's syntax chain; the
    // App-owned engine serves App::doc_ (the single document).
    script_->set_syntax(&syntax_);
    // Compile failures surface through the status bar's notice lane.
    script_->set_notice_channel(
        [this](const std::string &text) { show_status_notice(text); });
  }

  // (B3, ruling 7) The Editor's indent ask-point: the slot answers along
  // the focused mode stack; no engine, nil or an error → -1 → the
  // Editor's built-in default (copy the previous line's blanks).
  editor_.set_indent_provider([this](std::size_t line, std::size_t prev_line) {
    return script_ == nullptr ? -1
                              : script_->indent_columns(doc_, line, prev_line);
  });
}

App::~App() { stop_save(); }

namespace {

const otter::log::Logger log_;

// Log and report a startup step's failure; the message already names the
// failing operation.
int startup_failed(const sdl::Error &error) {
  log_.error("startup failed: " + sdl::message(error));
  return 1;
}

} // namespace

int App::run() {
  if (sdl_startup_error_)
    return startup_failed(*sdl_startup_error_);

  auto window = sdl::Window::create("Otter", 1280, 720);
  if (!window)
    return startup_failed(window.error());
  window_ = std::move(*window);

  auto font_path = default_font_path();
  if (!font_path)
    return startup_failed(font_path.error());
  auto fallback = fallback_font_path();
  if (!fallback)
    return startup_failed(fallback.error());
  auto upper = upper_font_path();
  if (!upper)
    return startup_failed(upper.error());
  auto backend = render::BackendFactory::create(window_->renderer(), *font_path,
                                                {*fallback, *upper});
  if (!backend)
    return startup_failed(backend.error());
  backend_ = std::move(*backend);

  // The registry owns every state transition (keys, M-x, Lua, rollback), so
  // this hook is the one place that sees them all: a real mode change ends
  // the typing run, and any change re-syncs the IME policy.
  states_.set_change_hook([this](std::string_view from, std::string_view to) {
    if (from != to) {
      editor_.end_typing_run();
      clear_preedit(); // a mode switch cancels the IME composition
    }
    sync_text_input();
  });

  doc_.set_change_listener([this](const document::Change &c) {
    viewport_.on_change(c);
    syntax_.consume(c, doc_);
    lsp_.on_document_changed(doc_);
    // The mergeable edit hook (ruling 4): no arguments, once per frame.
    if (script_)
      script_->hooks().queue("on_text_change");
  });

  // Seed only a fresh untitled buffer: an empty FILE opened by main() is a
  // real buffer, and saving it must not write the demo text into it.
  if (doc_.byte_length() == 0 && !session_.has_path()) {
    doc_.insert(0,
                "Otter — an SDL3 code editor in the making.\n"
                "\xe7\xbc\x96\xe8\xbe\x91\xe5\x99\xa8: "
                "type to edit, arrows move, M-x runs commands, C-x C-c quits.\n"
                "\n");
    doc_.mark_clean(); // demo seed, not a user edit: start untitled-clean
  }
  update_title();

  // The whole startup load sequence runs through the loader now
  // (built-in modal_vim.lua -> user init.lua -> plugins/ scan; ruling 1
  // keeps that order). The OTTER_NO_PLUGIN / OTTER_NO_CONFIG escapes
  // and the OTTER_CONFIG override are read inside.
  if (script_ && script_->loader() != nullptr) {
    std::string builtin_dir;
    if (auto base = sdl::base_path())
      builtin_dir = *base;
    else
      log_.warning(sdl::message(base.error()));
    script_->loader()->load_all(builtin_dir);
    // The startup file opened before this scan, so its `for` trigger ran
    // against an empty pending table; re-evaluate it (and any document
    // opened through the App earlier) now that plugins are known.
    script_->notify_open_documents();
  }
  // Re-apply the startup theme AFTER the load sequence: the config may
  // register on_theme_changed, and the re-application is idempotent —
  // this is the first application the hook can actually hear.
  apply_theme();
  // The startup state may be modal (NORMAL): settle the IME before the loop.
  sync_text_input();

  // Event-driven loop: redraw only when something changed. While idle the
  // loop sleeps inside sdl::wait (a flat-out poll/present loop burned a
  // full core, especially under software GL); the timeout is the hook for
  // a future caret blink. A half-typed key sequence shortens the sleep so
  // its timeout and the which-key panel stay responsive.
  update_geometry();
  draw();
  while (!quit_requested_) {
    // While a save runs, wake often enough to advance its progress bar.
    std::optional<sdl::Event> waiting =
        sdl::wait(save_ ? 33u : (pending_keymap() != nullptr ? 50u : 250u));

    // geometry first: scroll clamping needs the current row count
    // (resize events refresh it again below)
    update_geometry();
    bool dirty = false;
    // file-dialog answers arrive here: async callback -> main loop
    if (const auto chosen = dialog_.poll()) {
      if (dialog_intent_ == Dialog_intent::open)
        load_file(*chosen);
      else if (dialog_intent_ == Dialog_intent::save_as)
        save_file_as(*chosen);
      dialog_intent_ = Dialog_intent::none;
      dirty = true;
    }
    while (waiting) {
      handle_event(*waiting);
      // the state-change hook already ended the typing run; keep the policy
      // sync as a cheap net for in-place policy edits
      sync_text_input();
      if (waiting->type != sdl::Event_type::other)
        dirty = true;
      if (quit_requested_)
        break;
      waiting = sdl::poll();
    }
    if (!quit_requested_ && service_timers())
      dirty = true;
    if (!quit_requested_ && dirty)
      draw();
  }

  return 0;
}

bool App::load_file(const std::string &path) {
  if (save_) {
    status_notice_ = "Saving... open again when it finishes";
    return false;
  }
  // replacing the buffer would silently discard unsaved work
  if (doc_dirty()) {
    status_notice_ = "Unsaved changes — save or M-x quit_forget first";
    return false;
  }
  file::recover_interrupted_save(path);

  std::error_code size_ec;
  const auto file_size = std::filesystem::file_size(path, size_ec);
  const bool stream_open = !size_ec && file_size >= stream_threshold_;

  // Read (heap) or map (streaming) BEFORE touching the live buffer: a
  // failure must leave the current session untouched.
  std::optional<platform::Mapped_file> mapped;
  std::string content;
  if (stream_open) {
    auto opened = platform::Mapped_file::open(path);
    if (!opened) {
      const std::string why = platform::message(opened.error());
      log_.warning("open failed: " + why);
      status_notice_ = "Open failed — " + why;
      return false;
    }
    mapped = std::move(*opened);
  } else {
    auto loaded = session_.load(path);
    if (!loaded) {
      const std::string why = file::message(loaded.error());
      log_.warning("open failed: " + why);
      status_notice_ = "Open failed — " + why;
      return false;
    }
    content = std::move(*loaded);
  }

  pending_scroll_ = 0.0f;
  viewport_.drop_all();
  editor_.reset();
  caret_line_ = static_cast<std::size_t>(-1); // force a caret re-measure
  // the old grammar must not parse the new content while set_text streams
  // its change events; the extension-selected grammar opens afterwards
  syntax_.close();
  lsp_.on_document_closed(doc_);
  // The buffer identity swap runs the script engine's close flow too:
  // mode teardown for the outgoing buffer and — the point of B1's
  // lifecycle — every Lua-held doc object for the old buffer goes inert
  // BEFORE the bytes are replaced.
  if (script_)
    script_->on_document_closed(doc_);
  history_deferred_dir_.clear();

  if (stream_open) {
    session_.adopt(path);
    doc_.open_mapped(
        std::make_shared<const platform::Mapped_file>(std::move(*mapped)));
  } else {
    doc_.set_text(content);
  }
  // Requests for the old buffer may still be in flight; their responses
  // carry the old anchor and must not reach the new document. The panels
  // belong to the old buffer too.
  ++document_generation_;
  completion_panel_.reset();
  hover_panel_.reset();
  completion_request_ = 0;
  hover_request_ = 0;
  // The old document released its mapping with the buffer swap; a file an
  // earlier save renamed aside can now be removed (stale ones too).
  try_remove_aside();
  std::error_code stale_ec;
  std::filesystem::remove(path + ".otter-old", stale_ec);

  // The undo journal is keyed by the absolute path and anchored to the
  // file identity plus 4 MiB block hashes. A metadata match restores
  // without reading the file; otherwise the journal verifies the blocks
  // its replay touches. A streamed file with no journal yet keeps its RAM
  // journal and attaches it on the first save.
  const std::string undo_dir = history::undo_dir_for(path);
  std::optional<history::Error> history_error;
  bool anchor_discarded = false;
  bool weak_base = false;
  if (!undo_dir.empty()) {
    const bool has_journal = std::filesystem::exists(
        std::filesystem::path(undo_dir) / "manifest.json");
    if (stream_open && !has_journal) {
      history_deferred_dir_ = undo_dir;
    } else {
      history::Anchor_witness witness;
      // A stat failure leaves an empty identity; the journal then relies
      // on its block hashes (or the strong hash for string anchors).
      if (auto meta = platform::file_metadata(path); meta)
        witness.meta = *meta;
      witness.block_hash = [this](std::uint64_t index,
                                  history::Block_digest &out) {
        return history::hash_document_block(doc_, index, out);
      };
      witness.strong_hash = [this] { return history::document_hash(doc_); };
      if (auto opened = editor_.open_history(undo_dir, witness); !opened) {
        history_error = opened.error();
      } else {
        anchor_discarded = editor_.anchor_discarded();
        weak_base = editor_.weak_base();
      }
    }
  }
  // Streamed documents parse only a viewport window (the windowed syntax
  // path); a whole-file parse of a 1GB buffer is not an option. Heap
  // documents keep the full parse.
  const auto lang = syntax::language_for_path(path);
  if (!lang.empty()) {
    // Streamed documents defer their first parse to the viewport window;
    // heap documents parse fully here.
    if (auto opened = syntax_.open(lang, doc_); !opened)
      log_.warning("syntax highlighting unavailable: " +
                   syntax::message(opened.error()));
  }
  // The manager matches the extension itself and declines quietly when no
  // server is configured for this file type.
  lsp_.on_document_opened(doc_, path);
  // The script engine re-opens the (same-object) buffer under its new
  // identity: mode selection by extension, `for` triggers, and the
  // focused-document pointer the otter.buffer sugar resolves through.
  if (script_) {
    script_->on_document_opened(doc_, path);
    script_->set_focused_doc(&doc_);
    // (B2) The open/load hooks (path argument), after the engine's own
    // open flow (mode selection, `for` triggers) — the task's order.
    static_cast<void>(emit_script_hook("on_open", path));
    static_cast<void>(emit_script_hook("on_load", path));
  }
  status_notice_.clear();
  history_error_noted_ = false; // a new buffer, a new journal
  note_history_error(history_error);
  if (!history_error) {
    if (anchor_discarded)
      status_notice_ = "Disk file changed outside Otter — undo history reset";
    else if (weak_base)
      log_.warning(
          "undo history: weak base (identity differs, checked blocks match)");
  }
  update_title();
  return true;
}

void App::save_file() {
  if (save_) {
    status_notice_ = "Saving already in progress";
    return;
  }
  if (!session_.has_path()) {
    // nothing to save over yet: route through save-as
    dialog_intent_ = Dialog_intent::save_as;
    dialog_.show_save(*window_);
    return;
  }
  start_save(session_.path(), /*save_as=*/false);
}

void App::save_file_as(const std::string &path) {
  if (save_) {
    status_notice_ = "Saving already in progress";
    return;
  }
  start_save(path, /*save_as=*/true);
}

bool App::start_save(const std::string &path, bool save_as) {
  if (save_)
    return false;
  // (B2) The veto hook: any callback returning boolean false abandons
  // this save with a status notice — the write (and the typing-run seal
  // below it) never happens.
  if (emit_script_hook("on_before_save", path)) {
    status_notice_ = "save canceled by hook";
    return false;
  }
  // Seal the open typing burst first: the snapshot seq must name a journal
  // node, and the saved bytes include that burst.
  editor_.end_typing_run();
  // (B3, ruling 8) format-before-save: the slot's replacement batch
  // applies as ONE undo group before the snapshot, so the saved bytes are
  // the formatted ones (and one undo step brings the user back). Any
  // failure — no slot, nil, an error, an empty or malformed batch — skips
  // formatting and saves as-is. This runs after the veto hook, on both
  // the save and save-as paths (they share start_save).
  if (script_ != nullptr) {
    if (auto edits = script_->format_before_save(doc_)) {
      std::vector<editor::Text_replacement> rows;
      rows.reserve(edits->size());
      for (script::Format_edit &edit : *edits)
        rows.push_back(editor::Text_replacement{edit.start, edit.finish,
                                                std::move(edit.text)});
      editor_.apply_replacements(std::move(rows), "format-before-save");
    }
  }
  const std::optional<std::uint64_t> token = editor_.save_point();
  document::Document_snapshot snapshot = doc_.snapshot();

  auto job = std::make_unique<Save_job>();
  job->total = snapshot.byte_length;
  job->path = path;
  job->save_as = save_as;
  job->token = token;
  job->revision = snapshot.revision;

  // The worker touches only the immutable snapshot: no Document, no rope,
  // no Editor. The buffer stays editable while the write runs.
  Save_job *raw = job.get();
  job->thread = std::jthread([raw, snap = std::move(snapshot),
                              path](std::stop_token stop) {
    constexpr std::size_t kChunk = 1024 * 1024;
    history::Block_hash_builder blocks;
    file::Error error{file::Error_code::write_failed, path, 0,
                      "save cancelled"};
    auto written = file::write_atomic_stream(
        path, [&](const file::Sink &sink) -> file::Result<void> {
          const auto emit = [&](std::string_view chunk) {
            if (stop.stop_requested())
              return false;
            blocks.update(chunk);
            if (auto put = sink(chunk); !put) {
              error = put.error();
              return false;
            }
            raw->progress.fetch_add(chunk.size(), std::memory_order_relaxed);
            return true;
          };
          for (const auto &span : snap.spans) {
            bool ok = true;
            if (span.mapping) {
              for (std::uint64_t off = 0; off < span.length; off += kChunk) {
                const std::uint64_t n =
                    std::min<std::uint64_t>(kChunk, span.length - off);
                if (!emit(span.mapping->view(span.file_offset + off, n))) {
                  ok = false;
                  break;
                }
                // pages just copied out are not needed again this pass
                span.mapping->drop_cache(span.file_offset + off, n);
              }
            } else {
              const std::string_view text = span.text;
              for (std::size_t off = 0; off < text.size(); off += kChunk) {
                if (!emit(text.substr(off, kChunk))) {
                  ok = false;
                  break;
                }
              }
            }
            if (!ok)
              return std::unexpected(error);
          }
          return {};
        });
    Save_outcome outcome;
    if (written)
      outcome.blocks = blocks.finish();
    outcome.written = std::move(written);
    std::lock_guard<std::mutex> lock(raw->mutex);
    raw->outcome = std::move(outcome);
  });
  save_ = std::move(job);
  return true;
}

bool App::service_save() {
  if (!save_)
    return false;
  std::optional<Save_outcome> outcome;
  {
    std::lock_guard<std::mutex> lock(save_->mutex);
    if (!save_->outcome)
      return false;
    outcome = std::move(*save_->outcome);
    save_->outcome.reset();
  }
  save_->thread.join();

  const std::string path = save_->path;
  const bool save_as = save_->save_as;
  const std::optional<std::uint64_t> token = save_->token;
  const std::uint64_t revision = save_->revision;
  save_.reset(); // the worker is joined

  if (!outcome->written) {
    const std::string why = file::message(outcome->written.error());
    log_.error("save failed for " + path + ": " + why);
    status_notice_ = "Save failed — " + why;
  } else {
    if (!outcome->written->empty())
      deferred_unlink_ = *outcome->written; // Windows: old file moved aside
    if (save_as)
      session_.adopt(path);
    history::Save_anchor anchor;
    anchor.blocks = std::move(outcome->blocks);
    if (auto meta = platform::file_metadata(path); meta)
      anchor.meta = *meta;
    // Edits made while the worker wrote are not in the file: keep dirty.
    if (doc_.revision() == revision)
      doc_.mark_clean();
    if (save_as) {
      // the buffer changed identity: carry its history to the new path's
      // journal (an untitled or streamed RAM history migrates here)
      const std::string undo_dir = history::undo_dir_for(path);
      status_notice_.clear();
      if (!undo_dir.empty()) {
        if (auto moved = editor_.relocate_history(undo_dir, anchor, token);
            !moved) {
          // the bytes are saved; the old path's history stays behind (a
          // live instance owns the target, or the target is not writable)
          log_.warning("save-as: " + history::message(moved.error()));
          status_notice_ = "Saved — undo history did not move to the new path";
          history_deferred_dir_ = undo_dir; // retry on the next save
        } else {
          history_deferred_dir_.clear();
        }
      } else {
        editor_.mark_saved(anchor, token); // no usable data dir: RAM anchor
        history_deferred_dir_.clear();
      }
    } else {
      status_notice_.clear();
      finish_save_history(anchor, token);
    }
    update_title();
    // (B2) The save hooks (path argument), once the write landed and the
    // history anchor settled — save and save-as both pass here.
    static_cast<void>(emit_script_hook("on_save", path));
    static_cast<void>(emit_script_hook("on_after_save", path));
  }
  if (quit_after_save_) {
    quit_after_save_ = false;
    if (quit_forget_after_save_) {
      quit_forget_after_save_ = false;
      // quit_forget named the snapshot the worker is writing, not the edits
      // that landed after it (or a failed write, which saved nothing).
      // Discarding now would lose those silently, so re-ask through the
      // normal unsaved guard.
      if (!outcome->written || doc_.revision() != revision) {
        request_quit();
      } else {
        // The anchor (if the write succeeded) is the new base: discarding
        // now moves the journal to the saved bytes, not their predecessor.
        if (auto discarded = editor_.discard_unsaved_history(); !discarded)
          log_.warning("quit_forget: " + history::message(discarded.error()));
        quit_requested_ = true;
      }
    } else {
      request_quit();
    }
  }
  return true;
}

void App::stop_save() {
  if (!save_)
    return;
  save_->thread.request_stop();
  save_->thread.join();
  save_.reset();
}

int App::save_percent() const {
  if (!save_ || save_->total == 0)
    return 100;
  const std::size_t done =
      std::min(save_->progress.load(std::memory_order_relaxed), save_->total);
  return static_cast<int>(done * 100 / save_->total);
}

void App::finish_save_history(const history::Save_anchor &anchor,
                              std::optional<std::uint64_t> token) {
  if (!history_deferred_dir_.empty()) {
    if (auto attached =
            editor_.relocate_history(history_deferred_dir_, anchor, token);
        !attached) {
      log_.warning("history attach failed: " +
                   history::message(attached.error()));
      status_notice_ = "Saved — undo history did not attach to this path";
      return; // retried on the next save
    }
    history_deferred_dir_.clear();
    return;
  }
  editor_.mark_saved(anchor, token);
}

void App::note_history_error(const std::optional<history::Error> &error) {
  if (!error)
    return;
  // editing still works, only persistence is lost
  log_.warning("undo history unavailable: " + history::message(*error));
  status_notice_ = error->code == history::Error_code::locked
                       ? "Undo history in use by another instance"
                       : "Undo history unavailable — see log";
}

void App::try_remove_aside() {
  if (deferred_unlink_.empty())
    return;
  std::error_code ec;
  std::filesystem::remove(deferred_unlink_, ec);
  if (!ec || !std::filesystem::exists(deferred_unlink_, ec))
    deferred_unlink_.clear();
}

void App::update_title() {
  if (!window_)
    return; // pre-run loads: run() titles the window once it exists
  std::string title = "Otter — " + session_.display_name();
  if (doc_dirty())
    title += " •";
  window_->set_title(title);
  title_dirty_ = doc_dirty();
}

void App::apply_theme() {
  render::apply_theme(theme_, applied_theme_);
  // (B2) The theme hook: after the style table rebuilt. Null-safe — the
  // constructor's first application has no engine yet, so Lua hears the
  // startup theme through run()'s post-load_all re-application.
  static_cast<void>(emit_script_hook("on_theme_changed"));
}

void App::sync_text_input() {
  if (!window_)
    return;
  const keymap::state::State *active = states_.active();
  // insert (no state) and redirect (M-x) want text/IME input; swallow
  // (NORMAL/VISUAL) must keep the IME from stealing the alphabet.
  const bool want =
      active == nullptr ||
      active->text_input_policy != keymap::state::Text_input_policy::swallow;
  if (want == text_input_on_)
    return;
  text_input_on_ = want;
  // A consumed printable arms the one-shot swallow guard for its paired
  // text event. Across a text-input transition that event never arrives
  // (off) or belongs to the old mode; a stale guard would eat the first
  // real IME commit, so drop it with the transition.
  swallow_next_text_ = false;
  if (want)
    window_->start_text_input();
  else
    window_->stop_text_input();
}

void App::set_preedit(std::string_view text, std::size_t start,
                      std::size_t length) {
  preedit_.assign(text);
  if (preedit_.empty()) {
    clear_preedit();
    return;
  }
  preedit_cursor_ = utf8_byte_at(preedit_, start);
  preedit_sel_end_ = utf8_byte_at(preedit_, start + length);
  if (preedit_sel_end_ < preedit_cursor_)
    std::swap(preedit_sel_end_, preedit_cursor_);
}

void App::clear_preedit() {
  preedit_.clear();
  preedit_cursor_ = 0;
  preedit_sel_end_ = 0;
}

void App::draw() {
  const float line_h = backend_->line_height();
  const editor::Cursor &cur = editor_.cursor();
  const std::size_t first_line = viewport_.first_line();
  const std::size_t rows = viewport_.visible_rows();
  // A full window only needs the last row checked; a short last page needs
  // the total, and the failed line_exists scan already reached EOF (free).
  const bool full_window = doc_.line_exists(first_line + rows - 1);
  const std::size_t total_lines = full_window ? 0 : doc_.line_count();
  const std::size_t visible =
      full_window ? rows
                  : (total_lines > first_line ? total_lines - first_line : 0);

  // The render chain lives here (ruling 15): on_before_render fires at
  // draw entry along the focused document's canonical mode stack.
  std::vector<std::string> mode_stack = script_ != nullptr
                                            ? script_->focused_mode_stack()
                                            : std::vector<std::string>{};
  if (script_ != nullptr)
    static_cast<void>(script_->emit_hook(
        "on_before_render", std::span<const std::string>(mode_stack)));

  // Mergeable render edges (ruling 4): the visible window's (first line,
  // row count) pair queues on_visible_range_changed on change.
  if (const std::pair<std::size_t, std::size_t> range{first_line, visible};
      range != last_visible_range_) {
    last_visible_range_ = range;
    queue_script_hook("on_visible_range_changed");
  }

  // Highlight every drawn row. A document whose visible lines fit the
  // per-row draw prefix is one query; otherwise the drawn prefixes are
  // queried per contiguous run, so the rows below the budget keep their
  // colors and a pathological line's skipped middle is never parsed or
  // highlighted. (Back-to-back runs may re-window the parser once each;
  // only a file with multi-KiB lines pays that.)
  const std::size_t vis_last = first_line + visible;
  const std::size_t first_byte = viewport_.line_offset(first_line);
  const std::size_t visible_last_byte = doc_.line_exists(vis_last)
                                            ? doc_.byte_offset_of_line(vis_last)
                                            : doc_.byte_length();

  // Render properties: syntax now; LSP diagnostics (priority 100) will use
  // the same tree later. Rebuilt per frame by design.
  document::PropertyIntervalTree properties;
  const auto add_syntax_spans = [&](std::size_t from, std::size_t to) {
    // Windowed parsing: only a streamed document needs this (heap documents
    // were parsed whole at open); it is a no-op inside the current window.
    syntax_.ensure_window(from, to, doc_);
    for (const syntax::Span &span : syntax_.highlight_spans(from, to)) {
      document::PropertySpan prop;
      prop.start_byte = span.start_byte;
      prop.end_byte = span.end_byte;
      prop.source = "tree-sitter";
      prop.priority = 10;
      prop.props.emplace("face",
                         render::capture_style(applied_theme_, span.scope));
      properties.insert(std::move(prop));
    }
  };
  if (visible_last_byte <= first_byte ||
      visible_last_byte - first_byte <= kLineDrawBytes * visible) {
    add_syntax_spans(first_byte, visible_last_byte);
  } else {
    // A line drawn whole extends the run through its '\n'; a truncated line
    // closes the run before its skipped middle, and the next whole line
    // opens a new one.
    std::size_t run_from = first_byte;
    bool run_open = true;
    for (std::size_t i = 0; i < visible; ++i) {
      const std::size_t line = first_line + i;
      const std::size_t ls = viewport_.line_offset(line);
      const std::size_t line_bytes = viewport_.line_text(line).size();
      if (line_bytes <= kLineDrawBytes) {
        if (!run_open) {
          run_from = ls;
          run_open = true;
        }
        continue;
      }
      if (!run_open)
        run_from = ls;
      add_syntax_spans(run_from, ls + kLineDrawBytes);
      run_open = false;
    }
    if (run_open)
      add_syntax_spans(run_from, visible_last_byte);
  }
  // Script rules (rulings 2/3) join between syntax and diagnostics: one
  // 50 ms budgeted pass; failures log rate-limited and never break the
  // frame. Collected spans enter as lua-rule (priority 10) properties.
  if (script_ != nullptr)
    script_->run_visible_rules(doc_, first_byte, visible_last_byte, properties);
  // LSP diagnostics (priority 100) paint over syntax colors. A zero-width
  // range (e.g. "expected ;") gets one byte so it stays visible.
  const std::string lsp_uri = lsp_.uri_for(doc_);
  if (!lsp_uri.empty()) {
    for (const lsp::Diagnostic *diagnostic :
         lsp_.diagnostics().query(lsp_uri, first_byte, visible_last_byte)) {
      document::PropertySpan prop;
      prop.start_byte = diagnostic->start_byte;
      prop.end_byte =
          std::max(diagnostic->end_byte, diagnostic->start_byte + 1);
      prop.source = "lsp:diag";
      prop.priority = 100;
      prop.props.emplace("face", diagnostic_face(applied_theme_, *diagnostic));
      properties.insert(std::move(prop));
    }
  }
  // IME composition: a cool tint with a hairline underline, distinct from
  // document text but not as loud as syntax colors.
  constexpr render::Color kPreeditFg{200, 220, 255, 255};
  constexpr render::Color kPreeditUnderline{235, 235, 120, 255};
  // selection background, translucent (the renderer blend mode is set
  // once at renderer creation)
  constexpr render::Color kSelectionColor{64, 96, 200, 90};
  // every selection paints its own range; the caret block below may be
  // scrolled out of view while a selection is not. Ranges are computed
  // once per frame, not once per line.
  const auto selections = editor_.selections();
  // Selection edge (ruling 4): an integer-only signature (no rope walks)
  // detects change between frames; a difference queues the mergeable
  // on_selection_change.
  std::vector<Selection_sig> selection_sig;
  selection_sig.reserve(selections.size());
  for (const editor::Selection &sel : selections)
    selection_sig.push_back({sel.anchor.line(), sel.anchor.char_col(),
                             sel.caret.line(), sel.caret.char_col(),
                             sel.linewise, sel.selecting});
  if (selection_sig != last_selection_sig_) {
    last_selection_sig_ = selection_sig;
    queue_script_hook("on_selection_change");
  }
  struct Highlight {
    std::size_t first;
    std::size_t second;
    bool linewise;
  };
  std::vector<Highlight> highlights;
  highlights.reserve(selections.size());
  for (const editor::Selection &sel : selections) {
    const auto [first, second] = sel.range(doc_);
    if (second > first)
      highlights.push_back({first, second, sel.linewise});
  }

  backend_->clear({30, 30, 30, 255});

  // chrome under the text: gutter panel + separator, then the current
  // line's band (text area only — the gutter keeps its own background)
  const float win_w = static_cast<float>(window_->size().first);
  backend_->draw_rect(0.0f, 0.0f, layout_.gutter_width, layout_.status_top,
                      kPanelBg);
  backend_->draw_rect(layout_.gutter_width, 0.0f, 1.0f, layout_.status_top,
                      kSeparator);
  if (cur.line() >= first_line && cur.line() - first_line < visible) {
    const float hl_y = layout_.content_top +
                       static_cast<float>(cur.line() - first_line) * line_h;
    backend_->draw_rect(layout_.text_left, hl_y, win_w - layout_.text_left,
                        line_h, kCurrentLineBg);
  }

  for (std::size_t i = 0; i < visible; ++i) {
    const float y = kMargin + static_cast<float>(i) * line_h;
    // Draw a bounded prefix: the tail of a giant line is off-screen (and
    // laying it out whole was the pathological cost).
    const std::string_view text =
        viewport_.line_text(first_line + i).substr(0, kLineDrawBytes);
    const std::size_t ls = viewport_.line_offset(first_line + i);
    const std::size_t le = ls + text.size();
    const auto line_props = properties.query(ls, le);
    const auto segments =
        render::build_segments(text, ls, line_props, &applied_theme_.styles);

    // line number, right-aligned in the gutter; the caret's line is
    // brighter so the gutter and the current-line band echo each other
    const std::string number = std::to_string(first_line + i + 1);
    const float number_w = backend_->measure_text(number);
    backend_->draw_text(layout_.gutter_width - kGutterPad - number_w, y, number,
                        first_line + i == cur.line() ? kLineNoCurFg
                                                     : kLineNoFg);

    // selection background under the text; the trailing '\n' of a
    // full-line selection is deliberately not painted, but a line mark
    // reaches the window edge so empty lines are visible too
    for (const Highlight &sel : highlights) {
      const std::size_t ss = sel.first;
      const std::size_t se = sel.second;
      if (sel.linewise) {
        if (se > ls && ss <= le)
          backend_->draw_rect(layout_.text_left, y, win_w - layout_.text_left,
                              line_h, kSelectionColor);
        continue;
      }
      if (se > ls && ss < le) {
        const std::size_t cs = std::max(ss, ls);
        const std::size_t ce = std::min(se, le);
        const float x0 =
            layout_.text_left + backend_->measure_text(text.substr(0, cs - ls));
        const float x1 =
            x0 + backend_->measure_text(text.substr(cs - ls, ce - cs));
        backend_->draw_rect(x0, y, x1 - x0, line_h, kSelectionColor);
      }
    }

    // draw the line as colored segments; uncovered gaps in default color.
    // With an IME composition on the primary caret's line the preedit is
    // drawn inline at the caret and the tail shifts right by its width.
    const bool caret_line = first_line + i == cur.line();
    std::size_t caret_in_line = 0;
    if (caret_line) {
      const std::size_t cb = cur.byte_offset(doc_);
      caret_in_line = cb <= ls ? 0 : std::min(cb, le) - ls;
    }
    float x = layout_.text_left;
    auto draw_range = [&](std::size_t from, std::size_t to) {
      for (const render::Segment &segment : segments) {
        const std::size_t seg_start = segment.doc_offset;
        const std::size_t seg_end = seg_start + segment.text.size();
        const std::size_t start = std::max(seg_start, from);
        const std::size_t end = std::min(seg_end, to);
        if (end <= start)
          continue;
        const std::string_view part(segment.text.data() + (start - seg_start),
                                    end - start);
        const render::Style &style =
            applied_theme_.styles.get(segment.style_id);
        const render::Color color{style.r, style.g, style.b, style.a};
        const float part_w = backend_->measure_text(part);
        backend_->draw_text(x, y, part, color);
        if (style.underline)
          backend_->draw_rect(x, y + line_h - 2.0f, part_w, 1.0f, color);
        x += part_w;
      }
    };
    if (caret_line && !preedit_.empty()) {
      draw_range(ls, ls + caret_in_line);
      const float pre_x = x;
      const float sel_x =
          pre_x + backend_->measure_text(preedit_.substr(0, preedit_cursor_));
      const float sel_w = backend_->measure_text(
          preedit_.substr(preedit_cursor_, preedit_sel_end_ - preedit_cursor_));
      if (preedit_sel_end_ > preedit_cursor_)
        backend_->draw_rect(sel_x, y, sel_w, line_h, kSelectionColor);
      backend_->draw_text(pre_x, y, preedit_, kPreeditFg);
      const float pre_w = backend_->measure_text(preedit_);
      backend_->draw_rect(pre_x, y + line_h - 2.0f, pre_w, 1.0f,
                          kPreeditUnderline);
      x += pre_w;
      draw_range(ls + caret_in_line, le);
    } else {
      draw_range(ls, le);
    }
  }

  // caret: 2px bar at the cursor's line and column. Skipped while scrolled
  // out of view (wheel browsing past the caret): the size_t row difference
  // would wrap, and the float->int casts feeding the IME area would be UB.
  // Also skipped while a redirect state (M-x) owns the keyboard: the echo
  // line draws its own caret and takes the IME anchor with it.
  const bool echo_mode = states_.active() != nullptr &&
                         states_.active()->text_input_policy ==
                             keymap::state::Text_input_policy::redirect;
  if (!echo_mode) {
    for (const editor::Selection &sel : selections) {
      const editor::Cursor &caret = sel.caret;
      // rows scrolled out of view are skipped: the size_t difference
      // would wrap, and the float->int casts feeding the IME area would
      // be UB
      if (caret.line() < first_line || caret.line() - first_line >= visible)
        continue;
      const std::size_t line_start = viewport_.line_offset(caret.line());
      const std::size_t caret_byte = caret.byte_offset(doc_);
      const bool is_primary = &sel == &selections.front();
      float width = 0.0f;
      if (is_primary) {
        // caret prefix width: cached while (line, byte) is unchanged
        if (caret_line_ != caret.line() || caret_byte_ != caret_byte) {
          caret_line_ = caret.line();
          caret_byte_ = caret_byte;
          // The mergeable cursor hook (ruling 4) rides the cache edge:
          // the primary caret moved since the last frame.
          queue_script_hook("on_cursor_move");
          const auto drawn =
              viewport_.line_text(caret.line()).substr(0, kLineDrawBytes);
          caret_width_ = backend_->measure_text(
              drawn.substr(0, std::min(caret_byte - line_start, drawn.size())));
        }
        width = caret_width_;
        // the preedit is drawn before the caret block: keep the bar at the
        // IME cursor inside the composition
        if (!preedit_.empty())
          width += backend_->measure_text(preedit_.substr(0, preedit_cursor_));
      } else {
        const auto drawn =
            viewport_.line_text(caret.line()).substr(0, kLineDrawBytes);
        width = backend_->measure_text(
            drawn.substr(0, std::min(caret_byte - line_start, drawn.size())));
      }
      const float caret_x = layout_.text_left + width;
      const float caret_y =
          kMargin + static_cast<float>(caret.line() - first_line) * line_h;
      backend_->draw_rect(caret_x, caret_y, 2.0f, line_h,
                          is_primary ? render::Color{235, 235, 120, 255}
                                     : render::Color{210, 210, 210, 140});

      if (is_primary) {
        // IME candidates anchor at the rect's bottom edge (SDL maps the
        // area to the XIM spot at y + h); ending the rect at the text
        // baseline removes the descent + line-gap offset.
        window_->set_text_input_area(static_cast<int>(caret_x),
                                     static_cast<int>(caret_y), 2,
                                     static_cast<int>(backend_->text_ascent()));
      }
    }
  }

  // status bar: the statusline slot owns the whole line while it answers
  // (ruling 9); otherwise the built-ins draw. Saving N% and the notice
  // ALWAYS overlay, no matter which segment drew the left side.
  backend_->draw_rect(0.0f, layout_.status_top,
                      static_cast<float>(window_->size().first), kStatusHeight,
                      kPanelBg);
  const editor::Editor_state st = editor_.state();
  const float status_y = layout_.status_top + (kStatusHeight - line_h) / 2.0f;
  const float window_width = static_cast<float>(window_->size().first);
  // The slot's whole-line string (empty = the built-in segments below).
  // The material carries everything ruling 9 listed; sol stays here.
  std::string statusline;
  if (script_ != nullptr) {
    script::Statusline_material material;
    material.mode_badge = states_.active() != nullptr
                              ? states_.active()->display_name
                              : std::string{};
    material.line = st.cursor_line + 1;
    material.col = st.cursor_char_col + 1;
    material.line_count = st.line_count;
    material.path = session_.has_path() ? session_.path() : std::string{};
    material.dirty = doc_dirty();
    statusline = script_->statusline_text(material);
  }
  const std::string total = std::to_string(st.line_count) +
                            (st.line_count_complete ? " lines" : "+ lines");
  float left = kMargin;
  float total_w = 0.0f;
  constexpr float kNoticePadding = 16.0f;
  if (!statusline.empty()) {
    // The slot owns the line, but the mandatory overlays keep their room
    // (ruling 9): a whole-window Lua bar must not push "Saving... N%" or
    // the notice off-window. Fit the string to the space the overlays
    // reserve (their worst-case widths plus the gaps they travel with);
    // nothing surviving the fit falls back to the built-in segments, the
    // same single-frame fallback an errored slot takes.
    float reserved = 0.0f;
    if (save_)
      reserved += backend_->measure_text("Saving... 100%") + 24.0f;
    if (!status_notice_.empty())
      reserved += 2.0f * kNoticePadding + backend_->measure_text("...") + 24.0f;
    statusline = fit_status_text(
        *backend_, statusline,
        std::max(0.0f, window_width - 2.0f * kMargin - reserved));
  }
  if (!statusline.empty()) {
    // the whole line belongs to the slot: it replaces the built-in left
    // segment and the right-aligned line count (both are in the material)
    const float width = backend_->measure_text(statusline);
    backend_->draw_text(kMargin, status_y, statusline, kStatusFg);
    left = kMargin + width + 24.0f;
    drawn_statusline_ = statusline;
  } else {
    drawn_statusline_.clear();
    const std::string pos = "Ln " + std::to_string(st.cursor_line + 1) +
                            ", Col " + std::to_string(st.cursor_char_col + 1);
    const float pos_w = backend_->measure_text(pos);
    backend_->draw_text(kMargin, status_y, pos, kStatusFg);
    left = kMargin + pos_w + 24.0f;
    // mode indicator: whatever state is active names itself here — plugin
    // modes get the badge for free (nothing shows in the pure-Emacs shape)
    if (const auto *active = states_.active();
        active != nullptr && !active->display_name.empty()) {
      backend_->draw_text(left, status_y, active->display_name, kLineNoCurFg);
      left += backend_->measure_text(active->display_name) + 24.0f;
    }
    total_w = backend_->measure_text(total);
    backend_->draw_text(window_width - kMargin - total_w, status_y, total,
                        kStatusFg);
  }
  // a background save owns no dialog: progress lives inline
  if (save_) {
    const std::string saving =
        "Saving... " + std::to_string(save_percent()) + "%";
    backend_->draw_text(left, status_y, saving, kStatusFg);
    left += backend_->measure_text(saving) + 24.0f;
  }
  // transient warning (blocked close, I/O errors): center it in the free
  // span only. On narrow windows it is ellipsized instead of colliding
  // with the position/mode text or the line count.
  if (!status_notice_.empty()) {
    const float gap =
        window_width - kMargin - total_w - left - 2.0f * kNoticePadding;
    if (gap > 0.0f) {
      const std::string notice =
          fit_status_text(*backend_, status_notice_, gap);
      if (!notice.empty()) {
        const float notice_w = backend_->measure_text(notice);
        backend_->draw_text(left + kNoticePadding + (gap - notice_w) / 2.0f,
                            status_y, notice, kNoticeFg);
      }
    }
  }

  // -- floating panels above the status bar ---------------------------------
  // While the echo line owns the keyboard the editor surface dims: the
  // interface has switched, the body is out of focus.
  if (echo_mode)
    backend_->draw_rect(0.0f, 0.0f, static_cast<float>(window_->size().first),
                        layout_.status_top, {0, 0, 0, 130});
  if (echo_active())
    draw_mx_panel(line_h);
  else if (which_key_visible_)
    draw_which_key(line_h);
  else
    draw_lsp_panels(line_h);

  // the title tracks the modified flag's edges only (setting it every
  // frame can make the window system flicker)
  if (doc_dirty() != title_dirty_) {
    if (!doc_dirty())
      status_notice_.clear(); // the warning dies with the dirty state
    update_title();
  }
  if (script_ != nullptr)
    static_cast<void>(script_->emit_hook(
        "on_after_render", std::span<const std::string>(mode_stack)));
  backend_->present();
}

void App::queue_script_hook(std::string_view name) {
  if (script_ != nullptr)
    script_->hooks().queue(name);
}

bool App::emit_script_hook(std::string_view name) {
  if (script_ == nullptr)
    return false;
  const std::vector<std::string> stack = script_->focused_mode_stack();
  return script_->emit_hook(name, std::span<const std::string>(stack));
}

bool App::emit_script_hook(std::string_view name, const std::string &arg) {
  if (script_ == nullptr)
    return false;
  const std::vector<std::string> stack = script_->focused_mode_stack();
  return script_->emit_hook(name, std::span<const std::string>(stack), arg);
}

// -- floating panels ---------------------------------------------------------

std::size_t App::completion_prefix_start() const {
  const editor::Cursor &cur = editor_.cursor();
  const std::size_t caret = cur.byte_offset(doc_);
  const std::string text = doc_.line_at(cur.line());
  const std::size_t line_start = doc_.byte_offset_of_line(cur.line());
  std::size_t col = caret > line_start ? caret - line_start : 0;
  col = std::min(col, text.size());
  while (col > 0) {
    const auto c = static_cast<unsigned char>(text[col - 1]);
    if (std::isalnum(c) == 0 && c != '_')
      break;
    --col;
  }
  return line_start + col;
}

void App::lsp_request_completion() {
  lsp::LspClient *client = lsp_.client_for(doc_);
  if (client == nullptr ||
      client->state() != lsp::LspClient::State::initialized ||
      !client->capabilities().completion) {
    status_notice_ = "No completion available for this file";
    return;
  }
  const std::string uri = lsp_.uri_for(doc_);
  if (uri.empty())
    return;
  const std::size_t caret = editor_.cursor().byte_offset(doc_);
  const lsp::Position pos = lsp::to_lsp_position(doc_, caret);
  const std::size_t start = completion_prefix_start();
  if (completion_request_ != 0)
    client->cancel(completion_request_);
  const nlohmann::json params = {
      {"textDocument", {{"uri", uri}}},
      {"position", {{"line", pos.line}, {"character", pos.character}}},
      {"context", {{"triggerKind", 1}}},
  };
  const std::uint64_t generation = document_generation_;
  completion_request_ = client->request(
      "textDocument/completion", params,
      [this, start, caret, generation](const nlohmann::json &result) {
        // A response for a replaced buffer, or one whose caret moved while
        // the request was in flight, would replace the wrong bytes.
        if (generation != document_generation_ ||
            editor_.cursor().byte_offset(doc_) != caret)
          return;
        completion_request_ = 0;
        auto items = lsp::parse_completion_items(result);
        if (items.empty()) {
          status_notice_ = "No completions";
          lsp_ui_dirty_ = true;
          return;
        }
        completion_panel_ = Lsp_completion_panel{std::move(items), 0, start};
        lsp_ui_dirty_ = true;
      },
      std::chrono::seconds(5));
}

void App::lsp_confirm_completion() {
  if (!completion_panel_) {
    return;
  }
  if (completion_panel_->items.empty()) {
    completion_panel_.reset();
    return;
  }
  const lsp::CompletionItem item =
      completion_panel_->items[completion_panel_->selected];
  const std::size_t anchor = completion_panel_->anchor;
  completion_panel_.reset();
  // Replace the typed prefix with the item's text as one undo step.
  editor_.select_range(anchor, editor_.cursor().byte_offset(doc_));
  editor_.paste(item.insert_text);
}

void App::lsp_goto_definition() {
  lsp::LspClient *client = lsp_.client_for(doc_);
  if (client == nullptr ||
      client->state() != lsp::LspClient::State::initialized ||
      !client->capabilities().definition) {
    status_notice_ = "No definition support for this file";
    return;
  }
  const std::string uri = lsp_.uri_for(doc_);
  if (uri.empty())
    return;
  const lsp::Position pos =
      lsp::to_lsp_position(doc_, editor_.cursor().byte_offset(doc_));
  const nlohmann::json params = {
      {"textDocument", {{"uri", uri}}},
      {"position", {{"line", pos.line}, {"character", pos.character}}},
  };
  const std::uint64_t generation = document_generation_;
  client->request(
      "textDocument/definition", params,
      [this, uri, generation](const nlohmann::json &result) {
        if (generation != document_generation_)
          return; // the buffer was replaced while the request ran
        std::string target;
        lsp::Position start;
        lsp::Position end;
        if (!lsp::first_location(result, target, start, end)) {
          status_notice_ = "No definition found";
          return;
        }
        // Remember where the jump started so alt-left can come back.
        if (session_.has_path()) {
          nav_back_.push_back(Nav_point{
              session_.path(),
              lsp::to_lsp_position(doc_, editor_.cursor().byte_offset(doc_))});
        }
        // Servers may spell the same file's URI differently (Windows 8.3
        // vs long paths): compare canonical files, not strings, so a
        // same-file jump never reloads the buffer through load_file.
        bool same_file = target == uri;
        if (!same_file && session_.has_path()) {
          std::error_code ec;
          same_file = std::filesystem::equivalent(platform::uri_to_path(target),
                                                  session_.path(), ec) &&
                      !ec;
        }
        if (same_file) {
          editor_.select_range(lsp::from_lsp_position(doc_, start),
                               lsp::from_lsp_position(doc_, end));
          lsp_ui_dirty_ = true;
          return;
        }
        const std::filesystem::path path = platform::uri_to_path(target);
        if (path.empty()) {
          status_notice_ = "Definition has no local file";
          return;
        }
        pending_jump_ = Pending_jump{path.string(), start};
      },
      std::chrono::seconds(5));
}

void App::lsp_nav_back() {
  if (nav_back_.empty()) {
    status_notice_ = "No earlier jump position";
    return;
  }
  const Nav_point point = nav_back_.back();
  nav_back_.pop_back();
  if (session_.has_path() && point.path == session_.path()) {
    const std::size_t byte = lsp::from_lsp_position(doc_, point.position);
    editor_.select_range(byte, byte);
    return;
  }
  pending_jump_ = Pending_jump{point.path, point.position};
}

void App::lsp_request_hover() {
  request_hover_at(editor_.cursor().byte_offset(doc_), -1.0f, -1.0f);
}

void App::lsp_hover_or_diagnostic() {
  const std::string uri = lsp_.uri_for(doc_);
  std::vector<const lsp::Diagnostic *> diagnostics;
  if (!uri.empty()) {
    const std::size_t caret = editor_.cursor().byte_offset(doc_);
    diagnostics = lsp_.diagnostics().query(uri, caret, caret + 1);
    if (diagnostics.empty()) {
      // K anywhere on an error line explains it, not only on the exact
      // red range (clangd often points at one punctuation byte).
      const std::size_t line = editor_.state().cursor_line;
      const std::size_t start = doc_.byte_offset_of_line(line);
      const std::size_t end = start + doc_.line_at(line).size() + 1;
      diagnostics = lsp_.diagnostics().query(uri, start, end);
    }
  }
  if (diagnostics.empty()) {
    lsp_request_hover();
    return;
  }
  std::string text;
  constexpr std::size_t kMaxShown = 6;
  const std::size_t shown = std::min(diagnostics.size(), kMaxShown);
  for (std::size_t i = 0; i < shown; ++i) {
    const lsp::Diagnostic &diagnostic = *diagnostics[i];
    if (!text.empty())
      text += "\n\n";
    text.append(diagnostic_severity_name(diagnostic.severity));
    text += ": ";
    text += diagnostic.message.empty() ? std::string("(no message)")
                                       : diagnostic.message;
    if (!diagnostic.code.empty())
      text += " [" + diagnostic.code + "]";
    if (!diagnostic.source.empty())
      text += " (" + diagnostic.source + ")";
  }
  if (diagnostics.size() > shown)
    text += "\n\n+ " + std::to_string(diagnostics.size() - shown) + " more";
  hover_panel_ = Hover_panel{std::move(text), -1.0f, -1.0f};
  lsp_ui_dirty_ = true;
}

void App::request_hover_at(std::size_t byte, float x, float y) {
  // (B3, ruling 13) the hover.content slot answers first: its string
  // takes the existing Hover_panel path (the same panel, coordinates and
  // dismissal flow as LSP hovers). nil / error / non-string falls through
  // to the LSP pipeline below, which behaves exactly as before.
  if (script_ != nullptr) {
    if (auto content = script_->hover_content(doc_, byte)) {
      hover_panel_ = Hover_panel{std::move(*content), x, y};
      lsp_ui_dirty_ = true;
      return;
    }
  }
  lsp::LspClient *client = lsp_.client_for(doc_);
  if (client == nullptr ||
      client->state() != lsp::LspClient::State::initialized ||
      !client->capabilities().hover) {
    if (x < 0.0f)
      status_notice_ = "No hover support for this file";
    return;
  }
  const std::string uri = lsp_.uri_for(doc_);
  if (uri.empty())
    return;
  const lsp::Position pos = lsp::to_lsp_position(doc_, byte);
  const nlohmann::json params = {
      {"textDocument", {{"uri", uri}}},
      {"position", {{"line", pos.line}, {"character", pos.character}}},
  };
  if (hover_request_ != 0)
    client->cancel(hover_request_);
  const std::uint64_t generation = document_generation_;
  hover_request_ = client->request(
      "textDocument/hover", params,
      [this, x, y, generation](const nlohmann::json &result) {
        if (generation != document_generation_)
          return; // the buffer was replaced while the request ran
        hover_request_ = 0;
        const auto contents = result.find("contents");
        const std::string text = contents == result.end()
                                     ? std::string{}
                                     : lsp::hover_text(*contents);
        if (text.empty()) {
          if (x < 0.0f)
            status_notice_ = "No hover information";
          return;
        }
        hover_panel_ = Hover_panel{text, x, y};
        lsp_ui_dirty_ = true;
      },
      std::chrono::seconds(5));
}

bool App::completion_has_item(std::string_view text) const {
  if (!completion_panel_)
    return false;
  for (const lsp::CompletionItem &item : completion_panel_->items) {
    if (item.label == text || item.insert_text == text)
      return true;
  }
  return false;
}

bool App::handle_lsp_popup_key(const key::Key &k) {
  if (hover_panel_) {
    const bool escape = k.code == key::kEsc && k.mods == key::mod_none;
    hover_panel_.reset(); // any key dismisses the tooltip
    if (escape)
      return true;
  }
  if (!completion_panel_)
    return false;
  const bool ctrl = (k.mods & key::mod_ctrl) != 0;
  if (k.code == key::kEsc && k.mods == key::mod_none) {
    completion_panel_.reset();
    return true;
  }
  const std::size_t count = completion_panel_->items.size();
  if (count == 0) {
    completion_panel_.reset();
    return false;
  }
  if (k.code == key::kUp || (ctrl && k.code == 'p')) {
    completion_panel_->selected =
        (completion_panel_->selected + count - 1) % count;
    return true;
  }
  if (k.code == key::kDown || (ctrl && k.code == 'n')) {
    completion_panel_->selected = (completion_panel_->selected + 1) % count;
    return true;
  }
  if (k.code == key::kRet || k.code == key::kTab) {
    lsp_confirm_completion();
    return true;
  }
  // Any other key dismisses the list and keeps its normal meaning.
  completion_panel_.reset();
  return false;
}

void App::service_pending_jump() {
  if (!pending_jump_)
    return;
  const Pending_jump jump = std::move(*pending_jump_);
  pending_jump_.reset();
  if (!load_file(jump.path))
    return; // load_file has set the status notice
  const std::size_t byte = lsp::from_lsp_position(doc_, jump.position);
  editor_.select_range(byte, byte);
}

void App::draw_lsp_panels(float line_h) {
  const float win_w = static_cast<float>(window_->size().first);
  const float max_w = win_w - 2.0f * kMargin;
  const editor::Cursor &cur = editor_.cursor();
  const std::size_t first_line = viewport_.first_line();
  const bool caret_visible = cur.line() >= first_line &&
                             cur.line() - first_line < viewport_.visible_rows();
  float caret_y = kMargin;
  if (caret_visible)
    caret_y =
        kMargin + static_cast<float>(cur.line() - first_line + 1) * line_h;

  if (hover_panel_) {
    const std::string &text = hover_panel_->text;
    std::vector<std::string> lines;
    std::size_t start = 0;
    while (start <= text.size()) {
      const std::size_t end = text.find('\n', start);
      lines.push_back(text.substr(
          start, end == std::string::npos ? std::string::npos : end - start));
      if (end == std::string::npos)
        break;
      start = end + 1;
    }
    const std::size_t rows = std::min(lines.size(), std::size_t{12});
    float text_w = 0.0f;
    for (std::size_t i = 0; i < rows; ++i)
      text_w = std::max(text_w, backend_->measure_text(lines[i]));
    const float panel_w = std::min(max_w, text_w + 24.0f);
    const float panel_h = static_cast<float>(rows) * line_h + 12.0f;
    float y = caret_y;
    float x = layout_.text_left;
    if (hover_panel_->x >= 0.0f) {
      x = hover_panel_->x + 14.0f;
      y = hover_panel_->y + 18.0f;
    }
    if (y + panel_h > layout_.status_top)
      y = std::max(kMargin, caret_y - panel_h - line_h);
    y = std::min(y, std::max(kMargin, layout_.status_top - panel_h));
    x = std::min(std::max(kMargin, x), win_w - panel_w - kMargin);
    backend_->draw_rect(x, y, panel_w, panel_h, kSeparator);
    backend_->draw_rect(x + 1.0f, y + 1.0f, panel_w - 2.0f, panel_h - 2.0f,
                        kPanelBg);
    for (std::size_t i = 0; i < rows; ++i)
      backend_->draw_text(x + 12.0f, y + 6.0f + static_cast<float>(i) * line_h,
                          lines[i], kStatusFg);
  }

  if (completion_panel_) {
    const auto &items = completion_panel_->items;
    const std::size_t rows = std::min(items.size(), std::size_t{8});
    const std::size_t selected = completion_panel_->selected;
    const std::size_t first_item = selected >= rows ? selected - rows + 1 : 0;
    float list_w = 0.0f;
    for (std::size_t i = 0; i < rows; ++i) {
      const auto &item = items[first_item + i];
      float w = backend_->measure_text(item.label);
      if (!item.detail.empty())
        w += 16.0f + backend_->measure_text(item.detail);
      list_w = std::max(list_w, w);
    }
    const float panel_w = std::min(560.0f, std::max(220.0f, list_w + 24.0f));
    const float panel_h = static_cast<float>(rows) * line_h + 8.0f;
    float y = caret_y;
    if (y + panel_h > layout_.status_top)
      y = std::max(kMargin, caret_y - panel_h - line_h);
    const float x =
        std::min(std::max(kMargin, layout_.text_left + caret_width_),
                 win_w - panel_w - kMargin);
    backend_->draw_rect(x, y, panel_w, panel_h, kSeparator);
    backend_->draw_rect(x + 1.0f, y + 1.0f, panel_w - 2.0f, panel_h - 2.0f,
                        kPanelBg);
    for (std::size_t i = 0; i < rows; ++i) {
      const std::size_t index = first_item + i;
      const auto &item = items[index];
      const float row_y = y + 4.0f + static_cast<float>(i) * line_h;
      if (index == selected)
        backend_->draw_rect(x + 1.0f, row_y, panel_w - 2.0f, line_h,
                            kCurrentLineBg);
      const float label_w = backend_->measure_text(item.label);
      backend_->draw_text(x + 12.0f, row_y, item.label,
                          index == selected ? kLineNoCurFg : kStatusFg);
      if (!item.detail.empty())
        backend_->draw_text(x + 12.0f + label_w + 16.0f, row_y, item.detail,
                            kLineNoFg);
    }
  }
}

void App::draw_mx_panel(float line_h) {
  const float win_w = static_cast<float>(window_->size().first);
  const float panel_w = std::min(560.0f, win_w - 2.0f * kMargin);
  const float panel_x = (win_w - panel_w) / 2.0f;
  const float panel_y = 12.0f;
  const std::size_t rows = std::min(mx_.filtered.size(), mx_max_visible_);
  const float panel_h = (static_cast<float>(rows) + 1.0f) * line_h + 10.0f;
  const float text_x = panel_x + 12.0f;

  // 1px frame from two nested rects
  backend_->draw_rect(panel_x, panel_y, panel_w, panel_h, kSeparator);
  backend_->draw_rect(panel_x + 1.0f, panel_y + 1.0f, panel_w - 2.0f,
                      panel_h - 2.0f, kPanelBg);

  const std::string query_line = "M-x " + mx_.query;
  const float query_y = panel_y + 6.0f;
  backend_->draw_text(text_x, query_y, query_line, kNoticeFg);
  // the palette owns the caret and the IME anchor while mx is up; the
  // bar sits AT the caret's byte offset, not just at the end
  const float prefix_w =
      backend_->measure_text(query_line.substr(0, 4 + mx_.caret));
  backend_->draw_rect(text_x + prefix_w, query_y, 2.0f, line_h,
                      {235, 235, 120, 255});
  window_->set_text_input_area(static_cast<int>(text_x + prefix_w),
                               static_cast<int>(query_y), 2,
                               static_cast<int>(backend_->text_ascent()));
  // a hairline under the query separates input from the candidates
  backend_->draw_rect(panel_x + 1.0f, query_y + line_h + 1.0f, panel_w - 2.0f,
                      1.0f, kSeparator);

  for (std::size_t i = 0; i < rows; ++i) {
    const float y = query_y + static_cast<float>(i + 1) * line_h + 2.0f;
    // Widths are measured at refilter; the command resolves by id so a
    // candidate unregistered while the palette is open renders inert
    // instead of dereferencing a dangling pointer.
    const command::Command *cmd = commands_.get(mx_.filtered[i].id);
    if (cmd == nullptr)
      continue;
    const float name_w = mx_.filtered[i].name_width;
    if (i == mx_.selected)
      backend_->draw_rect(panel_x + 1.0f, y, panel_w - 2.0f, line_h,
                          kCurrentLineBg);
    backend_->draw_text(text_x, y, cmd->name,
                        i == mx_.selected ? kLineNoCurFg : kStatusFg);
    const std::string desc =
        "  " + (cmd->description.empty() ? cmd->name : cmd->description);
    backend_->draw_text(text_x + name_w + 16.0f, y, desc, kLineNoFg);
  }
  if (mx_.filtered.empty()) {
    backend_->draw_text(text_x, query_y + line_h + 2.0f, "no match", kLineNoFg);
  } else if (mx_.filtered.size() > mx_max_visible_) {
    const std::string more =
        "+" + std::to_string(mx_.filtered.size() - mx_max_visible_) +
        " more  (C-n/C-p)";
    const float more_w = backend_->measure_text(more);
    backend_->draw_text(panel_x + panel_w - more_w - 10.0f, query_y, more,
                        kLineNoFg);
  }
}

void App::draw_which_key(float line_h) {
  const keymap::Keymap *km = pending_keymap();
  if (!km || !km->has_pending())
    return;
  auto cands = km->candidates(km->pending());
  // commands can hide from the panel (visible_in_which_key=false); a
  // prefix-only candidate has no command and always shows
  const auto hidden = [this](const keymap::Keymap::Candidate &c) {
    if (!c.command)
      return false;
    const command::Command *cmd = commands_.get(*c.command);
    return cmd != nullptr && !cmd->visible_in_which_key;
  };
  cands.erase(std::remove_if(cands.begin(), cands.end(), hidden), cands.end());
  if (cands.empty())
    return;
  const float panel_h = static_cast<float>(cands.size()) * line_h + 8.0f;
  const float panel_y = layout_.status_top - panel_h - 4.0f;
  backend_->draw_rect(kMargin - 8.0f, panel_y, 380.0f, panel_h, kPanelBg);
  backend_->draw_rect(kMargin - 8.0f, panel_y, 380.0f, 1.0f, kSeparator);
  for (std::size_t i = 0; i < cands.size(); ++i) {
    const float y = panel_y + 4.0f + static_cast<float>(i) * line_h;
    const std::string key_str = key::format_key(cands[i].next_key); // once
    backend_->draw_text(kMargin, y, key_str, kNoticeFg);
    std::string label;
    if (cands[i].command) {
      const std::string &desc = commands_.description_of(*cands[i].command);
      label = desc.empty() ? "command" : desc;
    } else {
      label = "… (" + std::to_string(cands[i].deeper_count) + " more)";
    }
    const float key_w = backend_->measure_text(key_str); // reuses key_str
    backend_->draw_text(kMargin + key_w + 16.0f, y, label, kStatusFg);
  }
}

void App::handle_event(const sdl::Event &event) {
  last_event_ms_ = sdl::ticks_ms();
  switch (event.type) {
  case sdl::Event_type::quit:
    // window X: same guarded path as the quit command
    request_quit();
    return;
  case sdl::Event_type::key_down:
    // a bare key means the IME no longer owns the keyboard: any composition
    // it was showing is stale (the IME consumes composing keys itself)
    clear_preedit();
    dispatch_key(key::Key{event.key_code, event.key_mods});
    return;
  case sdl::Event_type::text_editing: {
    // composition update: draw only, never part of the document
    const auto *st = states_.active();
    const auto policy =
        st ? st->text_input_policy : keymap::state::Text_input_policy::insert;
    if (policy == keymap::state::Text_input_policy::insert)
      set_preedit(event.text, event.text_start, event.text_length);
    return;
  }
  case sdl::Event_type::text_input: {
    // a commit always ends the composition, even if its text is swallowed
    clear_preedit();
    // a half-typed sequence swallows the text its keys would produce
    if (pending_keymap() != nullptr)
      return; // a half-typed sequence swallows the text its keys would produce
    // ...and so does a key that just completed or died in one: the key
    // died with the sequence, its text dies too (one event, one clear)
    if (swallow_next_text_) {
      swallow_next_text_ = false;
      return;
    }
    const auto *st = states_.active();
    const auto policy =
        st ? st->text_input_policy : keymap::state::Text_input_policy::insert;
    switch (policy) {
    case keymap::state::Text_input_policy::insert:
      editor_.on_text_input(event.text);
      viewport_.ensure_cursor_visible(editor_.cursor().line());
      return;
    case keymap::state::Text_input_policy::swallow:
      return;
    case keymap::state::Text_input_policy::redirect:
      if (st->on_text_input) {
        if (auto fed = st->on_text_input(event.text); !fed)
          log_.warning("text input hook failed: " +
                       command::message(fed.error()));
      }
      return;
    }
    return;
  }
  case sdl::Event_type::mouse_wheel: {
    // Accumulate fractional motion (trackpads); scroll whole notches only.
    // wheel_y > 0 = view earlier content. Each notch is a keymap event:
    // <wheel-up>/<wheel-down> (and ctrl-/alt- variants) are rebindable,
    // and the mx state binds them to its own pagers.
    constexpr float kLinesPerUnit = 3.0f;
    // the echo line pages one candidate per unit (its old feel); the body
    // scrolls three text lines per unit
    const float scale = echo_active() ? 1.0f : kLinesPerUnit;
    pending_scroll_ += event.wheel_y * scale;
    const int whole = static_cast<int>(pending_scroll_);
    if (whole == 0)
      return;
    pending_scroll_ -= static_cast<float>(whole);
    const std::uint32_t code =
        whole > 0 ? key::kMouseWheelUp : key::kMouseWheelDown;
    const int steps = whole > 0 ? whole : -whole;
    for (int i = 0; i < steps; ++i)
      dispatch_key(key::Key{code, event.key_mods});
    return;
  }
  case sdl::Event_type::mouse_button: {
    if (!event.mouse_down)
      return;        // release: the press/drag own the selection state
    clear_preedit(); // clicking cancels an IME composition
    completion_panel_.reset(); // a click leaves any LSP panel
    hover_panel_.reset();

    // a click in the document is focus moving back to the body: any
    // echo-line state (M-x) yields before the caret lands
    if (echo_active())
      switch_state_off();
    mouse_byte_ = byte_at(event.mouse_x, event.mouse_y);
    // Pointer gestures are pseudo-keys in the same keymap as keyboard
    // chords: <mouse-left>, <mouse-double>, <mouse-triple>. The default
    // table binds ctrl-/alt-<mouse-left> to mouse_add_cursor; a user can
    // rebind any of them from Lua.
    const std::uint32_t code = event.mouse_clicks >= 3   ? key::kMouseTriple
                               : event.mouse_clicks == 2 ? key::kMouseDouble
                                                         : key::kMouseLeft;
    dispatch_key(key::Key{code, event.key_mods});
    return;
  }
  case sdl::Event_type::mouse_motion:
    mouse_byte_ = byte_at(event.mouse_x, event.mouse_y);
    if (event.mouse_down) {
      // drag: the press set the anchor; the caret follows the pointer and
      // extends the selection (the binding is <mouse-drag>)
      hover_panel_.reset();
      dispatch_key(key::Key{key::kMouseDrag, event.key_mods});
      return;
    }
    // Bare motion only feeds hover tracking; service_timers fires the
    // request once the pointer has been still for 300 ms.
    mouse_present_ = true;
    hover_x_ = event.mouse_x;
    hover_y_ = event.mouse_y;
    last_mouse_move_ms_ = sdl::ticks_ms();
    hover_panel_.reset();
    return;
  case sdl::Event_type::mouse_leave:
    mouse_present_ = false;
    hover_panel_.reset();
    return;
  case sdl::Event_type::window:
  case sdl::Event_type::other:
    return;
  }
}

std::size_t App::byte_at(float x, float y) {
  // pixel -> line: rows are line_h tall under the top margin (truncation
  // is fine: negative rows clamp to 0 anyway); rows past the content
  // clamp onto the last line, so bottom-margin clicks land there
  const float line_h = backend_->line_height();
  const auto row =
      static_cast<std::ptrdiff_t>((y - layout_.content_top) / line_h);
  const std::size_t first_line = viewport_.first_line();
  const std::size_t rows = viewport_.visible_rows();
  const std::size_t visible =
      doc_.line_exists(first_line + rows - 1)
          ? rows
          : (doc_.line_count() > first_line ? doc_.line_count() - first_line
                                            : 0);
  const auto max_row =
      static_cast<std::ptrdiff_t>(visible > 1 ? visible - 1 : 0);
  const std::size_t line =
      first_line +
      static_cast<std::size_t>(std::clamp<std::ptrdiff_t>(row, 0, max_row));

  // pixel -> byte column: walk UTF-8 characters (continuation bytes stay
  // with their lead byte); the caret goes on the left edge of the glyph
  // whose left half was clicked, past the end it sits at end-of-line
  const std::size_t ls = viewport_.line_offset(line);
  const std::string_view text = viewport_.line_text(line);
  // clicks left of the text (gutter or the gap behind the text) clamp to
  // column 0 naturally: a non-positive offset stops the walk immediately
  float px = x - layout_.text_left;
  std::size_t byte = 0;
  while (px > 0.0f && byte < text.size()) {
    std::size_t next = byte + 1;
    while (next < text.size() &&
           (static_cast<unsigned char>(text[next]) & 0xC0) == 0x80)
      ++next;
    const float w = backend_->measure_text(text.substr(byte, next - byte));
    if (px < w / 2.0f)
      break; // left half of the glyph: caret before it
    px -= w;
    byte = next;
  }
  return ls + byte;
}

void App::update_geometry() {
  const float line_h = backend_->line_height();
  const int win_h = window_->size().second;
  // the gutter tracks the line count's digit count and only ever grows:
  // crossing 9->10 or 99->100 widens it once, never back
  // Known lines only: a streamed document discovers lines on demand, and
  // the gutter is allowed to grow when the index finds more.
  while (doc_.known_line_count() > gutter_capacity_)
    gutter_capacity_ *= 10;
  std::size_t digits = 1;
  for (std::size_t cap = gutter_capacity_; cap >= 10; cap /= 10)
    ++digits;
  // measure_text("0") + breathing room on both sides
  layout_.gutter_width =
      static_cast<float>(digits) * backend_->measure_text("0") + kGutterPad +
      4.0f;
  layout_.content_top = kMargin;
  layout_.status_top = static_cast<float>(win_h) - kStatusHeight;
  layout_.content_bottom = layout_.status_top - kBottomPad;
  layout_.text_left = layout_.gutter_width + kMargin;
  const auto rows = static_cast<std::size_t>(
      std::max(0.0f, (layout_.content_bottom - layout_.content_top) / line_h));
  viewport_.set_geometry(rows);
}

// -- key dispatch -----------------------------------------------------------

void App::add_command(std::string name, std::string description,
                      std::string category, std::function<void()> handler) {
  // the common C++ case: a handler that cannot fail
  add_command(std::move(name), std::move(description), std::move(category),
              command::Handler(
                  [handler = std::move(handler)]() -> command::Result<void> {
                    handler();
                    return {};
                  }));
}

void App::add_command(std::string name, std::string description,
                      std::string category, command::Handler handler) {
  command::Command cmd;
  cmd.name = std::move(name);
  cmd.description = std::move(description);
  cmd.category = std::move(category);
  cmd.handler = std::move(handler);
  if (auto added = commands_.register_command(std::move(cmd)); !added)
    log_.error("command registration failed: " +
               command::message(added.error()));
}

void App::switch_state_back() {
  if (auto switched = states_.switch_back(); !switched)
    log_.warning("state switch failed: " +
                 keymap::state::message(switched.error()));
}

void App::switch_state_off() {
  if (auto left = states_.switch_to_none(); !left)
    log_.warning("state exit failed: " + keymap::state::message(left.error()));
}

void App::setup_keymap() {
  // -- editor primitives ---------------------------------------------------
  const auto motion = [&](const char *name, const char *desc,
                          editor::Key_action action, bool extend) {
    add_command(name, desc, "edit", [this, action, extend] {
      editor_.on_key_action(action, extend);
    });
  };
  motion("move_char_left", "Move left one character", editor::Key_action::left,
         false);
  motion("move_char_right", "Move right one character",
         editor::Key_action::right, false);
  motion("move_line_up", "Move up one line", editor::Key_action::up, false);
  motion("move_line_down", "Move down one line", editor::Key_action::down,
         false);
  motion("move_line_start", "Move to start of line", editor::Key_action::home,
         false);
  motion("move_line_end", "Move to end of line", editor::Key_action::end,
         false);
  motion("extend_char_left", "Extend selection left", editor::Key_action::left,
         true);
  motion("extend_char_right", "Extend selection right",
         editor::Key_action::right, true);
  motion("extend_line_up", "Extend selection up", editor::Key_action::up, true);
  motion("extend_line_down", "Extend selection down", editor::Key_action::down,
         true);
  motion("extend_line_start", "Extend selection to start of line",
         editor::Key_action::home, true);
  motion("extend_line_end", "Extend selection to end of line",
         editor::Key_action::end, true);
  motion("delete_char_back", "Delete the character before the caret",
         editor::Key_action::backspace, false);
  motion("delete_char_fwd", "Delete the character at the caret",
         editor::Key_action::del, false);
  motion("insert_newline", "Insert a newline", editor::Key_action::enter,
         false);
  motion("insert_tab", "Insert a tab (spaces)", editor::Key_action::tab, false);

  add_command("move_word_forward", "Move to the next word start", "edit",
              [this] { editor_.move_word_forward(); });
  add_command("move_word_backward", "Move to the previous word start", "edit",
              [this] { editor_.move_word_backward(); });
  add_command("extend_word_forward", "Extend selection to the next word start",
              "edit", [this] { editor_.move_word_forward(/*extend=*/true); });
  add_command("extend_word_backward",
              "Extend selection to the previous word start", "edit",
              [this] { editor_.move_word_backward(/*extend=*/true); });
  add_command("move_word_end", "Move to the end of the word", "edit",
              [this] { editor_.move_word_end(); });
  add_command("extend_word_end", "Extend selection to the word end", "edit",
              [this] { editor_.move_word_end(/*extend=*/true); });
  // Vim ce/cw: the selection includes the word's last character.
  add_command(
      "extend_word_end_inclusive",
      "Extend selection through the word's last character", "edit",
      [this] { editor_.move_word_end(/*extend=*/true, /*inclusive=*/true); });
  add_command("move_line_smart_start", "Move to the line's first non-blank",
              "edit", [this] { editor_.move_line_smart_start(); });
  add_command("extend_line_smart_start",
              "Extend selection to the line's first non-blank", "edit",
              [this] { editor_.move_line_smart_start(/*extend=*/true); });
  add_command("paste_before", "Paste before the caret / a line above",
              "clipboard",
              [this] { editor_.paste_before(sdl::clipboard_text()); });
  add_command("join_lines", "Join the next line into this one", "edit",
              [this] { editor_.join_lines(); });
  add_command("select_char_backward", "Mark the character before the caret",
              "edit", [this] { editor_.select_char_backward(); });
  add_command("move_doc_start", "Move to the start of the document", "edit",
              [this] { editor_.move_doc_start(); });
  add_command("move_doc_end", "Move to the end of the document", "edit",
              [this] { editor_.move_doc_end(); });
  add_command("extend_doc_start", "Extend selection to the document start",
              "edit", [this] { editor_.move_doc_start(/*extend=*/true); });
  add_command("extend_doc_end", "Extend selection to the document end", "edit",
              [this] { editor_.move_doc_end(/*extend=*/true); });
  add_command("select_line", "Mark whole lines from the cursor line (V)",
              "edit", [this] { editor_.select_line(); });
  add_command("select_charwise", "Mark by characters (v)", "edit",
              [this] { editor_.select_charwise(); });
  add_command("select_char_forward", "Mark the character at the caret", "edit",
              [this] { editor_.select_char_forward(); });
  add_command("select_word_next",
              "Select the word / add its next occurrence (Ctrl+Shift+D)",
              "edit", [this] { editor_.select_word_next(); });
  add_command("select_all", "Select the whole document", "edit",
              [this] { editor_.select_all(); });
  add_command("lsp_completion", "Language server completion (Ctrl-Space)",
              "lsp", [this] { lsp_request_completion(); });
  add_command("lsp_goto_definition", "Jump to the definition (F12)", "lsp",
              [this] { lsp_goto_definition(); });
  add_command("lsp_hover", "Show hover information", "lsp",
              [this] { lsp_request_hover(); });
  add_command("lsp_hover_or_diagnostic",
              "Show the diagnostic at the cursor, else hover (K)", "lsp",
              [this] { lsp_hover_or_diagnostic(); });
  add_command("lsp_nav_back", "Return to the previous jump position", "lsp",
              [this] { lsp_nav_back(); });
  add_command("add_cursor_above", "Add a cursor on the line above", "edit",
              [this] { editor_.add_cursor_above(); });
  add_command("add_cursor_below", "Add a cursor on the line below", "edit",
              [this] { editor_.add_cursor_below(); });
  add_command("remove_last_cursor", "Retract the most recently added cursor",
              "edit", [this] { editor_.remove_last_cursor(); });
  add_command("clear_extra_cursors", "Drop every cursor but the primary",
              "edit", [this] { editor_.clear_extra_cursors(); });
  // -- mouse -----------------------------------------------------------------
  // The pointer gesture commands read mouse_byte_ (set by the event
  // handler just before the keymap dispatch), so binding a click is the
  // same mechanism as binding a chord.
  add_command("mouse_click", "Place the caret at the pointer", "mouse",
              [this] { editor_.on_click(mouse_byte_); });
  add_command("mouse_extend_selection", "Extend the selection to the pointer",
              "mouse",
              [this] { editor_.on_click(mouse_byte_, /*extend=*/true); });
  add_command("mouse_add_cursor", "Add a cursor at the pointer", "mouse",
              [this] { editor_.add_cursor_at(mouse_byte_); });
  add_command("mouse_select_word", "Select the word at the pointer", "mouse",
              [this] { editor_.on_double_click(mouse_byte_); });
  add_command("mouse_select_line", "Select the line at the pointer", "mouse",
              [this] { editor_.on_triple_click(mouse_byte_); });
  add_command("switch_back", "Return to the previous mode", "app",
              [this] { switch_state_back(); });
  add_command("scroll_line_up", "Scroll the view up one line", "view",
              [this] { viewport_.scroll_by(-1); });
  add_command("scroll_line_down", "Scroll the view down one line", "view",
              [this] { viewport_.scroll_by(1); });
  add_command(
      "scroll_half_up", "Scroll the view half a page up", "view", [this] {
        viewport_.scroll_by(-static_cast<int>(viewport_.visible_rows() / 2));
      });
  add_command(
      "scroll_half_down", "Scroll the view half a page down", "view", [this] {
        viewport_.scroll_by(static_cast<int>(viewport_.visible_rows() / 2));
      });
  add_command("view_center", "Keep the cursor line centered in the view",
              "view", [this] { viewport_.center_on(editor_.cursor().line()); });
  add_command("delete_to_line_end",
              "Delete to end of line (join at end of line)", "edit",
              [this] { editor_.delete_to_line_end(); });
  add_command("delete_line", "Delete the current line", "edit",
              [this] { editor_.delete_line(); });
  add_command("delete_word_forward", "Delete to the next word start", "edit",
              [this] { editor_.delete_word_forward(); });

  // -- clipboard -------------------------------------------------------------
  const auto copy_to_clipboard = [this](const std::string &text) {
    if (auto copied = sdl::set_clipboard_text(text); !copied)
      log_.warning(sdl::message(copied.error()));
  };
  add_command("copy_selection", "Copy the selection to the clipboard",
              "clipboard", [this, copy_to_clipboard] {
                if (const auto text = editor_.copy_selection())
                  copy_to_clipboard(*text);
              });
  add_command("cut_selection", "Cut the selection to the clipboard",
              "clipboard", [this, copy_to_clipboard] {
                if (const auto text = editor_.cut_selection())
                  copy_to_clipboard(*text);
              });
  add_command("paste", "Paste the clipboard at the caret", "clipboard",
              [this] { editor_.paste(sdl::clipboard_text()); });
  add_command(
      "yank_line", "Copy the current line to the clipboard", "clipboard",
      [this, copy_to_clipboard] { copy_to_clipboard(editor_.yank_line()); });
  add_command(
      "paste_after", "Paste the clipboard at/after the caret (line-wise below)",
      "clipboard", [this] { editor_.paste_after(sdl::clipboard_text()); });
  add_command("delete_selection", "Delete the selection", "edit",
              [this] { editor_.delete_selection(); });
  add_command("clear_selection", "Drop the selection, keep the caret", "edit",
              [this] { editor_.clear_selection(); });

  // -- history ----------------------------------------------------------------
  add_command("undo", "Undo the last edit", "history", [this] {
    editor_.undo();
    static_cast<void>(emit_script_hook("on_undo"));
  });
  add_command("redo", "Redo the undone edit", "history", [this] {
    editor_.redo();
    static_cast<void>(emit_script_hook("on_redo"));
  });

  // -- files ------------------------------------------------------------------
  add_command("save_file", "Save the current file", "file",
              [this] { save_file(); });
  add_command("save_file_as", "Save to a chosen path", "file", [this] {
    dialog_intent_ = Dialog_intent::save_as;
    dialog_.show_save(*window_);
  });
  add_command("open_file", "Open a file", "file", [this] {
    dialog_intent_ = Dialog_intent::open;
    dialog_.show_open(*window_);
  });

  // -- app / modes
  // --------------------------------------------------------------
  add_command("quit", "Quit (unsaved changes block)", "app",
              [this] { request_quit(); });
  add_command(
      "quit_forget", "Quit now, discarding unsaved changes", "app", [this] {
        if (save_) {
          // The discard must land on the snapshot seq (the new
          // base), so it waits for the anchor; then quit.
          quit_after_save_ = true;
          quit_forget_after_save_ = true;
          status_notice_ = "Saving... will quit when it finishes";
          return;
        }
        if (auto discarded = editor_.discard_unsaved_history(); !discarded)
          log_.warning("quit_forget: " + history::message(discarded.error()));
        quit_requested_ = true;
      });
  // Esc's base rung: dismiss inward-out — selection, then a status
  // notice. Esc never quits; quitting is C-x C-c (or M-x quit).
  add_command("cancel", "Esc: clear extra cursors, selection or notice", "app",
              [this] {
                if (editor_.clear_extra_cursors())
                  return;
                if (editor_.clear_selection())
                  return;
                if (!status_notice_.empty())
                  status_notice_.clear();
              });
  add_command("open_mx", "Execute a command by name (M-x)", "app", [this] {
    if (states_.find("mx")) {
      if (auto switched = states_.switch_to("mx"); !switched)
        log_.warning("mx switch failed: " +
                     keymap::state::message(switched.error()));
    }
  });
  add_command("exit_state", "Leave the active mode (back to typing)", "app",
              [this] { switch_state_off(); });
  // -- M-x echo line
  // --------------------------------------------------------------
  // UTF-8 continuation-byte test for the query caret math
  const auto mx_cont = [](char c) {
    return (static_cast<unsigned char>(c) & 0xC0) == 0x80;
  };
  add_command("mx_backspace", "M-x: erase the character before the caret",
              "app", [this, mx_cont] {
                if (mx_.caret == 0)
                  return;
                std::size_t b = mx_.caret;
                while (b > 0 && mx_cont(mx_.query[b - 1]))
                  --b;
                if (b > 0)
                  --b; // the lead byte
                mx_.query.erase(b, mx_.caret - b);
                mx_.caret = b;
                mx_refilter();
              });
  add_command("mx_delete", "M-x: erase the character at the caret", "app",
              [this, mx_cont] {
                if (mx_.caret >= mx_.query.size())
                  return;
                std::size_t e = mx_.caret + 1;
                while (e < mx_.query.size() && mx_cont(mx_.query[e]))
                  ++e;
                mx_.query.erase(mx_.caret, e - mx_.caret);
                mx_refilter();
              });
  add_command("mx_left", "M-x: move the query caret left", "app",
              [this, mx_cont] {
                if (mx_.caret == 0)
                  return;
                --mx_.caret;
                while (mx_.caret > 0 && mx_cont(mx_.query[mx_.caret]))
                  --mx_.caret;
              });
  add_command(
      "mx_right", "M-x: move the query caret right", "app", [this, mx_cont] {
        if (mx_.caret >= mx_.query.size())
          return;
        ++mx_.caret;
        while (mx_.caret < mx_.query.size() && mx_cont(mx_.query[mx_.caret]))
          ++mx_.caret;
      });
  add_command("mx_home", "M-x: query caret to start", "app",
              [this] { mx_.caret = 0; });
  add_command("mx_end", "M-x: query caret to end", "app",
              [this] { mx_.caret = mx_.query.size(); });
  add_command("mx_kill_to_end", "M-x: erase from the caret to the end", "app",
              [this] {
                mx_.query.erase(mx_.caret);
                mx_refilter();
              });
  add_command("mx_prev", "M-x: previous candidate", "app", [this] {
    if (mx_.selected > 0)
      --mx_.selected;
    else if (!mx_.filtered.empty())
      mx_.selected = mx_.filtered.size() - 1;
  });
  add_command("mx_next", "M-x: next candidate", "app", [this] {
    if (!mx_.filtered.empty())
      mx_.selected = (mx_.selected + 1) % mx_.filtered.size();
  });
  add_command("mx_confirm", "M-x: run the selected command", "app", [this] {
    if (mx_.selected >= mx_.filtered.size()) {
      switch_state_off(); // nothing to run: just leave
      return;
    }
    const command::CommandId id = mx_.filtered[mx_.selected].id;
    // exit BEFORE executing: the command may switch modes itself
    switch_state_back();
    execute(id);
  });
  add_command("mx_cancel", "M-x: dismiss without running", "app",
              [this] { switch_state_back(); });

  // -- state skeleton: only mx is engine-owned (the echo line mechanism).
  // normal/insert/visual are PLUGIN territory — see
  // src/script/builtin/modal_vim.lua.
  // None is active by default: zero states is the pure-Emacs baseline.
  keymap::state::State mx;
  mx.name = "mx";
  mx.display_name = "M-x";
  mx.text_input_policy = keymap::state::Text_input_policy::redirect;
  mx.on_enter = keymap::state::as_hook([this] {
    mx_.query.clear();
    mx_.caret = 0;
    mx_refilter();
  });
  mx.on_exit = keymap::state::as_hook([this] { mx_.query.clear(); });
  mx.on_text_input = keymap::state::as_text_hook([this](std::string_view text) {
    mx_.query.insert(mx_.caret, text);
    mx_.caret += text.size();
    mx_refilter();
  });
  if (auto added = states_.register_state(std::move(mx)); !added)
    log_.error("mx state registration failed: " +
               keymap::state::message(added.error()));

  // -- default bindings: data, loaded with validation -------------------------
  for (const keymap::Default_binding &b : keymap::k_default_bindings) {
    keymap::Keymap *km = nullptr;
    if (b.layer == "base") {
      km = &base_keymap_;
    } else if (auto *st = states_.find(std::string(b.layer))) {
      km = &st->keymap;
    }
    const command::Command *cmd = commands_.find_by_name(b.command);
    if (!km || !cmd) {
      log_.error("default binding skipped: layer=" + std::string(b.layer) +
                 " seq=" + std::string(b.seq) +
                 " command=" + std::string(b.command));
      continue;
    }
    auto seq = key::parse_seq(b.seq);
    if (!seq) {
      log_.error("default binding failed: " + std::string(b.seq) + ": " +
                 key::message(seq.error()));
      continue;
    }
    if (auto bound = km->bind(*seq, cmd->id); !bound)
      log_.error("default binding failed: " + std::string(b.seq) + ": " +
                 keymap::message(bound.error()));
  }

  // the wheel pagers by id: no per-tick name lookups
  if (const auto *prev = commands_.find_by_name("mx_prev"))
    mx_pager_[0] = prev->id;
  if (const auto *next = commands_.find_by_name("mx_next"))
    mx_pager_[1] = next->id;
}

void App::mx_refilter() {
  std::vector<const command::Command *> hits =
      mx_filter_ ? mx_filter_(mx_.query, commands_.list_for_mx())
                 : commands_.search(mx_.query);
  mx_.filtered.clear();
  mx_.filtered.reserve(hits.size());
  for (const command::Command *cmd : hits)
    mx_.filtered.push_back({cmd->id, backend_->measure_text(cmd->name)});
  mx_.selected = 0;
}

keymap::Keymap *App::pending_keymap() {
  if (pending_owner_ == nullptr)
    return nullptr;
  // A mode owner re-resolves by NAME: a re-registered mode replaces the
  // Keymap object (ModeDef's unique_ptr), so a pointer alone can dangle —
  // the layer the name now resolves to is the sequence's owner.
  if (!pending_owner_mode_.empty()) {
    script::ModeManager *modes =
        script_ != nullptr ? script_->mode_manager() : nullptr;
    if (modes == nullptr ||
        modes->keymap_for_mode(pending_owner_mode_) != pending_owner_) {
      pending_owner_ = nullptr;
      pending_owner_mode_.clear();
      return nullptr;
    }
  }
  // A state owner re-resolves by name the same way: otter.state.remove,
  // an overriding re-registration and the reload sweep each destroy the
  // State (its Keymap is a by-value member) — the pointer alone dangles
  // exactly like a mode layer's would.
  if (!pending_owner_state_.empty()) {
    const keymap::state::State *st = states_.find(pending_owner_state_);
    if (st == nullptr || &st->keymap != pending_owner_) {
      pending_owner_ = nullptr;
      pending_owner_state_.clear();
      return nullptr;
    }
  }
  // The sequence ended (matched/not_found reset the layer's pending; esc
  // or a state switch reset it too): the memory is stale — drop it.
  if (!pending_owner_->has_pending()) {
    pending_owner_ = nullptr;
    pending_owner_mode_.clear();
    pending_owner_state_.clear();
    return nullptr;
  }
  return pending_owner_;
}

// The test-visible owner accessor: same resolution the which-key panel
// uses (the panel draws the pending's candidates from this keymap).
const keymap::Keymap *App::pending_owner() const {
  if (pending_owner_ == nullptr)
    return nullptr;
  if (!pending_owner_mode_.empty()) {
    script::ModeManager *modes =
        script_ != nullptr ? script_->mode_manager() : nullptr;
    if (modes == nullptr ||
        modes->keymap_for_mode(pending_owner_mode_) != pending_owner_)
      return nullptr;
  }
  if (!pending_owner_state_.empty()) {
    const keymap::state::State *st = states_.find(pending_owner_state_);
    if (st == nullptr || &st->keymap != pending_owner_)
      return nullptr;
  }
  return pending_owner_->has_pending() ? pending_owner_ : nullptr;
}

void App::cancel_pending() {
  // The memory goes first: layers below reset defensively (a sequence
  // may only ever live in the owner, but a mode re-registration or a
  // rollback could have left residue in a replaced layer object).
  pending_owner_ = nullptr;
  pending_owner_mode_.clear();
  pending_owner_state_.clear();
  base_keymap_.reset_pending();
  if (auto *st = states_.active())
    st->keymap.reset_pending();
  // The mode layers can hold the sequence too (the owner memory made
  // them first-class dispatch layers): they reset along.
  if (script_ != nullptr) {
    if (auto *modes = script_->mode_manager(); modes != nullptr)
      for (const auto &layer : modes->mutable_mode_keymaps(doc_))
        layer.second->reset_pending();
  }
}

void App::execute(command::CommandId id) {
  if (auto ran = commands_.execute(id); !ran)
    log_.warning("command failed: " + command::message(ran.error()));
  // Motions and edits both end here; keeping the caret in view covers
  // both (a no-op when it never left). View commands own the scroll
  // position themselves — pulling the caret back would undo the scroll
  // (wheel browsing away from the caret is legitimate until it moves).
  // Echo-line commands never drag the body viewport either.
  const command::Command *cmd = commands_.get(id);
  const bool view_command = cmd != nullptr && cmd->category == "view";
  if (!view_command && !echo_active())
    viewport_.ensure_cursor_visible(editor_.cursor().line());
}

bool App::echo_active() const {
  const auto *st = states_.active();
  return st != nullptr &&
         st->text_input_policy == keymap::state::Text_input_policy::redirect;
}

bool App::text_would_insert() const {
  const auto *st = states_.active();
  return st == nullptr ||
         st->text_input_policy == keymap::state::Text_input_policy::insert;
}

void App::dispatch_key(const key::Key &k, bool evaluate_triggers) {
  // Holding a modifier to start a chord delivers key_downs for the
  // modifier ITSELF (scancodes) — those are never chords and must not
  // kill a pending sequence or reach any keymap. The chord is judged
  // when its real key arrives.
  if (key::is_modifier_key(k.code))
    return;
  // A swallow flag only ever guards the text of THIS key: that text, if
  // any, arrives before the next real key_down. Clearing here bounds a
  // platform that produced no text for the matched key (Linux alt chords
  // emit none) — the flag must never eat a later keystroke's character.
  swallow_next_text_ = false;
  // LSP panels own their keys while open (navigation, confirm, dismiss).
  if (handle_lsp_popup_key(k))
    return;
  // Esc cancels a half-typed sequence before anything else — the esc
  // bindings must not fire mid-sequence. The B2 owner memory answers:
  // a pending exists iff pending_keymap() is non-null.
  if (k.code == key::kEsc && k.mods == key::mod_none &&
      pending_keymap() != nullptr) {
    cancel_pending();
    return;
  }

  // The echo line must ALWAYS be exitable: Esc (tolerating stray mods,
  // some IMEs deliver them) and the Emacs C-g leave a redirect state
  // before any keymap is consulted.
  if (const auto *st = states_.active();
      st != nullptr &&
      st->text_input_policy == keymap::state::Text_input_policy::redirect &&
      (k.code == key::kEsc || (k.code == 'g' && k.mods == key::mod_ctrl))) {
    switch_state_back(); // the mx_cancel dance lives in the registry
    return;
  }

  // (B2) The on_key_press hook: any callback returning boolean false
  // swallows the key — it reaches no layer, no policy and no hook.
  if (emit_script_hook("on_key_press"))
    return;

  // 1. a pending sequence only continues in the keymap it started in
  // (the B2 owner memory): the first key picked the owner, so later keys
  // feed ONLY that layer — lower layers never see the continuation.
  if (keymap::Keymap *km = pending_keymap()) {
    const auto r = km->feed(k);
    if (r.prefix_fired)
      execute(r.prefix_fired);
    if (r.status == keymap::Keymap::Status::matched) {
      // the key died with the sequence; its text dies too (set BEFORE
      // execute: the command may switch states and change the policy)
      swallow_next_text_ = text_producing(k);
      execute(r.command);
      return;
    }
    if (r.status == keymap::Keymap::Status::pending) {
      pending_since_ = sdl::ticks_ms(); // timeout restarts per key
      return;
    }
    // not_found: the stray key dies with the sequence — and so does the
    // text it would have produced (covers the prefix_fired retry too:
    // its status is the retried key's outcome)
    swallow_next_text_ = text_producing(k);
    return;
  }

  // 2. the active state sees the key first
  if (auto *st = states_.active()) {
    const auto r = st->keymap.feed(k);
    if (r.prefix_fired)
      execute(r.prefix_fired);
    if (r.status == keymap::Keymap::Status::matched) {
      // the state's keymap consumed the key: its text dies, UNCONDITIONALLY
      // — evaluating the policy here would read the OUTGOING state, while
      // the command below may switch to insert and let the text through
      // (the A/i/o bug). redirect states never reach this with a
      // printable: their unbound keys die in the redirect branch below.
      swallow_next_text_ = text_producing(k);
      execute(r.command);
      return;
    }
    if (r.status == keymap::Keymap::Status::pending) {
      pending_owner_ = &st->keymap;
      pending_owner_state_ = st->name;
      pending_owner_mode_.clear();
      pending_since_ = sdl::ticks_ms();
      return;
    }
    // not found in the state: a redirect state OWNS the keyboard — its
    // key path only ever SWALLOWS (text_input is the single text source)
    if (st->text_input_policy == keymap::state::Text_input_policy::redirect)
      return;
    // swallow/insert states fall through to the mode layers and base on
    // purpose: the Emacs chords stay available inside normal/insert
  }

  // 3. the focused document's mode layers (minors first, ruling 5): the
  // first layer that recognizes the key owns any pending it starts —
  // recorded by name so a re-registration invalidates the pointer.
  if (script_ != nullptr) {
    if (auto *modes = script_->mode_manager(); modes != nullptr) {
      for (const auto &[mode, layer] : modes->mutable_mode_keymaps(doc_)) {
        const auto r = layer->feed(k);
        if (r.prefix_fired)
          execute(r.prefix_fired);
        if (r.status == keymap::Keymap::Status::matched) {
          swallow_next_text_ = text_producing(k);
          execute(r.command);
          return;
        }
        if (r.status == keymap::Keymap::Status::pending) {
          pending_owner_ = layer;
          pending_owner_mode_ = mode;
          pending_owner_state_.clear();
          pending_since_ = sdl::ticks_ms();
          return;
        }
        // not_found: the next layer (or base) sees the key
      }
    }
  }

  // 4. base — a pending it starts makes base the owner (the pointer
  // alone suffices: the base keymap outlives every dispatch).
  const auto r = base_keymap_.feed(k);
  if (r.prefix_fired)
    execute(r.prefix_fired);
  if (r.status == keymap::Keymap::Status::matched) {
    // consumed by base: same unconditional rule — base commands can
    // switch states too (open_mx from a future bare binding)
    swallow_next_text_ = text_producing(k);
    execute(r.command);
    return;
  }
  if (r.status == keymap::Keymap::Status::pending) {
    pending_owner_ = &base_keymap_;
    pending_owner_mode_.clear();
    pending_owner_state_.clear();
    pending_since_ = sdl::ticks_ms();
    return;
  }

  // 5. every layer missed: the `keys` trigger evaluation point (ruling
  // 16) — first-key only (a pending continuation returned above) and the
  // replay cannot re-enter (evaluate_triggers=false there). A hit loads
  // the plugin now and the same key re-dispatches once, so its fresh
  // binding answers immediately.
  if (evaluate_triggers && script_ != nullptr && script_->loader() != nullptr) {
    if (script_->loader()->note_keys_trigger(k)) {
      script_->loader()->drain();
      // The load can leave a stale owner; the replay starts clean — and
      // the replayed dispatch cannot re-enter the trigger branch.
      pending_owner_ = nullptr;
      pending_owner_mode_.clear();
      pending_owner_state_.clear();
      dispatch_key(k, /*evaluate_triggers=*/false);
      return;
    }
  }

  // 6. nothing handled the key: character production arrives as a
  // text_input event (which applies the policy), so a text-producing key
  // under an insert policy IS handled. Everything else — an unbound <f5>,
  // a printable under a swallow state — is unhandled; the hook fires (it
  // never stops the chain; nothing follows it anyway).
  if (!text_producing(k) || !text_would_insert())
    static_cast<void>(emit_script_hook("on_key_unhandled"));
}

bool App::service_timers() {
  bool dirty = false;
  // A background save reports progress and completion here; the document
  // stays editable throughout.
  if (save_) {
    const int percent = save_percent();
    if (percent != save_->last_percent) {
      save_->last_percent = percent;
      dirty = true;
    }
    if (service_save())
      dirty = true;
  }
  // history::now_ms (steady clock), never the SDL tick clock below
  editor_.flush_idle_history();
  // One honest notice per session: the journal keeps working in memory,
  // but the disk copy stopped at the failure point.
  if (!history_error_noted_ &&
      (editor_.history_write_failed() || editor_.history_degraded())) {
    history_error_noted_ = true;
    log_.error("undo history write failed; continuing in memory");
    status_notice_ = "Undo history could not be saved — check disk space";
    dirty = true;
  }
  const std::uint32_t now = sdl::ticks_ms();

  // No timers kill a pending sequence any more: a prefix key has exactly
  // one meaning (binding OR prefix, never both — ruling 4), so there is
  // no ambiguity to resolve by timeout. A pending lives until its next
  // key, an escape, or a mode switch; which-key stays up the whole time.
  (void)now;

  // Background line scan: only after a quiet period and with no multi-key
  // sequence pending (a scan started mid-typing is discarded by the next
  // edit anyway). Merging may discover lines or EOF -> redraw.
  const bool idle = pending_keymap() == nullptr && now - last_event_ms_ >= 500;
  if (doc_.poll_background_scan(idle))
    dirty = true;

  const bool want_panel = which_key_enabled_ && pending_keymap() != nullptr &&
                          now - pending_since_ >= which_key_delay_ms_;
  if (want_panel != which_key_visible_) {
    which_key_visible_ = want_panel;
    dirty = true;
  }
  // Poll language servers: diagnostics arriving (or a crashed server)
  // need the next frame. A cross-file jump requested by a response runs
  // here, outside the manager's client iteration.
  if (lsp_.tick())
    dirty = true;
  // Script engine per-frame tick: the load queue drains, mergeable
  // hooks fire, and (once a second) a memory verdict lands — the first
  // hard one reloads Lua, a second disables it (ruling 10).
  if (script_)
    script_->tick();
  if (lsp_ui_dirty_) {
    lsp_ui_dirty_ = false;
    dirty = true;
  }
  if (pending_jump_) {
    service_pending_jump();
    dirty = true;
  }
  // 300 ms of stillness over a new byte asks the server for hover text.
  if (mouse_present_ && !hover_panel_ && !completion_panel_ && !echo_active() &&
      now - last_mouse_move_ms_ >= 300 && mouse_byte_ != last_hover_byte_) {
    last_hover_byte_ = mouse_byte_;
    request_hover_at(mouse_byte_, hover_x_, hover_y_);
  }
  return dirty;
}

script::Result<void> App::load_plugin(const std::string &path) {
  return load_config(path); // the same snapshot/rollback contract
}

script::Result<void> App::load_config(const std::string &path) {
  if (script_ == nullptr || script_->loader() == nullptr)
    return std::unexpected(script::Error{"script engine unavailable", ""});
  auto loaded = script_->loader()->load_file(path);
  if (!loaded)
    log_.warning("config failed, defaults retained: " +
                 script::message(loaded.error()));
  return loaded;
}

void App::request_quit() {
  // A save in flight finishes first; then the normal unsaved guard runs.
  if (save_) {
    quit_after_save_ = true;
    status_notice_ = "Saving... will quit when it finishes";
    return;
  }
  // data safety first: unsaved work blocks closing until saved (or
  // explicitly discarded via quit_forget; a real Save/Discard/Cancel
  // dialog is a later phase)
  if (doc_dirty()) {
    status_notice_ =
        "Unsaved changes — C-x C-s saves; M-x quit_forget discards";
    return;
  }
  quit_requested_ = true;
}

bool App::doc_dirty() {
  // the raw flag says "some edit happened"; the save point says whether
  // undos walked the content back to what is on disk
  return doc_.modified() && !editor_.at_saved_position();
}

} // namespace otter::app

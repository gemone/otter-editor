// One open buffer: the four per-document objects App used to keep as single
// members (session_/doc_/editor_/viewport_), plus the per-buffer state the
// multi-tab app needs. App owns the tab list; exactly one tab is active at a
// time and the list never empties — closing the last tab opens a fresh
// untitled one. Editing flows through the ACTIVE tab (commands, hooks, the
// editor body); the watcher and the save job name their tab by address, so
// they keep acting on the right buffer after the user switches away.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "app/progress.h"
#include "document/document.h"
#include "document/property.h"
#include "editor/display_map.h"
#include "editor/editor.h"
#include "file/file.h"
#include "lsp/completion.h"
#include "lsp/features.h"
#include "lsp/position.h"
#include "platform/file_stat.h"

namespace otter::app {

class Tab {
public:
  Tab() = default;
  ~Tab();
  Tab(const Tab &) = delete;
  Tab &operator=(const Tab &) = delete;

  // The tab's state bundle, open to App (App routes everything through the
  // active tab). Declaration order is destruction order: the editor dies
  // before the doc it references; session lives longest (its dtor is
  // trivial).
  // Buffer-level state only. The line cache, scroll anchor mirror, wrap
  // cache and caret slots are per VIEW (ui::Editor_view / editor::Editor
  // view slots), so the same buffer can be shown by more than one viewport
  // (stage-16 foundation).
  file::File_session session;
  document::Document doc;
  editor::Editor editor{doc};

  // What the watcher saw on disk while this tab was in the background. The
  // live prompt flow only runs for the active tab, so the event latches here
  // and the switch-in path resolves it (a deletion drops the path at event
  // time; only its notice waits for the switch-in).
  enum class External_change : std::uint8_t { none, modified, deleted };
  External_change external_change = External_change::none;

  // The file metadata this buffer was last loaded from (open, buffer swap,
  // external adopt) or written to (save completion). A settled git status
  // install re-checks every open document against it: a worktree rewrite
  // (checkout, stash pop, an external tool) may land with no watcher event
  // naming the path, and this is the baseline that spots it. nullopt for an
  // untitled/generated buffer or a stat that failed at load time.
  std::optional<platform::File_stat> loaded_stat;

  // Merge-marker spans derived from this buffer (G-V4), cached by revision
  // and rebuilt only while the repository reports unmerged rows. The draw
  // clips them to each pane's visible window.
  std::uint64_t merge_marker_revision = static_cast<std::uint64_t>(-1);
  // The cache's install sequence the spans were derived under: a cold
  // bind/install after the first draw re-evaluates the unmerged gate.
  std::uint64_t merge_marker_install = static_cast<std::uint64_t>(-1);
  std::vector<document::PropertySpan> merge_marker_spans;

  // The top row shown when this tab was last active. A switch-in hands it
  // back to Editor_view::attach; a replaced buffer (open, reload) starts at
  // the top.

  // A session restore created this clean untitled tab for a SAVED untitled
  // row. open_tab's placeholder rule (a clean untitled active tab is
  // replaced by the opened file) must skip it until the restore finishes,
  // or the next path row would consume the saved slot and shift the tab
  // list. Cleared once the restore completes.
  bool restored_placeholder = false;

  // One completion tracker per bulk job. They live with the buffer because a
  // cut can finish while its tab is in the background: sampling the ACTIVE
  // editor would fire the toast the moment the user switches away.
  Completion_tracker paste_tracker;
  Completion_tracker cut_tracker;
  Completion_tracker replay_tracker;

  // A streamed open with no existing journal uses the RAM journal and
  // attaches it to this directory on the first save (hashing a huge file at
  // open would defeat the streaming startup). Per tab: the attach belongs
  // to the buffer's own journal, whichever tab is active by then.
  std::string history_deferred_dir;

  // A close the user confirmed with Save on this tab's dirty-close card:
  // set when Save is answered so the save it started can close the tab in its
  // completion (service_save reads it off the outcome's own owner tab — no
  // App-held pointer, so a different tab's completion can never close this
  // one). Lifecycle: it SURVIVES a failed write — this tab's next successful
  // save closes it (spec-sanctioned even when that save is a later manual one);
  // clears on a revision drift, on unsaved bytes after the write, and on busy
  // state after the write (each with a notice); clears when a fresh close card
  // opens for this tab (a new decision supersedes the old); dies with the tab
  // automatically.
  bool close_after_save = false;

  // Monotonic per-tab identity, stamped by App::append_tab. The veto ask's
  // post-ask re-validation re-locates its target by this id: pointer
  // identity is unsound across an erase+append inside one ask (the fresh
  // untitled replacement can land at the recycled address, and an
  // address match would close the wrong tab — the re-entrancy test caught
  // exactly that).
  std::uint64_t id = 0;

  // An LSP feature response (hover, completion, definition) that completed
  // while this tab was in the background: the request sites judge the
  // response against the requesting tab's identity and revision, and a
  // background tab parks the parsed payload here instead of writing App's
  // active-buffer surfaces with another buffer's data. Promotion is
  // switch-in only (App::promote_lsp_landing from activate_tab) and always
  // exactly once; the latch dies with the tab, so no close-path cleanup
  // exists. Parsed fields per kind — the payload the landing body needs,
  // kept free of the raw response json (no nlohmann here).
  struct Lsp_latch {
    enum class Kind : std::uint8_t {
      hover,
      completion,
      definition,
      references,
      rename,
      format,
      code_action,
      signature,
    };
    // Defaulted so a default-constructed latch is never indeterminate (the
    // landing switch reads kind unconditionally).
    Kind kind = Kind::hover;
    // Document::revision() captured when the response landed in the latch;
    // switch-in promotion re-judges it against the CURRENT revision, so a
    // watcher reload (resolve_external_change) or any edit between latch
    // and switch drops the stale payload.
    std::uint64_t revision = 0;
    // Hover: the parsed hover text and the screen anchor it was requested
    // at (< 0: the caret-adjacent keyboard shape).
    std::string text;
    float x = -1.0f;
    float y = -1.0f;
    // Completion: the parsed items, the prefix start the chosen text
    // replaces from, and the request-time caret (promotion re-checks it:
    // only caret motion survives to that point, no edit can). anchor/caret
    // default to 0 — a valid offset — but only completion, the lone
    // caret-sensitive kind, ever judges against them.
    std::vector<lsp::CompletionItem> items;
    std::size_t anchor = 0;
    std::size_t caret = 0;
    // Definition: the resolved location — the requesting document's own URI
    // (same-file string compare) and the parsed target with its range.
    std::string request_uri;
    std::string target_uri;
    lsp::Position target_start;
    lsp::Position target_end;
    // References: the parsed hits, in server order. The requesting
    // document's own URI rides request_uri for same-file detection.
    std::vector<lsp::Ref_location> refs;
    // The pending-band generation the request was issued under: a landing
    // whose generation moved (Esc cancelled, a newer grr superseded) drops.
    std::uint64_t request_gen = 0;
    // Rename: the name to show in the confirmation card, and the identifier
    // it replaces — every edit's current text must still equal rename_from
    // before the rewrite applies.
    std::string rename_to;
    std::string rename_from;
    // Rename: the per-uri edit sets of the WorkspaceEdit; open tabs are
    // edited in place and tabless files are rewritten on disk, both
    // recorded as one transaction for undo/redo.
    std::vector<lsp::File_edits> workspace_edits;
    // Formatting: the same per-uri shape (always the requesting document).
    // The landing converts the edits to byte replacements and applies them
    // as one undo group.
    // Signature help: the rendered tooltip text; the request-time caret
    // rides `caret`, so a moved caret drops the response like completion.
    std::string signature_text;
    // Code actions: the picker rows, parsed into the nlohmann-free shape.
    std::vector<lsp::Code_action> code_actions;
  };
  std::optional<Lsp_latch> lsp_latch;
};

} // namespace otter::app

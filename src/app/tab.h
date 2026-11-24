// One open buffer: the four per-document objects App used to keep as single
// members (session_/doc_/editor_/viewport_), plus the per-buffer state the
// multi-tab app needs. App owns the tab list; exactly one tab is active at a
// time and the list never empties — closing the last tab opens a fresh
// untitled one. Editing flows through the ACTIVE tab (commands, hooks, the
// editor body); the watcher and the save job name their tab by address, so
// they keep acting on the right buffer after the user switches away.
#pragma once

#include <cstdint>
#include <string>

#include "app/progress.h"
#include "document/document.h"
#include "editor/display_map.h"
#include "editor/editor.h"
#include "editor/viewport.h"
#include "file/file.h"

namespace otter::app {

class Tab {
public:
  Tab() = default;
  ~Tab();
  Tab(const Tab &) = delete;
  Tab &operator=(const Tab &) = delete;

  // The tab's state bundle, open to App (App routes everything through the
  // active tab). Declaration order is destruction order: viewport/editor die
  // before the doc they reference; session lives longest (its dtor is
  // trivial).
  file::File_session session;
  document::Document doc;
  editor::Editor editor{doc};
  editor::Viewport viewport{doc};

  // What the watcher saw on disk while this tab was in the background. The
  // live prompt flow only runs for the active tab, so the event latches here
  // and the switch-in path resolves it (a deletion drops the path at event
  // time; only its notice waits for the switch-in).
  enum class External_change : std::uint8_t { none, modified, deleted };
  External_change external_change = External_change::none;

  // The top row shown when this tab was last active. A switch-in hands it
  // back to Editor_view::attach; a replaced buffer (open, reload) starts at
  // the top.
  editor::Visual_row scroll;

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

  // A close the user confirmed with Save on this tab's dirty-close card,
  // set when Save is answered so the save it started can close the tab in
  // its completion (service_save reads it off the outcome's own owner tab —
  // no App-held pointer, so a different tab's completion can never close
  // this one). Lifecycle: it SURVIVES a failed write — this tab's next
  // successful save closes it (spec-sanctioned even when that save is a
  // later manual one); clears on a revision drift, on unsaved bytes after
  // the write, and on busy state after the write (each with a notice);
  // clears when a fresh close card opens for this tab (a new decision
  // supersedes the old); dies with the tab automatically.
  bool close_after_save = false;

  // Monotonic per-tab identity, stamped by App::append_tab. The veto ask's
  // post-ask re-validation re-locates its target by this id: pointer
  // identity is unsound across an erase+append inside one ask (the fresh
  // untitled replacement can land at the recycled address, and an
  // address match would close the wrong tab — the re-entrancy test caught
  // exactly that).
  std::uint64_t id = 0;
};

} // namespace otter::app

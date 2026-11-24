#include "app/tab.h"

namespace otter::app {

// Out of line per the layer rule; the interesting destruction-order logic is
// the member declarations in tab.h (viewport/editor must die before the doc
// they reference, and the script/LSP close flow runs in App::close_tab before
// this dtor ever fires).
Tab::~Tab() = default;

} // namespace otter::app

#pragma once

// The Debug Adapter Protocol, over the same debugged session the prompt uses.
//
// An editor speaks DAP: it sends requests as Content-Length framed JSON and
// reads responses and events back the same way. This serves that protocol
// over one machine, so a breakpoint set in an editor's gutter is the same
// breakpoint `caldril-debug` would have set at its prompt, resolved through the same
// line table.

#include <istream>
#include <ostream>

#include "caldril/caldril_host.h"
#include "tools/host/debugger.h"

namespace caldril::host {

// Serve the protocol until the client disconnects or the stream ends. The
// return value is the program's exit value when it ran to completion, 1 when
// it trapped, and 0 when the client disconnected first.
int runDebugAdapter(rill_machine* machine, const DebuggerOptions& options, std::istream& in,
                    std::ostream& out);

}  // namespace caldril::host

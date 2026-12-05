/* tiny_compat - protocol compatibility between the Chromium 49 inspector
 * backend (protocol 1.1) and the DevTools front-ends of today's Chrome.
 *
 * The engine's inspector backend is Chromium 49's. A DevTools front-end
 * shipped with today's Chrome speaks today's protocol. Measured against the
 * front-end of Chrome 158: of the 78 methods it calls while starting and
 * opening its panels, 45 do not exist here - the Log, Overlay, Target,
 * Autofill, Storage and Preload domains among them - and the one loss that
 * matters most is not a missing method: page console output travels as
 * Console.messageAdded, which modern front-ends no longer listen for, so
 * their Console panel stayed empty.
 *
 * This layer sits between a remote client and the backend and adapts both
 * directions without the engine knowing:
 *
 *   client command  -> OnClientCommand    rewrite the command, add commands
 *   backend message -> OnBackendMessage   rewrite it, add events, answer
 *                                        unknown commands in the backend's place
 *
 * What it does:
 *   - when a client enables Runtime (as modern front-ends do instead of
 *     Console), enables Console on the backend in its name and turns every
 *     Console.messageAdded into the modern events:
 *       console API call -> Runtime.consoleAPICalled
 *       script error    -> Runtime.exceptionThrown
 *       everything else -> Log.entryAdded
 *     (the original event is not passed on: modern front-ends have no
 *     Console domain and report it as a protocol error). Enabling Console
 *     also makes the backend send what the page printed before the client
 *     attached - so a front-end that opens late still sees the page's
 *     start-up output, as it would with today's Chrome.
 *   - reports the page's execution context to a client that attached after
 *     the page loaded (the backend only announces contexts as they are
 *     created, and a front-end has nowhere to evaluate without one)
 *   - translates commands that changed shape (Debugger.setBreakpointByUrl)
 *     or moved to another domain (Overlay.highlightNode & co.)
 *   - answers, with the result shape the caller expects, the methods the
 *     backend does not have; anything else still gets the backend's error
 *
 * It is additive for the protocol the engine already speaks: only remote
 * sessions are routed through it (the bundled M49 front-end and host
 * callbacks are not), a client that speaks the old protocol and enables
 * Console itself gets its events exactly as before, and nothing in the
 * engine depends on the layer beyond the hooks.
 *
 * Everything runs on the engine thread, like the protocol itself. */

#ifndef TINY_COMPAT_H_
#define TINY_COMPAT_H_

#include <string>
#include <vector>

namespace tiny {
namespace compat {

/* a remote client attached to the engine / detached again */
void SessionAttached(int session_id);
void SessionDetached(int session_id);

/* A client's command before the backend sees it. */
struct Incoming {
  std::string rewrite;           /* empty: pass the command on unchanged */
  std::vector<std::string> own;  /* commands of the layer's own, dispatched in
                                    the client's name right after its command */
  Incoming() {}
};
Incoming OnClientCommand(int session_id, const std::string& json);

/* A backend message (response or event) on its way to one remote client. */
struct Outgoing {
  std::string rewrite;            /* empty: send the message as it is */
  std::vector<std::string> extra; /* sent to the client right after it */
  bool drop;                      /* do not send the message itself (it is the
                                      answer to a command of the layer's own,
                                      or an event replaced by translated ones) */
  Outgoing() : drop(false) {}
};
Outgoing OnBackendMessage(int session_id, const std::string& json);

}  // namespace compat
}  // namespace tiny

#endif  // TINY_COMPAT_H_

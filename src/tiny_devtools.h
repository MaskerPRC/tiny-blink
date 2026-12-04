/* Remote debugging: CDP targets (one per debuggable view) exposed over the
 * loopback WebSocket server. See tiny_ws.h for the transport.
 *
 * This layer knows nothing about Blink: a view plugs in as a `Target` and
 * the engine (tiny_blink.cc) translates sessions into
 * WebDevToolsAgent::dispatchOnInspectorBackend / sendProtocolMessage. */
#ifndef TINY_DEVTOOLS_H_
#define TINY_DEVTOOLS_H_

#include <string>

namespace tiny {
namespace devtools {

class Target {
 public:
  virtual ~Target() {}
  virtual std::string DebugTitle() = 0;
  virtual std::string DebugUrl() = 0;
  /* a WebSocket client attached to this target (session ids come from the
   * ws server and are unique per connection) */
  virtual void RemoteAttached(int session_id) = 0;
  virtual void RemoteMessage(int session_id, const char* utf8, size_t len) = 0;
  virtual void RemoteDetached(int session_id) = 0;
};

/* Starts the server on 127.0.0.1 (port 0 = pick a free one) and serves the
 * DevTools front-end next to the DLL (devtools_fe/) for browser clients.
 * Idempotent; returns false when remote debugging is off or failed to start. */
bool Start(int port);
void Pump();      /* call from the engine tick; non-blocking */
void Shutdown();
bool Enabled();
int Port();

int AddTarget(Target* target);   /* returns the target id (>= 1) */
void RemoveTarget(int id);
/* ws sessions attached to this target (count) */
int ClientCount(int target_id);
/* CDP message -> one ws session / every attached client */
bool SendToSession(int session_id, const char* utf8, size_t len);
void Broadcast(int target_id, const char* utf8, size_t len);
/* "ws://127.0.0.1:<port>/devtools/page/<id>", empty when disabled */
std::string WebSocketUrl(int target_id);

}  // namespace devtools
}  // namespace tiny

#endif  /* TINY_DEVTOOLS_H_ */

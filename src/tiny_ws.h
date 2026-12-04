/* Minimal single-threaded HTTP + WebSocket server on Winsock (RFC 6455).
 *
 * It is the transport of the remote debugging endpoint: Chrome DevTools
 * front-ends attach with `ws://127.0.0.1:<port>/devtools/page/<id>` and talk
 * Chrome DevTools Protocol as text frames. tiny links neither //net nor
 * //ui, so the few hundred lines of protocol live here.
 *
 * Single thread: the owner calls Pump() from its tick; nothing blocks. Loopback
 * only. Built-in endpoints: /json/version, /json/list and static files from a
 * web root; everything else goes to Sink::OnHttpRequest. */
#ifndef TINY_WS_H_
#define TINY_WS_H_

#include <stddef.h>
#include <string>

namespace tiny {
namespace ws {

struct Server;

struct Sink {
  virtual ~Sink() {}
  /* WebSocket handshake finished on /devtools/page/<target_id>. */
  virtual void OnWebSocketOpen(int session, int target_id) = 0;
  /* One complete text message from the client (fragments reassembled). */
  virtual void OnWebSocketMessage(int session, int target_id, const char* utf8,
                                  size_t len) = 0;
  /* Socket closed by the peer, by a protocol error, or through Close(). */
  virtual void OnWebSocketClose(int session, int target_id) = 0;
  /* HTTP request not answered by the built-in endpoints. Fill status
   * ("200 OK"), extra headers (each ending with \r\n) and the body; return
   * false for 404. */
  virtual bool OnHttpRequest(const char* method, const char* path_with_query,
                             const char* request_body, size_t request_body_len,
                             std::string* status, std::string* headers,
                             std::string* response_body) = 0;
  /* JSON array for /json/list in Chrome's format. */
  virtual std::string GetTargetListJson() = 0;
};

/* Binds 127.0.0.1:<port> (0 = pick a free port). web_root_utf8 is served for
 * plain GETs. Returns null when Winsock or the bind fails. */
Server* Start(int port, const char* web_root_utf8, Sink* sink);
int Port(Server* server);
/* accept + read + write whatever is ready now; never blocks */
void Pump(Server* server);
/* server -> client text frame; false when the session is gone */
bool SendText(Server* server, int session, const char* utf8, size_t len);
void Close(Server* server, int session);
int SessionCount(Server* server);
/* closes everything; `server` is invalid afterwards */
void Stop(Server* server);

}  // namespace ws
}  // namespace tiny

#endif  /* TINY_WS_H_ */

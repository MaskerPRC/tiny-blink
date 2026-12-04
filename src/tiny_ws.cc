/* Loopback HTTP + WebSocket server (see tiny_ws.h). */

#include "tiny_ws.h"

#include <cstring>
#include <list>
#include <map>
#include <string>
#include <vector>

#include <winsock2.h>
#include <ws2tcpip.h>

#include "base/base64.h"
#include "base/files/file_util.h"
#include "base/macros.h"
#include "base/sha1.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_split.h"
#include "base/strings/string_util.h"
#include "base/strings/stringprintf.h"
#include "base/strings/utf_string_conversions.h"

namespace tiny {
namespace ws {

namespace {

const size_t kMaxHeaderBytes = 64 * 1024;
const size_t kMaxBodyBytes = 16 * 1024 * 1024;
const size_t kMaxMessageBytes = 64 * 1024 * 1024;
const size_t kMaxOutBufferBytes = 256 * 1024 * 1024;
const char kWebSocketGuid[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

enum ConnState { kHttp, kWebSocket, kClosed };

struct Conn {
  SOCKET socket;
  int id;
  int target_id;
  ConnState state;
  std::string in;       /* bytes received, not consumed yet */
  std::string out;      /* bytes to write */
  bool http_keep_alive;
  bool close_after_flush;
  bool shutdown_sent;
  /* fragmented websocket message being assembled */
  std::string fragment;
  int fragment_opcode;

  Conn() : socket(INVALID_SOCKET), id(0), target_id(0), state(kHttp),
            http_keep_alive(true), close_after_flush(false),
            shutdown_sent(false), fragment_opcode(0) {}
};

std::string Lower(const std::string& s) {
  return base::ToLowerASCII(s);
}

struct Request {
  std::string method;
  std::string target;   /* path + query as sent */
  std::string path;
  std::string query;
  std::string version;
  std::string body;
  std::map<std::string, std::string> headers;  /* lower-case names */

  bool Header(const std::string& name, std::string* value) const {
    std::map<std::string, std::string>::const_iterator it = headers.find(name);
    if (it == headers.end()) return false;
    *value = it->second;
    return true;
  }
  bool HasHeaderToken(const std::string& name, const std::string& token) const {
    std::string value;
    if (!Header(name, &value)) return false;
    std::vector<std::string> parts = base::SplitString(
        value, ",", base::TRIM_WHITESPACE, base::SPLIT_WANT_NONEMPTY);
    for (size_t i = 0; i < parts.size(); ++i)
      if (Lower(parts[i]) == token) return true;
    return false;
  }
};

/* header ends at "\r\n\r\n"; returns 0 when incomplete, -1 when malformed */
int FindHeaderEnd(const std::string& in, size_t* header_len) {
  size_t at = in.find("\r\n\r\n");
  if (at == std::string::npos) return 0;
  *header_len = at + 4;
  return 1;
}

bool ParseRequest(const std::string& head, Request* req) {
  size_t line_end = head.find("\r\n");
  if (line_end == std::string::npos) return false;
  std::vector<std::string> parts = base::SplitString(
      head.substr(0, line_end), " ", base::TRIM_WHITESPACE, base::SPLIT_WANT_NONEMPTY);
  if (parts.size() != 3) return false;
  req->method = parts[0];
  req->target = parts[1];
  req->version = parts[2];
  if (req->version.compare(0, 5, "HTTP/") != 0) return false;
  size_t q = req->target.find('?');
  req->path = (q == std::string::npos) ? req->target : req->target.substr(0, q);
  req->query = (q == std::string::npos) ? "" : req->target.substr(q + 1);
  size_t at = line_end + 2;
  while (at + 2 <= head.size() && head.compare(at, 2, "\r\n") != 0) {
    size_t end = head.find("\r\n", at);
    if (end == std::string::npos) return false;
    size_t colon = head.find(':', at);
    if (colon == std::string::npos || colon > end) return false;
    std::string name = Lower(
        base::TrimWhitespaceASCII(head.substr(at, colon - at), base::TRIM_ALL).as_string());
    std::string value =
        base::TrimWhitespaceASCII(head.substr(colon + 1, end - colon - 1), base::TRIM_ALL).as_string();
    req->headers[name] = value;
    at = end + 2;
  }
  return true;
}

std::string MimeTypeFor(const std::string& path) {
  size_t dot = path.rfind('.');
  std::string ext = (dot == std::string::npos) ? "" : Lower(path.substr(dot));
  if (ext == ".html" || ext == ".htm") return "text/html; charset=utf-8";
  if (ext == ".js") return "application/javascript; charset=utf-8";
  if (ext == ".css") return "text/css; charset=utf-8";
  if (ext == ".json" || ext == ".map") return "application/json; charset=utf-8";
  if (ext == ".png") return "image/png";
  if (ext == ".jpg" || ext == ".jpeg") return "image/jpeg";
  if (ext == ".gif") return "image/gif";
  if (ext == ".svg") return "image/svg+xml";
  if (ext == ".ico") return "image/x-icon";
  if (ext == ".woff") return "application/font-woff";
  if (ext == ".woff2") return "font/woff2";
  if (ext == ".ttf") return "application/x-font-ttf";
  if (ext == ".wav") return "audio/wav";
  if (ext == ".txt") return "text/plain; charset=utf-8";
  return "application/octet-stream";
}

void AppendFrame(std::string* out, int opcode, const char* payload, size_t len) {
  std::string header;
  header.push_back(static_cast<char>(0x80 | opcode));  /* FIN + opcode, unmasked */
  if (len < 126) {
    header.push_back(static_cast<char>(len));
  } else if (len <= 0xFFFF) {
    header.push_back(static_cast<char>(126));
    header.push_back(static_cast<char>((len >> 8) & 0xFF));
    header.push_back(static_cast<char>(len & 0xFF));
  } else {
    /* 64-bit length: shift a 64-bit value. With size_t (32 bits on an x86
     * build) the shifts by 56..32 are undefined - MSVC masks the count to 5
     * bits, the header announced a payload of ~2^48 bytes and the client
     * waited forever, swallowing everything sent after it. Every DevTools
     * answer above 64 KB (a screenshot, a script's source) went missing on
     * x86. */
    header.push_back(static_cast<char>(127));
    const unsigned long long length = len;
    for (int shift = 56; shift >= 0; shift -= 8)
      header.push_back(static_cast<char>((length >> shift) & 0xFF));
  }
  out->append(header);
  out->append(payload, len);
}

class ServerImpl {
 public:
  ServerImpl() : listener_(INVALID_SOCKET), sink_(nullptr), next_id_(1) {}

  bool Start(int port, const std::string& web_root, Sink* sink) {
    WSADATA data;
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return false;
    wsa_started_ = true;
    sink_ = sink;
    web_root_ = web_root;
    listener_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener_ == INVALID_SOCKET) return false;
    sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(static_cast<u_short>(port));
    if (bind(listener_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR ||
        listen(listener_, 16) == SOCKET_ERROR)
      return false;
    u_long non_block = 1;
    ioctlsocket(listener_, FIONBIO, &non_block);
    sockaddr_in bound = {0};
    int len = sizeof(bound);
    getsockname(listener_, reinterpret_cast<sockaddr*>(&bound), &len);
    port_ = ntohs(bound.sin_port);
    return true;
  }

  int port() const { return port_; }

  void Pump() {
    fd_set read_set, write_set;
    FD_ZERO(&read_set);
    FD_ZERO(&write_set);
    FD_SET(listener_, &read_set);
    for (std::list<Conn>::iterator it = conns_.begin(); it != conns_.end(); ++it) {
      FD_SET(it->socket, &read_set);
      if (!it->out.empty()) FD_SET(it->socket, &write_set);
    }
    timeval zero = {0, 0};
    int ready = select(0, &read_set, &write_set, nullptr, &zero);
    if (ready <= 0) {
      DropClosed();
      return;
    }
    if (FD_ISSET(listener_, &read_set)) Accept();
    for (std::list<Conn>::iterator it = conns_.begin(); it != conns_.end(); ++it) {
      if (it->state == kClosed) continue;
      if (FD_ISSET(it->socket, &write_set)) Flush(*it);
      if (it->state != kClosed && FD_ISSET(it->socket, &read_set)) Receive(*it);
    }
    DropClosed();
  }

  bool SendText(int id, const char* utf8, size_t len) {
    Conn* c = Find(id);
    if (!c || c->state != kWebSocket) return false;
    if (c->out.size() + len + 14 > kMaxOutBufferBytes) {
      CloseConn(c, true);
      return false;
    }
    AppendFrame(&c->out, 0x1, utf8, len);
    Flush(*c);
    return c->state == kWebSocket;
  }

  void Close(int id) {
    Conn* c = Find(id);
    if (c) CloseConn(c, true);
  }

  int SessionCount() const {
    int n = 0;
    for (std::list<Conn>::const_iterator it = conns_.begin(); it != conns_.end(); ++it)
      if (it->state == kWebSocket) ++n;
    return n;
  }

  void Stop() {
    /* CloseConn only marks; pop each one so the loop ends */
    while (!conns_.empty()) {
      CloseConn(&conns_.front(), false);
      conns_.pop_front();
    }
    if (listener_ != INVALID_SOCKET) {
      closesocket(listener_);
      listener_ = INVALID_SOCKET;
    }
    if (wsa_started_) {
      WSACleanup();
      wsa_started_ = false;
    }
  }

  ~ServerImpl() { Stop(); }

 private:
  Conn* Find(int id) {
    for (std::list<Conn>::iterator it = conns_.begin(); it != conns_.end(); ++it)
      if (it->id == id) return &*it;
    return nullptr;
  }

  void Accept() {
    for (;;) {
      SOCKET s = accept(listener_, nullptr, nullptr);
      if (s == INVALID_SOCKET) return;
      u_long non_block = 1;
      ioctlsocket(s, FIONBIO, &non_block);
      BOOL no_delay = TRUE;
      setsockopt(s, IPPROTO_TCP, TCP_NODELAY,
                 reinterpret_cast<const char*>(&no_delay), sizeof(no_delay));
      Conn c;
      c.socket = s;
      c.id = next_id_++;
      conns_.push_back(c);
    }
  }

  void Flush(Conn& c) {
    while (!c.out.empty()) {
      int sent = send(c.socket, c.out.data(), static_cast<int>(c.out.size()), 0);
      if (sent > 0) {
        c.out.erase(0, static_cast<size_t>(sent));
        continue;
      }
      if (sent == 0 || WSAGetLastError() != WSAEWOULDBLOCK) {
        CloseConn(&c, false);
        return;
      }
      break;  /* socket full: retry on the next Pump */
    }
    if (c.out.empty() && c.close_after_flush) CloseConn(&c, false);
  }

  void Receive(Conn& c) {
    char buf[65536];
    int got = recv(c.socket, buf, sizeof(buf), 0);
    if (got == 0) {
      CloseConn(&c, false);
      return;
    }
    if (got < 0) {
      if (WSAGetLastError() != WSAEWOULDBLOCK) CloseConn(&c, false);
      return;
    }
    c.in.append(buf, static_cast<size_t>(got));
    if (c.state == kHttp)
      ProcessHttp(c);
    else if (c.state == kWebSocket)
      ProcessWebSocket(c);
  }

  /* ---- HTTP ---- */
  void WriteResponse(Conn& c, const std::string& status, const std::string& content_type,
                     const std::string& body, const std::string& extra_headers,
                     bool keep_alive, bool head_only) {
    std::string head = base::StringPrintf(
        "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %u\r\n"
        "Cache-Control: no-cache\r\nConnection: %s\r\n%s\r\n",
        status.c_str(), content_type.c_str(), static_cast<unsigned>(body.size()),
        keep_alive ? "keep-alive" : "close", extra_headers.c_str());
    c.out.append(head);
    if (!head_only) c.out.append(body);
    c.close_after_flush = !keep_alive;
    Flush(c);
  }

  /* path -> file under web_root; both "/x" and "/devtools/x" are mapped */
  bool ServeFile(Conn& c, const Request& req) {
    std::string rel = req.path;
    if (rel.empty() || rel[0] != '/') return false;
    rel.erase(0, 1);
    size_t bad = rel.find("..");
    if (bad != std::string::npos) return false;
    std::vector<std::string> candidates;
    /* /devtools/<file> and /devtools/bundled/<file>: the front-end root */
    if (base::StartsWith(rel, "devtools/", base::CompareCase::SENSITIVE)) {
      std::string under = rel.substr(9);
      if (base::StartsWith(under, "bundled/", base::CompareCase::SENSITIVE))
        candidates.push_back(under.substr(8));
      candidates.push_back(under);
    }
    candidates.push_back(rel);
    for (size_t i = 0; i < candidates.size(); ++i) {
      base::FilePath file = base::FilePath::FromUTF8Unsafe(web_root_)
                                .Append(base::FilePath::FromUTF8Unsafe(candidates[i]));
      std::string body;
      if (!base::PathExists(file) || base::DirectoryExists(file) ||
          !base::ReadFileToString(file, &body))
        continue;
      WriteResponse(c, "200 OK", MimeTypeFor(candidates[i]), body, "",
                    c.http_keep_alive, req.method == "HEAD");
      return true;
    }
    return false;
  }

  bool UpgradeToWebSocket(Conn& c, const Request& req) {
    std::string key, version;
    if (!req.Header("sec-websocket-key", &key) || !req.Header("sec-websocket-version", &version)) {
      WriteResponse(c, "400 Bad Request", "text/plain; charset=utf-8", "bad handshake", "",
                    false, false);
      return false;
    }
    if (version != "13" && version != "8") {
      WriteResponse(c, "426 Upgrade Required", "text/plain; charset=utf-8", "",
                    "Sec-WebSocket-Version: 13\r\n", false, false);
      return false;
    }
    int target = 0;
    const std::string kPrefix = "/devtools/page/";
    if (base::StartsWith(req.path, kPrefix, base::CompareCase::SENSITIVE)) {
      std::string digits = req.path.substr(kPrefix.size());
      if (digits.empty() || !base::StringToInt(digits, &target) || target < 0) {
        WriteResponse(c, "404 Not Found", "text/plain; charset=utf-8", "404 Not Found", "", false, false);
        return false;
      }
    } else if (!base::StartsWith(req.path, "/devtools/browser",
                                 base::CompareCase::SENSITIVE)) {
      WriteResponse(c, "404 Not Found", "text/plain; charset=utf-8", "404 Not Found", "", false, false);
      return false;
    }
    std::string accept;
    base::Base64Encode(base::SHA1HashString(key + kWebSocketGuid), &accept);
    std::string head = base::StringPrintf(
        "HTTP/1.1 101 WebSocket Protocol Handshake\r\nUpgrade: WebSocket\r\n"
        "Connection: Upgrade\r\nSec-WebSocket-Accept: %s\r\n\r\n",
        accept.c_str());
    c.out.append(head);
    c.state = kWebSocket;
    c.target_id = target;
    c.close_after_flush = false;
    Flush(c);
    if (c.state == kWebSocket && sink_) sink_->OnWebSocketOpen(c.id, c.target_id);
    return true;
  }

  void HandleRequest(Conn& c, const Request& req) {
    c.http_keep_alive =
        req.version == "HTTP/1.1" ? !req.HasHeaderToken("connection", "close")
                                  : req.HasHeaderToken("connection", "keep-alive");
    if (req.HasHeaderToken("upgrade", "websocket") && req.method == "GET") {
      UpgradeToWebSocket(c, req);
      return;
    }
    const bool get = req.method == "GET" || req.method == "HEAD";
    if (get && (req.path == "/json/version")) {
      std::string body = base::StringPrintf(
          "{\"Browser\":\"tiny-blink/49.0.2623.112\",\"Protocol-Version\":\"1.1\","
          "\"User-Agent\":\"\",\"webSocketDebuggerUrl\":\"ws://127.0.0.1:%d/devtools/browser\"}",
          port_);
      WriteResponse(c, "200 OK", "application/json; charset=UTF-8", body, "",
                    c.http_keep_alive, req.method == "HEAD");
      return;
    }
    if (get && (req.path == "/json/list" || req.path == "/json")) {
      WriteResponse(c, "200 OK", "application/json; charset=UTF-8",
                    sink_ ? sink_->GetTargetListJson() : "[]", "", c.http_keep_alive,
                    req.method == "HEAD");
      return;
    }
    if (get && ServeFile(c, req)) return;
    std::string status = "200 OK", headers, body;
    if (sink_ && sink_->OnHttpRequest(req.method.c_str(), req.target.c_str(),
                                      req.body.data(), req.body.size(), &status,
                                      &headers, &body)) {
      if (headers.empty() && body.find('{') != std::string::npos)
        headers = "Content-Type: application/json; charset=UTF-8\r\n";
      WriteResponse(c, status, "text/plain; charset=utf-8", body, headers,
                    c.http_keep_alive, req.method == "HEAD");
      return;
    }
    WriteResponse(c, "404 Not Found", "text/plain; charset=utf-8", "404 Not Found", "",
                  c.http_keep_alive, req.method == "HEAD");
  }

  void ProcessHttp(Conn& c) {
    for (;;) {
      size_t head_len = 0;
      int found = FindHeaderEnd(c.in, &head_len);
      if (found == 0) {
        if (c.in.size() > kMaxHeaderBytes)
          WriteResponse(c, "431 Request Header Fields Too Large",
                        "text/plain; charset=utf-8", "", "", false, false);
        return;
      }
      if (found < 0) {
        WriteResponse(c, "400 Bad Request", "text/plain; charset=utf-8", "", "", false, false);
        return;
      }
      Request req;
      if (!ParseRequest(c.in.substr(0, head_len), &req)) {
        WriteResponse(c, "400 Bad Request", "text/plain; charset=utf-8", "", "", false, false);
        return;
      }
      size_t content_length = 0;
      std::string length;
      if (req.Header("content-length", &length)) {
        if (!base::StringToSizeT(length, &content_length) ||
            content_length > kMaxBodyBytes) {
          WriteResponse(c, "413 Payload Too Large", "text/plain; charset=utf-8", "", "",
                        false, false);
          return;
        }
      }
      if (c.in.size() - head_len < content_length) return;  /* body still arriving */
      req.body.assign(c.in, head_len, content_length);
      c.in.erase(0, head_len + content_length);
      HandleRequest(c, req);
      if (c.state != kHttp) return;
    }
  }

  /* ---- WebSocket ---- */
  void SendControl(Conn& c, int opcode, const char* payload, size_t len) {
    AppendFrame(&c.out, opcode, payload, len);
    Flush(c);
  }

  void FailWebSocket(Conn& c, int code, const char* reason) {
    char payload[128];
    size_t reason_len = strlen(reason);
    if (reason_len > sizeof(payload) - 2) reason_len = sizeof(payload) - 2;
    payload[0] = static_cast<char>((code >> 8) & 0xFF);
    payload[1] = static_cast<char>(code & 0xFF);
    memcpy(payload + 2, reason, reason_len);
    AppendFrame(&c.out, 0x8, payload, reason_len + 2);
    Flush(c);
    CloseConn(&c, true);
  }

  void DeliverMessage(Conn& c, int opcode, const std::string& payload) {
    if (!sink_) return;
    sink_->OnWebSocketMessage(c.id, c.target_id, payload.data(), payload.size());
  }

  void ProcessWebSocket(Conn& c) {
    for (;;) {
      const std::string in = c.in;
      if (in.size() < 2) return;
      const unsigned b0 = static_cast<unsigned char>(in[0]);
      const unsigned b1 = static_cast<unsigned char>(in[1]);
      const bool fin = (b0 & 0x80) != 0;
      const int opcode = b0 & 0x0F;
      const bool masked = (b1 & 0x80) != 0;
      unsigned long long length = b1 & 0x7F;
      size_t offset = 2;
      if (b0 & 0x70) {  /* RSV bits */
        FailWebSocket(c, 1002, "RSV bits must be 0");
        return;
      }
      if (length == 126) {
        if (in.size() < offset + 2) return;
        length = (static_cast<unsigned char>(in[2]) << 8) | static_cast<unsigned char>(in[3]);
        offset += 2;
      } else if (length == 127) {
        if (in.size() < offset + 8) return;
        length = 0;
        for (size_t i = 0; i < 8; ++i)
          length = (length << 8) | static_cast<unsigned char>(in[offset + i]);
        offset += 8;
      }
      if (!masked) {  /* RFC 6455 5.1: client frames must be masked */
        FailWebSocket(c, 1002, "client frames must be masked");
        return;
      }
      if (in.size() < offset + 4) return;
      const unsigned char mask[4] = {
          static_cast<unsigned char>(in[offset]), static_cast<unsigned char>(in[offset + 1]),
          static_cast<unsigned char>(in[offset + 2]), static_cast<unsigned char>(in[offset + 3])};
      offset += 4;
      const bool control = (opcode & 0x8) != 0;
      if (control && (length > 125 || !fin)) {
        FailWebSocket(c, 1002, "invalid control frame");
        return;
      }
      const size_t total = offset + static_cast<size_t>(length);
      if (total > kMaxMessageBytes) {
        FailWebSocket(c, 1009, "message too big");
        return;
      }
      if (in.size() < total) return;  /* frame still arriving */
      std::string payload(in, offset, static_cast<size_t>(length));
      for (size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<char>(payload[i] ^ mask[i % 4]);
      c.in.erase(0, total);

      if (opcode == 0x8) {  /* close */
        if (!c.shutdown_sent) {
          c.shutdown_sent = true;
          AppendFrame(&c.out, 0x8, payload.data(), payload.size() >= 2 ? 2 : 0);
          c.close_after_flush = true;
          Flush(c);
          if (c.state == kWebSocket) CloseConn(&c, false);
        }
        return;
      }
      if (opcode == 0x9) {  /* ping -> pong */
        SendControl(c, 0xA, payload.data(), payload.size());
        if (c.state != kWebSocket) return;
        continue;
      }
      if (opcode == 0xA) continue;  /* pong */
      if (opcode == 0x0) {          /* continuation */
        if (c.fragment_opcode == 0) {
          FailWebSocket(c, 1002, "unexpected continuation");
          return;
        }
        c.fragment.append(payload);
        if (c.fragment.size() > kMaxMessageBytes) {
          FailWebSocket(c, 1009, "message too big");
          return;
        }
        if (fin) {
          std::string message;
          message.swap(c.fragment);
          const int kind = c.fragment_opcode;
          c.fragment_opcode = 0;
          DeliverMessage(c, kind, message);
        }
      } else if (opcode == 0x1 || opcode == 0x2) {  /* text / binary */
        if (c.fragment_opcode != 0) {
          FailWebSocket(c, 1002, "expected continuation");
          return;
        }
        if (fin) {
          DeliverMessage(c, opcode, payload);
        } else {
          c.fragment.swap(payload);
          c.fragment_opcode = opcode;
        }
      } else {
        FailWebSocket(c, 1002, "unknown opcode");
        return;
      }
      if (c.state != kWebSocket) return;
    }
  }

  /* ---- lifecycle ---- */
  void CloseConn(Conn* c, bool notify) {
    if (c->state == kClosed) return;
    const bool was_ws = c->state == kWebSocket;
    const int id = c->id, target = c->target_id;
    c->state = kClosed;
    if (c->socket != INVALID_SOCKET) {
      shutdown(c->socket, SD_BOTH);
      closesocket(c->socket);
      c->socket = INVALID_SOCKET;
    }
    if (notify && was_ws && sink_) sink_->OnWebSocketClose(id, target);
  }

  void DropClosed() {
    for (std::list<Conn>::iterator it = conns_.begin(); it != conns_.end();) {
      if (it->state == kClosed)
        it = conns_.erase(it);
      else
        ++it;
    }
  }

  SOCKET listener_;
  Sink* sink_;
  std::string web_root_;
  std::list<Conn> conns_;
  int next_id_;
  int port_;
  bool wsa_started_;

  DISALLOW_COPY_AND_ASSIGN(ServerImpl);
};

}  // namespace

Server* Start(int port, const char* web_root_utf8, Sink* sink) {
  ServerImpl* server = new ServerImpl();
  if (!server->Start(port, web_root_utf8 ? web_root_utf8 : "", sink)) {
    server->Stop();
    delete server;
    return nullptr;
  }
  return reinterpret_cast<Server*>(server);
}

int Port(Server* server) {
  ServerImpl* impl = reinterpret_cast<ServerImpl*>(server);
  return impl ? impl->port() : 0;
}

void Pump(Server* server) {
  ServerImpl* impl = reinterpret_cast<ServerImpl*>(server);
  if (impl) impl->Pump();
}

bool SendText(Server* server, int session, const char* utf8, size_t len) {
  ServerImpl* impl = reinterpret_cast<ServerImpl*>(server);
  return impl && impl->SendText(session, utf8, len);
}

void Close(Server* server, int session) {
  ServerImpl* impl = reinterpret_cast<ServerImpl*>(server);
  if (impl) impl->Close(session);
}

int SessionCount(Server* server) {
  ServerImpl* impl = reinterpret_cast<ServerImpl*>(server);
  return impl ? impl->SessionCount() : 0;
}

void Stop(Server* server) {
  ServerImpl* impl = reinterpret_cast<ServerImpl*>(server);
  if (!impl) return;
  impl->Stop();
  delete impl;
}

}  // namespace ws
}  // namespace tiny

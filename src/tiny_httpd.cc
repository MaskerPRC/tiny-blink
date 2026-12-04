/* tiny loopback HTTP server (devtools frontend + future M5 E2E).
 *
 * Why: file:// and custom-scheme pages have unique/opaque origins - the
 * devtools frontend's XHR-based module loading can never pass the same-
 * origin checks there. Chrome itself serves the frontend over
 * http://127.0.0.1 for remote debugging; we do the same in-process:
 * non-blocking Winsock pumped from BlinkWebView::Tick, static files from
 * the source tree, inspector.html gets the embedder-bridge rewrite.
 */

#include <cstdio>
#include <cstring>
#include <string>

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

namespace tiny {
namespace internal {

std::wstring TreeBase();
/* defined in tiny_loader.cc */
const char* TinyHostShimSource();
void TinyRewriteInspectorHtml(std::string* html);

namespace {

std::string SlurpFile(const std::wstring& path, bool* ok) {
  *ok = false;
  HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f == INVALID_HANDLE_VALUE) return std::string();
  DWORD size = GetFileSize(f, nullptr);
  std::string data(size, 0);
  DWORD read_bytes = 0;
  if (ReadFile(f, size ? &data[0] : nullptr, size, &read_bytes, nullptr))
    *ok = true;
  data.resize(read_bytes);
  CloseHandle(f);
  return data;
}

const char* HttpMime(const std::string& path) {
  size_t dot = path.rfind('.');
  if (dot == std::string::npos) return "application/octet-stream";
  std::string ext = path.substr(dot + 1);
  if (ext == "html" || ext == "htm") return "text/html; charset=utf-8";
  if (ext == "js") return "application/javascript";
  if (ext == "css") return "text/css";
  if (ext == "json") return "application/json";
  if (ext == "png") return "image/png";
  if (ext == "jpg" || ext == "jpeg") return "image/jpeg";
  if (ext == "gif") return "image/gif";
  if (ext == "svg") return "image/svg+xml";
  if (ext == "ico") return "image/x-icon";
  return "application/octet-stream";
}

class HttpServer {
 public:
  bool Start(int requested_port, int* actual_port) {
    if (live_) {
      *actual_port = port_;
      return true;
    }
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return false;
    listen_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listen_ == INVALID_SOCKET) return false;
    u_long nb = 1;
    ioctlsocket(listen_, FIONBIO, &nb);
    sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((u_short)requested_port);
    if (bind(listen_, (sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR ||
        listen(listen_, 8) == SOCKET_ERROR) {
      closesocket(listen_);
      listen_ = INVALID_SOCKET;
      return false;
    }
    sockaddr_in bound;
    int blen = sizeof(bound);
    getsockname(listen_, (sockaddr*)&bound, &blen);
    port_ = ntohs(bound.sin_port);
    live_ = true;
    *actual_port = port_;
    return true;
  }

  void Pump() {
    if (!live_) return;
    /* accept (single client is plenty for a devtools frontend) */
    if (client_ == INVALID_SOCKET) {
      sockaddr_in peer;
      int plen = sizeof(peer);
      SOCKET s = accept(listen_, (sockaddr*)&peer, &plen);
      if (s != INVALID_SOCKET) {
        u_long nb = 1;
        ioctlsocket(s, FIONBIO, &nb);
        client_ = s;
        in_.clear();
        out_.clear();
        sent_ = 0;
      }
    }
    if (client_ == INVALID_SOCKET) return;
    /* recv request */
    char buf[8192];
    for (;;) {
      int n = recv(client_, buf, sizeof(buf), 0);
      if (n > 0) {
        in_.append(buf, n);
        if (in_.size() > 65536) break;
        continue;
      }
      break;
    }
    if (in_.find("\r\n\r\n") != std::string::npos && out_.empty())
      BuildResponse();
    /* send response */
    if (!out_.empty()) {
      int n = send(client_, out_.data() + sent_, (int)(out_.size() - sent_),
                   0);
      if (n > 0) sent_ += n;
      if (sent_ >= out_.size()) {
        closesocket(client_);
        client_ = INVALID_SOCKET;
        in_.clear();
        out_.clear();
        sent_ = 0;
      }
    }
  }

 private:
  void BuildResponse() {
    size_t sp1 = in_.find(' ');
    size_t sp2 = in_.find(' ', sp1 + 1);
    if (sp1 == std::string::npos || sp2 == std::string::npos) {
      out_ = "HTTP/1.0 400 Bad Request\r\nContent-Length: 0\r\n\r\n";
      return;
    }
    std::string path = in_.substr(sp1 + 1, sp2 - sp1 - 1);
    size_t q = path.find('?');
    if (q != std::string::npos) path = path.substr(0, q);
    if (!path.empty() && path[0] == '/') path = path.substr(1);
    if (path.empty()) path = "inspector.html";

    /* map into the devtools front_end dir */
    std::wstring base = TreeBase() +
        L"\\third_party\\WebKit\\Source\\devtools\\front_end\\";
    std::wstring wrel(path.begin(), path.end());  /* tree paths are ASCII */
    bool ok = false;
    std::string body;
    if (path == "tiny_host_shim.js") {
      body = TinyHostShimSource();
      ok = true;
    } else {
      body = SlurpFile(base + wrel, &ok);
    }
    if (ok && path.size() > 14 &&
        path.compare(path.size() - 14, 14, "inspector.html") == 0)
      TinyRewriteInspectorHtml(&body);
    if (!ok) {
      out_ = "HTTP/1.0 404 Not Found\r\nContent-Length: 0\r\n\r\n";
      return;
    }
    char head[256];
    _snprintf(head, sizeof(head),
              "HTTP/1.0 200 OK\r\nContent-Type: %s\r\n"
              "Content-Length: %d\r\n"
              "Access-Control-Allow-Origin: *\r\n"
              "Cache-Control: no-store\r\n\r\n",
              HttpMime(path), (int)body.size());
    out_ = std::string(head) + body;
  }

  SOCKET listen_ = INVALID_SOCKET;
  SOCKET client_ = INVALID_SOCKET;
  std::string in_, out_;
  size_t sent_ = 0;
  int port_ = 0;
  bool live_ = false;
};

HttpServer* g_httpd = nullptr;

}  // namespace

int StartHttpServer(int port) {
  if (!g_httpd) g_httpd = new HttpServer();
  int actual = 0;
  if (!g_httpd->Start(port, &actual)) return -1;
  return actual;
}

void PumpHttpServer() {
  if (g_httpd) g_httpd->Pump();
}

}  // namespace internal
}  // namespace tiny

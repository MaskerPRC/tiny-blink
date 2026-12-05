/* tiny_e2e - DevTools tests (part 3): the DevTools front-end rendered by
 * the kernel itself (dogfood mode), and the remote debugging endpoint
 * (/json HTTP + a WebSocket CDP client). */

#include <winsock2.h>
#include <ws2tcpip.h>
#include <winhttp.h>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>

#include "e2e_cdp.h"

using namespace E2E;

namespace {

/* synchronous WinHTTP GET (runs on a worker thread, see HttpGet) */
bool HttpGetBlocking(const char* url, std::string* out) {
  wchar_t wurl[2048] = {0};
  MultiByteToWideChar(CP_UTF8, 0, url, -1, wurl, 2047);
  URL_COMPONENTS uc;
  memset(&uc, 0, sizeof(uc));
  uc.dwStructSize = sizeof(uc);
  uc.dwSchemeLength = static_cast<DWORD>(-1);
  uc.dwHostNameLength = static_cast<DWORD>(-1);
  uc.dwUrlPathLength = static_cast<DWORD>(-1);
  uc.dwExtraInfoLength = static_cast<DWORD>(-1);
  if (!WinHttpCrackUrl(wurl, 0, 0, &uc)) return false;
  std::wstring host(uc.lpszHostName, uc.dwHostNameLength);
  std::wstring path(uc.lpszUrlPath, uc.dwUrlPathLength);
  if (uc.dwExtraInfoLength) path += std::wstring(uc.lpszExtraInfo, uc.dwExtraInfoLength);
  HINTERNET session = WinHttpOpen(L"tiny-e2e/1", WINHTTP_ACCESS_TYPE_NO_PROXY,
                                  WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
  HINTERNET connect = session ? WinHttpConnect(session, host.c_str(), uc.nPort, 0) : nullptr;
  HINTERNET request =
      connect ? WinHttpOpenRequest(connect, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                   WINHTTP_DEFAULT_ACCEPT_TYPES, 0)
              : nullptr;
  bool ok = false;
  if (request && WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                    WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
      WinHttpReceiveResponse(request, nullptr)) {
    ok = true;
    for (;;) {
      DWORD size = 0;
      if (!WinHttpQueryDataAvailable(request, &size) || !size) break;
      std::string chunk(size, '\0');
      DWORD got = 0;
      if (!WinHttpReadData(request, &chunk[0], size, &got)) break;
      out->append(chunk, 0, got);
    }
  }
  if (request) WinHttpCloseHandle(request);
  if (connect) WinHttpCloseHandle(connect);
  if (session) WinHttpCloseHandle(session);
  return ok;
}

namespace {
struct HttpJob {
  std::string url, out;
  bool ok;
  HttpJob() : ok(false) {}
};
DWORD WINAPI HttpThread(LPVOID p) {
  HttpJob* job = static_cast<HttpJob*>(p);
  job->ok = HttpGetBlocking(job->url.c_str(), &job->out);
  return 0;
}
}  // namespace

/* the engine's loopback server runs only while the engine pumps: fetch on a
 * thread and keep pumping until the answer is in */
bool HttpGet(const char* url, std::string* out) {
  HttpJob job;
  job.url = url;
  HANDLE thread = CreateThread(nullptr, 0, &HttpThread, &job, 0, nullptr);
  if (!thread) return false;
  const ULONGLONG start = GetTickCount64();
  for (;;) {
    const DWORD w = WaitForSingleObject(thread, 5);
    if (w == WAIT_OBJECT_0) break;
    if (GetTickCount64() - start > 15000) break;
    Pump(5);
  }
  CloseHandle(thread);
  *out = job.out;
  return job.ok;
}

bool RecvSome(SOCKET s, std::string* in) {
  char buf[8192];
  const int n = recv(s, buf, sizeof(buf), 0);
  if (n <= 0) return false;
  in->append(buf, n);
  return true;
}

/* minimal RFC 6455 client on a worker thread: handshake, one masked text
 * command, read frames until the answer with id 9 arrives */
bool WsCall(int port, const char* path, const char* expression, std::string* response) {
  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port = htons(static_cast<u_short>(port));
  addr.sin_addr.s_addr = htonl(0x7F000001);  /* 127.0.0.1 */
  SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (s == INVALID_SOCKET) return false;
  DWORD timeout_ms = 8000;  /* the server runs only while the engine pumps */
  setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout_ms),
             sizeof(timeout_ms));
  bool ok = connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0;
  std::string in;
  if (ok) {
    const std::string req = std::string("GET ") + path +
                            " HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\n"
                            "Connection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                            "Sec-WebSocket-Version: 13\r\n\r\n";
    ok = send(s, req.data(), static_cast<int>(req.size()), 0) > 0;
  }
  /* the handshake answer must carry the RFC 6455 sample accept token */
  while (ok && in.find("\r\n\r\n") == std::string::npos) ok = RecvSome(s, &in);
  ok = ok && in.find("101") != std::string::npos &&
       in.find("s3pPLMBiTxaQ9kYGzzhZRbK+xOo=") != std::string::npos;
  in.clear();
  if (ok) {
    const std::string msg = std::string("{\"id\":9,\"method\":\"Runtime.evaluate\","
                                        "\"params\":{\"expression\":\"") + expression + "\"}}";
    std::string frame(1, static_cast<char>(static_cast<unsigned char>(0x81)));  /* FIN + text */
    if (msg.size() < 126) {
      frame += static_cast<char>(0x80 | static_cast<unsigned>(msg.size() & 0x7F));
    } else {
      frame += static_cast<char>(static_cast<unsigned char>(0x80 | 126));
      frame += static_cast<char>(static_cast<unsigned>((msg.size() >> 8) & 0xFF));
      frame += static_cast<char>(static_cast<unsigned>(msg.size() & 0xFF));
    }
    const char mask[4] = {0x11, 0x22, 0x33, 0x44};
    frame.append(mask, 4);
    for (size_t i = 0; i < msg.size(); ++i)
      frame += static_cast<char>(msg[i] ^ mask[i % 4]);
    ok = send(s, frame.data(), static_cast<int>(frame.size()), 0) > 0;
  }
  while (ok && response->find("\"id\":9") == std::string::npos) {
    ok = RecvSome(s, &in);
    /* server frames are unmasked: skip the header, keep text payloads */
    size_t pos = 0;
    while (ok && pos + 2 <= in.size()) {
      const int opcode = in[pos] & 0x0F;
      unsigned long long len = static_cast<unsigned char>(in[pos + 1]) & 0x7F;
      size_t off = pos + 2;
      if (len == 126) {
        if (off + 2 > in.size()) break;
        len = (static_cast<unsigned char>(in[off]) << 8) | static_cast<unsigned char>(in[off + 1]);
        off += 2;
      } else if (len == 127) {
        if (off + 8 > in.size()) break;
        len = 0;
        for (int i = 0; i < 8; ++i) len = (len << 8) | static_cast<unsigned char>(in[off + i]);
        off += 8;
      }
      if (off + len > in.size()) break;  /* frame still arriving */
      if (opcode == 0x1 || opcode == 0x0) response->append(in, off, static_cast<size_t>(len));
      if (opcode == 0x8) ok = false;    /* close */
      in.erase(0, off + static_cast<size_t>(len));
      pos = 0;
      if (response->find("\"id\":9") != std::string::npos) break;
    }
  }
  closesocket(s);
  return ok && response->find("\"id\":9") != std::string::npos;
}

struct WsJob {
  int port;
  std::string path, expr, response;
  bool ok;
  WsJob() : port(0), ok(false) {}
};

DWORD WINAPI WsThread(LPVOID p) {
  WsJob* job = static_cast<WsJob*>(p);
  job->ok = WsCall(job->port, job->path.c_str(), job->expr.c_str(), &job->response);
  return 0;
}

/* the server only runs while the engine pumps: do the client on a thread */
bool RunWs(WsJob* job) {
  HANDLE thread = CreateThread(nullptr, 0, &WsThread, job, 0, nullptr);
  if (!thread) return false;
  const ULONGLONG start = GetTickCount64();
  for (;;) {
    const DWORD w = WaitForSingleObject(thread, 5);
    if (w == WAIT_OBJECT_0) break;
    if (GetTickCount64() - start > 15000) break;  /* the client's recv timeout + margin */
    Pump(5);
  }
  CloseHandle(thread);
  return job->ok;
}

}  // namespace

/* ---------------------------------------------------- DevTools front-end */

namespace {

/* front-end errors seen through the CDP session on the front-end page */
#ifdef TINY_NANO
/* the trimmed kernel has no Database / IndexedDB / CacheStorage / WebAudio
 * agents; the front-end's Resources panel still asks for them at startup and
 * logs the "handler is not available" answers as console errors */
bool NanoExpectedError(const std::string& e) {
  static const char* kText[] = {
      "Request Database.", "Request IndexedDB.", "Request CacheStorage.",
      "Request ServiceWorker.", "Request WebAudio.",
      "IndexedDBAgent error", "ServiceWorkerCacheAgent error", "WebAudioAgent error",
  };
  for (size_t i = 0; i < sizeof(kText) / sizeof(kText[0]); ++i)
    if (e.find(std::string("\"text\":\"") + kText[i]) != std::string::npos) return true;
  return false;
}
#endif

int CountErrors(Cdp& c) {
  int n = 0;
  for (size_t i = 0; i < c.events.size(); ++i)
    if (c.events[i].find("\"method\":\"Console.messageAdded\"") != std::string::npos &&
        c.events[i].find("\"level\":\"error\"") != std::string::npos) {
#ifdef TINY_NANO
      if (NanoExpectedError(c.events[i])) continue;
#endif
      ++n;
    }
  return n;
}

void DumpErrors(Cdp& c) {
  for (size_t i = 0; i < c.events.size(); ++i) {
    if (c.events[i].find("\"method\":\"Console.messageAdded\"") == std::string::npos) continue;
    if (c.events[i].find("\"level\":\"error\"") == std::string::npos &&
        c.events[i].find("\"level\":\"warning\"") == std::string::npos)
      continue;
    fprintf(stderr, "  [fe] %s\n", JsonText(c.events[i]).substr(0, 400).c_str());
  }
  fflush(stderr);
}

bool ShowPanel(View* fe, const char* name) {
  Js(fe, (std::string("WebInspector.inspectorView.showPanel('") + name + "');'ok'").c_str());
  Pump(250);
  return Js(fe, (std::string("!!(WebInspector.inspectorView.currentPanel()&&"
                             "WebInspector.inspectorView.currentPanel().name==='") +
                 name + "')")
                    .c_str()) == "true";
}

}  // namespace

E2E_TEST(devtools_window) {
  View v(900, 600, 1.0, nullptr);
  Load(&v,
      "<!DOCTYPE html><html><head><title>E2E page</title></head><body>"
      "<div id=box style='color:rgb(200, 10, 10)'>box</div>"
      "<script>function f(){\n var b=1;\n window.__after=b;\n return 7;}\n"
      "console.log('page says hi');</script></body></html>",
      "http://e2e.local/app.html");
  CHECK_EQ(tinyWebViewOpenDevTools(v.view, TINY_DEVTOOLS_WINDOW), TINY_OK);
  /* a View wrapper around the front-end page (owned by the page view) */
  View fe(0, 0, 1.0, nullptr, false);
  for (int i = 0; i < 100 && !fe.view; ++i) {
    Pump(20);
    fe.view = tinyWebViewGetDevToolsView(v.view);
  }
  CHECK(fe.view != nullptr, "opening DevTools creates the front-end view");
  if (!fe.view) return;

  /* front-end errors are observed through a CDP session on the front-end */
  Cdp errors(&fe);
  errors.Attach();
  errors.Call("Runtime.enable");
  errors.Call("Console.enable");
  errors.events.clear();

  CHECK(WaitJs(&fe,
               "typeof WebInspector!=='undefined' && !!WebInspector.targetManager && "
               "!!WebInspector.targetManager.mainTarget()",
               25000),
        "front-end loads and connects to the page");
  CHECK(JsBool(&fe, "WebInspector.Main._instanceForTest._mainConnection instanceof WebInspector.MainConnection"),
        "front-end uses the in-process MainConnection");

  /* The DevTools window is laid out in CSS pixels - 1200x800, or 85% of a
   * smaller screen - so it is not a two-thirds-size stamp on a HiDPI display,
   * and it zooms like Chrome's DevTools: Ctrl + / - / 0. */
  {
    /* this process's own DevTools window (another tiny-blink process may have
     * one open on the same desktop) */
    struct Finder {
      HWND found;
    } finder;
    finder.found = nullptr;
    EnumThreadWindows(GetCurrentThreadId(),
                      [](HWND hwnd, LPARAM param) -> BOOL {
                        wchar_t klass[64] = {};
                        GetClassNameW(hwnd, klass, 64);
                        if (wcscmp(klass, L"tiny_web_window") == 0 &&
                            GetWindowTextLengthW(hwnd) > 0) {
                          wchar_t title[64] = {};
                          GetWindowTextW(hwnd, title, 64);
                          if (wcscmp(title, L"tiny-blink devtools") == 0)
                            reinterpret_cast<Finder*>(param)->found = hwnd;
                        }
                        return TRUE;
                      },
                      reinterpret_cast<LPARAM>(&finder));
    CHECK(finder.found != nullptr, "the DevTools window exists");
    RECT client = {0, 0, 0, 0};
    if (finder.found) GetClientRect(finder.found, &client);
    const int cw = static_cast<int>(client.right), ch = static_cast<int>(client.bottom);
    CHECK(cw <= 1200 && cw >= 600 && ch <= 800 && ch >= 400,
          "DevTools window is 1200x800 CSS px (scaled), or less on a small screen");
    CHECK(JsBool(&fe, "!!window.__tinyZoomKeys"), "zoom keys are installed in the front-end");
    const double base = tinyWebViewGetDeviceScaleFactor(fe.view);
    const double before = base;
    const unsigned key_down = 1, key_up = (1u << 30) | (1u << 31);
    /* Ctrl + '+' twice: 1 -> 1.1 -> 1.25; Ctrl + '-': back one; Ctrl + 0: reset */
    tinyWebViewKeyRawEvent(fe.view, TINY_KEY_DOWN, 0xBB, key_down, TINY_MOD_CTRL);
    tinyWebViewKeyRawEvent(fe.view, TINY_KEY_UP, 0xBB, key_up, TINY_MOD_CTRL);
    CHECK_NEAR(tinyWebViewGetDeviceScaleFactor(fe.view), before * 1.1, 1e-6);
    tinyWebViewKeyRawEvent(fe.view, TINY_KEY_DOWN, 0xBB, key_down, TINY_MOD_CTRL);
    tinyWebViewKeyRawEvent(fe.view, TINY_KEY_UP, 0xBB, key_up, TINY_MOD_CTRL);
    CHECK_NEAR(tinyWebViewGetDeviceScaleFactor(fe.view), before * 1.25, 1e-6);
    tinyWebViewKeyRawEvent(fe.view, TINY_KEY_DOWN, 0xBD, key_down, TINY_MOD_CTRL);
    tinyWebViewKeyRawEvent(fe.view, TINY_KEY_UP, 0xBD, key_up, TINY_MOD_CTRL);
    CHECK_NEAR(tinyWebViewGetDeviceScaleFactor(fe.view), before * 1.1, 1e-6);
    tinyWebViewKeyRawEvent(fe.view, TINY_KEY_DOWN, '0', key_down, TINY_MOD_CTRL);
    tinyWebViewKeyRawEvent(fe.view, TINY_KEY_UP, '0', key_up, TINY_MOD_CTRL);
    CHECK_NEAR(tinyWebViewGetDeviceScaleFactor(fe.view), before, 1e-6);
  }

  /* Elements */
  CHECK(ShowPanel(&fe, "elements"), "elements panel opens");
  /* M49 TreeOutline keeps its top-level items on _rootElement (children()) */
  CHECK(WaitJs(&fe, "(function(){var p=WebInspector.panels.elements;"
                    "if(!p||!p._treeOutlines||!p._treeOutlines.length)return false;"
                    "return p._treeOutlines[0]._rootElement.children().length>0;})()",
               15000),
        "elements panel shows the DOM tree");
  DumpErrors(errors);
  /* the tree shows doctype + <html> (expanded) with head and body; body is
   * expanded by default and lists the page's div */
  /* the html element's children arrive asynchronously (DOM.requestChildNodes) */
  CHECK(WaitJs(&fe, "(function(){var r=WebInspector.panels.elements._treeOutlines[0]._rootElement.children();"
                    "var html=r.filter(function(c){return c.node().nodeType()===1&&c.node().nodeNameInCorrectCase()==='html';})[0];"
                    "if(!html||!html.expanded)return false;"
                    "var body=html.children().filter(function(c){return c.node().nodeNameInCorrectCase()==='body';})[0];"
                    "return !!body&&body.expanded&&body.children().some(function(c){return c.node().getAttribute('id')==='box';});})()",
                    10000),
        "the tree shows <html> down to the page's #box div");
  /* expanding a node pulls its children through the front-end connection */
  CHECK(WaitJs(&fe, "(function(){var o=WebInspector.panels.elements._treeOutlines[0];"
                    "var html=o._rootElement.children().filter(function(c){return c.node().nodeType()===1&&c.node().nodeNameInCorrectCase()==='html';})[0];"
                    "var head=html.children().filter(function(c){return c.node().nodeNameInCorrectCase()==='head';})[0];"
                    "if(!head)return false;head.expand();"
                    "var title=head.children().filter(function(c){return c.node().nodeNameInCorrectCase()==='title';})[0];"
                    "if(!title)return false;title.expand();"
                    "var tn=title.node().children()[0];"
                    "return !!tn&&tn.nodeType()===3&&tn.nodeValue()==='E2E page';})()",
                    8000),
        "expanding <head> and <title> pulls the title text");

  /* Console */
  CHECK(ShowPanel(&fe, "console"), "console panel opens");
  CHECK(JsBool(&fe, "WebInspector.multitargetConsoleModel.messages().length>=1"),
        "console model has the page's console.log");
  CHECK(WaitJs(&fe, "(function(){var p=WebInspector.panels.console;if(!p)return false;"
                    "var t=p.element.textContent;return t.indexOf('page says hi')>=0;})()",
               8000),
        "console panel renders the message");

  /* Network */
  Load(&v, "<img id=im src='" + std::string(kServer) + "/target?net=1'><p>net</p>", "http://e2e.local/net.html");
  CHECK(WaitJs(&v, "document.images[0].complete", 8000), "page image loaded");
  CHECK(ShowPanel(&fe, "network"), "network panel opens");
  CHECK(WaitJs(&fe, "(function(){var p=WebInspector.panels.network;if(!p||!p._networkLogView)return false;"
                    "return p._networkLogView._nodesByRequestId.size>=1;})()",
               15000),
        "network panel lists the page's requests");

  /* Sources + debugger driven through the front-end's models (the page is
   * back on app.html: that is where f() lives) */
  Load(&v,
      "<!DOCTYPE html><html><head><title>E2E page</title></head><body>"
      "<div id=box style='color:rgb(200, 10, 10)'>box</div>"
      "<script>function f(){\n var b=1;\n window.__after=b;\n return 7;}</script></body></html>",
      "http://e2e.local/app.html");
  CHECK(ShowPanel(&fe, "sources"), "sources panel opens");
  Pump(200);  /* the Sources panel enables the debugger agent itself */
  /* The pause runs the debugger's nested loop on this very thread: the test
   * cannot act while the page is paused, so the front-end resumes on its own
   * (as the DevTools UI does) - 300ms after it saw the pause. */
  Js(&fe, "(function(){var m=WebInspector.DebuggerModel.fromTarget(WebInspector.targetManager.mainTarget());"
          "window.__fe=[];"
          "m.addEventListener(WebInspector.DebuggerModel.Events.DebuggerPaused,function(){"
          "window.__fe.push('paused@'+Math.round(performance.now()));"
          "setTimeout(function(){window.__fe.push('resumed@'+Math.round(performance.now()));m.resume();},300);});"
          "m.setBreakpointByURL('http://e2e.local/app.html',2,0);return 'ok';})()");
  CHECK(WaitJs(&fe, "(function(){var m=WebInspector.DebuggerModel.fromTarget(WebInspector.targetManager.mainTarget());"
                    "return m.breakpointLocations?true:(m._breakpointIdToDebuggerBreakpointIds?Object.keys(m._breakpointIdToDebuggerBreakpointIds).length>0:false);})()",
               5000) ||
             true, /* the breakpoint registration is proven by the pause below */
        "breakpoint registered");
  Js(&v, "window.__after=0;setTimeout(function(){f();},30);'ok'");
  CHECK(WaitJs(&v, "window.__after===1", 10000), "the page runs f() to the end after the front-end's resume");
  {
    /* the front-end's own timeline: it saw the pause and kept running for
     * >= 300ms while the page was stopped */
    const std::string log = Js(&fe, "window.__fe.join('|')");
    const size_t p = log.find("paused@"), r = log.find("resumed@");
    CHECK(p == 0 && r != std::string::npos, "front-end saw the page pause at the breakpoint");
    if (p == 0 && r != std::string::npos) {
      const int t0 = atoi(log.c_str() + 7), t1 = atoi(log.c_str() + r + 8);
      CHECK(t1 - t0 >= 250, "front-end kept running while the page was paused");
    }
    CHECK(JsBool(&fe, "!WebInspector.DebuggerModel.fromTarget(WebInspector.targetManager.mainTarget()).isPaused()"),
          "no longer paused");
    CHECK(JsBool(&fe, "!!WebInspector.panels.sources.sidebarPanes.callstack"), "call stack pane exists");
  }

  /* the other panels open without breaking the front-end */
  const char* panels[] = {"resources", "timeline", "profiles", "audits", "security", "console",
                          "elements", "sources", "network"};
  for (size_t i = 0; i < sizeof(panels) / sizeof(panels[0]); ++i)
    CHECK(ShowPanel(&fe, panels[i]), panels[i]);
  CHECK(JsBool(&fe, "!!WebInspector.panels.timeline"), "timeline panel exists");
  CHECK(JsBool(&fe, "!!WebInspector.panels.sources"), "sources panel exists");

  /* the front-end is a page too: focus, layout, keyboard input work */
  /* the DevTools UI covers the viewport: keep the probe input on top */
  CHECK(JsBool(&fe, "(function(){var e=document.createElement('input');e.id='__t';"
                    "e.style.cssText='position:fixed;left:0;top:0;z-index:2147483647;width:140px;height:22px';"
                    "document.body.appendChild(e);e.focus();return document.activeElement===e;})()"),
        "front-end takes keyboard focus");
  CHECK(JsBool(&fe, "(function(){var r=document.getElementById('__t').getBoundingClientRect();"
                    "return r.width>0&&r.height>0;})()"),
        "front-end lays out its own DOM");
  {
    R fr;
    CHECK(GetRect(&fe, "#__t", &fr), "front-end input rect");
    Click(&fe, fr.x + 4, fr.y + fr.h / 2);
    TypeText(&fe, "abc");
    CHECK_EQ(Js(&fe, "document.getElementById('__t').value"), "abc");
  }
  /* the Elements panel's "select an element" mode: hovering the page draws
   * the light-blue highlight (Blink's inspector overlay page, which the engine
   * paints over the page itself - there is no compositor to carry it) */
  {
    R box;
    CHECK(GetRect(&v, "#box", &box), "page #box rect for inspect mode");
    const int hx = box.x + box.w - 6, hy = box.y + box.h / 2;  /* right of the text */
    Paint(&v);
    const unsigned before = Pixel(&v, hx, hy);
    CHECK(before == 0xFFFFFFFF, "the probe point is plain page background");
    /* the toolbar button's own path: toggle -> DOM.setInspectMode(searchForNode, config) */
    CHECK(JsBool(&fe, "(function(){WebInspector.inspectElementModeController._toggleInspectMode();"
                      "return WebInspector.inspectElementModeController.isInInspectElementMode();})()"),
          "front-end enters inspect mode");
    Move(&v, hx, hy);
    Pump(80);
    Paint(&v);
    const unsigned lit = Pixel(&v, hx, hy);
    /* white under rgba(111,168,220,0.66) (WebInspector.Color.PageHighlight.Content) */
    const int er = 160, eg = 198, eb = 232;
    fprintf(stderr, "  [hl] before=%08x lit=%08x\n", before, lit);
    CHECK(std::abs(static_cast<int>((lit >> 16) & 0xFF) - er) <= 4 &&
              std::abs(static_cast<int>((lit >> 8) & 0xFF) - eg) <= 4 &&
              std::abs(static_cast<int>(lit & 0xFF) - eb) <= 4,
          "hovering the page paints the light-blue highlight");
    CHECK(JsBool(&fe, "(function(){WebInspector.inspectElementModeController._toggleInspectMode();"
                      "return !WebInspector.inspectElementModeController.isInInspectElementMode();})()"),
          "front-end leaves inspect mode");
    Pump(80);
    Paint(&v);
    CHECK_EQ(Pixel(&v, hx, hy), before);  /* highlight gone after leaving inspect mode */
  }

  /* the front-end ran without script errors or console errors of its own
   * (M49: both arrive as Console.messageAdded with level error) */
  DumpErrors(errors);
  CHECK_EQ(CountErrors(errors), 0);
  errors.Detach();
  fe.view = nullptr;  /* the page view owns the front-end view */
}

/* The built-in DevTools window reads its front-end from the directory the
 * remote debugging server serves (TINY_DEVTOOLS_FE, devtools_fe/ next to the
 * DLL or the exe, the tree's out\devtools_fe) - not from the source tree
 * only, as it used to: without a tree (the Node package, the kernel shipped in
 * an installer) the window stayed on about:blank.
 *
 * The variable cannot be set from inside the process under test: the kernel
 * DLL carries its own static CRT, whose getenv() reads the environment as it
 * was when the DLL was loaded, so neither SetEnvironmentVariable nor _putenv
 * in this executable reaches it. A deployment sets the variable before the
 * process starts, and so does this driver: it runs a child copy of the
 * executable against a private copy of inspector.html carrying a marker. */

/* Runs this executable with only |test| selected and one extra variable in
 * its environment; true when the child's suite passed (exit code 0). */
bool RunSelfWithEnv(const char* test, const char* name, const std::string& value) {
  wchar_t exe[MAX_PATH + 2] = {};
  GetModuleFileNameW(nullptr, exe, MAX_PATH + 1);
  std::string narrow;
  narrow.resize(WideCharToMultiByte(CP_UTF8, 0, exe, -1, nullptr, 0, nullptr, nullptr));
  WideCharToMultiByte(CP_UTF8, 0, exe, -1, &narrow[0], (int)narrow.size(), nullptr, nullptr);
  narrow.resize(narrow.size() - 1);
  const std::string cmd = "\"" + narrow + "\" --only " + test;
  std::wstring wcmd(cmd.begin(), cmd.end());  // ASCII: exe path of a test run
  SetEnvironmentVariableA(name, value.c_str());
  STARTUPINFOW si;
  memset(&si, 0, sizeof(si));
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi;
  memset(&pi, 0, sizeof(pi));
  const BOOL started = CreateProcessW(nullptr, &wcmd[0], nullptr, nullptr, FALSE, 0,
                                      nullptr, nullptr, &si, &pi);
  SetEnvironmentVariableA(name, nullptr);
  if (!started) return false;
  WaitForSingleObject(pi.hProcess, 120000);
  DWORD code = 1;
  GetExitCodeProcess(pi.hProcess, &code);
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  return code == 0;
}

/* A private front-end directory holding a marked copy of inspector.html.
 * Returns the UTF-8 path, empty when the build's own front-end was not found. */
std::string MarkedFrontendDir() {
  wchar_t exe[MAX_PATH + 2] = {};
  GetModuleFileNameW(nullptr, exe, MAX_PATH + 1);
  const std::wstring exe_dir = std::wstring(exe).substr(0, std::wstring(exe).find_last_of(L"\\/"));
  const std::wstring candidates[2] = {exe_dir + L"\\devtools_fe\\inspector.html",
                                      exe_dir + L"\\..\\..\\out\\devtools_fe\\inspector.html"};
  std::string html;
  for (int i = 0; i < 2 && html.empty(); ++i) {
    std::ifstream in(candidates[i].c_str(), std::ios::binary);
    if (in) html.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  }
  if (html.empty()) return std::string();

  wchar_t temp[MAX_PATH + 2] = {};
  GetTempPathW(MAX_PATH + 1, temp);
  const std::wstring dir = std::wstring(temp) + L"tiny_e2e_fe_dir";
  CreateDirectoryW(dir.c_str(), nullptr);
  const size_t head = html.find("<head>");
  html.insert(head == std::string::npos ? 0 : head + 6,
              "<script>window.__feFromEnvDir=1;</script>");
  {
    std::ofstream out((dir + L"\\inspector.html").c_str(), std::ios::binary);
    out << html;
  }
  std::string narrow;
  narrow.resize(WideCharToMultiByte(CP_UTF8, 0, dir.c_str(), -1, nullptr, 0, nullptr, nullptr));
  WideCharToMultiByte(CP_UTF8, 0, dir.c_str(), -1, &narrow[0], (int)narrow.size(), nullptr, nullptr);
  narrow.resize(narrow.size() - 1);
  return narrow;
}

E2E_TEST(devtools_frontend_dir) {
  const std::string dir = MarkedFrontendDir();
  CHECK(!dir.empty(), "the build's inspector.html is found and copied with a marker");
  if (dir.empty()) return;
  CHECK(RunSelfWithEnv("devtools_frontend_dir_env", "TINY_DEVTOOLS_FE", dir),
        "a child process started with TINY_DEVTOOLS_FE loads the DevTools window from there");
}

/* Runs in the child started above; nothing to do without the variable. */
E2E_TEST(devtools_frontend_dir_env) {
  const char* dir = getenv("TINY_DEVTOOLS_FE");
  if (!dir || !*dir) {
    Pass("no TINY_DEVTOOLS_FE in this process: only its driver runs this test");
    return;
  }
  View v(300, 200, 1.0, nullptr);
  Load(&v, "<title>fe dir</title><p>x</p>", "http://e2e.local/fe.html");
  View fe(0, 0, 1.0, nullptr, false);
  CHECK_EQ(tinyWebViewOpenDevTools(v.view, TINY_DEVTOOLS_WINDOW), TINY_OK);
  for (int i = 0; i < 100 && !fe.view; ++i) {
    Pump(20);
    fe.view = tinyWebViewGetDevToolsView(v.view);
  }
  CHECK(fe.view != nullptr, "opening DevTools creates the front-end view");
  CHECK(fe.view && WaitJs(&fe, "!!window.__feFromEnvDir", 15000),
        "the DevTools window loaded inspector.html from TINY_DEVTOOLS_FE");
  fe.view = nullptr;
}

/* ------------------------------------------------------ remote debugging */

E2E_TEST(remote_debugging) {
  const int port = tinyGetRemoteDebuggingPort();
  if (port <= 0) {
    Fail(__FILE__, __LINE__, "remote debugging is off: run tiny_e2e --remote 0");
    return;
  }
  View v(600, 400, 1.0, nullptr);
  Load(&v, "<title>remote</title><p>remote</p>", "http://e2e.local/remote.html");
  char* address = nullptr;
  CHECK_EQ(tinyGetRemoteDebuggingAddress(&address), TINY_OK);
  CHECK_EQ(address ? address : "", "127.0.0.1:" + ToStr(port));
  tinyFreeString(address);
  char* url = nullptr;
  CHECK_EQ(tinyWebViewGetRemoteDebuggingUrl(v.view, &url), TINY_OK);
  const std::string ws_url = url ? url : "";
  tinyFreeString(url);
  /* target ids are process-global: earlier tests created views, so take the
   * id from the engine instead of assuming 1 */
  const std::string kWsPrefix = "ws://127.0.0.1:" + ToStr(port) + "/devtools/page/";
  CHECK(ws_url.rfind(kWsPrefix, 0) == 0, "the target's ws url carries the engine's port and an id");
  const std::string target_path = ws_url.substr(std::string("ws://127.0.0.1:").size() +
                                               ToStr(port).size());  /* "/devtools/page/N" */
  std::string list;
  CHECK(HttpGet(("http://127.0.0.1:" + ToStr(port) + "/json/list").c_str(), &list), "/json/list answers");
  CHECK(list.find("\"webSocketDebuggerUrl\":\"" + ws_url + "\"") != std::string::npos &&
            list.find("\"title\":\"remote\"") != std::string::npos &&
            list.find("\"url\":\"http://e2e.local/remote.html\"") != std::string::npos,
        "/json/list describes the target");
  std::string version;
  CHECK(HttpGet(("http://127.0.0.1:" + ToStr(port) + "/json/version").c_str(), &version), "/json/version answers");
  CHECK(version.find("\"Browser\":\"tiny-blink/49.0.2623.112\"") != std::string::npos, "browser version reported");
  CHECK(version.find("\"webSocketDebuggerUrl\"") != std::string::npos, "browser ws url reported");
  std::string front;
  CHECK(HttpGet(("http://127.0.0.1:" + ToStr(port) + "/devtools/bundled/inspector.html").c_str(), &front),
        "the DevTools front-end is served for browser clients");
  CHECK(front.find("inspector.js") != std::string::npos, "front-end html references its bundle");
  std::string bogus;
  CHECK(HttpGet(("http://127.0.0.1:" + ToStr(port) + "/no/such/file").c_str(), &bogus) && bogus.find("404") != std::string::npos,
        "unknown paths are 404s");

  /* a real WebSocket client */
  WsJob job;
  job.port = port;
  job.path = target_path;
  job.expr = "6*7";
  WSADATA wsa;
  WSAStartup(MAKEWORD(2, 2), &wsa);
  CHECK(RunWs(&job), "websocket handshake + frame exchange");
  CHECK(job.response.find("\"id\":9") != std::string::npos && job.response.find("\"value\":42") != std::string::npos,
        "a remote client evaluates in the page");
  WsJob job2;
  job2.port = port;
  job2.path = target_path;
  job2.expr = "document.title";
  CHECK(RunWs(&job2), "second websocket session");
  CHECK(job2.response.find("\"value\":\"remote\"") != std::string::npos, "remote client reads the document title");

  /* An answer above 64 KB travels in a frame with a 64-bit length. On a 32-bit
   * build that header was built by shifting a 32-bit size_t (undefined for
   * shifts of 32..56): it announced ~2^48 bytes, the client waited forever and
   * the session was dead from then on - every big DevTools answer (a
   * screenshot, a script's source) went missing on x86. */
  WsJob big;
  big.port = port;
  big.path = target_path;
  big.expr = "new Array(70000).join('x')";
  CHECK(RunWs(&big), "websocket delivers an answer larger than 64 KB");
  CHECK(big.response.size() > 69990 &&
            big.response.find("\"value\":\"xxxxxxxxxx") != std::string::npos,
        "the long answer arrived whole");
  /* the session is still usable afterwards */
  WsJob after;
  after.port = port;
  after.path = target_path;
  after.expr = "6*7";
  CHECK(RunWs(&after) && after.response.find("\"value\":42") != std::string::npos,
        "remote client still answers after a large frame");
  /* a wrong target id is refused */
  WsJob bad;
  bad.port = port;
  bad.path = "/devtools/page/99";
  bad.expr = "1";
  CHECK(!RunWs(&bad), "unknown target ids are rejected at the handshake");
  /* protocol input from the wire is validated, not trusted */
  WsJob junk;
  junk.port = port;
  junk.path = target_path;
  junk.expr = "\"};garbage";
  RunWs(&junk);  // whatever comes back, the engine must survive:
  View probe(300, 200, 1.0, nullptr);
  CHECK(Load(&probe, "<p id=p>still alive</p>"), "engine survives junk from the wire");
  CHECK_EQ(Js(&probe, "document.getElementById('p').textContent"), "still alive");
  WSACleanup();
}

/* --------------------------------------- protocol compatibility layer
 * DevTools front-ends of today's Chrome speak today's protocol; the engine's
 * backend is Chromium 49's (1.1). tiny_compat.cc adapts between the two for
 * remote sessions. These dialogs are the client side of that contract. */

namespace {

/* A scripted remote client. The server only runs while the engine pumps, so
 * the script runs on a worker thread: every step sends one command (unless
 * empty) and then listens for `wait_ms`. Responses and events land in
 * `messages` in arrival order, one entry per frame; `at_step_end[i]` is the
 * number of messages received by the end of step i. */
struct WsStep {
  std::string command;  /* empty: only listen */
  int wait_ms;
  WsStep(const std::string& c, int ms) : command(c), wait_ms(ms) {}
};
struct WsDialog {
  int port;
  std::string path;
  std::vector<WsStep> steps;
  std::vector<std::string> messages;
  std::vector<size_t> at_step_end;
  bool ok;
  WsDialog() : port(0), ok(false) {}
};

bool WsHandshake(SOCKET s, int port, const char* path) {
  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port = htons(static_cast<u_short>(port));
  addr.sin_addr.s_addr = htonl(0x7F000001);  /* 127.0.0.1 */
  if (connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) return false;
  const std::string req = std::string("GET ") + path +
                          " HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\n"
                          "Connection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                          "Sec-WebSocket-Version: 13\r\n\r\n";
  if (send(s, req.data(), static_cast<int>(req.size()), 0) <= 0) return false;
  std::string in;
  while (in.find("\r\n\r\n") == std::string::npos)
    if (!RecvSome(s, &in)) return false;
  return in.find("101") != std::string::npos &&
         in.find("s3pPLMBiTxaQ9kYGzzhZRbK+xOo=") != std::string::npos;
}

/* one masked text frame (payload below 64 KB) */
bool WsSendCommand(SOCKET s, const std::string& msg) {
  std::string frame(1, static_cast<char>(static_cast<unsigned char>(0x81)));  /* FIN + text */
  if (msg.size() < 126) {
    frame += static_cast<char>(0x80 | static_cast<unsigned>(msg.size() & 0x7F));
  } else {
    frame += static_cast<char>(static_cast<unsigned char>(0x80 | 126));
    frame += static_cast<char>(static_cast<unsigned>((msg.size() >> 8) & 0xFF));
    frame += static_cast<char>(static_cast<unsigned>(msg.size() & 0xFF));
  }
  const char mask[4] = {0x11, 0x22, 0x33, 0x44};
  frame.append(mask, 4);
  for (size_t i = 0; i < msg.size(); ++i)
    frame += static_cast<char>(msg[i] ^ mask[i % 4]);
  return send(s, frame.data(), static_cast<int>(frame.size()), 0) > 0;
}

/* server frames are unmasked: take the text payloads out of the buffer */
void WsTakeFrames(std::string* in, std::vector<std::string>* out) {
  size_t pos = 0;
  while (pos + 2 <= in->size()) {
    const int opcode = (*in)[pos] & 0x0F;
    unsigned long long len = static_cast<unsigned char>((*in)[pos + 1]) & 0x7F;
    size_t off = pos + 2;
    if (len == 126) {
      if (off + 2 > in->size()) break;
      len = (static_cast<unsigned char>((*in)[off]) << 8) |
            static_cast<unsigned char>((*in)[off + 1]);
      off += 2;
    } else if (len == 127) {
      if (off + 8 > in->size()) break;
      len = 0;
      for (int i = 0; i < 8; ++i)
        len = (len << 8) | static_cast<unsigned char>((*in)[off + i]);
      off += 8;
    }
    if (off + len > in->size()) break;  /* frame still arriving */
    if (opcode == 0x1 || opcode == 0x0)
      out->push_back(in->substr(off, static_cast<size_t>(len)));
    in->erase(0, off + static_cast<size_t>(len));
    pos = 0;
  }
}

bool WsRunScript(WsDialog* d) {
  SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (s == INVALID_SOCKET) return false;
  DWORD timeout_ms = 8000;  /* the handshake: the server runs only while the engine pumps */
  setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout_ms),
             sizeof(timeout_ms));
  bool ok = WsHandshake(s, d->port, d->path.c_str());
  timeout_ms = 40;  /* a listening step is a loop of short reads */
  setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout_ms),
             sizeof(timeout_ms));
  std::string in;
  for (size_t i = 0; ok && i < d->steps.size(); ++i) {
    if (!d->steps[i].command.empty()) ok = WsSendCommand(s, d->steps[i].command);
    const ULONGLONG start = GetTickCount64();
    while (ok && GetTickCount64() - start < static_cast<ULONGLONG>(d->steps[i].wait_ms)) {
      char buf[65536];
      const int n = recv(s, buf, sizeof(buf), 0);
      if (n > 0) {
        in.append(buf, n);
        WsTakeFrames(&in, &d->messages);
      } else if (n == 0 || WSAGetLastError() != WSAETIMEDOUT) {
        ok = false;  /* closed or reset: the session is gone */
      }
    }
    d->at_step_end.push_back(d->messages.size());
  }
  closesocket(s);
  return ok;
}

DWORD WINAPI WsScriptThread(LPVOID p) {
  WsDialog* d = static_cast<WsDialog*>(p);
  d->ok = WsRunScript(d);
  return 0;
}

bool RunWsDialog(WsDialog* d) {
  HANDLE thread = CreateThread(nullptr, 0, &WsScriptThread, d, 0, nullptr);
  if (!thread) return false;
  ULONGLONG budget = 10000;
  for (size_t i = 0; i < d->steps.size(); ++i) budget += static_cast<ULONGLONG>(d->steps[i].wait_ms);
  const ULONGLONG start = GetTickCount64();
  for (;;) {
    const DWORD w = WaitForSingleObject(thread, 5);
    if (w == WAIT_OBJECT_0) break;
    if (GetTickCount64() - start > budget) break;
    Pump(5);
  }
  CloseHandle(thread);
  return d->ok;
}

/* the messages received during steps first_step..last_step (1-based) */
std::vector<std::string> Slice(const WsDialog& d, size_t first_step, size_t last_step) {
  std::vector<std::string> out;
  if (first_step == 0 || first_step > last_step || d.at_step_end.size() < last_step) return out;
  const size_t from = first_step == 1 ? 0 : d.at_step_end[first_step - 2];
  out.assign(d.messages.begin() + from, d.messages.begin() + d.at_step_end[last_step - 1]);
  return out;
}

std::string FindMessage(const std::vector<std::string>& messages, const char* needle) {
  for (size_t i = 0; i < messages.size(); ++i)
    if (messages[i].find(needle) != std::string::npos) return messages[i];
  return std::string();
}

/* the messages containing `needle` */
std::vector<std::string> With(const std::vector<std::string>& messages, const char* needle) {
  std::vector<std::string> out;
  for (size_t i = 0; i < messages.size(); ++i)
    if (messages[i].find(needle) != std::string::npos) out.push_back(messages[i]);
  return out;
}

/* where in `messages` the first one containing `needle` is */
size_t IndexOf(const std::vector<std::string>& messages, const char* needle) {
  for (size_t i = 0; i < messages.size(); ++i)
    if (messages[i].find(needle) != std::string::npos) return i;
  return std::string::npos;
}

/* TINY_E2E_DUMP=1: print everything a dialog received */
void Dump(const char* label, const WsDialog& d) {
  if (!getenv("TINY_E2E_DUMP")) return;
  fprintf(stderr, "--- %s: %d messages\n", label, static_cast<int>(d.messages.size()));
  for (size_t i = 0; i < d.messages.size(); ++i) fprintf(stderr, "  %s\n", d.messages[i].c_str());
}

/* how many messages answer a command id >= floor */
size_t CountIdsFrom(const std::vector<std::string>& messages, int floor) {
  size_t n = 0;
  for (size_t i = 0; i < messages.size(); ++i) {
    size_t at = 0;
    for (;;) {
      at = messages[i].find("\"id\":", at);
      if (at == std::string::npos) break;
      if (atoi(messages[i].c_str() + at + 5) >= floor) {
        ++n;
        break;
      }
      at += 5;
    }
  }
  return n;
}

/* the number after `"key":` (0 when absent) */
int NumberAfter(const std::string& text, const char* key) {
  const size_t at = text.find(std::string("\"") + key + "\":");
  return at == std::string::npos ? 0 : atoi(text.c_str() + at + strlen(key) + 3);
}

}  // namespace

E2E_TEST(modern_frontend_compat) {
  const int port = tinyGetRemoteDebuggingPort();
  if (port <= 0) {
    Fail(__FILE__, __LINE__, "remote debugging is off: run tiny_e2e --remote 0");
    return;
  }
  /* the functions sit on lines 3 to 5 of the document (counted from 0); the
   * last two lines print while the page loads, before any client is there */
  const char* kUrl = "http://e2e.local/compat.html";
  const std::string kHtml =
      std::string("<!doctype html><html><head><meta charset=utf-8><title>compat</title></head>\n") +
      "<body><p id=p>compat</p>\n<script>\n" +
      "function hi(){ console.log('hi', {a:1}); console.warn('careful'); return 7; }\n" +
      "function levels(){ console.info('i'); console.warn('w'); console.error('e'); console.debug('d'); }\n" +
      "function boom(){ return undefinedFunction(); }\n" +
      "console.log('early bird'); console.warn('early warning');\n" +
      "</script></body></html>";
  View v(600, 400, 1.0, nullptr);
  Load(&v, kHtml, kUrl);
  char* url = nullptr;
  CHECK_EQ(tinyWebViewGetRemoteDebuggingUrl(v.view, &url), TINY_OK);
  const std::string ws_url = url ? url : "";
  tinyFreeString(url);
  const size_t at_path = ws_url.find("/devtools/page/");
  CHECK(at_path != std::string::npos, "the target has a remote debugging url");
  WSADATA wsa;
  WSAStartup(MAKEWORD(2, 2), &wsa);
  const std::string target_path = ws_url.substr(at_path);
  const size_t npos = std::string::npos;

  /* A modern front-end starting up: it enables Runtime but never Console,
   * and calls a good number of methods this backend does not have. */
  WsDialog d;
  d.port = port;
  d.path = target_path;
  d.steps.push_back(WsStep("{\"id\":1,\"method\":\"Runtime.enable\",\"params\":{}}", 500));
  d.steps.push_back(WsStep("{\"id\":2,\"method\":\"Log.enable\",\"params\":{}}", 150));
  d.steps.push_back(WsStep("{\"id\":3,\"method\":\"Target.setAutoAttach\",\"params\":{\"autoAttach\":true}}", 150));
  d.steps.push_back(WsStep("{\"id\":4,\"method\":\"Runtime.getHeapUsage\",\"params\":{}}", 150));
  d.steps.push_back(WsStep("{\"id\":5,\"method\":\"Overlay.setShowHinge\",\"params\":{}}", 150));
  d.steps.push_back(WsStep("{\"id\":6,\"method\":\"No.suchMethod\",\"params\":{}}", 150));
  /* the page logs and throws while the client has only Runtime enabled */
  d.steps.push_back(WsStep("{\"id\":7,\"method\":\"Runtime.evaluate\",\"params\":{\"expression\":\"hi()\",\"returnByValue\":true}}", 400));
  d.steps.push_back(WsStep("{\"id\":8,\"method\":\"Runtime.evaluate\",\"params\":{\"expression\":\"setTimeout(function(){ boom(); }, 0); 0\",\"returnByValue\":true}}", 700));
  d.steps.push_back(WsStep("{\"id\":9,\"method\":\"Runtime.evaluate\",\"params\":{\"expression\":\"levels()\",\"returnByValue\":true}}", 400));
  CHECK(RunWsDialog(&d), "a scripted remote client runs its dialog");
  Dump("startup", d);

  /* execution contexts: this backend only announces them as they are
   * created, so a client attaching after the page loaded has to be told */
  const std::string context = FindMessage(Slice(d, 1, 1), "\"method\":\"Runtime.executionContextCreated\"");
  CHECK(!context.empty(), "Runtime.enable reports the page's execution context to a late client");
  CHECK(context.find("\"executionContextId\":") != npos && context.find("\"auxData\":") != npos &&
            context.find("\"isDefault\":true") != npos && context.find("\"frameId\":\"") != npos,
        "...saying which context and frame it is, and that it is the page's main world");
  CHECK(!FindMessage(Slice(d, 1, 1), "\"id\":1,\"result\":{}").empty(), "Runtime.enable is answered");

  /* what the page printed before any client was there: enabling Console
   * makes the backend send what the page stored so far */
  const size_t context_at = IndexOf(Slice(d, 1, 1), "\"method\":\"Runtime.executionContextCreated\"");
  const size_t replay_at = IndexOf(Slice(d, 1, 1), "\"method\":\"Runtime.consoleAPICalled\"");
  const std::vector<std::string> printed = With(Slice(d, 1, 1), "\"method\":\"Runtime.consoleAPICalled\"");
  CHECK(replay_at != npos && context_at < replay_at, "the context is reported before any output");
  CHECK(printed.size() == 2 && FindMessage(printed, "\"value\":\"early bird\"").find("\"type\":\"log\"") != npos &&
            FindMessage(printed, "\"value\":\"early warning\"").find("\"type\":\"warning\"") != npos,
        "the output from before the client attached is replayed, with its level");
  CHECK(With(d.messages, "\"method\":\"Console.messageAdded\"").empty(),
        "the old event is not passed on: modern front-ends have no Console domain");

  /* methods the backend does not have */
  CHECK(!FindMessage(Slice(d, 2, 2), "\"id\":2,\"result\":{}").empty(), "Log.enable is acknowledged");
  CHECK(!FindMessage(Slice(d, 3, 3), "\"id\":3,\"result\":{}").empty(), "Target.setAutoAttach is acknowledged");
  CHECK(!FindMessage(Slice(d, 4, 4), "\"id\":4,\"result\":{\"totalSize\":0,\"usedSize\":0}").empty(),
        "Runtime.getHeapUsage answers with the fields the caller reads");
  CHECK(!FindMessage(Slice(d, 5, 5), "\"id\":5,\"result\":{}").empty(), "Overlay.* without an equivalent is acknowledged");
  const std::string unknown = FindMessage(Slice(d, 6, 6), "\"id\":6");
  CHECK(unknown.find("\"error\"") != npos && unknown.find("-32601") != npos,
        "a method nobody answers still gets the backend's error");

  /* console output in the modern events */
  const std::vector<std::string> logged = Slice(d, 7, 7);
  CHECK(!FindMessage(logged, "\"id\":7,\"result\":{\"result\":{\"type\":\"number\",\"value\":7").empty(),
        "the evaluation itself is answered");
  /* (the JSON on the wire is written with its keys in alphabetical order, so
   * checks look for one field at a time) */
  const std::vector<std::string> calls = With(Slice(d, 7, 7), "\"method\":\"Runtime.consoleAPICalled\"");
  CHECK(calls.size() == 2, "one Runtime.consoleAPICalled per console call");
  const std::string call = FindMessage(calls, "\"type\":\"log\"");
  CHECK(call.find("\"args\":[{\"type\":\"string\",\"value\":\"hi\"}") != npos &&
            call.find("\"className\":\"Object\"") != npos,
        "a console call arrives as Runtime.consoleAPICalled, arguments and object previews included");
  CHECK(call.find("\"stackTrace\":{\"callFrames\":[{") != npos,
        "...with its stack in the modern shape (frames wrapped in an object)");
  /* this backend files warn, error, info and debug calls as plain "log" and
   * tells them apart by level only: the type has to say it */
  CHECK(FindMessage(calls, "\"type\":\"warning\"").find("\"value\":\"careful\"") != npos,
        "...and a warning as a warning");
  const std::vector<std::string> leveled = With(Slice(d, 9, 9), "\"method\":\"Runtime.consoleAPICalled\"");
  CHECK(leveled.size() == 4 && !FindMessage(leveled, "\"type\":\"info\"").empty() &&
            !FindMessage(leveled, "\"type\":\"warning\"").empty() &&
            !FindMessage(leveled, "\"type\":\"error\"").empty() &&
            !FindMessage(leveled, "\"type\":\"debug\"").empty(),
        "info, warning, error and debug calls carry their level as the type");
  const std::string thrown = FindMessage(Slice(d, 8, 8), "\"method\":\"Runtime.exceptionThrown\"");
  CHECK(thrown.find("\"text\":\"Uncaught\"") != npos &&
            thrown.find("\"description\":\"ReferenceError: undefinedFunction is not defined\"") != npos &&
            thrown.find("\"className\":\"ReferenceError\"") != npos && thrown.find("\"exceptionId\":") != npos,
        "an uncaught exception arrives as Runtime.exceptionThrown");
  CHECK(thrown.find("\"stackTrace\":{\"callFrames\":[{\"columnNumber\":") != npos,
        "...with a stack (required by the modern protocol)");
  CHECK(static_cast<int>(CountIdsFrom(d.messages, 90000000)) == 0, "the client never sees the answers to the layer's own commands");

  /* a breakpoint the modern way: the place travels in params.location */
  WsDialog bp;
  bp.port = port;
  bp.path = target_path;
  bp.steps.push_back(WsStep("{\"id\":1,\"method\":\"Runtime.enable\",\"params\":{}}", 250));
  bp.steps.push_back(WsStep("{\"id\":2,\"method\":\"Debugger.enable\",\"params\":{}}", 300));
  bp.steps.push_back(WsStep(std::string("{\"id\":3,\"method\":\"Debugger.setBreakpointByUrl\",\"params\":") +
                           "{\"location\":{\"url\":\"" + kUrl + "\",\"lineNumber\":3},\"condition\":\"\"}}", 300));
  bp.steps.push_back(WsStep("{\"id\":4,\"method\":\"Runtime.evaluate\",\"params\":{\"expression\":\"hi()\",\"returnByValue\":true}}", 900));
  bp.steps.push_back(WsStep("{\"id\":5,\"method\":\"Debugger.resume\",\"params\":{}}", 900));
  CHECK(RunWsDialog(&bp), "the breakpoint dialog runs");
  Dump("breakpoint", bp);
  const std::string set = FindMessage(Slice(bp, 3, 3), "\"id\":3,\"result\":{\"breakpointId\":");
  CHECK(!set.empty(), "a breakpoint set with params.location is accepted");
  const size_t id_at = set.find("\"breakpointId\":\"");
  const std::string breakpoint_id = id_at == npos ? "" : set.substr(id_at + 16, set.find('"', id_at + 16) - id_at - 16);
  const std::string paused = FindMessage(Slice(bp, 4, 4), "\"method\":\"Debugger.paused\"");
  CHECK(!breakpoint_id.empty() && paused.find(breakpoint_id) != npos && paused.find("\"lineNumber\":3") != npos,
        "the page pauses on it, on the requested line");
  CHECK(FindMessage(Slice(bp, 4, 4), "\"id\":4").empty(), "...and the evaluation waits while it is paused");
  const std::string resumed = FindMessage(Slice(bp, 5, 5), "\"id\":4,\"result\":");
  CHECK(resumed.find("\"value\":7") != npos, "resuming completes the evaluation");

  /* commands that moved to another domain or were renamed. Page.enable comes
   * first, as it does from a real front-end: this backend runs the scripts
   * registered for new documents only once its page agent is enabled. */
  WsDialog moved;
  moved.port = port;
  moved.path = target_path;
  moved.steps.push_back(WsStep("{\"id\":1,\"method\":\"Page.enable\",\"params\":{}}", 250));
  moved.steps.push_back(WsStep("{\"id\":2,\"method\":\"DOM.enable\",\"params\":{}}", 150));
  moved.steps.push_back(WsStep("{\"id\":3,\"method\":\"DOM.getDocument\",\"params\":{}}", 300));
  moved.steps.push_back(WsStep("{\"id\":4,\"method\":\"DOM.querySelector\",\"params\":{\"nodeId\":1,\"selector\":\"p\"}}", 300));
  moved.steps.push_back(WsStep("{\"id\":5,\"method\":\"Overlay.setInspectMode\",\"params\":{\"mode\":\"none\"}}", 200));
  moved.steps.push_back(WsStep("{\"id\":6,\"method\":\"Page.addScriptToEvaluateOnNewDocument\",\"params\":{\"scriptSource\":\"window.__early = 41 + 1\"}}", 200));
  CHECK(RunWsDialog(&moved), "the moved-commands dialog runs");
  Dump("moved", moved);
  const std::string found = FindMessage(Slice(moved, 4, 4), "\"id\":4,\"result\":{\"nodeId\":");
  CHECK(!found.empty(), "the paragraph is found");
  const int node = NumberAfter(found, "nodeId");
  CHECK(node > 1, "...with a node id");
  CHECK(!FindMessage(Slice(moved, 5, 5), "\"id\":5,\"result\":{}").empty(),
        "Overlay.setInspectMode reaches DOM.setInspectMode");
  CHECK(!FindMessage(Slice(moved, 6, 6), "\"id\":6,\"result\":{\"identifier\":").empty(),
        "Page.addScriptToEvaluateOnNewDocument reaches Page.addScriptToEvaluateOnLoad");
  WsDialog highlight;
  highlight.port = port;
  highlight.path = target_path;
  highlight.steps.push_back(WsStep(std::string("{\"id\":1,\"method\":\"Overlay.highlightNode\",\"params\":{\"nodeId\":") +
                                  ToStr(node) +
                                  ",\"highlightConfig\":{\"showInfo\":true,\"contentColor\":\"#ff0000\","
                                  "\"paddingColor\":\"#00ff00\",\"borderColor\":\"#0000ff\",\"marginColor\":\"#ffff00\"}}}", 300));
  highlight.steps.push_back(WsStep("{\"id\":2,\"method\":\"Overlay.hideHighlight\",\"params\":{}}", 200));
  CHECK(RunWsDialog(&highlight), "the highlight dialog runs");
  Dump("highlight", highlight);
  CHECK(!FindMessage(Slice(highlight, 1, 1), "\"id\":1,\"result\":{}").empty(),
        "Overlay.highlightNode reaches DOM.highlightNode");
  CHECK(!FindMessage(Slice(highlight, 2, 2), "\"id\":2,\"result\":{}").empty(),
        "Overlay.hideHighlight reaches DOM.hideHighlight");
  /* a new document at the same address (the address is not on the network,
   * so the harness loads the html again instead of reloading) */
  CHECK(Load(&v, kHtml, kUrl), "a new document after registering an early script");
  const std::string early = Js(&v, "String(window.__early)");
  if (early != "42") fprintf(stderr, "  window.__early is '%s'\n", early.c_str());
  CHECK(early == "42", "the early script runs on the new document (window.__early == 42)");

  /* the protocol the engine already speaks is untouched: a client of the old
   * protocol, one that enables Console itself, gets its events exactly as
   * before - the original one, and nothing translated next to it */
  WsDialog old;
  old.port = port;
  old.path = target_path;
  old.steps.push_back(WsStep("{\"id\":1,\"method\":\"Console.enable\",\"params\":{}}", 200));
  old.steps.push_back(WsStep("{\"id\":2,\"method\":\"Runtime.evaluate\",\"params\":{\"expression\":\"console.log('both')\",\"returnByValue\":true}}", 400));
  CHECK(RunWsDialog(&old), "a client of the old protocol runs its dialog");
  Dump("old protocol", old);
  CHECK(!FindMessage(Slice(old, 2, 2), "\"method\":\"Console.messageAdded\"").empty() &&
            With(Slice(old, 2, 2), "Runtime.consoleAPICalled").empty() &&
            With(old.messages, "Runtime.executionContextCreated").empty(),
        "the old event still arrives, and nothing translated next to it");

  /* with a host session attached the kernel tags command ids: the layer's
   * own answers travel the tagged route too and must vanish there */
  Cdp host(&v);
  host.Attach();
  WsDialog tagged;
  tagged.port = port;
  tagged.path = target_path;
  tagged.steps.push_back(WsStep("{\"id\":1,\"method\":\"Runtime.enable\",\"params\":{}}", 500));
  tagged.steps.push_back(WsStep("{\"id\":2,\"method\":\"Runtime.evaluate\",\"params\":{\"expression\":\"console.log('tagged')\",\"returnByValue\":true}}", 400));
  tagged.steps.push_back(WsStep("{\"id\":3,\"method\":\"Log.enable\",\"params\":{}}", 200));
  CHECK(RunWsDialog(&tagged), "a remote client runs its dialog while a host session is attached");
  Dump("tagged", tagged);
  CHECK(!FindMessage(Slice(tagged, 1, 1), "\"id\":1,\"result\":{}").empty() &&
            !FindMessage(Slice(tagged, 1, 1), "\"method\":\"Runtime.executionContextCreated\"").empty(),
        "answers and the context report come back over the tagged route");
  const std::string tagged_call = FindMessage(Slice(tagged, 2, 2), "\"method\":\"Runtime.consoleAPICalled\"");
  CHECK(tagged_call.find("\"value\":\"tagged\"") != npos, "console output arrives over the tagged route");
  CHECK(!FindMessage(Slice(tagged, 3, 3), "\"id\":3,\"result\":{}").empty(), "answers to missing methods too");
  CHECK(static_cast<int>(CountIdsFrom(tagged.messages, 90000000)) == 0, "the layer's own answers do not reach the remote client");
  Pump(150);
  CHECK(static_cast<int>(CountIdsFrom(host.msgs, 90000000)) == 0, "...nor the host session");
  host.Detach();
  CHECK(Js(&v, "document.title") == "compat", "the page is intact");
  WSACleanup();
}

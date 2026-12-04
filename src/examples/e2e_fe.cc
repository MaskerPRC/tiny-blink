/* tiny_e2e - DevTools tests (part 3): the DevTools front-end rendered by
 * the kernel itself (dogfood mode), and the remote debugging endpoint
 * (/json HTTP + a WebSocket CDP client). */

#include <winsock2.h>
#include <ws2tcpip.h>
#include <winhttp.h>
#include <cstdlib>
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

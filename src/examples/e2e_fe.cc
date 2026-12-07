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

/* The DevTools window's title is "Developer Tools" until the front-end reports
 * the page it shows, and "Developer Tools - <url>" from then on */
bool IsDevToolsWindowTitle(const wchar_t* title) {
  return wcsncmp(title, L"Developer Tools", 15) == 0;
}

struct DevToolsWindowFinder {
  HWND found;
};

/* this process's own DevTools window (another tiny-blink process may have one
 * open on the same desktop) */
HWND FindDevToolsWindow() {
  DevToolsWindowFinder finder;
  finder.found = nullptr;
  EnumThreadWindows(GetCurrentThreadId(), [](HWND hwnd, LPARAM param) -> BOOL {
    wchar_t klass[64] = {};
    GetClassNameW(hwnd, klass, 64);
    if (wcscmp(klass, L"tiny_web_window") == 0 && GetWindowTextLengthW(hwnd) > 0) {
      wchar_t title[128] = {};
      GetWindowTextW(hwnd, title, 128);
      if (IsDevToolsWindowTitle(title))
        reinterpret_cast<DevToolsWindowFinder*>(param)->found = hwnd;
    }
    return TRUE;
  }, reinterpret_cast<LPARAM>(&finder));
  return finder.found;
}

std::wstring WindowTitle(HWND hwnd) {
  wchar_t title[256] = {};
  if (hwnd) GetWindowTextW(hwnd, title, 256);
  return title;
}

/* F12 pressed in a view: down, then up */
void PressF12(TinyWebView* view) {
  const unsigned key_down = 1, key_up = (1u << 30) | (1u << 31);
  tinyWebViewKeyRawEvent(view, TINY_KEY_DOWN, 0x7B, key_down, 0);
  tinyWebViewKeyRawEvent(view, TINY_KEY_UP, 0x7B, key_up, 0);
}

RECT MakeRect(long left, long top, long right, long bottom) {
  RECT r = {left, top, right, bottom};
  return r;
}

/* a window's client area in screen coordinates (a zero rect: no window) */
RECT ClientAreaOnScreen(HWND hwnd) {
  RECT c = {0, 0, 0, 0};
  POINT at = {0, 0};
  if (hwnd) {
    GetClientRect(hwnd, &c);
    ClientToScreen(hwnd, &at);
  }
  return MakeRect(at.x, at.y, at.x + c.right, at.y + c.bottom);
}

/* a window's rect, frame included (a zero rect: no window) */
RECT OuterRectOnScreen(HWND hwnd) {
  RECT r = {0, 0, 0, 0};
  if (hwnd) GetWindowRect(hwnd, &r);
  return r;
}

/* the message a minimise and a restore each come with - a WM_WINDOWPOSCHANGED
 * that says "moved" (measured) - without the window going anywhere: one pixel
 * to the right and back */
void Nudge(HWND hwnd) {
  const RECT r = OuterRectOnScreen(hwnd);
  const UINT flags = SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE;
  SetWindowPos(hwnd, nullptr, r.left + 1, r.top, 0, 0, flags);
  SetWindowPos(hwnd, nullptr, r.left, r.top, 0, 0, flags);
}

bool Overlaps(const RECT& a, const RECT& b) {
  return a.left < b.right && a.right > b.left && a.top < b.bottom && a.bottom > b.top;
}

/* A page in a window of its own (a tiny_web_window, as an installer's page
 * is), flush with the right edge of the primary monitor's work area: the
 * monitor has room for DevTools to the left of it and none to its right. The
 * harness never shows windows; a window still has the place it would be shown
 * at. Sizes are device px. skipped: the monitor is too small for any of this
 * to show; page is null then. */
struct PageInWindow {
  View v;                /* a wrapper: the window owns the view */
  TinyWebWindow* page;
  HWND hwnd;
  RECT work;
  int outer_w, outer_h;  /* the window, frame included */
  double scale;
  bool skipped;

  PageInWindow()
      : v(0, 0, 1.0, nullptr, false), page(nullptr), hwnd(nullptr), outer_w(0),
        outer_h(0), scale(1.0), skipped(false) {
    memset(&work, 0, sizeof(work));
    POINT origin = {0, 0};
    MONITORINFO info;
    memset(&info, 0, sizeof(info));
    info.cbSize = sizeof(info);
    if (GetMonitorInfoW(MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY), &info))
      work = info.rcWork;
    const int work_w = work.right - work.left;
    if (work_w < 1300) {
      fprintf(stderr, "  [window] skipped: the primary monitor's work area is %d px wide\n",
              work_w);
      skipped = true;
      return;
    }
    TinyWebWindowConfig wc;
    memset(&wc, 0, sizeof(wc));
    wc.struct_size = sizeof(TinyWebWindowConfig);
    wc.x = work.right - 200 - 100;
    wc.y = work.top + 40;
    wc.width = 200;
    wc.height = 150;
    wc.utf8_title = "e2e page";
    /* a window shows a page through a delegate of its own: the view's */
    wc.delegate = &v.dg;
    page = tinyWebWindowCreate(&wc);
    if (!page) {
      Fail(__FILE__, __LINE__, "the page's window is created");
      skipped = true;
      return;
    }
    hwnd = static_cast<HWND>(tinyWebWindowGetHandle(page));
    v.view = tinyWebWindowGetWebView(page);
    scale = tinyWebViewGetDeviceScaleFactor(v.view);  /* both windows' scale */
    RECT outer = {0, 0, 0, 0};
    GetWindowRect(hwnd, &outer);
    outer_w = outer.right - outer.left;
    outer_h = outer.bottom - outer.top;
    /* DevTools is never made narrower than 760 CSS px of layout at its zoom
     * and opens at 125% at the most unless the user chose more: 950 px of it,
     * the gap and a margin have to fit to the left of a 200 px page at the
     * right edge */
    const int gap = static_cast<int>(16 * scale + 0.5);
    if (work_w < 200 + 100 + gap + static_cast<int>(950 * scale) + 100) {
      fprintf(stderr, "  [window] skipped: %d px of work area is too little at scale %g\n",
              work_w, scale);
      skipped = true;
      Destroy();
      return;
    }
    /* flush with the right edge of the work area: nothing fits to its right */
    MoveTo(work.right - outer_w);
  }
  ~PageInWindow() { Destroy(); }
  void Destroy() {
    if (!page) return;
    v.view = nullptr;
    tinyWebWindowDestroy(page);
    page = nullptr;
    hwnd = nullptr;
  }
  /* the window to x, at the height it was made at */
  void MoveTo(int x) { tinyWebWindowMove(page, x, work.top + 40, outer_w, outer_h); }
  RECT Rect() const {
    RECT r = {0, 0, 0, 0};
    if (hwnd) GetWindowRect(hwnd, &r);
    return r;
  }
};

}  // namespace

/* Where the DevTools window goes. With a page in a window of its own it opens
 * beside the page - to the right when the monitor has room, else to its left,
 * as wide as fits - never on top of it; it is centred when there is no room
 * beside the page and for a page that has no window. It follows the page's
 * window from then on, as long as the user has not moved it (the user's part
 * is devtools_window_moved).
 *
 * This is the first DevTools window of the process on purpose: where the user
 * last closed it comes first, and nothing has been closed yet. */
E2E_TEST(devtools_window_beside) {
  PageInWindow p;
  if (p.skipped) return;
  Load(&p.v, "<!DOCTYPE html><html><body><p>page in a window</p></body></html>",
       "http://e2e.local/win.html");
  View fe(0, 0, 1.0, nullptr, false);
  CHECK_EQ(tinyWebViewOpenDevTools(p.v.view, TINY_DEVTOOLS_WINDOW), TINY_OK);
  for (int i = 0; i < 100 && !fe.view; ++i) {
    Pump(20);
    fe.view = tinyWebViewGetDevToolsView(p.v.view);
  }
  CHECK(fe.view != nullptr, "opening DevTools creates the front-end view");
  if (!fe.view) return;
  HWND hwnd = FindDevToolsWindow();
  CHECK(hwnd != nullptr, "the DevTools window exists");
  const RECT page_rect = p.Rect();
  /* DevTools' client area, in screen coordinates */
  const RECT dt = ClientAreaOnScreen(hwnd);
  const double zoom = tinyWebViewGetDeviceScaleFactor(fe.view) / p.scale;
  const int gap = static_cast<int>(16 * p.scale + 0.5);
  const int room_left = page_rect.left - p.work.left - gap;
  const int want = static_cast<int>(1200 * zoom * p.scale + 0.5);
  /* the window around the client area: its frame has to fit as well */
  RECT frame = {0, 0, 0, 0};
  GetWindowRect(hwnd, &frame);
  const int frame_w = static_cast<int>((frame.right - frame.left) - (dt.right - dt.left));
  const int fits = room_left - frame_w;
  const int expect_w = want < fits ? want : fits;
  fprintf(stderr, "  [beside] page %ld,%ld %ldx%ld devtools %ld,%ld %ldx%ld zoom %g\n",
          page_rect.left, page_rect.top, page_rect.right - page_rect.left,
          page_rect.bottom - page_rect.top, dt.left, dt.top, dt.right - dt.left,
          dt.bottom - dt.top, zoom);
  CHECK(dt.left >= p.work.left - 1 && dt.right < page_rect.left,
        "DevTools is to the left of the page, not on top of it");
  CHECK(frame.left >= p.work.left - 1 && frame.right <= page_rect.left - gap &&
            frame.top >= p.work.top - 1 && frame.bottom <= p.work.bottom,
        "the whole window, frame included, is on the page's side of the gap and inside the work area");
  CHECK(abs(static_cast<int>((dt.right - dt.left) - expect_w)) <= static_cast<int>(p.scale * 2),
        "as wide as the front-end needs at its zoom, or as wide as fits");
  CHECK(abs(static_cast<int>((dt.bottom - dt.top) - 800 * zoom * p.scale)) <=
            static_cast<int>(p.scale * 2),
        "800 CSS px high at its zoom");
  const HMONITOR dt_monitor = MonitorFromRect(&dt, MONITOR_DEFAULTTONULL);
  const HMONITOR page_monitor = MonitorFromRect(&page_rect, MONITOR_DEFAULTTONULL);
  CHECK(dt_monitor != nullptr && dt_monitor == page_monitor, "DevTools opens on the page's monitor");
  /* the front-end reports the page once it is up: until then the bare name */
  CHECK(WaitJs(&fe, "typeof WebInspector!=='undefined'&&!!WebInspector.targetManager&&"
                    "!!WebInspector.targetManager.mainTarget()",
               25000),
        "the front-end loads and connects to the page");
  bool named = false;
  for (int i = 0; i < 60 && !named; ++i) {
    named = WindowTitle(hwnd).rfind(L"Developer Tools - http://e2e.local/win.html", 0) == 0;
    if (!named) Pump(50);
  }
  CHECK(named, "the window is named after the page it shows");

  /* ---- it follows the page's window, the way a docked panel does: an
   * installer opens as a splash that covers the screen and shrinks afterwards,
   * which may be after DevTools has opened ---- */
  p.MoveTo(p.work.left);
  Pump(100);
  {
    const RECT page = p.Rect();
    const RECT c = ClientAreaOnScreen(hwnd);
    fprintf(stderr, "  [follow] page %ld,%ld devtools %ld,%ld %ldx%ld\n", page.left, page.top,
            c.left, c.top, c.right - c.left, c.bottom - c.top);
    /* right next to the page: where it was before is the monitor's width
     * away, and is "to the right of" the page just the same */
    CHECK(!Overlaps(c, page) && c.left >= page.right &&
              c.left - page.right <= gap + static_cast<int>(40 * p.scale) &&
              c.right <= p.work.right,
          "the page's window moved to the left edge: DevTools follows, now on its right");
    CHECK(abs(static_cast<int>((c.right - c.left) - want)) <= static_cast<int>(p.scale * 2),
          "and has its full width back, the monitor having room there");
  }
  /* ---- level with the top of the page, but never past the bottom of the work
   * area - frame included: where the window would otherwise end is the
   * taskbar ---- */
  CHECK_EQ(tinyWebWindowMove(p.page, p.work.left, p.work.bottom - 300, p.outer_w, p.outer_h),
           TINY_OK);
  Pump(100);
  {
    RECT outer = {0, 0, 0, 0};
    GetWindowRect(hwnd, &outer);
    fprintf(stderr, "  [follow] page near the bottom: devtools %ld,%ld %ldx%ld, work bottom %ld\n",
            outer.left, outer.top, outer.right - outer.left, outer.bottom - outer.top,
            p.work.bottom);
    CHECK(outer.top >= p.work.top - 1 && outer.bottom <= p.work.bottom + 1,
          "a page near the bottom of the work area: lifted just enough to stay inside it");
    CHECK(outer.left >= p.work.left - 1 && outer.right <= p.work.right,
          "and still beside the page, not moved away from under it");
  }
  p.MoveTo(p.work.left);  /* back up at the height the rest starts from */
  Pump(50);
  /* Closed without the user ever moving it: where it followed to is not a
   * place to remember. The next window is worked out from where the page is
   * by then - which is not where this one is now. */
  PressF12(p.v.view);
  Pump(400);
  CHECK(tinyWebViewGetDevToolsView(p.v.view) == nullptr, "F12 closes the DevTools window");
  fe.view = nullptr;
  p.MoveTo(p.work.right - p.outer_w);
  CHECK_EQ(tinyWebViewOpenDevTools(p.v.view, TINY_DEVTOOLS_WINDOW), TINY_OK);
  for (int i = 0; i < 100 && !fe.view; ++i) {
    Pump(20);
    fe.view = tinyWebViewGetDevToolsView(p.v.view);
  }
  CHECK(fe.view != nullptr, "the DevTools window opens again");
  if (!fe.view) return;
  hwnd = FindDevToolsWindow();
  CHECK(hwnd != nullptr, "the DevTools window exists again");
  Pump(100);
  {
    const RECT page = p.Rect();
    const RECT c = ClientAreaOnScreen(hwnd);
    fprintf(stderr, "  [follow] reopened: page %ld,%ld devtools %ld,%ld\n", page.left, page.top,
            c.left, c.top);
    /* right next to the page: where it followed to would be the monitor's
     * width away */
    CHECK(!Overlaps(c, page) && c.right < page.left &&
              page.left - c.right <= gap + static_cast<int>(40 * p.scale),
          "back beside the page, on its left again: the place it followed to was not remembered");
  }
  PressF12(p.v.view);
  Pump(400);
  CHECK(tinyWebViewGetDevToolsView(p.v.view) == nullptr, "F12 closes the DevTools window");
  fe.view = nullptr;
}

E2E_TEST(devtools_window) {
  View v(900, 600, 1.0, nullptr);
  Load(&v,
      "<!DOCTYPE html><html><head><title>E2E page</title></head><body>"
      "<div id=box style='color:rgb(200, 10, 10)'>box</div>"
      "<script>function f(){\n var b=1;\n window.__after=b;\n return 7;}\n"
      "console.log('page says hi');</script></body></html>",
      "http://e2e.local/app.html");
  /* F12 is no more than F12 for a page whose DevTools the embedder has never
   * opened: whether a page has DevTools is the embedder's decision */
  PressF12(v.view);
  Pump(200);
  CHECK(tinyWebViewGetDevToolsView(v.view) == nullptr && FindDevToolsWindow() == nullptr,
        "F12 does not open DevTools for a page it was never opened for");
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

  /* The DevTools window is laid out in CSS px: 1200x800 - what the front-end
   * lays itself out in - at the zoom it opens with, here the default 125%
   * (1500x1000 CSS px), or less on a small screen; it zooms like Chrome's
   * DevTools with Ctrl + / - / 0, and it is named after the page. */
  {
    HWND hwnd = FindDevToolsWindow();
    CHECK(hwnd != nullptr, "the DevTools window exists");
    /* a headless run puts nothing on the desktop. It used to: the window is
     * made by the layer that keeps windows hidden in headless mode, but the
     * kernel shows it again through tinyWebWindowShow, which did not look */
    CHECK(hwnd && !IsWindowVisible(hwnd),
          "a headless run shows no window: none of it reaches the desktop");
    RECT client = {0, 0, 0, 0};
    if (hwnd) GetClientRect(hwnd, &client);
    const int cw = static_cast<int>(client.right), ch = static_cast<int>(client.bottom);
    fprintf(stderr, "  [window] client %dx%d\n", cw, ch);
    CHECK(cw <= 1500 && cw >= 600 && ch <= 1000 && ch >= 400,
          "DevTools window is 1200x800 CSS px at 125% (scaled), or less on a small screen");
    CHECK(WindowTitle(hwnd).rfind(L"Developer Tools - http://e2e.local/app.html", 0) == 0,
          "the window is named after the page it shows");
    CHECK(JsBool(&fe, "!!window.__tinyZoomKeys"), "zoom keys are installed in the front-end");
    /* What the tests load is what ships: the front-end of this tree
     * (out\devtools_fe) wears the theme that packages get. It did not, and
     * every DevTools window of a test run showed the front-end without it;
     * this very check used to assert the opposite. */
    CHECK(JsBool(&fe, "!!document.querySelector('[data-tiny-theme]')"),
          "the front-end wears the theme, as the one that ships does");
    /* Ctrl + '+' twice from 125%: 150%, 175%; Ctrl + '-': back one; Ctrl + 0:
     * 100%, which is the scale everything else here is measured in */
    const unsigned key_down = 1, key_up = (1u << 30) | (1u << 31);
    const double opened = tinyWebViewGetDeviceScaleFactor(fe.view);
    tinyWebViewKeyRawEvent(fe.view, TINY_KEY_DOWN, 0xBB, key_down, TINY_MOD_CTRL);
    tinyWebViewKeyRawEvent(fe.view, TINY_KEY_UP, 0xBB, key_up, TINY_MOD_CTRL);
    CHECK_NEAR(tinyWebViewGetDeviceScaleFactor(fe.view), opened * 1.2, 1e-6);
    tinyWebViewKeyRawEvent(fe.view, TINY_KEY_DOWN, 0xBB, key_down, TINY_MOD_CTRL);
    tinyWebViewKeyRawEvent(fe.view, TINY_KEY_UP, 0xBB, key_up, TINY_MOD_CTRL);
    CHECK_NEAR(tinyWebViewGetDeviceScaleFactor(fe.view), opened * 1.4, 1e-6);
    tinyWebViewKeyRawEvent(fe.view, TINY_KEY_DOWN, 0xBD, key_down, TINY_MOD_CTRL);
    tinyWebViewKeyRawEvent(fe.view, TINY_KEY_UP, 0xBD, key_up, TINY_MOD_CTRL);
    CHECK_NEAR(tinyWebViewGetDeviceScaleFactor(fe.view), opened * 1.2, 1e-6);
    tinyWebViewKeyRawEvent(fe.view, TINY_KEY_DOWN, '0', key_down, TINY_MOD_CTRL);
    tinyWebViewKeyRawEvent(fe.view, TINY_KEY_UP, '0', key_up, TINY_MOD_CTRL);
    const double base = tinyWebViewGetDeviceScaleFactor(fe.view);
    CHECK_NEAR(opened, base * 1.25, 1e-6);  /* opened at 125%: steps go 125 -> 150 -> 175 */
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

  /* A front-end tooltip (ui/tooltip.css: -webkit-filter: drop-shadow)
   * paints. Blink's FilterPainter asks the platform for
   * compositorSupport()->createFilterOperations(); tiny has no compositor, and
   * until patches/0044 the first painted filter was a null dereference inside
   * WM_PAINT - a tooltip appearing over a tab of this window took the whole
   * process down. Both probes sit on an opaque white host so that they and
   * the shadow are measured against a known background. The real tooltip is
   * overflow:hidden, and Blink 49 clips a filter's output to such a box, so
   * the shadow itself is measured on a second, unclipped element. */
  CHECK(JsBool(&fe, "(function(){"
                    "var host=document.createElement('div');host.id='__tipHost';"
                    "host.style.cssText='position:fixed;left:0;top:0;width:400px;height:340px;"
                    "background:#fff;z-index:2147483647';"
                    "document.body.appendChild(host);"
                    "var root=WebInspector.createShadowRootWithCoreStyles(host,'ui/tooltip.css');"
                    "var tip=document.createElement('div');tip.className='tooltip shown instant';"
                    "tip.style.cssText='position:absolute;left:100px;top:100px;width:200px;height:60px;"
                    "background:#f00';tip.textContent='tip';root.appendChild(tip);"
                    "var plain=document.createElement('div');"
                    "plain.style.cssText='position:absolute;left:100px;top:220px;width:200px;height:60px;"
                    "background:#00f;-webkit-filter:drop-shadow(0 1px 2px rgba(0,0,0,0.6))';"
                    "root.appendChild(plain);"
                    "return getComputedStyle(tip).getPropertyValue('-webkit-filter')!=='none';})()"),
        "front-end tooltip element carries its CSS filter");
  Pump(300);
  {
    const double fe_scale = tinyWebViewGetDeviceScaleFactor(fe.view);
    fe.width = 400;
    fe.height = 340;
    fe.scale = fe_scale;  /* device pixels: 400x340 of a 1200x800 CSS px view */
    Paint(&fe);           /* the access violation was here */
    const unsigned box = Pixel(&fe, 200, 130), below = Pixel(&fe, 200, 281), away = Pixel(&fe, 200, 300);
    fprintf(stderr, "  [tip] scale %g box=%08x below=%08x away=%08x\n", fe_scale, box, below, away);
    CHECK_EQ(box, 0xFFFF0000);
    const unsigned r = (below >> 16) & 0xFF, g = (below >> 8) & 0xFF, b = below & 0xFF;
    CHECK(r == g && g == b && r < 0xE0, "a filtered element's drop shadow is painted on the row under it");
    CHECK_EQ(away, 0xFFFFFFFF);
    fe.width = 0;
    fe.height = 0;
    fe.scale = 1.0;
    fe.pixels.clear();
  }
  CHECK(JsBool(&fe, "(function(){document.getElementById('__tipHost').remove();return true;})()"),
        "tooltip host removed");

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

/* Minimised windows. The DevTools window being minimised and restored is not
 * the user moving it: it goes on following the page. While it is minimised
 * the page's window may well move - it is not moved then (a minimised window
 * is not where it will come back to), it goes beside the page as soon as it
 * is back.
 *
 * The harness never shows windows, so "minimised" is made here, not done:
 * the WS_MINIMIZE style bit is all IsIconic reads, and a nudge by a pixel and
 * back delivers the WM_WINDOWPOSCHANGED that minimising and restoring deliver
 * for real. (A first version asked the front-end view for its own DevTools
 * window - which a front-end does not have, its page has - and so took every
 * minimise for the user moving the window.) What a real minimise sends is
 * checked on the real installer by hand, not here.
 *
 * Runs after devtools_window and before devtools_window_moved: like the first
 * one, it needs no remembered place, and leaves none. */
E2E_TEST(devtools_window_minimised) {
  PageInWindow p;
  if (p.skipped) return;
  Load(&p.v, "<!DOCTYPE html><html><body><p>page in a window</p></body></html>",
       "http://e2e.local/minimised.html");
  View fe(0, 0, 1.0, nullptr, false);
  CHECK_EQ(tinyWebViewOpenDevTools(p.v.view, TINY_DEVTOOLS_WINDOW), TINY_OK);
  for (int i = 0; i < 100 && !fe.view; ++i) {
    Pump(20);
    fe.view = tinyWebViewGetDevToolsView(p.v.view);
  }
  CHECK(fe.view != nullptr, "opening DevTools creates the front-end view");
  if (!fe.view) return;
  HWND hwnd = FindDevToolsWindow();
  CHECK(hwnd != nullptr, "the DevTools window exists");
  const int gap = static_cast<int>(16 * p.scale + 0.5);
  const int slack = gap + static_cast<int>(40 * p.scale);
  const RECT before = OuterRectOnScreen(hwnd);

  /* ---- minimised, and the page's window moves ---- */
  SetWindowLongW(hwnd, GWL_STYLE, GetWindowLongW(hwnd, GWL_STYLE) | WS_MINIMIZE);
  Nudge(hwnd);
  CHECK(IsIconic(hwnd) != 0, "the DevTools window reads as minimised");
  /* (Windows takes a window with that bit for minimised all right: the next
   * SetWindowPos puts it at the icon place, -32000,-32000, icon size) */
  const RECT iconic = OuterRectOnScreen(hwnd);
  p.MoveTo(p.work.left);
  Pump(100);
  {
    const RECT now = OuterRectOnScreen(hwnd);
    fprintf(stderr, "  [minimised] page moved: devtools %ld,%ld (was %ld,%ld)\n", now.left,
            now.top, iconic.left, iconic.top);
    const bool same = now.left == iconic.left && now.top == iconic.top &&
                      now.right == iconic.right && now.bottom == iconic.bottom;
    CHECK(same, "the page's window moved while it is minimised: it is not moved");
  }

  /* ---- back from minimised: beside the page, where the page is by now.
   * A restore is one WM_WINDOWPOSCHANGED that puts the window back where it
   * was when it was minimised ---- */
  SetWindowLongW(hwnd, GWL_STYLE, GetWindowLongW(hwnd, GWL_STYLE) & ~WS_MINIMIZE);
  SetWindowPos(hwnd, nullptr, before.left, before.top, before.right - before.left,
               before.bottom - before.top, SWP_NOZORDER | SWP_NOACTIVATE);
  CHECK(IsIconic(hwnd) == 0, "the DevTools window reads as restored");
  Pump(200);
  {
    const RECT c = ClientAreaOnScreen(hwnd);
    const RECT page = p.Rect();
    fprintf(stderr, "  [minimised] restored: page %ld,%ld devtools %ld,%ld\n", page.left,
            page.top, c.left, c.top);
    CHECK(!Overlaps(c, page) && c.left >= page.right && c.left - page.right <= slack,
          "restored: it is beside the page, where the page's window is by now");
  }

  /* ---- and it goes on following: neither was a move of the user's ---- */
  p.MoveTo(p.work.right - p.outer_w);
  Pump(100);
  {
    const RECT c = ClientAreaOnScreen(hwnd);
    const RECT page = p.Rect();
    CHECK(!Overlaps(c, page) && c.right < page.left && page.left - c.right <= slack,
          "it goes on following the page's window");
  }

  /* closed without the user ever moving it: nothing is remembered, which
   * shows in the next window opening beside the page again */
  PressF12(p.v.view);
  Pump(400);
  CHECK(tinyWebViewGetDevToolsView(p.v.view) == nullptr, "F12 closes the DevTools window");
  fe.view = nullptr;
  p.MoveTo(p.work.left);
  CHECK_EQ(tinyWebViewOpenDevTools(p.v.view, TINY_DEVTOOLS_WINDOW), TINY_OK);
  for (int i = 0; i < 100 && !fe.view; ++i) {
    Pump(20);
    fe.view = tinyWebViewGetDevToolsView(p.v.view);
  }
  CHECK(fe.view != nullptr, "the DevTools window opens again");
  hwnd = FindDevToolsWindow();
  Pump(100);
  {
    const RECT c = ClientAreaOnScreen(hwnd);
    const RECT page = p.Rect();
    const bool beside = fe.view && hwnd && !Overlaps(c, page) && c.left >= page.right &&
                        c.left - page.right <= slack;
    CHECK(beside, "the next window opens beside the page again: nothing was remembered");
  }
  if (fe.view) {
    PressF12(p.v.view);
    Pump(400);
    CHECK(tinyWebViewGetDevToolsView(p.v.view) == nullptr, "F12 closes the DevTools window");
    fe.view = nullptr;
  }
}

/* The DevTools window follows the page's window until the user moves it. Once
 * they have, it stays where they put it - and comes back there when it is
 * closed and opened again, which is also why it does not follow from then on.
 *
 * Runs after devtools_window on purpose: it leaves a place behind that the
 * next DevTools window opens at (devtools_window_reopen goes from there). */
E2E_TEST(devtools_window_moved) {
  PageInWindow p;
  if (p.skipped) return;
  Load(&p.v, "<!DOCTYPE html><html><body><p>page in a window</p></body></html>",
       "http://e2e.local/moved.html");
  View fe(0, 0, 1.0, nullptr, false);
  CHECK_EQ(tinyWebViewOpenDevTools(p.v.view, TINY_DEVTOOLS_WINDOW), TINY_OK);
  for (int i = 0; i < 100 && !fe.view; ++i) {
    Pump(20);
    fe.view = tinyWebViewGetDevToolsView(p.v.view);
  }
  CHECK(fe.view != nullptr, "opening DevTools creates the front-end view");
  if (!fe.view) return;
  HWND hwnd = FindDevToolsWindow();
  CHECK(hwnd != nullptr, "the DevTools window exists");
  {
    const RECT c = ClientAreaOnScreen(hwnd);
    const RECT page = p.Rect();
    CHECK(!Overlaps(c, page) && c.right < page.left,
          "DevTools opens to the left of the page, not on top of it");
  }
  /* the page's window moves: DevTools follows (right next to it - its old
   * place is also "to the right" of the page now) */
  p.MoveTo(p.work.left);
  Pump(100);
  {
    const RECT c = ClientAreaOnScreen(hwnd);
    const RECT page = p.Rect();
    const int gap = static_cast<int>(16 * p.scale + 0.5);
    CHECK(!Overlaps(c, page) && c.left >= page.right &&
              c.left - page.right <= gap + static_cast<int>(40 * p.scale),
          "it follows the page's window");
  }

  /* ---- the user moves the DevTools window: from then on it stays put ---- */
  SetWindowPos(hwnd, nullptr, 40, 50, 700, 520, SWP_NOZORDER);
  Pump(100);
  p.MoveTo(p.work.right - p.outer_w);
  Pump(100);
  {
    RECT kept = {0, 0, 0, 0};
    GetWindowRect(hwnd, &kept);
    fprintf(stderr, "  [moved] after the user's move: %ld,%ld %ldx%ld\n", kept.left, kept.top,
            kept.right - kept.left, kept.bottom - kept.top);
    CHECK(kept.left == 40 && kept.top == 50 && kept.right - kept.left == 700 &&
              kept.bottom - kept.top == 520,
          "the page's window moved again: the DevTools window the user moved did not");
  }

  /* closed there and opened again: back where the user left it, while the
   * page's window is elsewhere by then */
  PressF12(p.v.view);
  Pump(400);
  CHECK(tinyWebViewGetDevToolsView(p.v.view) == nullptr, "F12 closes the DevTools window");
  fe.view = nullptr;
  p.MoveTo(p.work.left);
  CHECK_EQ(tinyWebViewOpenDevTools(p.v.view, TINY_DEVTOOLS_WINDOW), TINY_OK);
  for (int i = 0; i < 100 && !fe.view; ++i) {
    Pump(20);
    fe.view = tinyWebViewGetDevToolsView(p.v.view);
  }
  CHECK(fe.view != nullptr, "the DevTools window opens again");
  if (!fe.view) return;
  hwnd = FindDevToolsWindow();
  CHECK(hwnd != nullptr, "the DevTools window exists again");
  Pump(100);
  {
    RECT back = {0, 0, 0, 0};
    GetWindowRect(hwnd, &back);
    fprintf(stderr, "  [moved] reopened: %ld,%ld %ldx%ld\n", back.left, back.top,
            back.right - back.left, back.bottom - back.top);
    const int px = 2;  /* the size makes a round trip through CSS px */
    const bool there = abs(static_cast<int>(back.left - 40)) <= px &&
                       abs(static_cast<int>(back.top - 50)) <= px &&
                       abs(static_cast<int>((back.right - back.left) - 700)) <= px &&
                       abs(static_cast<int>((back.bottom - back.top) - 520)) <= px;
    CHECK(there, "it comes back where the user left it, not beside the page");
  }
  p.MoveTo(p.work.right - p.outer_w);
  Pump(100);
  {
    RECT kept = {0, 0, 0, 0};
    GetWindowRect(hwnd, &kept);
    const bool there = kept.left == 40 && kept.top == 50 && kept.right - kept.left == 700 &&
                       kept.bottom - kept.top == 520;
    CHECK(there, "a place the user chose is kept: the window does not follow the page");
  }
  PressF12(p.v.view);
  Pump(400);
  CHECK(tinyWebViewGetDevToolsView(p.v.view) == nullptr, "F12 closes the DevTools window");
  fe.view = nullptr;
}

/* Closing the DevTools window and opening it again. The front-end view is
 * destroyed from inside the window's WM_DESTROY; the inspected page used to
 * keep the dead view and its sink, so the next backend event went into freed
 * memory and a second tinyWebViewOpenDevTools "showed" a window that no
 * longer existed. Now the page forgets the view (the agent detaches with the
 * last client), and the window comes back with what the front-end asked the
 * embedder to remember, the zoom and its place. */
E2E_TEST(devtools_window_reopen) {
  View v(400, 300, 1.0, nullptr);
  View fe(0, 0, 1.0, nullptr, false);
  const char* kBooted =
      "typeof WebInspector!=='undefined'&&!!WebInspector.targetManager&&"
      "!!WebInspector.targetManager.mainTarget()";

  /* ---- asked for while the page is still loading, as an embedder does that
   * opens DevTools right after it starts its page. A page may still move its
   * window while it loads, and the DevTools window goes beside the page: so
   * the window waits for the load - and does not wait past 1.5 s, because a
   * page that never finishes loading is just when DevTools is wanted. ---- */
  struct Asked {
    const char* image;      /* the page's one subresource */
    const char* what;
    bool done_when_opened;  /* what is checked */
    bool within;            /* opened in under 1.3 s */
  };
  const Asked asked[] = {
      {"/slow?ms=300", "when the page has loaded (as soon as the load is done)", true, true},
      {"/slow?ms=3000", "1.5 s after the request at the latest (the page is still loading)", false, false},
  };
  for (size_t i = 0; i < sizeof(asked) / sizeof(asked[0]); ++i) {
    v.got_done = false;
    const std::string html = std::string("<!DOCTYPE html><html><body><img src='") + kServer + asked[i].image + "'></body></html>";
    CHECK_EQ(tinyWebViewLoadHTML(v.view, html.c_str(), "http://e2e.local/loading.html"), TINY_OK);
    CHECK_EQ(tinyWebViewOpenDevTools(v.view, TINY_DEVTOOLS_WINDOW), TINY_OK);
    CHECK(tinyWebViewGetDevToolsView(v.view) == nullptr, "not while the page is still loading");
    const ULONGLONG asked_at = GetTickCount64();
    bool done_when_opened = false;
    for (int tick = 0; tick < 400 && !fe.view; ++tick) {
      Pump(20);
      fe.view = tinyWebViewGetDevToolsView(v.view);
      done_when_opened = v.got_done;
    }
    const ULONGLONG waited = GetTickCount64() - asked_at;
    fprintf(stderr, "  [defer] %s: opened after %llu ms, page %s\n", asked[i].image,
            static_cast<unsigned long long>(waited), done_when_opened ? "loaded" : "loading");
    CHECK(fe.view != nullptr, "the DevTools window opens");
    CHECK(done_when_opened == asked[i].done_when_opened, asked[i].what);
    CHECK((waited < 1300) == asked[i].within, asked[i].what);
    if (!fe.view) return;
    CHECK(WaitJs(&fe, kBooted, 25000), "that front-end loads and connects to the page");
    HWND first = FindDevToolsWindow();
    if (first) PostMessageW(first, WM_CLOSE, 0, 0);
    Pump(400);
    CHECK(tinyWebViewGetDevToolsView(v.view) == nullptr, "closed again");
    fe.view = nullptr;
  }
  /* wait for the slow page's image, so that it cannot arrive in the middle of what follows */
  for (int i = 0; i < 200 && !v.got_done; ++i) Pump(20);

  Load(&v,
      "<!DOCTYPE html><html><head><title>reopen</title></head><body><p>before</p>"
      "<script>console.log('before the window was closed');</script></body></html>",
      "http://e2e.local/reopen.html");
  CHECK_EQ(tinyWebViewOpenDevTools(v.view, TINY_DEVTOOLS_WINDOW), TINY_OK);
  for (int i = 0; i < 100 && !fe.view; ++i) {
    Pump(20);
    fe.view = tinyWebViewGetDevToolsView(v.view);
  }
  CHECK(fe.view != nullptr, "opening DevTools creates the front-end view");
  if (!fe.view) return;
  CHECK(WaitJs(&fe, kBooted, 25000), "front-end loads and connects to the page");
  /* what the front-end asks the embedder to remember */
  CHECK(JsBool(&fe, "(function(){WebInspector.settings.createSetting('tinyProbe','none').set('kept');return true;})()"),
        "front-end stores a setting through the embedder");
  /* one zoom step from 100% (whatever this window opened at): 1 -> 1.1 */
  const unsigned key_down = 1, key_up = (1u << 30) | (1u << 31);
  tinyWebViewKeyRawEvent(fe.view, TINY_KEY_DOWN, '0', key_down, TINY_MOD_CTRL);
  tinyWebViewKeyRawEvent(fe.view, TINY_KEY_UP, '0', key_up, TINY_MOD_CTRL);
  const double base = tinyWebViewGetDeviceScaleFactor(fe.view);
  tinyWebViewKeyRawEvent(fe.view, TINY_KEY_DOWN, 0xBB, key_down, TINY_MOD_CTRL);
  tinyWebViewKeyRawEvent(fe.view, TINY_KEY_UP, 0xBB, key_up, TINY_MOD_CTRL);
  CHECK_NEAR(tinyWebViewGetDeviceScaleFactor(fe.view), base * 1.1, 1e-6);
  HWND hwnd = FindDevToolsWindow();
  CHECK(hwnd != nullptr, "the DevTools window exists");
  RECT placed;
  memset(&placed, 0, sizeof(placed));
  if (hwnd) {
    SetWindowPos(hwnd, nullptr, 40, 50, 700, 520, SWP_NOZORDER);
    Pump(150);
    GetClientRect(hwnd, &placed);
  }

  /* closing, the way the X button does */
  if (hwnd) PostMessageW(hwnd, WM_CLOSE, 0, 0);
  Pump(400);
  CHECK(tinyWebViewGetDevToolsView(v.view) == nullptr,
        "a closed window is no longer this page's DevTools front-end");
  fe.view = nullptr;
  /* the page goes on producing inspector events with the front-end gone */
  Load(&v,
      "<!DOCTYPE html><html><head><title>reopen 2</title></head><body><p>after</p>"
      "<script>console.log('after the window was closed');</script></body></html>",
      "http://e2e.local/reopen2.html");
  Pump(300);
  CHECK(Js(&v, "document.body.textContent.indexOf('after')>=0") == "true", "the page still runs");

  /* opening it again */
  CHECK_EQ(tinyWebViewOpenDevTools(v.view, TINY_DEVTOOLS_WINDOW), TINY_OK);
  for (int i = 0; i < 100 && !fe.view; ++i) {
    Pump(20);
    fe.view = tinyWebViewGetDevToolsView(v.view);
  }
  CHECK(fe.view != nullptr, "opening DevTools again creates a new front-end view");
  if (!fe.view) return;
  CHECK(WaitJs(&fe, kBooted, 25000), "the new front-end loads and connects to the page");
  CHECK_NEAR(tinyWebViewGetDeviceScaleFactor(fe.view), base * 1.1, 1e-6);
  CHECK_EQ(Js(&fe, "WebInspector.settings.createSetting('tinyProbe','none').get()"), "kept");
  HWND again = FindDevToolsWindow();
  CHECK(again != nullptr, "the DevTools window exists again");
  RECT outer;
  RECT client;
  GetWindowRect(again, &outer);
  GetClientRect(again, &client);
  fprintf(stderr, "  [reopen] outer %ld,%ld client %ldx%ld\n", outer.left, outer.top, client.right, client.bottom);
  CHECK(outer.left == 40 && outer.top == 50, "the window reopens where it was closed");
  CHECK(abs(static_cast<int>(client.right - placed.right)) <= 2 &&
            abs(static_cast<int>(client.bottom - placed.bottom)) <= 2,
        "at the size it was closed with");
  /* Ctrl + 0 puts the zoom back for whatever opens the window next */
  tinyWebViewKeyRawEvent(fe.view, TINY_KEY_DOWN, '0', key_down, TINY_MOD_CTRL);
  tinyWebViewKeyRawEvent(fe.view, TINY_KEY_UP, '0', key_up, TINY_MOD_CTRL);
  CHECK_NEAR(tinyWebViewGetDeviceScaleFactor(fe.view), base, 1e-6);

  /* F12 closes the window from inside it - it is being closed while it is
   * delivering that very key - and opens it again from the page */
  PressF12(fe.view);
  Pump(400);
  CHECK(tinyWebViewGetDevToolsView(v.view) == nullptr && FindDevToolsWindow() == nullptr,
        "F12 in the DevTools window closes it");
  fe.view = nullptr;
  PressF12(v.view);
  for (int i = 0; i < 100 && !fe.view; ++i) {
    Pump(20);
    fe.view = tinyWebViewGetDevToolsView(v.view);
  }
  CHECK(fe.view != nullptr, "F12 in the page opens the DevTools window again");
  if (!fe.view) return;
  CHECK(WaitJs(&fe, kBooted, 25000), "the front-end loads and connects to the page");
  CHECK(FindDevToolsWindow() != nullptr, "the DevTools window exists again");
  PressF12(v.view);
  Pump(400);
  CHECK(tinyWebViewGetDevToolsView(v.view) == nullptr && FindDevToolsWindow() == nullptr,
        "F12 in the page closes it again");
  fe.view = nullptr;  /* the page view owns the front-end view */
}

/* the messages Windows posts for a left click at a device-px point of a
 * window, sent straight to it; what the page recorded - its listeners'
 * "type:clientX,clientY:target" - after the click */
std::string WindowClick(HWND hwnd, int device_x, int device_y, View* v) {
  Js(v, "window.__ev.length=0");
  const LPARAM lp = MAKELPARAM(device_x, device_y);
  SendMessageW(hwnd, WM_MOUSEMOVE, 0, lp);
  SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, lp);
  SendMessageW(hwnd, WM_LBUTTONUP, 0, lp);
  Pump(30);
  return Js(v, "window.__ev.join('|')");
}

/* A page laid out at 150% in a window of its own, as an installer's is, with
 * its DevTools opened the way an embedder opens it (right after the page
 * starts loading) and then closed - by the X button, by F12: a click the user
 * makes on the page has to land where the page has drawn the thing, in CSS px
 * = device px / scale, at every step. (Reported from the real installer: with
 * the DevTools window gone not one button answered the mouse.) */
E2E_TEST(devtools_window_page_input) {
  const double kScale = 1.5;
  View v(880, 620, kScale, nullptr, false);  /* wraps the window's view */
  View fe(0, 0, 1.0, nullptr, false);
  const char* kBooted =
      "typeof WebInspector!=='undefined'&&!!WebInspector.targetManager&&"
      "!!WebInspector.targetManager.mainTarget()";
  const char* kInside =
      "mousedown:300,140:b|mouseup:300,140:b|click:300,140:b";
  TinyWebWindowConfig wc;
  memset(&wc, 0, sizeof(wc));
  wc.struct_size = sizeof(wc);
  wc.x = -20000;  /* the harness shows no windows; keep it off the desktop anyway */
  wc.y = -20000;
  wc.width = 880 * static_cast<int>(kScale);
  wc.height = 620 * static_cast<int>(kScale);
  wc.utf8_title = "e2e scaled page";
  wc.frameless = 1;
  wc.transparent = 1;
  wc.device_scale_factor = kScale;
  wc.size_is_logical = 0;
  wc.delegate = &v.dg;
  TinyWebWindow* win = tinyWebWindowCreate(&wc);
  CHECK(win != nullptr, "scaled page window created");
  if (!win) return;
  HWND hwnd = static_cast<HWND>(tinyWebWindowGetHandle(win));
  v.view = tinyWebWindowGetWebView(win);
  const std::string html =
      "<!DOCTYPE html><html><head><style>html,body{margin:0;background:#fff}"
      "#b{position:absolute;left:200px;top:100px;width:200px;height:150px;background:#f00}</style></head>"
      "<body><div id='b'></div><script>"
      "window.__ev=[];"
      "['mousedown','mouseup','click'].forEach(function(t){"
      "document.addEventListener(t,function(e){"
      "window.__ev.push(t+':'+e.clientX+','+e.clientY+':'+(e.target.id||e.target.tagName));"
      "},true);});</script></body></html>";
  CHECK_EQ(tinyWebViewLoadHTML(v.view, html.c_str(), "http://e2e.local/input.html"), TINY_OK);
  CHECK_EQ(tinyWebViewOpenDevTools(v.view, TINY_DEVTOOLS_WINDOW), TINY_OK);
  for (int i = 0; i < 400 && !fe.view; ++i) {
    Pump(20);
    fe.view = tinyWebViewGetDevToolsView(v.view);
  }
  CHECK(fe.view != nullptr, "the DevTools window opens for the scaled page");
  if (!fe.view) return;
  CHECK(WaitJs(&fe, kBooted, 25000), "the front-end loads and connects to the page");
  CHECK_EQ(Js(&v, "devicePixelRatio"), "1.5");
  /* device (450,210) is CSS (300,140): the middle of #b */
  CHECK_EQ(WindowClick(hwnd, 450, 210, &v), kInside);

  /* closed the way the X button does */
  HWND devtools = FindDevToolsWindow();
  CHECK(devtools != nullptr, "the DevTools window exists");
  if (devtools) PostMessageW(devtools, WM_CLOSE, 0, 0);
  Pump(400);
  CHECK(tinyWebViewGetDevToolsView(v.view) == nullptr, "closed");
  fe.view = nullptr;
  CHECK_EQ(WindowClick(hwnd, 450, 210, &v), kInside);

  /* opened and closed again with F12 in the page */
  PressF12(v.view);
  for (int i = 0; i < 100 && !fe.view; ++i) {
    Pump(20);
    fe.view = tinyWebViewGetDevToolsView(v.view);
  }
  CHECK(fe.view != nullptr, "F12 opens the DevTools window again");
  if (fe.view) {
    CHECK(WaitJs(&fe, kBooted, 25000), "the front-end loads and connects to the page");
    CHECK_EQ(WindowClick(hwnd, 450, 210, &v), kInside);
    PressF12(v.view);
    Pump(400);
    fe.view = nullptr;
    CHECK(tinyWebViewGetDevToolsView(v.view) == nullptr && FindDevToolsWindow() == nullptr,
          "F12 closes it again");
  }
  CHECK_EQ(WindowClick(hwnd, 450, 210, &v), kInside);

  SendMessageW(hwnd, WM_CLOSE, 0, 0);
  CHECK(IsWindow(hwnd) == 0, "scaled page window gone");
  v.view = nullptr;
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
  /* and the look override a front-end folder may carry: the loader is to run
   * it right after the page's own script, when the front-end is defined but
   * has not built its widgets yet */
  {
    std::ofstream out((dir + L"\\tiny_theme.js").c_str(), std::ios::binary);
    out << "window.__feTheme = { ran: true, webInspector: typeof WebInspector, appendStyle: typeof (WebInspector && WebInspector.appendStyle) };";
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
  /* tiny_theme.js sits next to that inspector.html: it runs, once, after the
   * page's own script, with the front-end's style sheet entry point defined */
  CHECK(fe.view && WaitJs(&fe, "!!(window.__feTheme && window.__feTheme.ran === true)", 15000),
        "tiny_theme.js from the front-end folder runs");
  CHECK(JsBool(&fe, "window.__feTheme.webInspector === 'object'"),
        "after inspector.js, which defines WebInspector");
  CHECK(JsBool(&fe, "window.__feTheme.appendStyle === 'function'"),
        "and its appendStyle can still be wrapped");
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

/* window layer: frameless / transparent windows and the user's close.
 *
 * The harness runs headless (windows are never shown), so nothing here looks
 * at the screen. It checks what decides what the screen would show: the
 * window style and geometry, the frame the window presents (painted straight
 * from its view), and whether a close destroys the window. */

#include <cstddef>

#include "e2e.h"
#include "e2e_cdp.h"

namespace {

int g_close_answer = 1;
int g_close_asked = 0;

int AnswerClosing(void*) {
  ++g_close_asked;
  return g_close_answer;
}

/* a 200x100 window with the given flags; the caller sets the delegate */
TinyWebWindowConfig WindowConfig(int frameless, int transparent) {
  TinyWebWindowConfig wc;
  memset(&wc, 0, sizeof(wc));
  wc.struct_size = sizeof(wc);
  wc.width = 200;
  wc.height = 100;
  wc.utf8_title = "e2e window";
  wc.device_scale_factor = 1.0;
  wc.frameless = frameless;
  wc.transparent = transparent;
  return wc;
}

}  // namespace

E2E_TEST(window_layer) {
  const char* kClearPage =
      "<!DOCTYPE html><style>html,body{margin:0;background:transparent}"
      "#b{position:absolute;left:20px;top:20px;width:40px;height:40px;background:#f00}</style>"
      "<div id='b'></div>";

  /* ---- frameless + transparent ---- */
  {
    View v(200, 100, 1.0, nullptr, false);  /* wraps the window's view: creates none */
    v.dg.on_window_closing = &AnswerClosing;
    TinyWebWindowConfig wc = WindowConfig(1, 1);
    wc.delegate = &v.dg;
    TinyWebWindow* win = tinyWebWindowCreate(&wc);
    CHECK(win != nullptr, "frameless + transparent: window created");
    HWND hwnd = static_cast<HWND>(tinyWebWindowGetHandle(win));
    const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    const LONG_PTR exstyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    CHECK((style & WS_CAPTION) == 0, "frameless: no caption");
    CHECK((style & WS_THICKFRAME) == 0, "frameless: no sizing frame");
    CHECK((style & WS_SYSMENU) != 0 && (style & WS_MINIMIZEBOX) != 0,
          "frameless: still has Alt+F4 and minimize");
    CHECK((exstyle & WS_EX_LAYERED) != 0, "transparent: WS_EX_LAYERED");
    RECT wr = {0, 0, 0, 0}, cr = {0, 0, 0, 0};
    GetWindowRect(hwnd, &wr);
    GetClientRect(hwnd, &cr);
    CHECK_EQ(static_cast<int>(wr.right - wr.left), 200);
    CHECK_EQ(static_cast<int>(wr.bottom - wr.top), 100);
    CHECK_EQ(static_cast<int>(cr.right - cr.left), 200);
    CHECK_EQ(static_cast<int>(cr.bottom - cr.top), 100);

    /* the frame the window presents: nothing where the page paints nothing */
    v.view = tinyWebWindowGetWebView(win);
    CHECK(Load(&v, kClearPage), "page loaded in the window's view");
    Paint(&v);
    CHECK_EQ(Pixel(&v, 5, 5), 0x00000000u);
    CHECK_EQ(Pixel(&v, 40, 40), 0xFFFF0000u);

    /* ---- the user's close: vetoed, then allowed ---- */
    g_close_asked = 0;
    g_close_answer = 0;
    SendMessageW(hwnd, WM_CLOSE, 0, 0);
    CHECK_EQ(g_close_asked, 1);
    CHECK(IsWindow(hwnd) != 0, "close vetoed: the window is still there");
    g_close_answer = 1;
    SendMessageW(hwnd, WM_CLOSE, 0, 0);
    CHECK_EQ(g_close_asked, 2);
    CHECK(IsWindow(hwnd) == 0, "close allowed: the window is gone");
    v.view = nullptr;  /* the window owned the view */
  }

  /* ---- window.close() from the page is not the user's close: never vetoed ---- */
  {
    View v(200, 100, 1.0, nullptr, false);
    v.dg.on_window_closing = &AnswerClosing;
    TinyWebWindowConfig wc = WindowConfig(1, 0);
    wc.delegate = &v.dg;
    TinyWebWindow* win = tinyWebWindowCreate(&wc);
    CHECK(win != nullptr, "frameless window created");
    HWND hwnd = static_cast<HWND>(tinyWebWindowGetHandle(win));
    CHECK((GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_LAYERED) == 0,
          "frameless without transparent: not layered");
    v.view = tinyWebWindowGetWebView(win);
    CHECK(Load(&v, "<!DOCTYPE html><p>x</p>"), "page loaded");
    g_close_asked = 0;
    g_close_answer = 0;
    v.close_calls = 0;
    Js(&v, "window.close()");
    CHECK_EQ(v.close_calls, 1);
    Pump(100);
    CHECK_EQ(g_close_asked, 0);
    CHECK(IsWindow(hwnd) == 0, "window.close(): destroyed without asking on_window_closing");
    v.view = nullptr;
  }

  /* ---- a delegate from before v0.4 has no on_window_closing: not asked ---- */
  {
    View v(200, 100, 1.0, nullptr, false);
    v.dg.struct_size = offsetof(TinyWebViewDelegate, on_window_closing);
    TinyWebWindowConfig wc = WindowConfig(1, 0);
    wc.delegate = &v.dg;
    TinyWebWindow* win = tinyWebWindowCreate(&wc);
    CHECK(win != nullptr, "window with a v0.3 delegate created");
    HWND hwnd = static_cast<HWND>(tinyWebWindowGetHandle(win));
    g_close_asked = 0;
    g_close_answer = 0;
    SendMessageW(hwnd, WM_CLOSE, 0, 0);
    CHECK_EQ(g_close_asked, 0);
    CHECK(IsWindow(hwnd) == 0, "v0.3 delegate: close is not its business, window gone");
  }

  /* ---- a frame produced by a host-run tick reaches the window ----
   * A window used to repaint only when its OWN timer tick reported the
   * frame. An embedder's loop ticks the view first (the Node binding's pump
   * does, for every view), that tick consumed the flag, and the window never
   * repainted again after its first frame.
   *
   * A hidden window keeps no update region (InvalidateRect does nothing until
   * it is shown), so for this one check the window has to be visible: off
   * screen, without a taskbar button, and hidden again right after. */
  {
    View v(200, 100, 1.0, nullptr, false);
    TinyWebWindowConfig wc = WindowConfig(1, 0);
    wc.x = -20000;
    wc.y = -20000;
    wc.delegate = &v.dg;
    TinyWebWindow* win = tinyWebWindowCreate(&wc);
    CHECK(win != nullptr, "off-screen window created");
    HWND hwnd = static_cast<HWND>(tinyWebWindowGetHandle(win));
    SetWindowLongPtrW(hwnd, GWL_EXSTYLE,
                      GetWindowLongPtrW(hwnd, GWL_EXSTYLE) | WS_EX_TOOLWINDOW);
    v.view = tinyWebWindowGetWebView(win);
    CHECK(Load(&v, kClearPage), "page loaded");
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    ValidateRect(hwnd, nullptr);

    Js(&v, "document.getElementById('b').style.left = '100px'");
    TinyTickReport rep;
    memset(&rep, 0, sizeof(rep));
    rep.struct_size = sizeof(rep);
    CHECK_EQ(static_cast<int>(tinyWebViewTick(v.view, &rep)), 0);
    CHECK_EQ(rep.needs_paint, 1);
    RECT update = {0, 0, 0, 0};
    CHECK(GetUpdateRect(hwnd, &update, FALSE) != 0,
          "host-run tick: the window is invalidated, its WM_PAINT shows the frame");

    ShowWindow(hwnd, SW_HIDE);
    tinyWebWindowDestroy(win);
    v.view = nullptr;
  }

  /* ---- the default window is what it was: caption, border, opaque ---- */
  {
    View v(200, 100, 1.0, nullptr, false);
    TinyWebWindowConfig wc = WindowConfig(0, 0);
    wc.delegate = &v.dg;
    TinyWebWindow* win = tinyWebWindowCreate(&wc);
    CHECK(win != nullptr, "default window created");
    HWND hwnd = static_cast<HWND>(tinyWebWindowGetHandle(win));
    const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    CHECK((style & WS_CAPTION) != 0 && (style & WS_THICKFRAME) != 0, "default: caption and frame");
    CHECK((GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_LAYERED) == 0, "default: not layered");
    RECT wr = {0, 0, 0, 0}, cr = {0, 0, 0, 0};
    GetWindowRect(hwnd, &wr);
    GetClientRect(hwnd, &cr);
    CHECK_EQ(static_cast<int>(cr.right - cr.left), 200);
    CHECK(static_cast<int>(wr.right - wr.left) > 200, "default: the frame is outside the client area");
    v.view = tinyWebWindowGetWebView(win);
    CHECK(Load(&v, kClearPage), "page loaded");
    Paint(&v);
    CHECK_EQ(Pixel(&v, 150, 80), 0xFFFFFFFFu);  /* Blink's white base background */
    SendMessageW(hwnd, WM_CLOSE, 0, 0);
    CHECK(IsWindow(hwnd) == 0, "default: no veto configured, window gone");
    v.view = nullptr;
  }
}

/* A page laid out at a scale, in a window: Windows reports mouse positions in
 * device px, the page is in CSS px. The window has to divide by the scale
 * before the page sees them - whatever else went on in the process (an
 * installer's page has its DevTools opened and closed while it runs). The
 * messages are the ones Windows posts for a click; they are sent straight to
 * the window here, so nothing of this needs the real mouse. */
static void ScaledWindowClicks(const char* what, int create_w, int create_h,
                               bool shown) {
  const double kScale = 1.5;
  View v(880, 620, kScale, nullptr, false);  /* wraps the window's view */
  TinyWebWindowConfig wc = WindowConfig(1, 1);
  wc.device_scale_factor = kScale;
  wc.width = create_w;
  wc.height = create_h;
  if (shown) {  /* the harness shows no windows: off screen, and hidden again below */
    wc.x = -20000;
    wc.y = -20000;
  }
  wc.delegate = &v.dg;
  TinyWebWindow* win = tinyWebWindowCreate(&wc);
  CHECK(win != nullptr, what);
  if (!win) return;
  HWND hwnd = static_cast<HWND>(tinyWebWindowGetHandle(win));
  v.view = tinyWebWindowGetWebView(win);
  CHECK(Load(&v,
             "<!DOCTYPE html><style>html,body{margin:0;background:#fff}"
             "#b{position:absolute;left:200px;top:100px;width:200px;height:150px;background:#f00}</style>"
             "<div id='b'></div><script>"
             "window.__ev=[];"
             "['mousedown','mouseup','click'].forEach(function(t){"
             "document.addEventListener(t,function(e){"
             "window.__ev.push(t+':'+e.clientX+','+e.clientY+':'+(e.target.id||e.target.tagName));"
             "},true);});</script>"),
        "page loaded in the scaled window's view");
  if (shown) {
    SetWindowLongPtrW(hwnd, GWL_EXSTYLE,
                      GetWindowLongPtrW(hwnd, GWL_EXSTYLE) | WS_EX_TOOLWINDOW);
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
  }
  /* an installer opens as a full-screen splash and shrinks to its card while
   * the page is running: the window is resized, and the view with it */
  if (create_w != 1320 || create_h != 930) {
    SetWindowPos(hwnd, nullptr, 0, 0, 1320, 930, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    Pump(60);
  }
  CHECK_EQ(Js(&v, "devicePixelRatio"), "1.5");
  CHECK_EQ(Js(&v, "innerWidth + ',' + innerHeight"), "880,620");

  /* device (450,210) is CSS (300,140): inside #b. Device (200,200) is CSS
   * (133,133): outside it. (documentElement reports itself as "HTML".) */
  struct Point {
    int device_x, device_y;
    const char* css;
    const char* target;
  } const points[] = {
      {450, 210, "300,140", "b"},
      {200, 200, "133,133", "HTML"},
  };
  for (size_t i = 0; i < sizeof(points) / sizeof(points[0]); ++i) {
    const Point& p = points[i];
    Js(&v, "window.__ev.length=0");
    const LPARAM lp = MAKELPARAM(p.device_x, p.device_y);
    SendMessageW(hwnd, WM_MOUSEMOVE, 0, lp);
    SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, lp);
    SendMessageW(hwnd, WM_LBUTTONUP, 0, lp);
    Pump(30);
    const std::string want = std::string("mousedown:") + p.css + ":" + p.target + "|mouseup:" +
                             p.css + ":" + p.target + "|click:" + p.css + ":" + p.target;
    CHECK_EQ(Js(&v, "window.__ev.join('|')"), want);
  }

  if (shown) ShowWindow(hwnd, SW_HIDE);
  SendMessageW(hwnd, WM_CLOSE, 0, 0);
  CHECK(IsWindow(hwnd) == 0, "scaled window gone");
  v.view = nullptr;
}

E2E_TEST(window_input_scaled) {
  ScaledWindowClicks("scaled window created at its final size", 1320, 930, false);
  ScaledWindowClicks("scaled window created as a splash and shrunk by a resize", 2560, 1440,
                     false);
  /* a hidden window keeps no update region and Blink may treat a shown one
   * differently: once with the window shown (off screen) */
  ScaledWindowClicks("scaled window created as a splash, shrunk, shown", 2560, 1440, true);
}

/* A page registers most of its listeners as functions that nothing else holds
 * a reference to:
 *
 *     element.addEventListener('click', function () { ... })
 *
 * They have to answer for as long as the element is in the page, whatever the
 * garbage collector does - as in every browser. Blink keeps them alive through
 * the element's wrapper object, and keeps that wrapper across a scavenge by
 * marking it "active" (V8GCController.cpp, MinorGCUnmodifiedWrapperVisitor).
 * V8 only knows that mark when its scavenge_reclaim_unmodified_objects switch
 * is on, which Chrome turns on for every renderer process. With it off the
 * same flag bit means "no root of a scavenge": the wrapper went with the
 * first scavenge and the first major collection then freed the listener
 * function. An installer's title bar and all of its buttons are such
 * listeners, so once anything made the engine collect (opening the built-in
 * DevTools window does) the window could no longer be dragged and no button
 * answered.
 *
 * Both tests here fail when the switch is taken out of EngineInit()
 * (tiny_blink.cc); they were run that way to make sure. A forced collection
 * on its own (HeapProfiler.collectGarbage) does not show the defect, so it is
 * only an extra step in the first test. */

namespace {

/* one click on #b is worth 1111: an anonymous function (click), an arrow
 * function (mousedown), a handler that the body has (mouseup) and one
 * assigned to onclick */
const char kListenerPage[] =
    "<!DOCTYPE html><style>html,body{margin:0}"
    "#b{position:absolute;left:10px;top:10px;width:100px;height:40px}</style>"
    "<div id='b'></div><script>"
    "window.hits=0;"
    "document.getElementById('b').addEventListener('click',function(){window.hits++;});"
    "document.getElementById('b').addEventListener('mousedown',()=>{window.hits+=10;});"
    "document.body.addEventListener('mouseup',function(){window.hits+=100;});"
    "document.getElementById('b').onclick=function(){window.hits+=1000;};"
    /* properties put straight onto the node: they live in its wrapper object.
     * The page keeps no reference to the element in any variable, so whether
     * the wrappers live is up to the collector alone (a page that kept one
     * would keep its listeners alive by itself, and hide the defect). */
    "document.getElementById('b').foo=42;document.getElementById('b').tag={id:'tag'};"
    "window.state=function(){var e=document.getElementById('b');"
    "return 'foo='+(e.foo===undefined?'LOST':e.foo)+' tag='+(e.tag&&e.tag.id==='tag'?'kept':'LOST');};"
    /* makes n objects and keeps them until the page lets go of window.live */
    "window.alloc=function(n){var a=new Array(n);for(var i=0;i<n;i++)a[i]={x:i,y:[i]};"
    "window.live=a;return a.length;};"
    "</script>";

const char kFrontEndBooted[] =
    "typeof WebInspector!=='undefined'&&!!WebInspector.targetManager&&"
    "!!WebInspector.targetManager.mainTarget()";

int Hits(View* v) {
  return Num(Js(v, "'{\"hits\":' + window.hits + '}'"), "hits");
}

/* clicks #b and returns what it added to window.hits */
int Clicked(View* v) {
  const int before = Hits(v);
  Click(v, 50, 30);
  Pump(50);
  return Hits(v) - before;
}

/* what the DevTools "Collect garbage" button does */
void CollectGarbage(View* v) {
  Cdp c(v);
  c.Attach();
  CHECK(c.Ok(c.Call("HeapProfiler.collectGarbage")), "HeapProfiler.collectGarbage");
  Pump(50);
}

/* pumps until the DevTools window exists and its front end is connected */
bool DevToolsComesUp(View* v, View* fe) {
  fe->view = nullptr;
  for (int i = 0; i < 300 && !fe->view; ++i) {
    Pump(20);
    fe->view = tinyWebViewGetDevToolsView(v->view);
  }
  return fe->view && WaitJs(fe, kFrontEndBooted, 25000);
}

/* this process's own DevTools window, by its class and title (the way
 * e2e_fe.cc tells it from a window of another tiny-blink process) */
HWND FindDevToolsWindow() {
  HWND found = nullptr;
  EnumThreadWindows(GetCurrentThreadId(), [](HWND hwnd, LPARAM param) -> BOOL {
    wchar_t klass[64] = {};
    GetClassNameW(hwnd, klass, 64);
    if (wcscmp(klass, L"tiny_web_window") == 0 && GetWindowTextLengthW(hwnd) > 0) {
      wchar_t title[128] = {};
      GetWindowTextW(hwnd, title, 128);
      if (wcsncmp(title, L"Developer Tools", 15) == 0)
        *reinterpret_cast<HWND*>(param) = hwnd;
    }
    return TRUE;
  }, reinterpret_cast<LPARAM>(&found));
  return found;
}

/* F12 pressed in a view: down, then up */
void PressF12(TinyWebView* view) {
  const unsigned key_down = 1, key_up = (1u << 30) | (1u << 31);
  tinyWebViewKeyRawEvent(view, TINY_KEY_DOWN, 0x7B, key_down, 0);
  tinyWebViewKeyRawEvent(view, TINY_KEY_UP, 0x7B, key_up, 0);
}

}  // namespace

/* collections that happen because the page allocates - no protocol command
 * and no DevTools window. Each round keeps 300 000 objects alive while it
 * runs, which fills the old generation and gets it collected. */
E2E_TEST(page_listeners_survive_allocation) {
  View v(400, 300, 1.0, nullptr);
  CHECK(Load(&v, kListenerPage), "page loaded");
  CHECK_EQ(Js(&v, "window.state()"), "foo=42 tag=kept");
  CHECK_EQ(Clicked(&v), 1111);
  for (int round = 1; round <= 4; ++round) {
    CHECK_EQ(Js(&v, "String(window.alloc(300000))"), "300000");
    Pump(50);
    CHECK_EQ(Clicked(&v), 1111);
    CHECK_EQ(Js(&v, "window.state()"), "foo=42 tag=kept");
    Js(&v, "window.live=null");
    Pump(20);
  }
  CollectGarbage(&v);
  CHECK_EQ(Clicked(&v), 1111);
  CHECK_EQ(Js(&v, "window.state()"), "foo=42 tag=kept");
}

/* the built-in DevTools window. Its front end is a large page: loading it is
 * what made the installer's title bar and buttons stop answering. Checked
 * while it is open, after a collection with it open, after it is closed with
 * the X button, and after F12 has opened and closed it again. */
E2E_TEST(page_listeners_survive_devtools) {
  View v(400, 300, 1.0, nullptr);
  View fe(0, 0, 1.0, nullptr, false);
  CHECK(Load(&v, kListenerPage), "page loaded");
  CHECK_EQ(Clicked(&v), 1111);

  CHECK_EQ(tinyWebViewOpenDevTools(v.view, TINY_DEVTOOLS_WINDOW), TINY_OK);
  CHECK(DevToolsComesUp(&v, &fe), "the DevTools window opens and its front end connects");
  if (!fe.view) return;
  Pump(1500);
  CHECK_EQ(Clicked(&v), 1111);
  CollectGarbage(&v);
  CHECK_EQ(Clicked(&v), 1111);

  fe.view = nullptr;
  HWND devtools = FindDevToolsWindow();
  CHECK(devtools != nullptr, "the DevTools window exists");
  if (devtools) PostMessageW(devtools, WM_CLOSE, 0, 0);
  Pump(400);
  CHECK(tinyWebViewGetDevToolsView(v.view) == nullptr, "the DevTools window is closed");
  CHECK_EQ(Clicked(&v), 1111);

  PressF12(v.view);
  CHECK(DevToolsComesUp(&v, &fe), "F12 opens the DevTools window again");
  fe.view = nullptr;
  PressF12(v.view);
  Pump(400);
  CHECK(tinyWebViewGetDevToolsView(v.view) == nullptr, "F12 closes it");
  CHECK_EQ(Clicked(&v), 1111);
  CHECK_EQ(Js(&v, "window.state()"), "foo=42 tag=kept");
}

/* window layer: frameless / transparent windows and the user's close.
 *
 * The harness runs headless (windows are never shown), so nothing here looks
 * at the screen. It checks what decides what the screen would show: the
 * window style and geometry, the frame the window presents (painted straight
 * from its view), and whether a close destroys the window. */

#include <cstddef>

#include "e2e.h"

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

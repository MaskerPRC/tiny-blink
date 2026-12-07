/* tiny window layer (Win32 convenience over the offscreen core).
 *
 * One window class, a registry, and the translation between Win32 messages
 * and the kernel's input API (keyboard, mouse, wheel, IME). Rendering is a
 * back buffer the kernel paints into (device pixels) and WM_PAINT blits 1:1.
 *
 * Every window owns its view delegate: it forwards the callbacks to the
 * host's delegate and does the window's own bookkeeping (title bar, cursor,
 * tooltip, IME caret position). The native UI lives in tiny_window_ui.cc. */

#include "tiny_window.h"
#include "tiny_internal.h"

#include <windowsx.h>
#include <imm.h>
#include <vector>

namespace tiny {
namespace internal {

/* ---- live window registry (single-threaded by contract) ---- */
typedef std::vector<TinyWebWindow*> WindowList;
WindowList& Windows() {
  static WindowList* w = new WindowList();
  return *w;
}

static const wchar_t* kClassName = L"tiny_web_window";
static const UINT kTickTimerId = 1;
static const UINT kTickMs = 15;  /* ~60fps pump ceiling */
static const int kCursorTypeNone = 37;  /* blink::WebCursorInfo::TypeNone */
/* the page called window.close() and the host did not stop it: destroyed
 * without asking on_window_closing, which is for the user's X */
static const UINT kMsgPageClose = WM_APP + 1;

std::wstring Utf8ToWide(const char* s) {
  if (!s || !*s) return std::wstring();
  int len = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
  std::wstring out(len > 0 ? static_cast<size_t>(len - 1) : 0, L'\0');
  if (len > 1) MultiByteToWideChar(CP_UTF8, 0, s, -1, &out[0], len);
  return out;
}

std::string WideToUtf8(const std::wstring& s) {
  if (s.empty()) return std::string();
  int len = WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0,
                                nullptr, nullptr);
  std::string out(static_cast<size_t>(len), '\0');
  WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), &out[0], len, nullptr,
                      nullptr);
  return out;
}

TinyWebWindow* WindowFromHwnd(HWND hwnd) {
  if (!hwnd) return nullptr;
  return reinterpret_cast<TinyWebWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
}

/* The window that shows a view made by tinyWebWindowCreate, null for a view
 * the host embedded itself (tiny_blink.cc asks where to put a DevTools window
 * relative to the page it inspects). A view knows neither its public handle
 * nor its window; what it keeps is its delegate, and a window gives its view
 * a delegate struct of its own - so that is what identifies it. */
TinyWebWindow* WindowOfView(const TinyWebViewDelegate* delegate) {
  if (!delegate) return nullptr;
  WindowList& windows = Windows();
  for (size_t i = 0; i < windows.size(); ++i)
    if (&windows[i]->window_delegate == delegate) return windows[i];
  return nullptr;
}

/* is the callback present in this delegate version and set? (size first: a
 * delegate that predates the field does not have those bytes to read) */
static bool Has(const TinyWebViewDelegate* d, size_t offset) {
  return d && d->struct_size >= offset + sizeof(void*);
}
#define HAS(field) (win->user_delegate && \
                   Has(win->user_delegate, offsetof(TinyWebViewDelegate, field)) && \
                   win->user_delegate->field)
#define FORWARD(field, ...) \
  do { \
    if (HAS(field)) win->user_delegate->field(win->user_delegate->user, __VA_ARGS__); \
  } while (0)

/* ------------------------------------------------------- view delegate */

static void WdLoadingState(void* user, int state, int progress) {
  TinyWebWindow* win = static_cast<TinyWebWindow*>(user);
  FORWARD(on_loading_state, state, progress);
}
static void WdTitle(void* user, const char* title) {
  TinyWebWindow* win = static_cast<TinyWebWindow*>(user);
  if (title) {
    win->title = Utf8ToWide(title);
    if (win->hwnd) SetWindowTextW(win->hwnd, win->title.c_str());
  }
  FORWARD(on_title, title);
}
static void WdUrl(void* user, const char* url) {
  TinyWebWindow* win = static_cast<TinyWebWindow*>(user);
  FORWARD(on_url, url);
}
static void WdCursor(void* user, int cursor_id) {
  TinyWebWindow* win = static_cast<TinyWebWindow*>(user);
  win->cursor_type = cursor_id;
  /* apply at once: Blink reports cursor changes from inside the mouse
   * handler and WM_SETCURSOR only comes on the next mouse move */
  POINT pt;
  if (win->hwnd && GetCursorPos(&pt) && ScreenToClient(win->hwnd, &pt)) {
    RECT rc;
    GetClientRect(win->hwnd, &rc);
    if (PtInRect(&rc, pt)) SetCursor(CursorFor(cursor_id));
  }
  FORWARD(on_cursor, cursor_id);
}
static void WdConsole(void* user, int level, const char* msg, const char* source,
                      int line) {
  TinyWebWindow* win = static_cast<TinyWebWindow*>(user);
  FORWARD(on_console, level, msg, source, line);
}
static void WdDestroying(void* user) {
  TinyWebWindow* win = static_cast<TinyWebWindow*>(user);
  FORWARD(on_destroying);
}
static void WdTooltip(void* user, const char* text) {
  TinyWebWindow* win = static_cast<TinyWebWindow*>(user);
  ShowTooltip(win, text);
  FORWARD(on_tooltip, text);
}
static int WdContextMenu(void* user, const TinyContextMenu* menu) {
  TinyWebWindow* win = static_cast<TinyWebWindow*>(user);
  if (HAS(on_context_menu) &&
      win->user_delegate->on_context_menu(win->user_delegate->user, menu))
    return 1;
  const int action = NativeContextMenu(win, menu);
  if (action) tinyWebViewContextMenuAction(win->view, action);
  return 1;
}
static int WdAlert(void* user, const char* message) {
  TinyWebWindow* win = static_cast<TinyWebWindow*>(user);
  if (HAS(on_alert) && win->user_delegate->on_alert(win->user_delegate->user, message))
    return 1;
  NativeAlert(win, message);
  return 1;
}
static int WdConfirm(void* user, const char* message, int* result) {
  TinyWebWindow* win = static_cast<TinyWebWindow*>(user);
  if (HAS(on_confirm) &&
      win->user_delegate->on_confirm(win->user_delegate->user, message, result))
    return 1;
  *result = NativeConfirm(win, message);
  return 1;
}
static int WdPrompt(void* user, const char* message, const char* def,
                    char** out_value) {
  TinyWebWindow* win = static_cast<TinyWebWindow*>(user);
  if (HAS(on_prompt) &&
      win->user_delegate->on_prompt(win->user_delegate->user, message, def, out_value))
    return 1;
  return NativePrompt(win, message, def, out_value) ? 1 : 0;
}
static int WdFileChooser(void* user, int multiple, const char* accept,
                         char** out_paths, int* out_count) {
  TinyWebWindow* win = static_cast<TinyWebWindow*>(user);
  if (HAS(on_file_chooser) &&
      win->user_delegate->on_file_chooser(win->user_delegate->user, multiple,
                                          accept, out_paths, out_count))
    return 1;
  return NativeFileChooser(win, multiple, accept, out_paths, out_count);
}
static TinyWebView* WdCreateView(void* user, int width, int height) {
  TinyWebWindow* win = static_cast<TinyWebWindow*>(user);
  if (HAS(on_create_view))
    return win->user_delegate->on_create_view(win->user_delegate->user, width, height);
  return nullptr;  /* window.open is denied unless the host supplies a view */
}
static void WdLoadError(void* user, const char* url, int provisional, int code,
                        const char* description) {
  TinyWebWindow* win = static_cast<TinyWebWindow*>(user);
  FORWARD(on_load_error, url, provisional, code, description);
}
static void WdClose(void* user) {
  TinyWebWindow* win = static_cast<TinyWebWindow*>(user);
  FORWARD(on_close);
  if (win->hwnd) PostMessageW(win->hwnd, kMsgPageClose, 0, 0);
}
static void WdImeCaret(void* user, int x, int y, int height) {
  TinyWebWindow* win = static_cast<TinyWebWindow*>(user);
  win->ime_caret.x = x;
  win->ime_caret.y = y + (height > 0 ? height : 0);
  FORWARD(on_ime_caret, x, y, height);
}

static void InstallWindowDelegate(TinyWebWindow* win) {
  TinyWebViewDelegate& d = win->window_delegate;
  memset(&d, 0, sizeof(d));
  d.struct_size = sizeof(d);
  d.user = win;
  d.on_loading_state = &WdLoadingState;
  d.on_title = &WdTitle;
  d.on_url = &WdUrl;
  d.on_cursor = &WdCursor;
  d.on_console = &WdConsole;
  d.on_destroying = &WdDestroying;
  d.on_tooltip = &WdTooltip;
  d.on_context_menu = &WdContextMenu;
  d.on_alert = &WdAlert;
  d.on_confirm = &WdConfirm;
  d.on_prompt = &WdPrompt;
  d.on_file_chooser = &WdFileChooser;
  d.on_create_view = &WdCreateView;
  d.on_load_error = &WdLoadError;
  d.on_ime_caret = &WdImeCaret;
  d.on_close = &WdClose;
}

/* ------------------------------------------------------------- input */

/* keyboard + mouse-button modifier bits in blink::WebInputEvent::Modifiers
 * numbering (content: ui::GetModifiersFromKeyState) */
static unsigned KeyModifiersNow() {
  unsigned m = 0;
  if (GetKeyState(VK_SHIFT) & 0x8000) m |= TINY_MOD_SHIFT;
  if (GetKeyState(VK_CONTROL) & 0x8000) m |= TINY_MOD_CTRL;
  if (GetKeyState(VK_MENU) & 0x8000) m |= TINY_MOD_ALT;
  if ((GetKeyState(VK_LWIN) & 0x8000) || (GetKeyState(VK_RWIN) & 0x8000))
    m |= TINY_MOD_META;
  if (GetKeyState(VK_CAPITAL) & 1) m |= TINY_MOD_CAPSLOCK;
  if (GetKeyState(VK_NUMLOCK) & 1) m |= TINY_MOD_NUMLOCK;
  if (GetKeyState(VK_LBUTTON) & 0x8000) m |= TINY_MOD_LEFT_BTN;
  if (GetKeyState(VK_MBUTTON) & 0x8000) m |= TINY_MOD_MIDDLE_BTN;
  if (GetKeyState(VK_RBUTTON) & 0x8000) m |= TINY_MOD_RIGHT_BTN;
  return m;
}

static std::wstring ImeString(HIMC imc, DWORD index) {
  const LONG bytes = ImmGetCompositionStringW(imc, index, nullptr, 0);
  if (bytes <= 0) return std::wstring();
  std::vector<wchar_t> buf(static_cast<size_t>(bytes) / sizeof(wchar_t) + 1, L'\0');
  ImmGetCompositionStringW(imc, index, &buf[0], bytes);
  size_t len = 0;
  while (len < buf.size() && buf[len]) ++len;
  return std::wstring(&buf[0], len);
}

static void BlitFrame(TinyWebWindow* win, HDC hdc);
static void PresentLayered(TinyWebWindow* win);
static void ReleaseBackBuffer(TinyWebWindow* win);
static void CloseView(TinyWebWindow* win);

static void Mouse(TinyWebWindow* win, int type, LPARAM lp, int button) {
  tinyWebViewMouseEvent(win->view, type, GET_X_LPARAM(lp), GET_Y_LPARAM(lp), button,
                        KeyModifiersNow());
}

/* the host's answer to a user-initiated close; "yes" when it has no say */
static bool UserAllowsClose(TinyWebWindow* win) {
  if (!HAS(on_window_closing)) return true;
  return win->user_delegate->on_window_closing(win->user_delegate->user) != 0;
}

/* told by WndProc each time a window moved, was resized, was minimised or was
 * restored (not for a z-order change alone): tiny_blink.cc keeps the DevTools
 * window beside the page */
static void (*g_window_moved)(TinyWebView* view) = nullptr;

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  TinyWebWindow* win = WindowFromHwnd(hwnd);
  switch (msg) {
    case WM_NCCREATE: {
      CREATESTRUCTW* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
      TinyWebWindow* created = static_cast<TinyWebWindow*>(cs->lpCreateParams);
      created->hwnd = hwnd;
      SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(created));
      return DefWindowProcW(hwnd, msg, wp, lp);
    }
    case WM_NCDESTROY:
      SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
      if (win) win->hwnd = nullptr;
      return 0;
    case WM_CLOSE: {
      /* the user's X / Alt+F4 / taskbar close: the host may veto, and may
       * even destroy the window from inside the callback */
      TinyWebWindow* asking = win;
      if (asking && !UserAllowsClose(asking)) return 0;
      if (!WindowFromHwnd(hwnd)) return 0;  /* destroyed by the callback */
      DestroyWindow(hwnd);
      return 0;
    }
    case kMsgPageClose:
      /* window.close() from the page: on_close has already gone to the host */
      DestroyWindow(hwnd);
      return 0;
    case WM_DESTROY:
      if (win) {
        /* a window whose view never came up must not end the host's loop */
        const bool was_live = win->view != nullptr;
        win->closed = true;
        CloseView(win);
        ReleaseBackBuffer(win);
        if (was_live && Windows().empty()) PostQuitMessage(0);
      }
      return 0;
    case WM_WINDOWPOSCHANGED: {
      /* the default procedure sends WM_MOVE / WM_SIZE (the view follows a
         resize there); only then is the window where it ends up. Minimising
         and restoring come through here as a move too (measured: SWP_NOMOVE
         and SWP_NOSIZE are clear); a z-order change alone has both set */
      const LRESULT result = DefWindowProcW(hwnd, msg, wp, lp);
      const WINDOWPOS* pos = reinterpret_cast<const WINDOWPOS*>(lp);
      if (win && win->view && g_window_moved &&
          (!(pos->flags & SWP_NOMOVE) || !(pos->flags & SWP_NOSIZE)))
        g_window_moved(win->view);
      return result;
    }
    case WM_ERASEBKGND:
      return 1;  /* the whole client area is redrawn from the back buffer */
    case WM_PAINT: {
      PAINTSTRUCT ps;
      HDC hdc = BeginPaint(hwnd, &ps);
      if (win) BlitFrame(win, hdc);
      EndPaint(hwnd, &ps);
      return 0;
    }
    case WM_SIZE:
      if (win && win->view && wp != SIZE_MINIMIZED) {
        const int w = LOWORD(lp), h = HIWORD(lp);
        if (w > 0 && h > 0) {
          tinyWebViewResize(win->view, w, h);
          /* Present the new size at once, inside the same SetWindowPos. A
           * layered window keeps its old surface until the next frame, so
           * left to the tick timer that is one frame of stale pixels (a
           * splash shrinking to a card blinks); on an opaque window the new
           * area shows whatever was there. */
          TinyTickReport rep;
          memset(&rep, 0, sizeof(rep));
          rep.struct_size = sizeof(rep);
          tinyWebViewTick(win->view, &rep);
          InvalidateRect(hwnd, nullptr, FALSE);
          UpdateWindow(hwnd);
        }
      }
      return 0;
    case WM_TIMER:
      if (win && wp == kTickTimerId && win->view) {
        TinyTickReport rep;
        memset(&rep, 0, sizeof(rep));
        rep.struct_size = sizeof(TinyTickReport);
        if (tinyWebViewTick(win->view, &rep) == TINY_OK && rep.needs_paint)
          InvalidateRect(hwnd, nullptr, FALSE);
      }
      return 0;
    /* ---- mouse: button-down also grabs the capture so drags keep
     * reporting even outside the window ---- */
    case WM_MOUSEACTIVATE:
      return MA_ACTIVATE;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
      if (win && win->view) {
        SetFocus(hwnd);
        SetCapture(hwnd);
        Mouse(win, TINY_MOUSE_DOWN, lp, TINY_BUTTON_LEFT);
      }
      return 0;
    case WM_MBUTTONDOWN:
    case WM_MBUTTONDBLCLK:
      if (win && win->view) {
        SetCapture(hwnd);
        Mouse(win, TINY_MOUSE_DOWN, lp, TINY_BUTTON_MIDDLE);
      }
      return 0;
    case WM_RBUTTONDOWN:
    case WM_RBUTTONDBLCLK:
      if (win && win->view) {
        SetCapture(hwnd);
        Mouse(win, TINY_MOUSE_DOWN, lp, TINY_BUTTON_RIGHT);
      }
      return 0;
    case WM_LBUTTONUP:
      if (win && win->view) {
        Mouse(win, TINY_MOUSE_UP, lp, TINY_BUTTON_LEFT);
        if (GetCapture() == hwnd) ReleaseCapture();
      }
      return 0;
    case WM_MBUTTONUP:
      if (win && win->view) {
        Mouse(win, TINY_MOUSE_UP, lp, TINY_BUTTON_MIDDLE);
        if (GetCapture() == hwnd) ReleaseCapture();
      }
      return 0;
    case WM_RBUTTONUP:
      if (win && win->view) {
        Mouse(win, TINY_MOUSE_UP, lp, TINY_BUTTON_RIGHT);
        if (GetCapture() == hwnd) ReleaseCapture();
      }
      return 0;
    case WM_CAPTURECHANGED:
      if (win && win->view) tinyWebViewMouseCaptureLost(win->view);
      return 0;
    case WM_MOUSEMOVE:
      if (win && win->view) {
        if (!win->tracking_leave) {
          TRACKMOUSEEVENT tme;
          memset(&tme, 0, sizeof(tme));
          tme.cbSize = sizeof(tme);
          tme.dwFlags = TME_LEAVE;
          tme.hwndTrack = hwnd;
          TrackMouseEvent(&tme);
          win->tracking_leave = true;
        }
        Mouse(win, TINY_MOUSE_MOVE, lp, TINY_BUTTON_NONE);
      }
      return 0;
    case WM_MOUSELEAVE:
      if (win) win->tracking_leave = false;
      if (win && win->view) tinyWebViewMouseLeave(win->view);
      return 0;
    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL: {
      if (!win || !win->view) break;
      /* one notch (WHEEL_DELTA) = 120; high-resolution wheels report less */
      const double ticks = static_cast<double>(GET_WHEEL_DELTA_WPARAM(wp)) / 120.0;
      POINT pt = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
      ScreenToClient(hwnd, &pt);
      const unsigned mods = KeyModifiersNow();
      double dx = 0, dy = 0;
      if (msg == WM_MOUSEHWHEEL) {
        dx = -ticks;  /* Windows: right is negative, the web: positive */
      } else if (mods & TINY_MOD_SHIFT) {
        dx = ticks;   /* shift+wheel scrolls sideways, as in Chrome */
      } else {
        dy = ticks;
      }
      tinyWebViewWheelEvent(win->view, dx, dy, pt.x, pt.y, mods);
      return 0;
    }
    /* ---- keyboard: WM_KEYDOWN -> RawKeyDown, WM_CHAR -> Char,
     * WM_KEYUP -> KeyUp (the sequence Windows Chrome delivers) ---- */
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
    case WM_KEYUP:
    case WM_SYSKEYUP: {
      if (!win || !win->view) break;
      const bool down = msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN;
      const bool sys = msg == WM_SYSKEYDOWN || msg == WM_SYSKEYUP;
      unsigned mods = KeyModifiersNow();
      if (sys) mods |= TINY_MOD_SYSTEM_KEY;
      if (down && (lp & (1L << 30))) mods |= TINY_MOD_AUTOREPEAT;
      tinyWebViewKeyRawEvent(win->view, down ? TINY_KEY_DOWN : TINY_KEY_UP,
                             (unsigned)wp, (unsigned)lp, mods);
      if (msg == WM_SYSKEYDOWN || msg == WM_SYSKEYUP)
        return DefWindowProcW(hwnd, msg, wp, lp);  /* Alt+F4 and friends */
      return 0;
    }
    case WM_CHAR:
    case WM_SYSCHAR:
    case WM_IME_CHAR: {
      if (!win || !win->view) break;
      if (msg == WM_IME_CHAR && win->ime_committed)
        return 0;  /* already committed through GCS_RESULTSTR */
      win->ime_committed = false;
      unsigned mods = KeyModifiersNow();
      if (msg == WM_SYSCHAR) mods |= TINY_MOD_SYSTEM_KEY;
      tinyWebViewCharEvent(win->view, (unsigned)wp, mods);
      return 0;
    }
    /* ---- IME: Blink draws the composition inline; only the candidate
     * window is the IME's own, pinned to the caret ---- */
    case WM_IME_STARTCOMPOSITION: {
      if (!win || !win->view) break;
      HIMC imc = ImmGetContext(hwnd);
      if (imc) {
        COMPOSITIONFORM cf;
        memset(&cf, 0, sizeof(cf));
        cf.dwStyle = CFS_POINT;
        cf.ptCurrentPos = win->ime_caret;
        ImmSetCompositionWindow(imc, &cf);
        CANDIDATEFORM cand;
        memset(&cand, 0, sizeof(cand));
        cand.dwStyle = CFS_CANDIDATEPOS;
        cand.ptCurrentPos = win->ime_caret;
        cand.rcArea.left = win->ime_caret.x;
        cand.rcArea.top = win->ime_caret.y - 20;
        cand.rcArea.right = win->ime_caret.x + 1;
        cand.rcArea.bottom = win->ime_caret.y;
        ImmSetCandidateWindow(imc, &cand);
        ImmReleaseContext(hwnd, imc);
      }
      win->ime_committed = false;
      return 0;  /* no DefWindowProc: that would open the IME's own window */
    }
    case WM_IME_COMPOSITION: {
      if (!win || !win->view) break;
      HIMC imc = ImmGetContext(hwnd);
      if (!imc) break;
      if (lp & GCS_RESULTSTR) {
        const std::wstring result = ImeString(imc, GCS_RESULTSTR);
        if (!result.empty()) {
          const std::string utf8 = WideToUtf8(result);
          tinyWebViewImeCommit(win->view, utf8.c_str());
          win->ime_committed = true;
        }
      } else if (lp & GCS_COMPSTR) {
        const std::wstring comp = ImeString(imc, GCS_COMPSTR);
        const LONG caret = ImmGetCompositionStringW(imc, GCS_CURSORPOS, nullptr, 0);
        const std::string utf8 = WideToUtf8(comp);
        tinyWebViewImeSetComposition(win->view, utf8.c_str(),
                                     caret > 0 ? static_cast<int>(caret) : 0);
      }
      ImmReleaseContext(hwnd, imc);
      return 0;
    }
    case WM_IME_ENDCOMPOSITION:
      if (win && win->view && !win->ime_committed) tinyWebViewImeCancel(win->view);
      return 0;
    case WM_SETFOCUS:
    case WM_KILLFOCUS:
      if (win && win->view) {
        if (msg == WM_KILLFOCUS) tinyWebViewImeCancel(win->view);
        tinyWebViewFocusEvent(win->view, msg == WM_SETFOCUS ? 1 : 0);
      }
      return 0;
    case WM_SETCURSOR:
      if (win && win->view && LOWORD(lp) == HTCLIENT) {
        SetCursor(CursorFor(win->cursor_type));
        return TRUE;
      }
      break;
    case WM_GETDLGCODE:
      return DLGC_WANTARROWS | DLGC_WANTCHARS | DLGC_WANTALLKEYS;
    default:
      break;
  }
  return DefWindowProcW(hwnd, msg, wp, lp);
}

/* ---------------------------------------------------------- painting */

static void EnsureBackBuffer(TinyWebWindow* win, HDC hdc, int w, int h) {
  if (win->mem_dc && win->buf_w == w && win->buf_h == h) return;
  ReleaseBackBuffer(win);
  BITMAPINFO bi;
  memset(&bi, 0, sizeof(bi));
  bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bi.bmiHeader.biWidth = w;
  bi.bmiHeader.biHeight = -h;  /* top-down */
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;
  win->bits = nullptr;
  win->bitmap = CreateDIBSection(hdc, &bi, DIB_RGB_COLORS, &win->bits, nullptr, 0);
  if (!win->bitmap) return;
  win->mem_dc = CreateCompatibleDC(hdc);
  win->old_bitmap = SelectObject(win->mem_dc, win->bitmap);
  win->buf_w = w;
  win->buf_h = h;
}

static void BlitFrame(TinyWebWindow* win, HDC hdc) {
  RECT rc;
  GetClientRect(win->hwnd, &rc);
  const int w = rc.right, h = rc.bottom;
  if (w <= 0 || h <= 0 || !win->view) return;
  EnsureBackBuffer(win, hdc, w, h);
  if (!win->bits) return;
  TinyPaintInfo pi;
  memset(&pi, 0, sizeof(pi));
  pi.struct_size = sizeof(TinyPaintInfo);
  pi.buffer = win->bits;
  pi.width = w;
  pi.height = h;
  pi.stride_bytes = w * 4;
  if (tinyWebViewPaint(win->view, &pi) != TINY_OK) return;
  if (win->transparent) {
    PresentLayered(win);
    return;
  }
  GdiFlush();
  BitBlt(hdc, 0, 0, w, h, win->mem_dc, 0, 0, SRCCOPY);
}

/* Per-pixel alpha: the back buffer becomes the window's own surface. Blink
 * paints premultiplied BGRA, which is exactly what AC_SRC_ALPHA wants. A
 * layered window is never drawn by GDI, so there is no erase flash, and
 * nothing is on screen until the first frame. */
static void PresentLayered(TinyWebWindow* win) {
  RECT wr;
  GetWindowRect(win->hwnd, &wr);
  SIZE size = {wr.right - wr.left, wr.bottom - wr.top};
  POINT destination = {wr.left, wr.top};
  POINT source = {0, 0};
  BLENDFUNCTION blend;
  memset(&blend, 0, sizeof(blend));
  blend.BlendOp = AC_SRC_OVER;
  blend.SourceConstantAlpha = 255;
  blend.AlphaFormat = AC_SRC_ALPHA;
  UpdateLayeredWindow(win->hwnd, nullptr, &destination, &size, win->mem_dc,
                      &source, 0, &blend, ULW_ALPHA);
}

static void ReleaseBackBuffer(TinyWebWindow* win) {
  if (win->mem_dc) {
    SelectObject(win->mem_dc, win->old_bitmap);
    DeleteDC(win->mem_dc);
    win->mem_dc = nullptr;
  }
  if (win->bitmap) {
    DeleteObject(win->bitmap);
    win->bitmap = nullptr;
  }
  win->old_bitmap = nullptr;
  win->bits = nullptr;
  win->buf_w = win->buf_h = 0;
}

/* view gone + registry entry gone; safe to call more than once */
static void CloseView(TinyWebWindow* win) {
  if (win->view) {
    TinyWebView* view = win->view;
    win->view = nullptr;
    tinyWebViewDestroy(view);
  }
  for (size_t i = 0; i < Windows().size(); ++i) {
    if (Windows()[i] == win) {
      Windows().erase(Windows().begin() + i);
      break;
    }
  }
}

static void EnsureWindowClass() {
  static bool registered = false;
  if (registered) return;
  WNDCLASSEXW wc;
  memset(&wc, 0, sizeof(wc));
  wc.cbSize = sizeof(wc);
  wc.style = CS_DBLCLKS;
  wc.lpfnWndProc = WndProc;
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  wc.hbrBackground = nullptr;
  wc.lpszClassName = kClassName;
  RegisterClassExW(&wc);
  registered = true;
}

}  // namespace internal
}  // namespace tiny

using namespace tiny::internal;

/* the engine reaches the native UI through these hooks (tiny_internal.h):
 * the window that owns the page is the foreground one */
static TinyWebWindow* ForegroundWindow() {
  WindowList& windows = Windows();
  TinyWebWindow* win = WindowFromHwnd(GetForegroundWindow());
  if (!win && !windows.empty()) win = windows[0];
  return win;
}
static int HookContextMenu(const TinyContextMenu* menu) {
  TinyWebWindow* win = ForegroundWindow();
  return win ? NativeContextMenu(win, menu) : 0;
}
static int HookFileChooser(int multiple, const char* accept, char** out_paths,
                           int* out_count) {
  TinyWebWindow* win = ForegroundWindow();
  *out_paths = nullptr;
  *out_count = 0;
  return win ? NativeFileChooser(win, multiple, accept, out_paths, out_count) : 1;
}
static void HookAlert(const char* message) {
  TinyWebWindow* win = ForegroundWindow();
  NativeAlert(win, message);
}
static int HookConfirm(const char* message) {
  TinyWebWindow* win = ForegroundWindow();
  return NativeConfirm(win, message);
}
static int HookPrompt(const char* message, const char* def, char** out_value) {
  TinyWebWindow* win = ForegroundWindow();
  return NativePrompt(win, message, def, out_value);
}
/* any tick that produced a frame, whoever ran it: the window showing the view
 * repaints on its next WM_PAINT. (The window's own timer tick also reports
 * frames, but an embedder's loop - or the Node binding's pump - may tick the
 * view first and consume the flag; before this hook such a window never
 * repainted after its first frame.) */
static void HookViewNeedsPaint(TinyWebView* view) {
  WindowList& windows = Windows();
  for (size_t i = 0; i < windows.size(); ++i) {
    TinyWebWindow* win = windows[i];
    if (win->view == view && win->hwnd) {
      InvalidateRect(win->hwnd, nullptr, FALSE);
      break;
    }
  }
}
static const UiHooks kWindowUiHooks = {
    &HookContextMenu, &HookFileChooser, &HookAlert, &HookConfirm, &HookPrompt,
    &HookViewNeedsPaint,
};

/* ---------------------------------------------------------------- public */

extern "C" TINY_API TinyWebWindow* tinyWebWindowCreate(
    const TinyWebWindowConfig* config) {
  ClearError();
  if (!g_runtime) {
    SetError(TINY_ERR_NOT_INITIALIZED, __FILE__, __LINE__, "not initialized");
    return nullptr;
  }
  if (!config || config->struct_size != sizeof(TinyWebWindowConfig) ||
      config->width <= 0 || config->height <= 0) {
    SetError(TINY_ERR_INVALID_ARG, __FILE__, __LINE__, "bad WebWindowConfig");
    return nullptr;
  }
  EnsureWindowClass();
  g_ui_hooks = &kWindowUiHooks;

  TinyWebWindow* win = new(std::nothrow) TinyWebWindow();
  if (!win) return nullptr;
  memset(&win->window_delegate, 0, sizeof(win->window_delegate));
  win->view = nullptr;
  win->closed = false;
  win->user_delegate = config->delegate;
  win->device_scale = config->device_scale_factor;
  win->cursor_type = 0;
  win->tracking_leave = false;
  win->ime_committed = false;
  win->ime_caret.x = win->ime_caret.y = 0;
  win->mem_dc = nullptr;
  win->bitmap = nullptr;
  win->old_bitmap = nullptr;
  win->bits = nullptr;
  win->buf_w = win->buf_h = 0;
  win->title = config->utf8_title ? Utf8ToWide(config->utf8_title) : L"tiny";
  InstallWindowDelegate(win);

  /* A transparent window is always frameless: its surface is the whole
   * window, so there would be no caption to draw. */
  win->transparent = config->transparent != 0;
  win->frameless = win->transparent || config->frameless != 0;

  /* the client area is what the page renders into, in device pixels */
  int w = config->width, h = config->height;
  if (config->size_is_logical) {
    const double scale =
        config->device_scale_factor > 0 ? config->device_scale_factor : EngineDeviceScale();
    w = static_cast<int>(w * scale + 0.5);
    h = static_cast<int>(h * scale + 0.5);
  }
  const DWORD style = win->frameless ? (WS_POPUP | WS_MINIMIZEBOX | WS_SYSMENU)
                                     : WS_OVERLAPPEDWINDOW;
  const DWORD exstyle = win->transparent ? WS_EX_LAYERED : 0;
  RECT rc = {0, 0, w, h};
  AdjustWindowRect(&rc, style, FALSE);
  int x = config->x ? config->x : CW_USEDEFAULT;
  int y = config->y ? config->y : CW_USEDEFAULT;
  if (win->frameless && !config->x && !config->y) {
    /* CW_USEDEFAULT means nothing to a popup (it would land in the top-left
     * corner): centre it on the primary monitor's work area instead */
    POINT origin = {0, 0};
    MONITORINFO info;
    memset(&info, 0, sizeof(info));
    info.cbSize = sizeof(info);
    if (GetMonitorInfoW(MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY), &info)) {
      x = info.rcWork.left +
          (info.rcWork.right - info.rcWork.left - (rc.right - rc.left)) / 2;
      y = info.rcWork.top +
          (info.rcWork.bottom - info.rcWork.top - (rc.bottom - rc.top)) / 2;
    }
  }
  HWND hwnd = CreateWindowExW(exstyle, kClassName, win->title.c_str(), style, x, y,
                              rc.right - rc.left, rc.bottom - rc.top,
                              static_cast<HWND>(config->parent_hwnd), nullptr,
                              GetModuleHandleW(nullptr), win);
  if (!hwnd) {
    SetError(TINY_ERR_INTERNAL, __FILE__, __LINE__, "CreateWindow failed");
    delete win;
    return nullptr;
  }

  TinyWebViewConfig vc;
  memset(&vc, 0, sizeof(vc));
  vc.struct_size = sizeof(TinyWebViewConfig);
  vc.width = w;
  vc.height = h;
  vc.transparent = win->transparent ? 1 : 0;
  vc.device_scale_factor = config->device_scale_factor;
  vc.delegate = &win->window_delegate;
  TinyWebView* view = tinyWebViewCreate(&vc);
  if (!view) {
    win->view = nullptr;
    Windows().push_back(win);  /* so WM_DESTROY finds and tears it down */
    DestroyWindow(hwnd);
    delete win;
    return nullptr;
  }
  win->view = view;
  Windows().push_back(win);
  SetTimer(hwnd, kTickTimerId, kTickMs, nullptr);
  if (!(g_runtime && g_runtime->headless)) ShowWindow(hwnd, SW_SHOWNOACTIVATE);
  return win;
}

void tiny::internal::SetWindowMovedHandler(void (*handler)(TinyWebView* view)) {
  g_window_moved = handler;
}

/* A window's client area to w x h device pixels, the window (frame included)
   at x, y: what tinyWebWindowCreate does with its first size, again. (Both
   are declared in tiny_window.h inside tiny::internal; defined here, after
   WndProc, in the global namespace like the rest of this file.) */
tiny_status tiny::internal::MoveClientArea(TinyWebWindow* win, int x, int y, int w, int h) {
  if (!win) return TINY_ERR_HANDLE_DEAD;
  if (!win->hwnd) return TINY_ERR_HANDLE_DEAD;
  RECT rc = {0, 0, w, h};
  AdjustWindowRect(&rc, static_cast<DWORD>(GetWindowLongPtrW(win->hwnd, GWL_STYLE)), FALSE);
  SetWindowPos(win->hwnd, nullptr, x, y, rc.right - rc.left, rc.bottom - rc.top,
               SWP_NOZORDER | SWP_NOACTIVATE);
  return TINY_OK;
}

static tiny_status CheckWin(TinyWebWindow* win) {
  if (!g_runtime) return TINY_ERR_NOT_INITIALIZED;
  if (!win) return TINY_ERR_HANDLE_DEAD;
  return TINY_OK;
}

extern "C" TINY_API tiny_status tinyWebWindowDestroy(TinyWebWindow* win) {
  tiny_status s = CheckWin(win);
  if (s != TINY_OK) return s;
  const bool live = (win->hwnd && IsWindow(win->hwnd)) || win->view;
  if (win->hwnd && IsWindow(win->hwnd)) DestroyWindow(win->hwnd);
  CloseView(win);  /* already done by WM_DESTROY when the window existed */
  ReleaseBackBuffer(win);
  delete win;
  if (live && Windows().empty()) PostQuitMessage(0);
  return TINY_OK;
}

extern "C" TINY_API TinyWebView* tinyWebWindowGetWebView(TinyWebWindow* win) {
  return win ? win->view : nullptr;
}

extern "C" TINY_API void* tinyWebWindowGetHandle(TinyWebWindow* win) {
  return win ? static_cast<void*>(win->hwnd) : nullptr;
}

extern "C" TINY_API tiny_status tinyWebWindowShow(TinyWebWindow* win, int show) {
  tiny_status s = CheckWin(win);
  if (s != TINY_OK) return s;
  /* A headless runtime shows nothing, here as in tinyWebWindowCreate. This
   * is the one other place a window of this layer gets shown, and the kernel
   * goes through it for the DevTools window it opens: a test run in headless
   * mode used to put that window on the desktop all the same. */
  if (show && g_runtime && g_runtime->headless) return TINY_OK;
  ShowWindow(win->hwnd, show ? SW_SHOW : SW_HIDE);
  return TINY_OK;
}

extern "C" TINY_API tiny_status tinyWebWindowMove(TinyWebWindow* win, int x,
                                                  int y, int w, int h) {
  tiny_status s = CheckWin(win);
  if (s != TINY_OK) return s;
  SetWindowPos(win->hwnd, nullptr, x, y, w, h, SWP_NOZORDER);
  return TINY_OK;
}

extern "C" TINY_API tiny_status tinyWebWindowSetTitle(TinyWebWindow* win,
                                                     const char* utf8_title) {
  tiny_status s = CheckWin(win);
  if (s != TINY_OK) return s;
  if (!utf8_title) return TINY_ERR_INVALID_ARG;
  win->title = Utf8ToWide(utf8_title);
  if (win->hwnd) SetWindowTextW(win->hwnd, win->title.c_str());
  return TINY_OK;
}

extern "C" TINY_API tiny_status tinyWebWindowPumpOnce(void) {
  MSG msg;
  while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
    if (msg.message == WM_QUIT) return TINY_OK;
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
  return TINY_OK;
}

extern "C" TINY_API tiny_status tinyWebWindowRunMessageLoop(void) {
  MSG msg;
  while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
  return TINY_OK;
}

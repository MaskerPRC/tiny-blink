/* Win32 window layer internals (shared by tiny_window.cc and
 * tiny_window_ui.cc). NOT part of the public ABI. */
#ifndef TINY_WINDOW_H_
#define TINY_WINDOW_H_

#include <windows.h>

#include <string>

#include "tiny.h"

struct TinyWebWindow {
  HWND hwnd;
  TinyWebView* view;
  bool closed;
  const TinyWebViewDelegate* user_delegate;  /* borrowed */
  TinyWebViewDelegate window_delegate;       /* installed on the view */
  double device_scale;
  std::wstring title;
  int cursor_type;
  bool tracking_leave;
  bool ime_committed;       /* result already taken from GCS_RESULTSTR */
  POINT ime_caret;          /* device px, bottom of the caret */
  /* back buffer: the kernel paints here, WM_PAINT blits it 1:1 */
  HDC mem_dc;
  HBITMAP bitmap;
  HGDIOBJ old_bitmap;
  void* bits;
  int buf_w, buf_h;
  bool frameless;            /* created without caption / border */
  bool transparent;          /* layered window: WM_PAINT presents the back
                                * buffer with UpdateLayeredWindow (per-pixel
                                * alpha) instead of blitting it */
};

namespace tiny {
namespace internal {

/* --- tiny_window.cc --- */
std::wstring Utf8ToWide(const char* s);
std::string WideToUtf8(const std::wstring& s);
TinyWebWindow* WindowFromHwnd(HWND hwnd);
TinyWebWindow* WindowOfView(const TinyWebViewDelegate* delegate);  /* null: the host embedded it */
/* called each time a window of this layer moved, was resized, was minimised
 * or was restored (not for a z-order change alone) */
void SetWindowMovedHandler(void (*handler)(TinyWebView* view));
/* a window's client area to w x h device px, the window at x, y */
tiny_status MoveClientArea(TinyWebWindow* win, int x, int y, int w, int h);

/* --- tiny_window_ui.cc: the native UI behind UiHooks and the delegate --- */
HCURSOR CursorFor(int cursor_type);            /* blink WebCursorInfo::Type */
void ShowTooltip(TinyWebWindow* win, const char* utf8_text);
/* returns the chosen TinyContextMenuItem action, 0 when dismissed */
int NativeContextMenu(TinyWebWindow* win, const TinyContextMenu* menu);
void NativeAlert(TinyWebWindow* win, const char* utf8_message);
int NativeConfirm(TinyWebWindow* win, const char* utf8_message);  /* 1 = OK */
int NativePrompt(TinyWebWindow* win, const char* utf8_message,
                 const char* utf8_default, char** out_value);   /* 1 = OK */
int NativeFileChooser(TinyWebWindow* win, int multiple, const char* utf8_accept,
                      char** out_paths, int* out_count);        /* 1 = handled */

}  // namespace internal
}  // namespace tiny

#endif  /* TINY_WINDOW_H_ */

/* Native UI the engine asks for when the host installs no delegate handler:
 * cursors, tooltips, the context menu, alert / confirm / prompt boxes and
 * the file chooser. Plain Win32 (USER32 + GDI + COMDLG32), no common
 * controls: each piece is small enough to own. */

#include "tiny_window.h"

#include <commdlg.h>
#include <windowsx.h>
#include <vector>

namespace tiny {
namespace internal {

namespace {

LRESULT CALLBACK TooltipWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
LRESULT CALLBACK PromptWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

const wchar_t* kTooltipClass = L"tiny_web_tooltip";
const wchar_t* kPromptClass = L"tiny_web_prompt";
static const UINT kTooltipTimerId = 2;
static const UINT kTooltipMs = 8000;
static const int kTooltipPad = 4;

/* ---------------------------------------------------------------- cursor */

/* blink::WebCursorInfo::Type in M49 order (public/platform/WebCursorInfo.h) */
HCURSOR SystemCursor(int type) {
  static const wchar_t* const kCursors[] = {
      IDC_ARROW,       IDC_CROSS,     IDC_HAND,       IDC_IBEAM,   IDC_WAIT,
      IDC_HELP,        IDC_SIZEWE,    IDC_SIZENS,     IDC_SIZENESW, IDC_SIZENWSE,
      IDC_SIZENS,      IDC_SIZENWSE,  IDC_SIZENESW,   IDC_SIZEWE,  IDC_SIZENS,
      IDC_SIZEWE,      IDC_SIZENESW,  IDC_SIZENWSE,   IDC_SIZEWE,  IDC_SIZENS,
      IDC_SIZEALL,     IDC_SIZEWE,    IDC_SIZENS,     IDC_SIZENESW, IDC_SIZENWSE,
      IDC_SIZENS,      IDC_SIZENWSE,  IDC_SIZENESW,   IDC_SIZEWE,  IDC_SIZEALL,
      IDC_IBEAM,       IDC_CROSS,     IDC_ARROW,      IDC_ARROW,   IDC_APPSTARTING,
      IDC_NO,          IDC_ARROW,     nullptr /* TypeNone: hide */, IDC_NO,
      IDC_ARROW,       IDC_ARROW,     IDC_SIZEALL,    IDC_SIZEALL};
  const int count = static_cast<int>(sizeof(kCursors) / sizeof(kCursors[0]));
  if (type < 0 || type >= count || !kCursors[type]) return nullptr;
  return LoadCursorW(nullptr, kCursors[type]);
}

/* --------------------------------------------------------------- tooltip */

void EnsureTooltipClass() {
  static bool registered = false;
  if (registered) return;
  WNDCLASSEXW wc;
  memset(&wc, 0, sizeof(wc));
  wc.cbSize = sizeof(wc);
  wc.style = CS_DROPSHADOW | CS_SAVEBITS;
  wc.lpfnWndProc = TooltipWndProc;
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  wc.hbrBackground = nullptr;
  wc.lpszClassName = kTooltipClass;
  RegisterClassExW(&wc);
  registered = true;
}

/* the window owns a heap copy of its text (GWLP_USERDATA) */
LRESULT CALLBACK TooltipWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_PAINT: {
      PAINTSTRUCT ps;
      HDC dc = BeginPaint(hwnd, &ps);
      RECT rc;
      GetClientRect(hwnd, &rc);
      HBRUSH bg = CreateSolidBrush(RGB(255, 255, 225));
      FillRect(dc, &rc, bg);
      DeleteObject(bg);
      FrameRect(dc, &rc, reinterpret_cast<HBRUSH>(GetStockObject(GRAY_BRUSH)));
      const std::wstring* text = reinterpret_cast<const std::wstring*>(
          GetWindowLongPtrW(hwnd, GWLP_USERDATA));
      if (text) {
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, GetSysColor(COLOR_WINDOWTEXT));
        HGDIOBJ old = SelectObject(dc, GetStockObject(DEFAULT_GUI_FONT));
        rc.left += kTooltipPad;
        rc.right -= kTooltipPad;
        DrawTextW(dc, text->c_str(), -1, &rc, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
        SelectObject(dc, old);
      }
      EndPaint(hwnd, &ps);
      return 0;
    }
    case WM_MOUSEMOVE:
    case WM_LBUTTONDOWN:
    case WM_RBUTTONDOWN:
      DestroyWindow(hwnd);
      return 0;
    case WM_NCDESTROY: {
      delete reinterpret_cast<std::wstring*>(
          GetWindowLongPtrW(hwnd, GWLP_USERDATA));
      break;
    }
    case WM_TIMER:
      if (wp == kTooltipTimerId) DestroyWindow(hwnd);
      return 0;
    default:
      break;
  }
  return DefWindowProcW(hwnd, msg, wp, lp);
}

/* ------------------------------------------------------------- messages */

std::wstring Caption(TinyWebWindow* win) {
  return win->title.empty() ? L"tiny" : win->title;
}

/* --------------------------------------------------------------- prompt */

struct PromptState {
  std::wstring message;
  std::vector<wchar_t> value;
  bool ok;
  PromptState() : ok(false) {}
};

LRESULT CALLBACK PromptWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  PromptState* state = reinterpret_cast<PromptState*>(
      GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  switch (msg) {
    case WM_COMMAND: {
      const int id = LOWORD(wp);
      if (HIWORD(wp) == BN_CLICKED || HIWORD(wp) == 1) {
        if (id == IDOK) {
          HWND edit = GetDlgItem(hwnd, 101);
          const int len = GetWindowTextLengthW(edit);
          state->value.resize(static_cast<size_t>(len) + 1, L'\0');
          GetWindowTextW(edit, &state->value[0], len + 1);
          state->ok = true;
        }
        DestroyWindow(hwnd);
        return 0;
      }
      break;
    }
    case WM_CLOSE:
      DestroyWindow(hwnd);
      return 0;
    default:
      break;
  }
  return DefWindowProcW(hwnd, msg, wp, lp);
}

void EnsurePromptClass() {
  static bool registered = false;
  if (registered) return;
  WNDCLASSEXW wc;
  memset(&wc, 0, sizeof(wc));
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = PromptWndProc;
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
  wc.lpszClassName = kPromptClass;
  RegisterClassExW(&wc);
  registered = true;
}

/* ---------------------------------------------------------- file dialog */

std::wstring Token(std::string token) {
  while (!token.empty() && token.back() == ' ') token.pop_back();
  return Utf8ToWide(token.c_str());
}

/* "accept" is a comma list of extensions (".png") or MIME types ("image/*") */
std::wstring BuildFilter(const char* accept) {
  std::wstring pattern;
  const char* p = accept ? accept : "";
  while (*p) {
    while (*p == ' ' || *p == ',') ++p;
    const char* start = p;
    while (*p && *p != ',') ++p;
    std::string token(start, p);
    std::wstring spec = Token(token);
    std::wstring add;
    if (spec.size() > 1 && spec[0] == L'.') {
      add = L"*" + spec;
    } else if (spec == L"image/*") {
      add = L"*.png;*.jpg;*.jpeg;*.gif;*.bmp;*.webp;*.svg;*.ico";
    } else if (spec == L"audio/*") {
      add = L"*.mp3;*.wav;*.ogg;*.m4a";
    } else if (spec == L"video/*") {
      add = L"*.mp4;*.webm;*.ogv;*.mov";
    } else if (spec == L"text/*") {
      add = L"*.txt;*.html;*.htm;*.css;*.js;*.json;*.md;*.csv;*.xml";
    }
    if (!add.empty()) {
      if (!pattern.empty()) pattern += L';';
      pattern += add;
    }
  }
  std::wstring filter;
  if (!pattern.empty())
    filter = L"Supported files (" + pattern + L")\0" + pattern + L"\0";
  filter += L"All files (*.*)\0*.*\0";
  return filter;
}

}  // namespace

/* ------------------------------------------------------------ exported */

HCURSOR CursorFor(int cursor_type) {
  return SystemCursor(cursor_type);
}

void ShowTooltip(TinyWebWindow* win, const char* utf8_text) {
  HWND old = FindWindowW(kTooltipClass, nullptr);
  if (old) DestroyWindow(old);
  if (!utf8_text || !*utf8_text || !win->hwnd) return;
  EnsureTooltipClass();
  std::wstring text = Utf8ToWide(utf8_text);
  if (text.empty()) return;
  /* measure */
  HDC dc = GetDC(nullptr);
  HGDIOBJ old_font = SelectObject(dc, GetStockObject(DEFAULT_GUI_FONT));
  RECT rc = {0, 0, 0, 0};
  DrawTextW(dc, text.c_str(), -1, &rc, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
  SelectObject(dc, old_font);
  ReleaseDC(nullptr, dc);
  const int w = rc.right + kTooltipPad * 2 + 1;
  const int h = rc.bottom + kTooltipPad * 2 + 1;
  POINT pt;
  GetCursorPos(&pt);
  /* keep it on the monitor */
  MONITORINFO info;
  memset(&info, 0, sizeof(info));
  info.cbSize = sizeof(info);
  if (GetMonitorInfoW(MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST), &info)) {
    if (pt.x + w > info.rcWork.right) pt.x = info.rcWork.right - w;
    if (pt.x < info.rcWork.left) pt.x = info.rcWork.left;
    if (pt.y + 22 + h > info.rcWork.bottom) pt.y -= 22 + h;
  }
  HWND hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                              kTooltipClass, nullptr, WS_POPUP, pt.x, pt.y + 22,
                              w, h, win->hwnd, nullptr,
                              GetModuleHandleW(nullptr), nullptr);
  if (!hwnd) return;
  SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                    reinterpret_cast<LONG_PTR>(new std::wstring(text)));
  ShowWindow(hwnd, SW_SHOWNOACTIVATE);
  UpdateWindow(hwnd);
  SetTimer(hwnd, kTooltipTimerId, kTooltipMs, nullptr);
}

int NativeContextMenu(TinyWebWindow* win, const TinyContextMenu* menu) {
  HMENU popup = CreatePopupMenu();
  if (!popup) return 0;
  for (int i = 0; i < menu->item_count; ++i) {
    const TinyContextMenuItem& item = menu->items[i];
    if (item.type == TINY_MENU_SEPARATOR) {
      AppendMenuW(popup, MF_SEPARATOR, 0, nullptr);
      continue;
    }
    UINT flags = MF_STRING;
    if (!item.enabled) flags |= MF_GRAYED;
    if (item.checked) flags |= MF_CHECKED;
    AppendMenuW(popup, flags, static_cast<UINT_PTR>(item.action),
                Utf8ToWide(item.utf8_label).c_str());
  }
  /* TrackPopupMenu only dismisses on an outside click when the owner is the
   * foreground window */
  SetForegroundWindow(win->hwnd);
  POINT pt = {menu->x, menu->y};
  ClientToScreen(win->hwnd, &pt);
  const UINT cmd = TrackPopupMenu(popup, TPM_RETURNCMD | TPM_LEFTBUTTON |
                                         TPM_RIGHTBUTTON | TPM_LEFTALIGN,
                                  pt.x, pt.y, 0, win->hwnd, nullptr);
  PostMessageW(win->hwnd, WM_NULL, 0, 0);
  DestroyMenu(popup);
  return static_cast<int>(cmd);
}

void NativeAlert(TinyWebWindow* win, const char* utf8_message) {
  MessageBoxW(win->hwnd, Utf8ToWide(utf8_message).c_str(), Caption(win).c_str(),
              MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
}

int NativeConfirm(TinyWebWindow* win, const char* utf8_message) {
  return MessageBoxW(win->hwnd, Utf8ToWide(utf8_message).c_str(),
                     Caption(win).c_str(),
                     MB_OKCANCEL | MB_ICONQUESTION | MB_SETFOREGROUND) == IDOK;
}

int NativePrompt(TinyWebWindow* win, const char* utf8_message,
                 const char* utf8_default, char** out_value) {
  EnsurePromptClass();
  PromptState state;
  state.message = Utf8ToWide(utf8_message);
  const std::wstring def = Utf8ToWide(utf8_default);
  state.value.resize(def.size() + 1, L'\0');
  if (!def.empty()) memcpy(&state.value[0], def.c_str(), def.size() * sizeof(wchar_t));

  const DWORD style = WS_CAPTION | WS_SYSMENU | WS_POPUP;
  HWND dialog = CreateWindowExW(WS_EX_DLGMODALFRAME | WS_EX_TOPMOST | WS_EX_CONTROLPARENT,
                                kPromptClass, Caption(win).c_str(), style,
                                CW_USEDEFAULT, CW_USEDEFAULT, 360, 150, win->hwnd,
                                nullptr, GetModuleHandleW(nullptr), nullptr);
  if (!dialog) return 0;
  SetWindowLongPtr(dialog, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&state));

  HWND text = CreateWindowExW(0, L"STATIC", state.message.c_str(),
                              WS_CHILD | WS_VISIBLE | SS_LEFT, 10, 10, 340, 44,
                              dialog, reinterpret_cast<HMENU>(100),
                              GetModuleHandleW(nullptr), nullptr);
  HWND edit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", def.c_str(),
                              WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                              10, 60, 340, 24, dialog,
                              reinterpret_cast<HMENU>(101), GetModuleHandleW(nullptr),
                              nullptr);
  HWND ok = CreateWindowExW(0, L"BUTTON", L"OK",
                            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                            190, 95, 75, 26, dialog, reinterpret_cast<HMENU>(IDOK),
                            GetModuleHandleW(nullptr), nullptr);
  HWND cancel = CreateWindowExW(0, L"BUTTON", L"Cancel",
                                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                                275, 95, 75, 26, dialog,
                                reinterpret_cast<HMENU>(IDCANCEL),
                                GetModuleHandleW(nullptr), nullptr);
  HFONT gui = reinterpret_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
  SendMessageW(text, WM_SETFONT, reinterpret_cast<WPARAM>(gui), TRUE);
  SendMessageW(edit, WM_SETFONT, reinterpret_cast<WPARAM>(gui), TRUE);
  SendMessageW(ok, WM_SETFONT, reinterpret_cast<WPARAM>(gui), TRUE);
  SendMessageW(cancel, WM_SETFONT, reinterpret_cast<WPARAM>(gui), TRUE);
  SendMessageW(edit, EM_SETSEL, 0, -1);

  /* size the window to its content */
  RECT wr = {0, 0, 360, 135};
  AdjustWindowRectEx(&wr, style, FALSE, WS_EX_DLGMODALFRAME | WS_EX_CONTROLPARENT);
  SetWindowPos(dialog, nullptr, 0, 0, wr.right - wr.left, wr.bottom - wr.top,
               SWP_NOMOVE | SWP_NOZORDER);
  ShowWindow(dialog, SW_SHOW);
  SetFocus(edit);
  UpdateWindow(dialog);

  BOOL disabled = FALSE;
  if (win->hwnd && IsWindowEnabled(win->hwnd)) {
    EnableWindow(win->hwnd, FALSE);
    disabled = TRUE;
  }
  bool quit = false;
  for (;;) {
    MSG msg;
    memset(&msg, 0, sizeof(msg));
    const BOOL got = GetMessageW(&msg, nullptr, 0, 0);
    if (got == 0 || got == -1) {
      quit = got == 0;
      break;
    }
    if (IsDialogMessageW(dialog, &msg)) continue;
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
    if (!IsWindow(dialog)) break;
  }
  if (quit) PostQuitMessage(0);
  if (disabled) EnableWindow(win->hwnd, TRUE);
  if (!state.ok) return 0;
  std::string utf8 = WideToUtf8(std::wstring(&state.value[0]));
  *out_value = static_cast<char*>(malloc(utf8.size() + 1));
  if (!*out_value) return 0;
  memcpy(*out_value, utf8.c_str(), utf8.size() + 1);
  return 1;
}

int NativeFileChooser(TinyWebWindow* win, int multiple, const char* utf8_accept,
                      char** out_paths, int* out_count) {
  *out_paths = nullptr;
  *out_count = 0;
  std::vector<wchar_t> buf(65536, L'\0');
  OPENFILENAMEW ofn;
  memset(&ofn, 0, sizeof(ofn));
  ofn.lStructSize = sizeof(ofn);
  ofn.hwndOwner = win->hwnd;
  std::wstring filter = BuildFilter(utf8_accept);
  ofn.lpstrFilter = filter.c_str();
  ofn.lpstrFile = &buf[0];
  ofn.nMaxFile = static_cast<DWORD>(buf.size());
  ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_EXPLORER | OFN_NOCHANGEDIR |
              (multiple ? OFN_ALLOWMULTISELECT : 0);
  if (!GetOpenFileNameW(&ofn)) return 1;  /* cancelled */
  std::string out;
  int count = 0;
  const bool multi = ofn.nFileOffset > 0 && buf[ofn.nFileOffset] == 0;
  if (!multi) {
    out = WideToUtf8(std::wstring(&buf[0]));
    out.push_back('\0');
    count = 1;
  } else {
    const std::wstring dir(&buf[0]);
    const wchar_t* f = &buf[ofn.nFileOffset];
    while (*f) {
      out += WideToUtf8(dir + L"\\" + f);
      out.push_back('\0');
      ++count;
      f += wcslen(f) + 1;
    }
  }
  out.push_back('\0');
  char* result = static_cast<char*>(malloc(out.size()));
  if (!result) return 1;
  memcpy(result, out.data(), out.size());
  *out_paths = result;
  *out_count = count;
  return 1;
}

}  // namespace internal
}  // namespace tiny

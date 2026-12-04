/* tiny - embeddable HTML UI kernel extracted from Chromium 49 (Blink + V8).
 * C ABI, version 0.4. See docs/01-API设计.md for the full contract.
 *
 * v0.4: the window layer grows up - TinyWebWindowConfig.frameless (was
 * reserved) and .transparent (per-pixel alpha) are implemented, and the
 * delegate's on_window_closing lets a host veto the user's close.
 *
 * Threading contract: every call must happen on the thread that called
 * tinyInitialize(). M49 blink is main-thread bound; we surface that as a
 * first-class error instead of undefined behavior.
 *
 * Pixel contract (v0.3): width/height passed to Resize, the buffer handed to
 * Paint and mouse coordinates are all in DEVICE pixels of the host surface.
 * The kernel applies the device scale factor itself (layout in CSS px =
 * device px / scale, Blink paints at `scale`), so a 200% DPI window simply
 * allocates a 2x buffer and reports 2x mouse coordinates.
 */
#ifndef TINY_H_
#define TINY_H_

#include <stddef.h>  /* size_t: the header is self-contained for C callers */

#ifdef __cplusplus
extern "C" {
#endif

/* ---- export ---- */
#if defined(_WIN32)
#  if defined(TINY_EXPORTS)
#    define TINY_API __declspec(dllexport)
#  else
#    define TINY_API __declspec(dllimport)
#  endif
#else
#  define TINY_API __attribute__((visibility("default")))
#endif

/* ---- status ---- */
typedef enum {
  TINY_OK = 0,
  TINY_ERR_NOT_INITIALIZED,
  TINY_ERR_INVALID_ARG,
  TINY_ERR_WRONG_THREAD,
  TINY_ERR_HANDLE_DEAD,
  TINY_ERR_RUNTIME_MISMATCH,
  TINY_ERR_UNSUPPORTED,      /* API is declared but not wired (stand-in build) */
  TINY_ERR_OUT_OF_MEMORY,
  TINY_ERR_INTERNAL
} tiny_status;

/* ---- version ---- */
TINY_API tiny_status tinyGetVersion(int* major, int* minor, int* patch,
                                    const char** tag);

/* ---- runtime ---- */
typedef struct TinyRuntime TinyRuntime;

typedef enum {
  TINY_LOG_DEBUG = 0,
  TINY_LOG_INFO,
  TINY_LOG_WARN,
  TINY_LOG_ERROR
} TinyLogLevel;

typedef void (*TinyLogFn)(void* user, TinyLogLevel level, const char* msg,
                          const char* file, int line);

/* Generic font families. Blink starts with every size at 0 and every family
 * empty; an embedder that says nothing renders default text at 1px. The
 * kernel applies Chrome's Windows defaults (16/13px, Times New Roman, Arial,
 * Courier New ...) plus per-script CJK families; a field left at its
 * "default" value keeps those defaults. */
typedef struct {
  unsigned struct_size;        /* set to sizeof(TinyFontConfig) */
  int default_font_size;       /* px, 0 => 16 */
  int default_fixed_font_size; /* px, 0 => 13 */
  int minimum_font_size;       /* px, 0 => none */
  int minimum_logical_font_size; /* px, -1 => 6 */
  const char* standard_font_family;   /* utf-8, null => "Times New Roman" */
  const char* fixed_font_family;      /* null => "Courier New" */
  const char* serif_font_family;      /* null => "Times New Roman" */
  const char* sans_serif_font_family; /* null => "Arial" */
  const char* cursive_font_family;    /* null => "Comic Sans MS" */
  const char* fantasy_font_family;    /* null => "Impact" */
} TinyFontConfig;

typedef struct {
  unsigned struct_size;      /* set to sizeof(TinyConfig) */
  TinyLogFn log_fn;          /* optional */
  void* log_user;
  TinyLogLevel log_level;
  /* v0.3 (append-only; the struct_size check gates them) */
  const TinyFontConfig* fonts;   /* optional */
  const char* user_agent;        /* optional utf-8; default is a Chrome/49-compatible string */
  const char* locale;            /* optional BCP 47 ("zh-CN"); default = system UI locale */
  const char* accept_languages;  /* optional Accept-Language value; default derived from locale */
  const char* data_dir;          /* optional utf-8 dir for cookies + localStorage; null = memory only */
  double device_scale_factor;    /* 0 => follow the system DPI scale */
  int remote_debugging_port;     /* 0 => off; -1 = pick a free loopback port */
  /* proxy for http(s): null = system (Internet Explorer) settings, "" =
   * direct, otherwise "host:port" */
  const char* proxy;
  /* 1: windows created by the window layer stay hidden (test farms) */
  int headless;
} TinyConfig;

TINY_API tiny_status tinyInitialize(const TinyConfig* config);
TINY_API tiny_status tinyShutdown(void);

/* ---- last error (read-only, valid until next tiny call) ---- */
typedef struct {
  tiny_status code;
  const char* file;          /* static storage */
  int line;
  char message[256];
} TinyError;

TINY_API tiny_status tinyGetLastError(const TinyError** out);

/* ---- core: offscreen web view ---- */
typedef struct TinyWebView TinyWebView;

/* loading_state values */
enum { TINY_LOAD_IDLE = 0, TINY_LOAD_LOADING = 1, TINY_LOAD_DONE = 2 };

/* ---- context menu (see on_context_menu) ---- */
enum {
  TINY_MENU_ITEM = 0,      /* enabled, checked: flags */
  TINY_MENU_CHECK = 1,     /* checked: flag */
  TINY_MENU_SEPARATOR = 2,
  TINY_MENU_SUBMENU = 3    /* not supported by the default menu yet */
};
typedef struct {
  int type;                 /* TINY_MENU_* */
  const char* utf8_label;   /* null for separators */
  int enabled;
  int checked;
  int action;               /* identifier: Blink edit command id + media flags (see TINY_MENU_ACTION_*) */
} TinyContextMenuItem;
/* action ids of the standard items (what tinyWebViewContextMenuAction and
 * the host's on_context_menu handler exchange) */
enum {
  TINY_ACTION_UNDO = 1, TINY_ACTION_REDO = 2, TINY_ACTION_CUT = 3,
  TINY_ACTION_COPY = 4, TINY_ACTION_PASTE = 5, TINY_ACTION_DELETE = 6,
  TINY_ACTION_SELECT_ALL = 7, TINY_ACTION_OPEN_LINK = 8,
  TINY_ACTION_COPY_LINK = 9, TINY_ACTION_COPY_IMAGE = 10,
  TINY_ACTION_RELOAD = 11, TINY_ACTION_BACK = 12, TINY_ACTION_FORWARD = 13,
  TINY_ACTION_INSPECT = 14,
  TINY_ACTION_CUSTOM_BASE = 1000  /* + index: item supplied by the page */
};

struct TinyContextMenu {
  int x, y;                      /* view coordinates */
  int item_count;
  const TinyContextMenuItem* items;
  const char* utf8_selected_text;  /* null when empty */
  const char* utf8_link_url;       /* null when not on a link */
  const char* utf8_image_url;      /* null when not on an image */
  int is_editable;                 /* focused element is a text control/contenteditable */
};

/* ---- delegate callbacks (all optional; every field appended after v0.2 is
 * guarded by struct_size, so a v0.2 delegate keeps working) ---- */
typedef struct {
  unsigned struct_size;      /* set to sizeof(TinyWebViewDelegate) */
  void* user;
  void (*on_loading_state)(void* user, int state, int progress);
  void (*on_title)(void* user, const char* utf8_title);
  void (*on_url)(void* user, const char* utf8_url);
  void (*on_cursor)(void* user, int cursor_id);  /* blink WebCursorInfo::Type */
  void (*on_console)(void* user, int level, const char* utf8_msg,
                     const char* utf8_source, int line);
  void (*on_destroying)(void* user);
  /* v0.3 */
  void (*on_tooltip)(void* user, const char* utf8_text);  /* null text = hide */
  /* return 1 if handled; when not handled the window layer shows a native
   * menu and reports the chosen action back through tinyWebViewContextMenuAction */
  int (*on_context_menu)(void* user, const TinyContextMenu* menu);
  int (*on_alert)(void* user, const char* utf8_message);          /* return 1 if handled */
  int (*on_confirm)(void* user, const char* utf8_message, int* result);
  int (*on_prompt)(void* user, const char* utf8_message,
                   const char* utf8_default, char** out_value);  /* *out_value: malloc'd utf-8 */
  /* <input type=file>: fill *out_paths with malloc'd "path1\0path2\0\0" and
   * *out_count with the number of paths; return 1 if handled (0 = cancel too:
   * set *out_count = 0). Returning 0 lets the kernel ask the window layer for
   * a native dialog, which cancels when there is none. */
  int (*on_file_chooser)(void* user, int allow_multiple,
                         const char* utf8_accept_types, char** out_paths,
                         int* out_count);
  /* window.open / target=_blank: return a new view (created by the host) or
   * null to deny. The new view is loaded by the kernel. */
  TinyWebView* (*on_create_view)(void* user, int width, int height);
  void (*on_load_error)(void* user, const char* utf8_url, int is_provisional,
                        int error_code, const char* utf8_description);
  /* an editable got/lost the caret, or the caret moved: view coordinates in
   * device pixels; height 0 = no editable focused. Used to place IME UI. */
  void (*on_ime_caret)(void* user, int x, int y, int height);
  /* the page asked to close its own window (window.close()): the host
   * decides; the window layer destroys the window */
  void (*on_close)(void* user);
  /* v0.4: the USER asked to close the window showing this view (title bar X,
   * Alt+F4, the taskbar). Return 1 to let it, 0 to keep it open - typically
   * to confirm first and destroy the window later. Only asked for a view
   * owned by a TinyWebWindow; a window.close() from the page does not go
   * through here. */
  int (*on_window_closing)(void* user);
} TinyWebViewDelegate;

typedef struct {
  unsigned struct_size;      /* set to sizeof(TinyWebViewConfig) */
  int width;                 /* device pixels */
  int height;
  int transparent;
  double device_scale_factor;  /* 0 => the value from TinyConfig (default: system) */
  const TinyWebViewDelegate* delegate;   /* borrowed, must outlive the view */
} TinyWebViewConfig;

typedef struct {
  unsigned struct_size;      /* set to sizeof(TinyTickReport) */
  int needs_paint;
  int loading_state;
  int progress;
} TinyTickReport;

typedef struct {
  unsigned struct_size;      /* set to sizeof(TinyPaintInfo) */
  void* buffer;              /* BGRA, caller allocated, width*stride >= height*stride */
  int width;                 /* device pixels */
  int height;
  int stride_bytes;
  /* out params (dirty region of this paint): */
  int dirty_x, dirty_y, dirty_w, dirty_h;
} TinyPaintInfo;

TINY_API TinyWebView* tinyWebViewCreate(const TinyWebViewConfig* config);
TINY_API tiny_status tinyWebViewDestroy(TinyWebView* view);
TINY_API tiny_status tinyWebViewResize(TinyWebView* view, int w, int h);
TINY_API tiny_status tinyWebViewTick(TinyWebView* view, TinyTickReport* out);
TINY_API tiny_status tinyWebViewPaint(TinyWebView* view, TinyPaintInfo* io);
/* CSS px = device px / scale */
TINY_API double tinyWebViewGetDeviceScaleFactor(TinyWebView* view);

/* load / script */
TINY_API tiny_status tinyWebViewLoadHTML(TinyWebView* view,
                                         const char* utf8_html,
                                         const char* utf8_base_url);
TINY_API tiny_status tinyWebViewLoadURL(TinyWebView* view,
                                        const char* utf8_url);
TINY_API tiny_status tinyWebViewStop(TinyWebView* view);
TINY_API tiny_status tinyWebViewReload(TinyWebView* view);
TINY_API tiny_status tinyWebViewRunJS(TinyWebView* view,
                                      const char* utf8_source,
                                      char** out_result_json);
TINY_API void tinyFreeString(char* s);
/* Memory the kernel will free itself (TinyBoundFn results, on_prompt /
 * on_file_chooser output) is documented as "malloc'd". That is only the
 * same heap when the embedder shares the kernel's CRT: a Node.js addon
 * never does (other toolset, static CRT). Allocate such buffers here and
 * the free() happens in the kernel's own heap. */
TINY_API char* tinyAllocString(size_t size);
/* Blink editing command by name: "Copy", "Cut", "Paste", "SelectAll", "Undo",
 * "Redo", "Delete", "DeleteBackward", "InsertTab" ... */
TINY_API tiny_status tinyWebViewExecuteCommand(TinyWebView* view,
                                               const char* utf8_command);

/* ---- input injection ----
 * Coordinates are device pixels; the kernel scales to CSS px. */
enum { TINY_MOUSE_DOWN = 0, TINY_MOUSE_UP = 1, TINY_MOUSE_MOVE = 2 };
enum { TINY_BUTTON_NONE = -1, TINY_BUTTON_LEFT = 0, TINY_BUTTON_MIDDLE = 1,
       TINY_BUTTON_RIGHT = 2 };
/* modifier bits: numeric values equal blink::WebInputEvent::Modifiers */
enum {
  TINY_MOD_SHIFT = 1 << 0,
  TINY_MOD_CTRL = 1 << 1,
  TINY_MOD_ALT = 1 << 2,
  TINY_MOD_META = 1 << 3,
  TINY_MOD_KEYPAD = 1 << 4,
  TINY_MOD_AUTOREPEAT = 1 << 5,
  TINY_MOD_LEFT_BTN = 1 << 6,
  TINY_MOD_MIDDLE_BTN = 1 << 7,
  TINY_MOD_RIGHT_BTN = 1 << 8,
  TINY_MOD_CAPSLOCK = 1 << 9,
  TINY_MOD_NUMLOCK = 1 << 10,
  /* WM_SYSKEYDOWN / WM_SYSCHAR / WM_IME_CHAR family (Alt+key, system keys) */
  TINY_MOD_SYSTEM_KEY = (unsigned)1 << 31
};
TINY_API tiny_status tinyWebViewMouseEvent(TinyWebView* view, int type,
                                           int x, int y, int button,
                                           unsigned mods);
TINY_API tiny_status tinyWebViewMouseLeave(TinyWebView* view);
/* host lost the mouse capture (e.g. WM_CAPTURECHANGED) */
TINY_API tiny_status tinyWebViewMouseCaptureLost(TinyWebView* view);
/* wheel: one tick per WHEEL_DELTA notches (already divided), in either axis;
 * the kernel applies the system "lines per notch" setting (px per tick). */
TINY_API tiny_status tinyWebViewWheelEvent(TinyWebView* view, double dx_ticks,
                                           double dy_ticks, int x, int y,
                                           unsigned mods);
/* keyboard: Win32 -> Blink mapping done by the kernel (see docs). Deliver
 *   WM_KEYDOWN/WM_SYSKEYDOWN -> KeyRawEvent(TINY_KEY_DOWN, vk, lparam)
 *   WM_CHAR/WM_SYSCHAR/WM_IME_CHAR -> CharEvent(wparam)
 *   WM_KEYUP/WM_SYSKEYUP -> KeyRawEvent(TINY_KEY_UP, vk, lparam)            */
enum { TINY_KEY_DOWN = 0, TINY_KEY_UP = 1 };
TINY_API tiny_status tinyWebViewKeyRawEvent(TinyWebView* view, int type,
                                            unsigned vk, unsigned native_lparam,
                                            unsigned mods);
TINY_API tiny_status tinyWebViewCharEvent(TinyWebView* view,
                                          unsigned utf16_unit, unsigned mods);
/* legacy convenience: type TINY_KEY_DOWN/UP, vk = VK_ code. Characters typed
 * through `ch` are delivered as a Char event after a RawKeyDown. */
TINY_API tiny_status tinyWebViewKeyEvent(TinyWebView* view, int type,
                                         unsigned vk, unsigned ch,
                                         unsigned mods);
TINY_API tiny_status tinyWebViewFocusEvent(TinyWebView* view, int focused);
/* IME (inline composition rendered by Blink itself):
 *   set: preedit text + caret index (utf-16 units) inside it
 *   commit: final text replaces the composition
 *   cancel: drop the composition */
TINY_API tiny_status tinyWebViewImeSetComposition(TinyWebView* view,
                                                  const char* utf8_text,
                                                  int caret_index);
TINY_API tiny_status tinyWebViewImeCommit(TinyWebView* view,
                                          const char* utf8_text);
TINY_API tiny_status tinyWebViewImeCancel(TinyWebView* view);
/* true while a composition is active */
TINY_API int tinyWebViewImeIsComposing(TinyWebView* view);
/* text input type of the focused element: 0 none, 1 text, 2 search, 3 email,
 * 4 number, 4+ see blink WebTextInputType (passed through) */
TINY_API int tinyWebViewGetTextInputType(TinyWebView* view);

/* context menu follow-up from a host menu: run the picked item.
 * action = TinyContextMenuItem.action */
TINY_API tiny_status tinyWebViewContextMenuAction(TinyWebView* view,
                                                  int action);

/* ---- window layer (Win32 convenience, optional) ---- */
typedef struct TinyWebWindow TinyWebWindow;

typedef struct {
  unsigned struct_size;      /* set to sizeof(TinyWebWindowConfig) */
  int x, y;                  /* CW_USEDEFAULT when 0 */
  int width, height;         /* CLIENT area in device pixels */
  const char* utf8_title;
  void* parent_hwnd;         /* optional HWND */
  /* v0.4: 1 = no caption and no border: a plain popup that still has a
   * taskbar button, Alt+F4 and minimize. With no position given it is
   * centered on the primary monitor instead of the system's cascade. */
  int frameless;
  double device_scale_factor;  /* 0 => TinyConfig / system */
  /* 1: width/height are CSS pixels and get scaled by the device scale
   * factor (so a 1000x560 window is 1000 CSS px wide on any DPI) */
  int size_is_logical;
  const TinyWebViewDelegate* delegate;
  /* v0.4: 1 = the window is a layered window with per-pixel alpha: what the
   * page leaves unpainted shows the desktop through, so a page can draw its
   * own rounded corners. The view is created transparent. Nothing is visible
   * until the first frame. Usually combined with frameless. */
  int transparent;
} TinyWebWindowConfig;

TINY_API TinyWebWindow* tinyWebWindowCreate(const TinyWebWindowConfig* config);
TINY_API tiny_status tinyWebWindowDestroy(TinyWebWindow* win);
TINY_API TinyWebView* tinyWebWindowGetWebView(TinyWebWindow* win);
TINY_API void* tinyWebWindowGetHandle(TinyWebWindow* win);  /* HWND */
TINY_API tiny_status tinyWebWindowShow(TinyWebWindow* win, int show);
TINY_API tiny_status tinyWebWindowMove(TinyWebWindow* win, int x, int y,
                                       int w, int h);
/* sets the title bar text and the window icon (null = keep) */
TINY_API tiny_status tinyWebWindowSetTitle(TinyWebWindow* win,
                                           const char* utf8_title);
/* the last text the page asked to show as a tooltip (or null); the window
 * layer shows it itself, this is for hosts embedding the offscreen view */
TINY_API tiny_status tinyWebViewGetTooltip(TinyWebView* view,
                                           const char** out_utf8);
/* pumps every live window once (host loop integration point) */
TINY_API tiny_status tinyWebWindowPumpOnce(void);
/* blocks until all windows are closed */
TINY_API tiny_status tinyWebWindowRunMessageLoop(void);

/* ---- debug (M4) ---- */
typedef enum { TINY_DEVTOOLS_WINDOW = 0 } TinyDevToolsMode;
typedef void (*TinyDevToolsMessageFn)(void* user, const char* utf8_json);

/* raw CDP session: attach, dispatch one JSON command, detach. Responses and
 * events arrive on the callback during Tick/Pump. */
TINY_API tiny_status tinyWebViewDevToolsAttach(TinyWebView* view,
                                               TinyDevToolsMessageFn on_message,
                                               void* user);
TINY_API tiny_status tinyWebViewDevToolsDispatch(TinyWebView* view,
                                                 const char* utf8_json);
TINY_API tiny_status tinyWebViewDevToolsDetach(TinyWebView* view);

/* native function binding (M6): window[name] becomes a JS function whose
 * arguments are marshalled as a JSON array; return a JSON value expression
 * (malloc'd, or tinyAllocString when the embedder has its own CRT) or null
 * for undefined. Freed by the kernel. */
typedef char* (*TinyBoundFn)(void* user, const char* args_json);
TINY_API tiny_status tinyWebViewBindFunction(TinyWebView* view,
                                             const char* name,
                                             TinyBoundFn fn, void* user);

/* DevTools front-end in a window rendered by this kernel (dogfood mode). */
TINY_API tiny_status tinyWebViewOpenDevTools(TinyWebView* view,
                                             TinyDevToolsMode mode);
/* the view that renders the DevTools front-end of |view| (null until the
 * DevTools window is open); lets a host drive or test the front-end itself */
TINY_API TinyWebView* tinyWebViewGetDevToolsView(TinyWebView* view);

/* ---- remote debugging (Chrome DevTools Protocol over WebSocket) ----
 * Enabled by TinyConfig.remote_debugging_port. Any Chrome DevTools front-end
 * (chrome://inspect, "Open dedicated DevTools for Node" pages, VS Code,
 * puppeteer-style clients) can then attach to
 *   ws://127.0.0.1:<port>/devtools/page/<target_id>
 * and GET http://127.0.0.1:<port>/json/list enumerates the targets. */
TINY_API int tinyGetRemoteDebuggingPort(void);
/* "127.0.0.1:<port>" (malloc'd) or an error when remote debugging is off */
TINY_API tiny_status tinyGetRemoteDebuggingAddress(char** out_addr);
/* webSocketDebuggerUrl of this view (malloc'd) */
TINY_API tiny_status tinyWebViewGetRemoteDebuggingUrl(TinyWebView* view,
                                                      char** out_url);

/* diagnostics: TINY_STAT_DEVTOOLS_EMBEDDER_MSGS = 1 */
TINY_API tiny_status tinyGetStat(int id, long long* out_value);

#ifdef __cplusplus
}  /* extern "C" */
#endif

#endif  /* TINY_H_ */

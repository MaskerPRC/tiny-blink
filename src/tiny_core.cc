/* tiny runtime + C API layer (backend-agnostic).
 *
 * The webview backend is selected at build time: stand-in for the skeleton
 * "tiny" target, blink for "tiny_full" (TINY_WITH_BLINK).
 */

#include "tiny_internal.h"

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

#include <windows.h>

namespace tiny {
namespace internal {

Runtime* g_runtime = nullptr;

void Trace(const char* msg, const char* file, int line) {
  if (g_runtime && g_runtime->log_fn &&
      g_runtime->log_level <= TINY_LOG_INFO) {
    g_runtime->log_fn(g_runtime->log_user, TINY_LOG_INFO, msg, file, line);
  }
}

static TinyError g_last_error = { TINY_OK, nullptr, 0, "" };

void SetError(tiny_status code, const char* file, int line, const char* fmt, ...) {
  g_last_error.code = code;
  g_last_error.file = file;
  g_last_error.line = line;
  va_list args;
  va_start(args, fmt);
  _vsnprintf(g_last_error.message, sizeof(g_last_error.message), fmt, args);
  va_end(args);
  if (g_runtime && g_runtime->log_fn && g_runtime->log_level <= TINY_LOG_ERROR) {
    g_runtime->log_fn(g_runtime->log_user, TINY_LOG_ERROR, g_last_error.message,
                      file, line);
  }
}

void ClearError() {
  g_last_error.code = TINY_OK;
  g_last_error.file = nullptr;
  g_last_error.line = 0;
  g_last_error.message[0] = '\0';
}

static bool OnHomeThread() {
  return g_runtime && GetCurrentThreadId() == g_runtime->init_thread_id;
}

static bool g_shutdown_done = false;  /* blink 49 cannot come up twice in a process */

}  // namespace internal
}  // namespace tiny

using namespace tiny::internal;

/* ---------------------------------------------------------------- runtime */

extern "C" TINY_API tiny_status tinyGetVersion(int* major, int* minor,
                                               int* patch, const char** tag) {
  if (major) *major = TINY_VERSION_MAJOR;
  if (minor) *minor = TINY_VERSION_MINOR;
  if (patch) *patch = TINY_VERSION_PATCH;
  if (tag) *tag = TINY_VERSION_TAG;
  return TINY_OK;
}

extern "C" TINY_API tiny_status tinyInitialize(const TinyConfig* config) {
  ClearError();
  if (g_runtime) {
    g_runtime->ref_count++;
    return TINY_OK;  /* idempotent, refcounted */
  }
#ifdef TINY_WITH_BLINK
  if (g_shutdown_done) {
    SetError(TINY_ERR_UNSUPPORTED, __FILE__, __LINE__,
             "the engine was shut down in this process; blink 49 cannot be "
             "re-initialized - start a new process");
    return TINY_ERR_UNSUPPORTED;
  }
#endif
  if (!config || config->struct_size != sizeof(TinyConfig)) {
    SetError(TINY_ERR_INVALID_ARG, __FILE__, __LINE__,
             "config required with struct_size=sizeof(TinyConfig)");
    return TINY_ERR_INVALID_ARG;
  }
  g_runtime = new(std::nothrow) Runtime();
  if (!g_runtime) return TINY_ERR_OUT_OF_MEMORY;
  g_runtime->ref_count = 1;
  g_runtime->init_thread_id = GetCurrentThreadId();
  g_runtime->log_fn = config->log_fn;
  g_runtime->log_user = config->log_user;
  g_runtime->log_level = config->log_level ? config->log_level : TINY_LOG_INFO;
  /* v0.3 configuration: copied so the host may free its strings right after
   * tinyInitialize returns. */
  if (config->user_agent) g_runtime->user_agent = config->user_agent;
  if (config->locale) g_runtime->locale = config->locale;
  if (config->accept_languages) g_runtime->accept_languages = config->accept_languages;
  if (config->data_dir) g_runtime->data_dir = config->data_dir;
  g_runtime->device_scale_factor = config->device_scale_factor;
  g_runtime->remote_debugging_port = config->remote_debugging_port;
  g_runtime->proxy = config->proxy ? config->proxy : "system";
  if (config->proxy && !*config->proxy) g_runtime->proxy = "direct";
  g_runtime->headless = config->headless != 0;
  if (config->fonts) g_runtime->fonts = *config->fonts;
  else memset(&g_runtime->fonts, 0, sizeof(g_runtime->fonts));
#ifdef TINY_WITH_BLINK
  EngineInit();
#endif
  TINY_TRACE("tiny runtime initialized");
  return TINY_OK;
}

extern "C" TINY_API tiny_status tinyShutdown(void) {
  ClearError();
  if (!g_runtime) {
    SetError(TINY_ERR_NOT_INITIALIZED, __FILE__, __LINE__, "not initialized");
    return TINY_ERR_NOT_INITIALIZED;
  }
  if (!OnHomeThread()) {
    SetError(TINY_ERR_WRONG_THREAD, __FILE__, __LINE__, "shutdown on foreign thread");
    return TINY_ERR_WRONG_THREAD;
  }
  if (--g_runtime->ref_count == 0) {
#ifdef TINY_WITH_BLINK
    EngineShutdown();
    g_shutdown_done = true;
#endif
    TINY_TRACE("tiny runtime released");
    delete g_runtime;
    g_runtime = nullptr;
  }
  return TINY_OK;
}

extern "C" TINY_API tiny_status tinyGetLastError(const TinyError** out) {
  if (!out) return TINY_ERR_INVALID_ARG;
  *out = &g_last_error;
  return TINY_OK;
}

/* ---------------------------------------------------------------- webview */

static tiny_status CheckView(TinyWebView* view) {
  if (!g_runtime) {
    SetError(TINY_ERR_NOT_INITIALIZED, __FILE__, __LINE__, "not initialized");
    return TINY_ERR_NOT_INITIALIZED;
  }
  if (!OnHomeThread()) {
    SetError(TINY_ERR_WRONG_THREAD, __FILE__, __LINE__, "foreign thread");
    return TINY_ERR_WRONG_THREAD;
  }
  if (!view || view->header.dead || view->header.magic != kHandleMagic) {
    SetError(TINY_ERR_HANDLE_DEAD, __FILE__, __LINE__, "webview handle dead");
    return TINY_ERR_HANDLE_DEAD;
  }
  return TINY_OK;
}

extern "C" TINY_API TinyWebView* tinyWebViewCreate(
    const TinyWebViewConfig* config) {
  ClearError();
  if (!g_runtime) {
    SetError(TINY_ERR_NOT_INITIALIZED, __FILE__, __LINE__, "not initialized");
    return nullptr;
  }
  if (!OnHomeThread()) {
    SetError(TINY_ERR_WRONG_THREAD, __FILE__, __LINE__, "foreign thread");
    return nullptr;
  }
  if (!config || config->struct_size != sizeof(TinyWebViewConfig) ||
      config->width <= 0 || config->height <= 0) {
    SetError(TINY_ERR_INVALID_ARG, __FILE__, __LINE__, "bad WebViewConfig");
    return nullptr;
  }
#ifdef TINY_WITH_BLINK
  WebViewImpl* impl = CreateBlinkWebView(config);
#else
  WebViewImpl* impl = CreateStandInWebView(config->width, config->height,
                                           config->delegate);
#endif
  if (!impl) return nullptr;
  TinyWebView* v = new(std::nothrow) TinyWebView();
  if (!v) {
    impl->Destroy();
    delete impl;
    SetError(TINY_ERR_OUT_OF_MEMORY, __FILE__, __LINE__, "alloc");
    return nullptr;
  }
  v->header.magic = kHandleMagic;
  v->header.dead = false;
  v->impl = impl;
  v->delegate = config->delegate;
  return v;
}

extern "C" TINY_API tiny_status tinyWebViewDestroy(TinyWebView* view) {
  tiny_status s = CheckView(view);
  if (s != TINY_OK) return s;
  if (view->delegate && view->delegate->on_destroying &&
      view->delegate->struct_size >=
          offsetof(TinyWebViewDelegate, on_destroying) + sizeof(void*))
    view->delegate->on_destroying(view->delegate->user);
  view->header.dead = true;
  view->impl->Destroy();
  delete view->impl;
  delete view;
  return TINY_OK;
}

#define TINY_VIEW_FN(name, decl, call)                          \
  extern "C" TINY_API tiny_status name decl {                   \
    tiny_status s = CheckView(view);                            \
    if (s != TINY_OK) return s;                                 \
    ClearError();                                               \
    return view->impl->call;                                    \
  }

TINY_VIEW_FN(tinyWebViewResize, (TinyWebView* view, int w, int h), Resize(w, h))
/* tick is the one view call with an effect outside the view: a tick that
 * produced a frame must also get it on screen when a window shows the view,
 * no matter who ran the tick - see UiHooks.view_needs_paint */
extern "C" TINY_API tiny_status tinyWebViewTick(TinyWebView* view,
                                                TinyTickReport* out) {
  tiny_status s = CheckView(view);
  if (s != TINY_OK) return s;
  ClearError();
  s = view->impl->Tick(out);
  if (s == TINY_OK && out && out->needs_paint && g_ui_hooks &&
      g_ui_hooks->view_needs_paint)
    g_ui_hooks->view_needs_paint(view);
  return s;
}
TINY_VIEW_FN(tinyWebViewPaint, (TinyWebView* view, TinyPaintInfo* io), Paint(io))
TINY_VIEW_FN(tinyWebViewLoadHTML,
             (TinyWebView* view, const char* utf8_html, const char* utf8_base_url),
             LoadHTML(utf8_html, utf8_base_url))
TINY_VIEW_FN(tinyWebViewLoadURL, (TinyWebView* view, const char* utf8_url),
             LoadURL(utf8_url))
TINY_VIEW_FN(tinyWebViewBindFunction,
             (TinyWebView* view, const char* name, TinyBoundFn fn, void* user),
             BindFunction(name, fn, user))
TINY_VIEW_FN(tinyWebViewStop, (TinyWebView* view), Stop())
TINY_VIEW_FN(tinyWebViewReload, (TinyWebView* view), Reload())
TINY_VIEW_FN(tinyWebViewRunJS,
             (TinyWebView* view, const char* utf8_source, char** out_result_json),
             RunJS(utf8_source, out_result_json))
TINY_VIEW_FN(tinyWebViewMouseEvent,
             (TinyWebView* view, int type, int x, int y, int button, unsigned mods),
             Mouse(type, x, y, button, mods))
TINY_VIEW_FN(tinyWebViewWheelEvent,
             (TinyWebView* view, double dx, double dy, int x, int y, unsigned mods),
             Wheel(dx, dy, x, y, mods))
TINY_VIEW_FN(tinyWebViewKeyEvent,
             (TinyWebView* view, int type, unsigned vk, unsigned ch, unsigned mods),
             Key(type, vk, ch, mods))
TINY_VIEW_FN(tinyWebViewFocusEvent, (TinyWebView* view, int focused),
             Focus(focused))
TINY_VIEW_FN(tinyWebViewDevToolsAttach,
             (TinyWebView* view, TinyDevToolsMessageFn on_message, void* user),
             DevToolsAttach(on_message, user))
TINY_VIEW_FN(tinyWebViewDevToolsDispatch,
             (TinyWebView* view, const char* utf8_json),
             DevToolsDispatch(utf8_json))
TINY_VIEW_FN(tinyWebViewDevToolsDetach, (TinyWebView* view), DevToolsDetach())
TINY_VIEW_FN(tinyWebViewCharEvent,
             (TinyWebView* view, unsigned utf16_unit, unsigned mods),
             CharEvent(utf16_unit, mods))
TINY_VIEW_FN(tinyWebViewKeyRawEvent,
             (TinyWebView* view, int type, unsigned vk, unsigned native_lparam,
              unsigned mods),
             KeyRaw(type, vk, native_lparam, mods))
TINY_VIEW_FN(tinyWebViewMouseLeave, (TinyWebView* view), MouseLeave())
TINY_VIEW_FN(tinyWebViewMouseCaptureLost, (TinyWebView* view), MouseCaptureLost())
TINY_VIEW_FN(tinyWebViewImeSetComposition,
             (TinyWebView* view, const char* utf8_text, int caret_index),
             ImeSetComposition(utf8_text, caret_index))
TINY_VIEW_FN(tinyWebViewImeCommit, (TinyWebView* view, const char* utf8_text),
             ImeCommit(utf8_text))
TINY_VIEW_FN(tinyWebViewImeCancel, (TinyWebView* view), ImeCancel())
TINY_VIEW_FN(tinyWebViewExecuteCommand, (TinyWebView* view, const char* utf8_command),
             ExecuteCommand(utf8_command))
TINY_VIEW_FN(tinyWebViewContextMenuAction, (TinyWebView* view, int action),
             ContextMenuAction(action))
TINY_VIEW_FN(tinyWebViewGetTooltip, (TinyWebView* view, const char** out_utf8),
             GetTooltip(out_utf8))
TINY_VIEW_FN(tinyWebViewGetRemoteDebuggingUrl, (TinyWebView* view, char** out_url),
             RemoteDebuggingUrl(out_url))

extern "C" TINY_API int tinyWebViewImeIsComposing(TinyWebView* view) {
  if (CheckView(view) != TINY_OK) return 0;
  return view->impl->ImeIsComposing();
}

extern "C" TINY_API int tinyWebViewGetTextInputType(TinyWebView* view) {
  if (CheckView(view) != TINY_OK) return 0;
  return view->impl->TextInputType();
}

extern "C" TINY_API TinyWebView* tinyWebViewGetDevToolsView(TinyWebView* view) {
  if (CheckView(view) != TINY_OK) return nullptr;
  return view->impl->DevToolsView();
}

extern "C" TINY_API double tinyWebViewGetDeviceScaleFactor(TinyWebView* view) {
  if (CheckView(view) != TINY_OK) return 1.0;
  return view->impl->DeviceScaleFactor();
}

extern "C" TINY_API tiny_status tinyWebViewOpenDevTools(TinyWebView* view,
                                                        TinyDevToolsMode mode) {
  tiny_status s = CheckView(view);
  if (s != TINY_OK) return s;
  ClearError();
  if (mode == TINY_DEVTOOLS_WINDOW) return view->impl->OpenDevToolsWindow();
  (void)mode;
  SetError(TINY_ERR_UNSUPPORTED, __FILE__, __LINE__, "unknown devtools mode");
  return TINY_ERR_UNSUPPORTED;
}

/* remote debugging endpoint (tiny_blink.cc); 0 when disabled / stand-in */
namespace tiny { namespace internal { int RemoteDebuggingPort(); } }

extern "C" TINY_API int tinyGetRemoteDebuggingPort(void) {
  return g_runtime ? tiny::internal::RemoteDebuggingPort() : 0;
}

extern "C" TINY_API tiny_status tinyGetRemoteDebuggingAddress(
    char** out_addr) {
  if (!out_addr) return TINY_ERR_INVALID_ARG;
  *out_addr = nullptr;
  int port = tinyGetRemoteDebuggingPort();
  if (port <= 0) {
    SetError(TINY_ERR_UNSUPPORTED, __FILE__, __LINE__,
             "remote debugging is off (TinyConfig.remote_debugging_port)");
    return TINY_ERR_UNSUPPORTED;
  }
  char buf[32];
  _snprintf(buf, sizeof(buf), "127.0.0.1:%d", port);
  *out_addr = new char[strlen(buf) + 1];
  strcpy(*out_addr, buf);
  return TINY_OK;
}

extern "C" TINY_API void tinyFreeString(char* str) {
  if (str) delete[] str;
}

/* the kernel's heap, for buffers the kernel frees (see tiny.h) */
extern "C" TINY_API char* tinyAllocString(size_t size) {
  return static_cast<char*>(malloc(size));
}

/* diag-only helper for the selftest (not part of the stable API) */
extern const char* tinyFeUrlForDiag();

extern "C" TINY_API tiny_status tinyGetStat(int id, long long* out_value) {
  if (!out_value) return TINY_ERR_INVALID_ARG;
#ifdef TINY_WITH_BLINK
  *out_value = GetStat(id);
#else
  *out_value = 0;
#endif
  return TINY_OK;
}

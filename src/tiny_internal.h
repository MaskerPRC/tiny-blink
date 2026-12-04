/* tiny internal declarations - NOT part of the public ABI. */
#ifndef TINY_INTERNAL_H_
#define TINY_INTERNAL_H_

#include <stdint.h>
#include <string>
#include "tiny.h"

#define TINY_VERSION_MAJOR 0
#define TINY_VERSION_MINOR 4
#define TINY_VERSION_PATCH 0
#define TINY_VERSION_TAG "blink49-kernel"

#define TINY_TRACE(msg) tiny::internal::Trace(msg, __FILE__, __LINE__)

namespace blink {
class WebURLLoader;
class WebURLLoaderClient;
class WebURLRequest;
class WebURLResponse;
struct WebURLError;
class WebData;
class WebMessagePortChannel;
class WebTaskRunner;
}

namespace tiny {
namespace internal {

/* set by tiny_core.cc */
struct Runtime {
  unsigned ref_count;
  unsigned long init_thread_id;
  TinyLogFn log_fn;
  void* log_user;
  TinyLogLevel log_level;
  /* v0.3: process-wide configuration (copies of the TinyConfig strings) */
  std::string user_agent;
  std::string locale;
  std::string accept_languages;
  std::string data_dir;
  double device_scale_factor;   /* 0 = follow system */
  int remote_debugging_port;    /* 0 = off */
  std::string proxy;            /* "" = direct; null/empty-of-config = system */
  bool headless;                /* windows stay hidden */
  TinyFontConfig fonts;         /* zeroed fields keep Chrome's defaults */
};
extern Runtime* g_runtime;

void Trace(const char* msg, const char* file, int line);
void SetError(tiny_status code, const char* file, int line, const char* fmt, ...);
void ClearError();

/* handle guard: catches use-after-destroy */
struct HandleHeader {
  uint32_t magic;
  bool dead;
};
static const uint32_t kHandleMagic = 0x54414E59; /* 'TANY' lineage */

/* ---- window layer hooks (tiny_window.cc registers them; a headless host
 * leaves them null and the engine then behaves as "no UI": dialogs return
 * their default answer, file choosers cancel, context menus do nothing). ---- */
struct UiHooks {
  /* returns the chosen action id (TINY_ACTION_*) or 0 when dismissed */
  int (*show_context_menu)(const TinyContextMenu* menu);
  /* native file dialog; fills out_paths/out_count like the delegate */
  int (*run_file_chooser)(int allow_multiple, const char* utf8_accept_types,
                          char** out_paths, int* out_count);
  void (*show_alert)(const char* utf8_message);
  int (*show_confirm)(const char* utf8_message);   /* 1 = OK */
  int (*show_prompt)(const char* utf8_message, const char* utf8_default,
                     char** out_value);            /* 1 = OK */
  /* a tick produced a frame: show it when the view belongs to a window. The
   * window layer registers this so that it does not matter WHO ran the tick
   * (the window's own timer, an embedder's loop, the Node binding's pump):
   * the frame gets on screen either way. */
  void (*view_needs_paint)(TinyWebView* view);
};
extern const UiHooks* g_ui_hooks;

/* ---- webview backend interface ------------------------------------------
 * Two implementations share one C API:
 *   - stand-in (skeleton target): deterministic frame, no chromium deps
 *   - blink (tiny_full target): the real engine
 * Methods added after v0.2 have default bodies so the stand-in keeps
 * compiling and answers TINY_ERR_UNSUPPORTED like the rest of it.
 */
struct WebViewImpl {
  virtual ~WebViewImpl() {}
  virtual void Destroy() = 0;
  virtual tiny_status Resize(int w, int h) = 0;
  virtual tiny_status Tick(TinyTickReport* out) = 0;
  virtual tiny_status Paint(TinyPaintInfo* io) = 0;
  virtual tiny_status LoadHTML(const char* utf8_html,
                               const char* utf8_base_url) = 0;
  virtual tiny_status Stop() = 0;
  virtual tiny_status Reload() = 0;
  virtual tiny_status RunJS(const char* utf8_source, char** out_result) = 0;
  virtual tiny_status Mouse(int type, int x, int y, int button,
                            unsigned mods) = 0;
  virtual tiny_status Wheel(double dx_ticks, double dy_ticks, int x, int y,
                            unsigned mods) = 0;
  virtual tiny_status Key(int type, unsigned vk, unsigned ch, unsigned mods) = 0;
  virtual tiny_status Focus(int focused) = 0;
  virtual tiny_status DevToolsAttach(TinyDevToolsMessageFn on_message,
                                     void* user) = 0;
  virtual tiny_status DevToolsDispatch(const char* utf8_json) = 0;
  virtual tiny_status DevToolsDetach() = 0;
  virtual tiny_status LoadURL(const char* utf8_url) = 0;
  virtual tiny_status BindFunction(const char* name, TinyBoundFn fn,
                                   void* user) = 0;
  virtual tiny_status OpenDevToolsWindow() = 0;
  /* v0.3 */
  virtual tiny_status CharEvent(unsigned utf16_unit, unsigned mods) { return NotWired(); }
  virtual tiny_status KeyRaw(int type, unsigned vk, unsigned native_lparam,
                             unsigned mods) { return NotWired(); }
  virtual tiny_status MouseLeave() { return NotWired(); }
  virtual tiny_status MouseCaptureLost() { return NotWired(); }
  virtual tiny_status ImeSetComposition(const char* utf8_text, int caret_index) { return NotWired(); }
  virtual tiny_status ImeCommit(const char* utf8_text) { return NotWired(); }
  virtual tiny_status ImeCancel() { return NotWired(); }
  virtual int ImeIsComposing() { return 0; }
  virtual int TextInputType() { return 0; }
  virtual tiny_status ExecuteCommand(const char* utf8_command) { return NotWired(); }
  virtual tiny_status ContextMenuAction(int action) { return NotWired(); }
  virtual double DeviceScaleFactor() { return 1.0; }
  virtual TinyWebView* DevToolsView() { return nullptr; }
  virtual tiny_status GetTooltip(const char** out_utf8) { (void)out_utf8; return NotWired(); }
  virtual tiny_status RemoteDebuggingUrl(char** out_url) { (void)out_url; return NotWired(); }

 protected:
  static tiny_status NotWired() {
    SetError(TINY_ERR_UNSUPPORTED, __FILE__, __LINE__, "not wired in this build");
    return TINY_ERR_UNSUPPORTED;
  }
};

}  // namespace internal
}  // namespace tiny

/* public handle layout at GLOBAL scope - completes the C typedef in tiny.h
 * (must not live inside a namespace or ::TinyWebView stays incomplete). */
struct TinyWebView {
  tiny::internal::HandleHeader header;
  tiny::internal::WebViewImpl* impl;
  const TinyWebViewDelegate* delegate;  /* borrowed */
};

inline tiny::internal::WebViewImpl* ImplOf(TinyWebView* v) {
  return v ? v->impl : nullptr;
}

namespace tiny {
namespace internal {

WebViewImpl* CreateStandInWebView(int w, int h,
                                  const TinyWebViewDelegate* delegate);

blink::WebURLLoader* CreateTinyURLLoader();

/* diagnostics stats */
enum {
  TINY_STAT_DEVTOOLS_EMBEDDER_MSGS = 1,
};
int64_t GetStat(int id);

/* engine lifecycle (defined in tiny_blink.cc) */
void EngineInit();
/* Skia pixel memory (tiny_discardable.cc); called by EngineInit */
void InstallDiscardableAllocator();
void EngineShutdown();
/* device scale factor a new view picks when its config says 0 */
double EngineDeviceScale();

/* MessageChannel / MessagePort ends (tiny_messageport.cc): an in-process pair. */
void CreateMessageChannel(class blink::WebMessagePortChannel** channel1,
                          class blink::WebMessagePortChannel** channel2);

/* PNG/JPEG encoder (tiny_encode.cc): BGRA premultiplied pixels -> image bytes.
 * format "png" (default) or "jpeg" with quality 0..100. */
bool EncodeImage(const unsigned char* bgra, int width, int height, const char* format,
                 double quality, std::string* out);

/* DevTools front-end resource fetch (tiny_loader.cc): file:// and tiny://
 * URLs the engine can read itself. */
bool DevToolsLoadResource(const std::string& url, std::string* body);

/* loopback http server (tiny_httpd.cc): start returns the bound port */
int StartHttpServer(int port);
void PumpHttpServer();

/* real network (tiny_net.cc, WinHTTP async) */
bool NetFetchAsync(class blink::WebURLLoader* loader,
                   const class blink::WebURLRequest& request,
                   class blink::WebURLLoaderClient* client, void** out_job);
void NetCancelJob(void* job);
/* synchronous http(s) for sync XHR: blocks in WinHTTP, fills response+data
 * or error. (tiny_net.cc) */
bool NetFetchSync(const blink::WebURLRequest& request,
                  blink::WebURLResponse* response,
                  blink::WebURLError* error, blink::WebData* data);

/* thread-truth pump routing (tiny_blink.cc): deliver loader/net callbacks
 * on the ORIGINATING thread's pump. NOTE: the Task-taking overloads are
 * declared in the .cc files after including WebTaskRunner.h (a nested
 * type cannot be named through a forward-declared class). */
void* CaptureCurrentPump();
void PostToCapturedPumpVoid(void* pump, void* task);

#ifdef TINY_WITH_BLINK
WebViewImpl* CreateBlinkWebView(const TinyWebViewConfig* config);
#endif

}  // namespace internal
}  // namespace tiny

#endif  /* TINY_INTERNAL_H_ */

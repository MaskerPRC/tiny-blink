/* tiny-blink for Node.js - N-API addon over the kernel's C ABI (tiny.h).
 *
 * Plain C N-API, no exceptions (NAPI_DISABLE_CPP_EXCEPTIONS), no
 * node-addon-api. Everything runs on the JS thread that called init():
 * the kernel is main-thread bound (M49 Blink) and surfaces a violation as
 * TINY_ERR_WRONG_THREAD. Engine callbacks (page console, load state, CDP
 * messages...) arrive inside kernel calls (tick, loadURL...); they are
 * queued and dispatched to the JS handlers after the call returns, so a
 * handler may safely call back into the view. Exceptions thrown by a
 * handler are re-thrown through napi_fatal_exception (uncaughtException).
 *
 * Native functions bound into the page (view.bind) are the one exception:
 * the page is executing when the kernel calls us, so the JS function runs
 * synchronously and must not touch the view.
 */
#include <node_api.h>

#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>  /* GetClientRect: a Window's view reports the client area */

#include <string>
#include <vector>

#include "tiny.h"

#define NAPI_CALL(env, call)                                                    \
  do {                                                                          \
    napi_status _st = (call);                                                   \
    if (_st != napi_ok) {                                                       \
      napi_throw_error((env), nullptr, #call " failed");                        \
      return nullptr;                                                           \
    }                                                                           \
  } while (0)

namespace {

enum HandlerKind {
  kConsole = 0, kLoading, kTitle, kUrl, kTooltip, kLoadError, kClose, kImeCaret,
  kContextMenu, kAlert, kConfirm, kPrompt, kFileChooser, kCreateView, kCursor,
  kCdp, kWindowClosing, kHandlerCount
};
const char* const kHandlerNames[kHandlerCount] = {
    "console", "loading", "title", "url", "tooltip", "loadError", "close", "imeCaret",
    "contextMenu", "alert", "confirm", "prompt", "fileChooser", "createView", "cursor",
    "cdp", "closing"};

struct BoundFn {
  napi_ref fn;
  void* view;
};

struct Window;

struct Event {
  int kind;
  std::string s0, s1, s2, s3;
  int i0, i1, i2;
};

struct View {
  napi_env env = nullptr;
  napi_ref wrapper = nullptr;      /* the JS object (weak) */
  TinyWebView* view = nullptr;     /* null until created / borrowed, null once destroyed */
  bool own = true;                 /* destroy on GC (window views are borrowed) */
  Window* window = nullptr;        /* the Window that owns a borrowed view */
  TinyWebViewDelegate dg = {};
  napi_ref handlers[kHandlerCount] = {};
  std::vector<Event> events;
  std::vector<BoundFn*> bound;
  napi_ref paint_buf = nullptr;    /* the BGRA frame buffer handed to JS */
  void* paint_data = nullptr;
  size_t paint_size = 0;
  int width = 0, height = 0;       /* device pixels */
};

struct Window {
  napi_env env = nullptr;
  napi_ref wrapper = nullptr;
  TinyWebWindow* win = nullptr;
  napi_ref view_ref = nullptr;     /* the borrowed View object */
};

napi_ref g_view_ctor = nullptr;

napi_value CtorView(napi_env env) {
  napi_value ctor;
  if (napi_get_reference_value(env, g_view_ctor, &ctor) != napi_ok) return nullptr;
  return ctor;
}

/* exports[name] = function */
napi_status ExportFn(napi_env env, napi_value exports, const char* name, napi_callback cb) {
  napi_value fn;
  napi_status st = napi_create_function(env, name, NAPI_AUTO_LENGTH, cb, nullptr, &fn);
  if (st != napi_ok) return st;
  return napi_set_named_property(env, exports, name, fn);
}

/* ---------------------------------------------------------------- helpers */

napi_value Str(napi_env env, const char* s) {
  napi_value v;
  if (napi_create_string_utf8(env, s ? s : "", NAPI_AUTO_LENGTH, &v) != napi_ok) return nullptr;
  return v;
}
napi_value Int(napi_env env, int i) {
  napi_value v;
  if (napi_create_int32(env, i, &v) != napi_ok) return nullptr;
  return v;
}
napi_value Bool(napi_env env, bool b) {
  napi_value v;
  if (napi_get_boolean(env, b, &v) != napi_ok) return nullptr;
  return v;
}

bool GetUtf8(napi_env env, napi_value value, std::string* out) {
  size_t len = 0;
  if (napi_get_value_string_utf8(env, value, nullptr, 0, &len) != napi_ok) return false;
  out->resize(len);
  if (len && napi_get_value_string_utf8(env, value, &(*out)[0], len + 1, &len) != napi_ok) return false;
  return true;
}

bool GetInt(napi_env env, napi_value value, int* out) {
  return napi_get_value_int32(env, value, out) == napi_ok;
}

/* JSON string literal (utf-8 in, utf-8 out; control characters escaped) */
std::string JsonQuote(const char* s) {
  std::string out = "\"";
  for (const unsigned char* p = reinterpret_cast<const unsigned char*>(s); *p; ++p) {
    unsigned char c = *p;
    if (c == '"' || c == '\\') { out += '\\'; out += static_cast<char>(c); }
    else if (c < 0x20) { char esc[8]; snprintf(esc, sizeof(esc), "\\u%04x", c); out += esc; }
    else out += static_cast<char>(c);
  }
  out += "\"";
  return out;
}

/* JSON.parse(text); on a syntax error the exception is cleared and an empty
 * object returned (the texts come from us, so this is a bug guard) */
napi_value ParseJson(napi_env env, const char* text) {
  napi_value global, json, parse, arg, parsed, undefined;
  napi_get_undefined(env, &undefined);
  napi_create_object(env, &parsed);
  if (napi_get_global(env, &global) != napi_ok) return parsed;
  if (napi_get_named_property(env, global, "JSON", &json) != napi_ok) return parsed;
  if (napi_get_named_property(env, json, "parse", &parse) != napi_ok) return parsed;
  if (napi_create_string_utf8(env, text ? text : "{}", NAPI_AUTO_LENGTH, &arg) != napi_ok) return parsed;
  if (napi_call_function(env, json, parse, 1, &arg, &parsed) != napi_ok) {
    napi_get_and_clear_last_exception(env, &undefined);
    napi_create_object(env, &parsed);
  }
  return parsed;
}

int FindHandler(const char* name) {
  for (int i = 0; i < kHandlerCount; ++i)
    if (strcmp(name, kHandlerNames[i]) == 0) return i;
  return -1;
}

View* GetView(napi_env env, napi_callback_info info) {
  napi_value jsthis;
  View* v = nullptr;
  size_t argc = 0;
  if (napi_get_cb_info(env, info, &argc, nullptr, &jsthis, nullptr) != napi_ok) return nullptr;
  if (napi_unwrap(env, jsthis, reinterpret_cast<void**>(&v)) != napi_ok) return nullptr;
  return v;
}

napi_value ThrowStatus(napi_env env, tiny_status st, const char* what) {
  const TinyError* err = nullptr;
  const char* msg = "kernel error";
  char buf[320];
  if (tinyGetLastError(&err) == TINY_OK && err && err->message[0]) msg = err->message;
  snprintf(buf, sizeof(buf), "%s failed: %s (status %d)", what, msg, (int)st);
  napi_throw_error(env, nullptr, buf);
  return nullptr;
}

void Push(View* v, int kind, const char* s0 = nullptr, const char* s1 = nullptr,
          const char* s2 = nullptr, int i0 = 0, int i1 = 0, int i2 = 0) {
  Event e;
  e.kind = kind;
  if (s0) e.s0 = s0;
  if (s1) e.s1 = s1;
  if (s2) e.s2 = s2;
  e.i0 = i0;
  e.i1 = i1;
  e.i2 = i2;
  v->events.push_back(e);
}

void Emit(View* v, const Event& e) {
  napi_env env = v->env;
  napi_value fn;
  if (!v->handlers[e.kind] || napi_get_reference_value(env, v->handlers[e.kind], &fn) != napi_ok || !fn)
    return;
  napi_value argv[8];
  size_t argc = 0;
  switch (e.kind) {
    case kConsole: argv[0] = Int(env, e.i0); argv[1] = Str(env, e.s0.c_str()); argv[2] = Str(env, e.s1.c_str()); argv[3] = Int(env, e.i1); argc = 4; break;
    case kLoading: argv[0] = Int(env, e.i0); argv[1] = Int(env, e.i1); argc = 2; break;
    case kTitle:
    case kUrl:
    case kAlert:
    case kConfirm:
    case kPrompt: argv[0] = Str(env, e.s0.c_str()); argc = 1; break;
    case kTooltip:
      if (e.i0) argv[0] = Str(env, e.s0.c_str()); else napi_get_null(env, &argv[0]);
      argc = 1; break;
    case kLoadError: argv[0] = Str(env, e.s0.c_str()); argv[1] = Str(env, e.s1.c_str()); argv[2] = Int(env, e.i0); argv[3] = Bool(env, e.i1 != 0); argc = 4; break;
    case kClose: argc = 0; break;
    case kImeCaret: argv[0] = Int(env, e.i0); argv[1] = Int(env, e.i1); argv[2] = Int(env, e.i2); argc = 3; break;
    case kContextMenu: {
      napi_value obj;
      napi_create_object(env, &obj);
      napi_set_named_property(env, obj, "x", Int(env, e.i0));
      napi_set_named_property(env, obj, "y", Int(env, e.i1));
      napi_set_named_property(env, obj, "selectedText", Str(env, e.s0.c_str()));
      napi_set_named_property(env, obj, "linkUrl", Str(env, e.s1.c_str()));
      napi_set_named_property(env, obj, "imageUrl", Str(env, e.s2.c_str()));
      napi_set_named_property(env, obj, "editable", Bool(env, e.i2 != 0));
      napi_set_named_property(env, obj, "items", ParseJson(env, e.s3.c_str()));
      argv[0] = obj; argc = 1; break;
    }
    case kFileChooser: argv[0] = Bool(env, e.i0 != 0); argv[1] = Str(env, e.s0.c_str()); argc = 2; break;
    case kCreateView: argv[0] = Int(env, e.i0); argv[1] = Int(env, e.i1); argc = 2; break;
    case kCursor: argv[0] = Int(env, e.i0); argc = 1; break;
    case kCdp: argv[0] = Str(env, e.s0.c_str()); argc = 1; break;
    default: return;
  }
  napi_value undefined, res;
  napi_get_undefined(env, &undefined);
  napi_status st = napi_call_function(env, undefined, fn, argc, argv, &res);
  if (st == napi_pending_exception) {
    napi_value err;
    napi_get_and_clear_last_exception(env, &err);
    napi_fatal_exception(env, err);
  }
}

/* dispatch what the kernel queued during the last call */
void Drain(View* v) {
  if (v->events.empty()) return;
  std::vector<Event> evs;
  evs.swap(v->events);
  for (size_t i = 0; i < evs.size(); ++i) Emit(v, evs[i]);
}

/* ------------------------------------------------- kernel callbacks -> events */

void OnLoading(void* u, int state, int progress) { Push((View*)u, kLoading, nullptr, nullptr, nullptr, state, progress); }
void OnTitle(void* u, const char* t) { Push((View*)u, kTitle, t); }
void OnUrl(void* u, const char* t) { Push((View*)u, kUrl, t); }
void OnCursor(void* u, int id) { Push((View*)u, kCursor, nullptr, nullptr, nullptr, id); }
void OnConsole(void* u, int level, const char* msg, const char* src, int line) { Push((View*)u, kConsole, msg, src, nullptr, level, line); }
/* the kernel is destroying the view (we called close, GC, or the user closed
 * the window): from here on the pointer is dead; the queued 'close' event
 * tells JS. Never call the kernel from here. */
void OnDestroying(void* u) {
  View* v = (View*)u;
  Push(v, kClose);
  v->view = nullptr;
}
void OnTooltip(void* u, const char* text) { Push((View*)u, kTooltip, text, nullptr, nullptr, text ? 1 : 0); }
int OnContextMenu(void* u, const TinyContextMenu* m) {
  View* v = (View*)u;
  /* the items travel as a JSON array string and are parsed on the JS side */
  std::string items = "[";
  for (int i = 0; i < m->item_count; ++i) {
    const TinyContextMenuItem& it = m->items[i];
    char head[96];
    if (i) items += ",";
    snprintf(head, sizeof(head), "{\"type\":%d,\"label\":", it.type);
    items += head;
    items += JsonQuote(it.utf8_label ? it.utf8_label : "");
    snprintf(head, sizeof(head), ",\"enabled\":%s,\"checked\":%s,\"action\":%d}",
             it.enabled ? "true" : "false", it.checked ? "true" : "false", it.action);
    items += head;
  }
  items += "]";
  Push(v, kContextMenu, m->utf8_selected_text, m->utf8_link_url, m->utf8_image_url, m->x, m->y, m->is_editable);
  v->events.back().s3 = items;
  return v->handlers[kContextMenu] ? 1 : 0;
}
/* dialogs: answered immediately (alert ok, confirm false, prompt / file chooser
 * cancelled); the handler is only told about them */
int OnAlert(void* u, const char* m) { Push((View*)u, kAlert, m); return 1; }
int OnConfirm(void* u, const char* m, int* result) { Push((View*)u, kConfirm, m); *result = 0; return 1; }
int OnPrompt(void* u, const char* m, const char* def, char** out) { Push((View*)u, kPrompt, m); *out = nullptr; return 1; }
int OnFileChooser(void* u, int multiple, const char* accept, char** paths, int* count) {
  Push((View*)u, kFileChooser, accept, nullptr, nullptr, multiple);
  *count = 0;
  return 1;
}
TinyWebView* OnCreateView(void* u, int w, int h) { Push((View*)u, kCreateView, nullptr, nullptr, nullptr, w, h); return nullptr; }
void OnLoadError(void* u, const char* url, int provisional, int code, const char* desc) {
  Push((View*)u, kLoadError, url, desc, nullptr, code, provisional);
}
void OnImeCaret(void* u, int x, int y, int h) { Push((View*)u, kImeCaret, nullptr, nullptr, nullptr, x, y, h); }
void OnClose(void* u) { Push((View*)u, kClose); }
/* the user's close (X / Alt+F4): the kernel needs the handler's answer before
 * it can return, so - like CDP messages, unlike every other callback - this
 * one is dispatched from inside the kernel call. false keeps the window. */
int OnWindowClosing(void* u) {
  View* v = (View*)u;
  napi_env env = v->env;
  napi_handle_scope scope;
  if (napi_open_handle_scope(env, &scope) != napi_ok) return 1;
  int allow = 1;
  napi_value fn, undefined, res;
  if (v->handlers[kWindowClosing] &&
      napi_get_reference_value(env, v->handlers[kWindowClosing], &fn) == napi_ok && fn) {
    napi_get_undefined(env, &undefined);
    const napi_status st = napi_call_function(env, undefined, fn, 0, nullptr, &res);
    if (st == napi_ok) {
      napi_value yes;
      if (napi_coerce_to_bool(env, res, &yes) == napi_ok) {
        bool answer = true;
        napi_get_value_bool(env, yes, &answer);
        allow = answer ? 1 : 0;
      }
    } else if (st == napi_pending_exception) {
      napi_value err;
      napi_get_and_clear_last_exception(env, &err);
      napi_fatal_exception(env, err);
    }
  }
  napi_close_handle_scope(env, scope);
  return allow;
}
/* CDP messages are dispatched right away, not queued: while the debugger is
 * paused the kernel spins its own loop inside tick() and only a client that
 * answers the Debugger.paused event from inside that loop ever resumes. The
 * protocol path is built for re-entrancy (commands arriving during delivery
 * are deferred a tick by the kernel). */
void OnCdpMsg(void* u, const char* json) {
  View* v = (View*)u;
  napi_handle_scope scope;
  if (napi_open_handle_scope(v->env, &scope) != napi_ok) return;
  Event e;
  e.kind = kCdp;
  e.s0 = json ? json : "";
  Emit(v, e);
  napi_close_handle_scope(v->env, scope);
}

char* OnBoundFn(void* user, const char* args_json) {
  BoundFn* b = (BoundFn*)user;
  View* v = (View*)b->view;
  napi_env env = v->env;
  napi_handle_scope scope;
  napi_open_handle_scope(env, &scope);
  char* out = nullptr;
  napi_value fn, undefined, global, json, stringified, parsed, res;
  napi_get_reference_value(env, b->fn, &fn);
  napi_get_undefined(env, &undefined);
  /* the kernel hands the arguments as a JSON array string: fn(a, b, ...) */
  parsed = ParseJson(env, args_json ? args_json : "[]");
  napi_value argv[32];
  size_t argc = 1;
  bool is_array = false;
  napi_valuetype t;
  if (napi_typeof(env, parsed, &t) == napi_ok && t == napi_object) {
    if (napi_is_array(env, parsed, &is_array) == napi_ok && is_array) {
      uint32_t n = 0;
      napi_get_array_length(env, parsed, &n);
      argc = n < 32 ? n : 32;
      for (size_t i = 0; i < argc; ++i) napi_get_element(env, parsed, static_cast<uint32_t>(i), &argv[i]);
    }
  }
  if (!is_array) { argc = 1; argv[0] = parsed; }
  napi_status st = napi_call_function(env, undefined, fn, argc, argv, &res);
  if (st == napi_ok) {
    napi_value s;
    napi_get_global(env, &global);
    napi_get_named_property(env, global, "JSON", &json);
    napi_get_named_property(env, json, "stringify", &stringified);
    if (napi_call_function(env, json, stringified, 1, &res, &s) == napi_ok) {
      size_t len = 0;
      if (napi_get_value_string_utf8(env, s, nullptr, 0, &len) == napi_ok) {
        out = tinyAllocString(len + 1);  /* the kernel frees it with its own heap */
        if (out) {
          size_t dummy = 0;
          napi_get_value_string_utf8(env, s, out, len + 1, &dummy);
          out[len] = 0;
        }
      }
    }
  } else if (st == napi_pending_exception) {
    napi_value err;
    napi_get_and_clear_last_exception(env, &err);
    napi_fatal_exception(env, err);
  }
  napi_close_handle_scope(env, scope);
  return out;  /* the kernel frees it */
}

/* ----------------------------------------------------------- View lifetime */

void FinalizeView(napi_env env, void* data, void*) {
  View* v = (View*)data;
  if (v->view && v->own) tinyWebViewDestroy(v->view);
  v->view = nullptr;
  for (int i = 0; i < kHandlerCount; ++i)
    if (v->handlers[i]) napi_delete_reference(env, v->handlers[i]);
  for (size_t i = 0; i < v->bound.size(); ++i) {
    napi_delete_reference(env, v->bound[i]->fn);
    delete v->bound[i];
  }
  if (v->paint_buf) napi_delete_reference(env, v->paint_buf);
  delete v;
}

void FinalizeWindow(napi_env env, void* data, void*) {
  Window* w = (Window*)data;
  if (w->win) {
    tinyWebWindowDestroy(w->win);
    w->win = nullptr;
    napi_value vobj;
    View* bv = nullptr;
    if (w->view_ref && napi_get_reference_value(env, w->view_ref, &vobj) == napi_ok && vobj &&
        napi_unwrap(env, vobj, reinterpret_cast<void**>(&bv)) == napi_ok && bv)
      bv->view = nullptr;
  }
  if (w->view_ref) napi_delete_reference(env, w->view_ref);
  delete w;
}

/* --------------------------------------------------------------- View class */

napi_value ViewCtor(napi_env env, napi_callback_info info) {
  size_t argc = 1;
  napi_value args[1], jsthis;
  napi_get_cb_info(env, info, &argc, args, &jsthis, nullptr);
  View* v = new View();
  v->env = env;
  v->dg.struct_size = sizeof(TinyWebViewDelegate);
  v->dg.user = v;
  v->dg.on_loading_state = &OnLoading;
  v->dg.on_title = &OnTitle;
  v->dg.on_url = &OnUrl;
  v->dg.on_cursor = &OnCursor;
  v->dg.on_console = &OnConsole;
  v->dg.on_destroying = &OnDestroying;
  v->dg.on_tooltip = &OnTooltip;
  v->dg.on_context_menu = &OnContextMenu;
  v->dg.on_alert = &OnAlert;
  v->dg.on_confirm = &OnConfirm;
  v->dg.on_prompt = &OnPrompt;
  v->dg.on_file_chooser = &OnFileChooser;
  v->dg.on_create_view = &OnCreateView;
  v->dg.on_load_error = &OnLoadError;
  v->dg.on_ime_caret = &OnImeCaret;
  v->dg.on_close = &OnClose;
  v->dg.on_window_closing = &OnWindowClosing;

  napi_value opts = argc ? args[0] : nullptr;
  bool borrow = false;
  int width = 800, height = 600;
  bool transparent = false;
  double scale = 0;
  napi_value val;
  if (opts && napi_get_named_property(env, opts, "borrow", &val) == napi_ok) napi_get_value_bool(env, val, &borrow);
  if (opts && napi_get_named_property(env, opts, "width", &val) == napi_ok) napi_get_value_int32(env, val, &width);
  if (opts && napi_get_named_property(env, opts, "height", &val) == napi_ok) napi_get_value_int32(env, val, &height);
  if (opts && napi_get_named_property(env, opts, "transparent", &val) == napi_ok) napi_get_value_bool(env, val, &transparent);
  if (opts && napi_get_named_property(env, opts, "deviceScaleFactor", &val) == napi_ok) {
    napi_valuetype t;
    napi_typeof(env, val, &t);
    if (t == napi_number) napi_get_value_double(env, val, &scale);
  }
  if (napi_wrap(env, jsthis, v, &FinalizeView, nullptr, &v->wrapper) != napi_ok) {
    delete v;
    napi_throw_error(env, nullptr, "napi_wrap failed");
    return nullptr;
  }
  v->own = !borrow;
  if (borrow) return jsthis;  /* a Window lends us its kernel view */
  TinyWebViewConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.struct_size = sizeof(TinyWebViewConfig);
  cfg.width = width;
  cfg.height = height;
  cfg.transparent = transparent ? 1 : 0;
  cfg.device_scale_factor = scale;
  cfg.delegate = &v->dg;
  v->view = tinyWebViewCreate(&cfg);
  if (!v->view) {
    const TinyError* err = nullptr;
    tinyGetLastError(&err);
    napi_throw_error(env, nullptr, err && err->message[0] ? err->message : "tinyWebViewCreate failed");
    return nullptr;
  }
  v->width = width;
  v->height = height;
  return jsthis;
}

#define VIEW_METHOD(name) napi_value name(napi_env env, napi_callback_info info)
#define ARGS(n) size_t argc = (n); napi_value args[(n)]; napi_get_cb_info(env, info, &argc, args, nullptr, nullptr)

/* every method: unwrapped view + must be alive. A dead view still drains its
 * queue first so the 'close' event reaches JS before the error is thrown. */
#define GET_VIEW(what) View* v = GetView(env, info); \
  if (!v) { napi_throw_error(env, nullptr, what ": not a View"); return nullptr; } \
  if (!v->view) { Drain(v); napi_throw_error(env, nullptr, what ": the view is closed"); return nullptr; }

VIEW_METHOD(SetHandler) {
  ARGS(2);
  View* v = GetView(env, info);
  if (!v) { napi_throw_error(env, nullptr, "setHandler: not a View"); return nullptr; }
  std::string name;
  if (!GetUtf8(env, args[0], &name)) { napi_throw_error(env, nullptr, "setHandler: bad name"); return nullptr; }
  int kind = FindHandler(name.c_str());
  if (kind < 0) { napi_throw_error(env, nullptr, "setHandler: unknown handler"); return nullptr; }
  if (v->handlers[kind]) { napi_delete_reference(env, v->handlers[kind]); v->handlers[kind] = nullptr; }
  napi_valuetype t;
  napi_typeof(env, args[1], &t);
  if (t == napi_function) NAPI_CALL(env, napi_create_reference(env, args[1], 1, &v->handlers[kind]));
  return nullptr;
}

VIEW_METHOD(LoadURL) {
  ARGS(1);
  GET_VIEW("loadURL");
  std::string url;
  if (!GetUtf8(env, args[0], &url)) { napi_throw_error(env, nullptr, "loadURL: string expected"); return nullptr; }
  tiny_status st = tinyWebViewLoadURL(v->view, url.c_str());
  Drain(v);
  if (st != TINY_OK) return ThrowStatus(env, st, "loadURL");
  return nullptr;
}

VIEW_METHOD(LoadHTML) {
  ARGS(2);
  GET_VIEW("loadHTML");
  std::string html, base;
  if (!GetUtf8(env, args[0], &html)) { napi_throw_error(env, nullptr, "loadHTML: string expected"); return nullptr; }
  napi_valuetype t;
  if (argc > 1) { napi_typeof(env, args[1], &t); if (t == napi_string) GetUtf8(env, args[1], &base); }
  tiny_status st = tinyWebViewLoadHTML(v->view, html.c_str(), base.empty() ? nullptr : base.c_str());
  Drain(v);
  if (st != TINY_OK) return ThrowStatus(env, st, "loadHTML");
  return nullptr;
}

VIEW_METHOD(Stop) { GET_VIEW("stop"); tiny_status st = tinyWebViewStop(v->view); Drain(v); if (st != TINY_OK) return ThrowStatus(env, st, "stop"); return nullptr; }
VIEW_METHOD(Reload) { GET_VIEW("reload"); tiny_status st = tinyWebViewReload(v->view); Drain(v); if (st != TINY_OK) return ThrowStatus(env, st, "reload"); return nullptr; }

VIEW_METHOD(Resize) {
  ARGS(2);
  GET_VIEW("resize");
  int w = 0, h = 0;
  GetInt(env, args[0], &w);
  GetInt(env, args[1], &h);
  tiny_status st = tinyWebViewResize(v->view, w, h);
  Drain(v);
  if (st != TINY_OK) return ThrowStatus(env, st, "resize");
  v->width = w;
  v->height = h;
  return nullptr;
}

VIEW_METHOD(Tick) {
  GET_VIEW("tick");
  TinyTickReport rep;
  memset(&rep, 0, sizeof(rep));
  rep.struct_size = sizeof(rep);
  tiny_status st = tinyWebViewTick(v->view, &rep);
  Drain(v);
  if (st != TINY_OK) return ThrowStatus(env, st, "tick");
  napi_value obj;
  NAPI_CALL(env, napi_create_object(env, &obj));
  NAPI_CALL(env, napi_set_named_property(env, obj, "needsPaint", Bool(env, rep.needs_paint != 0)));
  NAPI_CALL(env, napi_set_named_property(env, obj, "loadingState", Int(env, rep.loading_state)));
  NAPI_CALL(env, napi_set_named_property(env, obj, "progress", Int(env, rep.progress)));
  return obj;
}

/* paint into a Buffer that stays the same JS object until the size changes */
VIEW_METHOD(Paint) {
  GET_VIEW("paint");
  size_t need = (size_t)v->width * (size_t)v->height * 4;
  if (!v->paint_buf || v->paint_size != need) {
    if (v->paint_buf) { napi_delete_reference(env, v->paint_buf); v->paint_buf = nullptr; }
    napi_value buf;
    NAPI_CALL(env, napi_create_buffer(env, need, &v->paint_data, &buf));
    NAPI_CALL(env, napi_create_reference(env, buf, 1, &v->paint_buf));
    v->paint_size = need;
  }
  TinyPaintInfo pi;
  memset(&pi, 0, sizeof(pi));
  pi.struct_size = sizeof(TinyPaintInfo);
  pi.buffer = v->paint_data;
  pi.width = v->width;
  pi.height = v->height;
  pi.stride_bytes = v->width * 4;
  tiny_status st = tinyWebViewPaint(v->view, &pi);
  Drain(v);
  if (st != TINY_OK) return ThrowStatus(env, st, "paint");
  napi_value buf, obj;
  NAPI_CALL(env, napi_get_reference_value(env, v->paint_buf, &buf));
  NAPI_CALL(env, napi_create_object(env, &obj));
  NAPI_CALL(env, napi_set_named_property(env, obj, "data", buf));
  NAPI_CALL(env, napi_set_named_property(env, obj, "width", Int(env, v->width)));
  NAPI_CALL(env, napi_set_named_property(env, obj, "height", Int(env, v->height)));
  NAPI_CALL(env, napi_set_named_property(env, obj, "stride", Int(env, v->width * 4)));
  napi_value dirty;
  NAPI_CALL(env, napi_create_array(env, &dirty));
  NAPI_CALL(env, napi_set_element(env, dirty, 0, Int(env, pi.dirty_x)));
  NAPI_CALL(env, napi_set_element(env, dirty, 1, Int(env, pi.dirty_y)));
  NAPI_CALL(env, napi_set_element(env, dirty, 2, Int(env, pi.dirty_w)));
  NAPI_CALL(env, napi_set_element(env, dirty, 3, Int(env, pi.dirty_h)));
  NAPI_CALL(env, napi_set_named_property(env, obj, "dirty", dirty));
  return obj;
}

VIEW_METHOD(Eval) {
  ARGS(1);
  GET_VIEW("eval");
  std::string src;
  if (!GetUtf8(env, args[0], &src)) { napi_throw_error(env, nullptr, "eval: string expected"); return nullptr; }
  char* result = nullptr;
  tiny_status st = tinyWebViewRunJS(v->view, src.c_str(), &result);
  Drain(v);
  if (st != TINY_OK) return ThrowStatus(env, st, "eval");
  napi_value out;
  if (result) {
    napi_create_string_utf8(env, result, NAPI_AUTO_LENGTH, &out);
    tinyFreeString(result);
  } else {
    napi_get_undefined(env, &out);
  }
  return out;
}

VIEW_METHOD(Bind) {
  ARGS(2);
  GET_VIEW("bind");
  std::string name;
  if (!GetUtf8(env, args[0], &name)) { napi_throw_error(env, nullptr, "bind: name expected"); return nullptr; }
  napi_valuetype t;
  napi_typeof(env, args[1], &t);
  if (t != napi_function) { napi_throw_error(env, nullptr, "bind: function expected"); return nullptr; }
  BoundFn* b = new BoundFn();
  b->view = v;
  NAPI_CALL(env, napi_create_reference(env, args[1], 1, &b->fn));
  tiny_status st = tinyWebViewBindFunction(v->view, name.c_str(), &OnBoundFn, b);
  if (st != TINY_OK) { napi_delete_reference(env, b->fn); delete b; return ThrowStatus(env, st, "bind"); }
  v->bound.push_back(b);
  return nullptr;
}

VIEW_METHOD(Mouse) {
  ARGS(5);
  GET_VIEW("mouse");
  int type = 2, x = 0, y = 0, button = -1;
  unsigned mods = 0;
  GetInt(env, args[0], &type);
  GetInt(env, args[1], &x);
  GetInt(env, args[2], &y);
  if (argc > 3) GetInt(env, args[3], &button);
  if (argc > 4) { int m = 0; GetInt(env, args[4], &m); mods = (unsigned)m; }
  tiny_status st = tinyWebViewMouseEvent(v->view, type, x, y, button, mods);
  Drain(v);
  if (st != TINY_OK) return ThrowStatus(env, st, "mouse");
  return nullptr;
}
VIEW_METHOD(MouseLeave) { GET_VIEW("mouseLeave"); tiny_status st = tinyWebViewMouseLeave(v->view); Drain(v); if (st != TINY_OK) return ThrowStatus(env, st, "mouseLeave"); return nullptr; }
VIEW_METHOD(Wheel) {
  ARGS(5);
  GET_VIEW("wheel");
  double dx = 0, dy = 0;
  int x = 0, y = 0, m = 0;
  napi_get_value_double(env, args[0], &dx);
  napi_get_value_double(env, args[1], &dy);
  if (argc > 2) GetInt(env, args[2], &x);
  if (argc > 3) GetInt(env, args[3], &y);
  if (argc > 4) GetInt(env, args[4], &m);
  tiny_status st = tinyWebViewWheelEvent(v->view, dx, dy, x, y, (unsigned)m);
  Drain(v);
  if (st != TINY_OK) return ThrowStatus(env, st, "wheel");
  return nullptr;
}
VIEW_METHOD(KeyRaw) {
  ARGS(4);
  GET_VIEW("keyRaw");
  int type = 0;
  unsigned vk = 0, lp = 0, mods = 0;
  GetInt(env, args[0], &type);
  if (argc > 1) GetInt(env, args[1], (int*)&vk);
  if (argc > 2) GetInt(env, args[2], (int*)&lp);
  if (argc > 3) GetInt(env, args[3], (int*)&mods);
  tiny_status st = tinyWebViewKeyRawEvent(v->view, type, vk, lp, mods);
  Drain(v);
  if (st != TINY_OK) return ThrowStatus(env, st, "keyRaw");
  return nullptr;
}
VIEW_METHOD(Char) {
  ARGS(2);
  GET_VIEW("char");
  unsigned unit = 0, mods = 0;
  GetInt(env, args[0], (int*)&unit);
  if (argc > 1) GetInt(env, args[1], (int*)&mods);
  tiny_status st = tinyWebViewCharEvent(v->view, unit, mods);
  Drain(v);
  if (st != TINY_OK) return ThrowStatus(env, st, "char");
  return nullptr;
}
VIEW_METHOD(Key) {
  ARGS(4);
  GET_VIEW("key");
  int type = 0, ch = 0, mods = 0;
  unsigned vk = 0;
  GetInt(env, args[0], &type);
  if (argc > 1) GetInt(env, args[1], (int*)&vk);
  if (argc > 2) GetInt(env, args[2], &ch);
  if (argc > 3) GetInt(env, args[3], &mods);
  tiny_status st = tinyWebViewKeyEvent(v->view, type, vk, (unsigned)ch, (unsigned)mods);
  Drain(v);
  if (st != TINY_OK) return ThrowStatus(env, st, "key");
  return nullptr;
}
VIEW_METHOD(Focus) {
  ARGS(1);
  GET_VIEW("focus");
  bool on = true;
  napi_get_value_bool(env, args[0], &on);
  tiny_status st = tinyWebViewFocusEvent(v->view, on ? 1 : 0);
  Drain(v);
  if (st != TINY_OK) return ThrowStatus(env, st, "focus");
  return nullptr;
}
VIEW_METHOD(ImeSetComposition) {
  ARGS(2);
  GET_VIEW("imeSetComposition");
  std::string text;
  int caret = 0;
  if (!GetUtf8(env, args[0], &text)) { napi_throw_error(env, nullptr, "imeSetComposition: text expected"); return nullptr; }
  if (argc > 1) GetInt(env, args[1], &caret);
  tiny_status st = tinyWebViewImeSetComposition(v->view, text.c_str(), caret);
  Drain(v);
  if (st != TINY_OK) return ThrowStatus(env, st, "imeSetComposition");
  return nullptr;
}
VIEW_METHOD(ImeCommit) {
  ARGS(1);
  GET_VIEW("imeCommit");
  std::string text;
  if (!GetUtf8(env, args[0], &text)) { napi_throw_error(env, nullptr, "imeCommit: text expected"); return nullptr; }
  tiny_status st = tinyWebViewImeCommit(v->view, text.c_str());
  Drain(v);
  if (st != TINY_OK) return ThrowStatus(env, st, "imeCommit");
  return nullptr;
}
VIEW_METHOD(ImeCancel) { GET_VIEW("imeCancel"); tiny_status st = tinyWebViewImeCancel(v->view); Drain(v); if (st != TINY_OK) return ThrowStatus(env, st, "imeCancel"); return nullptr; }
VIEW_METHOD(ImeIsComposing) { GET_VIEW("imeIsComposing"); return Int(env, tinyWebViewImeIsComposing(v->view)); }
VIEW_METHOD(TextInputType) { GET_VIEW("textInputType"); return Int(env, tinyWebViewGetTextInputType(v->view)); }
VIEW_METHOD(Tooltip) {
  GET_VIEW("tooltip");
  const char* t = nullptr;
  tiny_status st = tinyWebViewGetTooltip(v->view, &t);
  if (st != TINY_OK) return ThrowStatus(env, st, "tooltip");
  return t ? Str(env, t) : nullptr;
}
VIEW_METHOD(ExecuteCommand) {
  ARGS(1);
  GET_VIEW("executeCommand");
  std::string cmd;
  if (!GetUtf8(env, args[0], &cmd)) { napi_throw_error(env, nullptr, "executeCommand: string expected"); return nullptr; }
  tiny_status st = tinyWebViewExecuteCommand(v->view, cmd.c_str());
  Drain(v);
  if (st != TINY_OK) return ThrowStatus(env, st, "executeCommand");
  return nullptr;
}
/* run the item the host picked from a contextMenu event (TinyContextMenuItem.action) */
VIEW_METHOD(ContextMenuAction) {
  ARGS(1);
  GET_VIEW("contextMenuAction");
  int action = 0;
  GetInt(env, args[0], &action);
  tiny_status st = tinyWebViewContextMenuAction(v->view, action);
  Drain(v);
  if (st != TINY_OK) return ThrowStatus(env, st, "contextMenuAction");
  return nullptr;
}

/* CDP: attach before loading (M49 registers contexts through instrumentation) */
VIEW_METHOD(DevtoolsAttach) {
  GET_VIEW("devtoolsAttach");
  tiny_status st = tinyWebViewDevToolsAttach(v->view, &OnCdpMsg, v);
  Drain(v);
  if (st != TINY_OK) return ThrowStatus(env, st, "devtoolsAttach");
  return nullptr;
}
VIEW_METHOD(DevtoolsSend) {
  ARGS(1);
  GET_VIEW("devtoolsSend");
  std::string json;
  if (!GetUtf8(env, args[0], &json)) { napi_throw_error(env, nullptr, "devtoolsSend: string expected"); return nullptr; }
  tiny_status st = tinyWebViewDevToolsDispatch(v->view, json.c_str());
  Drain(v);
  if (st != TINY_OK) return ThrowStatus(env, st, "devtoolsSend");
  return nullptr;
}
VIEW_METHOD(DevtoolsDetach) { GET_VIEW("devtoolsDetach"); tiny_status st = tinyWebViewDevToolsDetach(v->view); Drain(v); if (st != TINY_OK) return ThrowStatus(env, st, "devtoolsDetach"); return nullptr; }
VIEW_METHOD(OpenDevTools) {
  GET_VIEW("openDevTools");
  tiny_status st = tinyWebViewOpenDevTools(v->view, TINY_DEVTOOLS_WINDOW);
  Drain(v);
  if (st != TINY_OK) return ThrowStatus(env, st, "openDevTools");
  return nullptr;
}
VIEW_METHOD(RemoteDebuggingUrl) {
  GET_VIEW("remoteDebuggingUrl");
  char* url = nullptr;
  tiny_status st = tinyWebViewGetRemoteDebuggingUrl(v->view, &url);
  if (st != TINY_OK) return ThrowStatus(env, st, "remoteDebuggingUrl");
  napi_value out = Str(env, url ? url : "");
  tinyFreeString(url);  /* the kernel's heap, not ours */
  return out;
}

VIEW_METHOD(GetScale) { GET_VIEW("deviceScaleFactor"); napi_value d; napi_create_double(env, tinyWebViewGetDeviceScaleFactor(v->view), &d); return d; }
VIEW_METHOD(GetSize) {
  GET_VIEW("size");
  int w = v->width, h = v->height;
  if (v->window && v->window->win) {  /* the window's client area decides */
    HWND hwnd = static_cast<HWND>(tinyWebWindowGetHandle(v->window->win));
    RECT rc;
    if (hwnd && GetClientRect(hwnd, &rc)) {
      w = rc.right - rc.left;
      h = rc.bottom - rc.top;
    }
  }
  napi_value obj;
  napi_create_object(env, &obj);
  napi_set_named_property(env, obj, "width", Int(env, w));
  napi_set_named_property(env, obj, "height", Int(env, h));
  return obj;
}
VIEW_METHOD(Close) {
  View* v = GetView(env, info);
  if (!v) { napi_throw_error(env, nullptr, "close: not a View"); return nullptr; }
  if (v->own && v->view) tinyWebViewDestroy(v->view);
  v->view = nullptr;
  v->events.clear();  /* no 'close' echo for an explicit close */
  return nullptr;
}

/* ------------------------------------------------------------- Window class */

napi_value WindowCtor(napi_env env, napi_callback_info info) {
  size_t argc = 1;
  napi_value args[1], jsthis;
  napi_get_cb_info(env, info, &argc, args, &jsthis, nullptr);
  napi_value opts = argc ? args[0] : nullptr;
  /* the View first (borrow mode): its delegate is what the window's view reports through */
  napi_value view_opts, view_obj;
  NAPI_CALL(env, napi_create_object(env, &view_opts));
  NAPI_CALL(env, napi_set_named_property(env, view_opts, "borrow", Bool(env, true)));
  napi_value val;
  if (opts) {
    const char* keys[] = {"deviceScaleFactor", "transparent"};
    for (int i = 0; i < 2; ++i)
      if (napi_get_named_property(env, opts, keys[i], &val) == napi_ok) napi_set_named_property(env, view_opts, keys[i], val);
  }
  NAPI_CALL(env, napi_new_instance(env, CtorView(env), 1, &view_opts, &view_obj));
  View* v = nullptr;
  napi_unwrap(env, view_obj, reinterpret_cast<void**>(&v));
  Window* w = new Window();
  w->env = env;
  NAPI_CALL(env, napi_wrap(env, jsthis, w, &FinalizeWindow, nullptr, &w->wrapper));
  NAPI_CALL(env, napi_create_reference(env, view_obj, 1, &w->view_ref));
  if (v) v->window = w;
  TinyWebWindowConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.struct_size = sizeof(TinyWebWindowConfig);
  cfg.utf8_title = "tiny-blink";
  std::string title;
  napi_valuetype t;
  if (opts) {
    if (napi_get_named_property(env, opts, "x", &val) == napi_ok) GetInt(env, val, &cfg.x);
    if (napi_get_named_property(env, opts, "y", &val) == napi_ok) GetInt(env, val, &cfg.y);
    if (napi_get_named_property(env, opts, "width", &val) == napi_ok) GetInt(env, val, &cfg.width);
    if (napi_get_named_property(env, opts, "height", &val) == napi_ok) GetInt(env, val, &cfg.height);
    if (napi_get_named_property(env, opts, "deviceScaleFactor", &val) == napi_ok) {
      napi_valuetype t;
      napi_typeof(env, val, &t);
      if (t == napi_number) napi_get_value_double(env, val, &cfg.device_scale_factor);
    }
    if (napi_get_named_property(env, opts, "sizeIsLogical", &val) == napi_ok) { bool b = false; napi_get_value_bool(env, val, &b); cfg.size_is_logical = b ? 1 : 0; }
    if (napi_get_named_property(env, opts, "title", &val) == napi_ok) { napi_valuetype t; napi_typeof(env, val, &t); if (t == napi_string) { GetUtf8(env, val, &title); cfg.utf8_title = title.c_str(); } }
    if (napi_get_named_property(env, opts, "parentHwnd", &val) == napi_ok) {
      napi_typeof(env, val, &t);
      if (t == napi_bigint) {
        uint64_t h = 0;
        bool lossless = false;
        napi_get_value_bigint_uint64(env, val, &h, &lossless);
        cfg.parent_hwnd = reinterpret_cast<void*>(static_cast<uintptr_t>(h));
      } else if (t == napi_number) {
        double d = 0;
        napi_get_value_double(env, val, &d);
        cfg.parent_hwnd = reinterpret_cast<void*>(static_cast<uintptr_t>(d));
      }
    }
    if (napi_get_named_property(env, opts, "frameless", &val) == napi_ok) { bool b = false; napi_get_value_bool(env, val, &b); cfg.frameless = b ? 1 : 0; }
    if (napi_get_named_property(env, opts, "transparent", &val) == napi_ok) { bool b = false; napi_get_value_bool(env, val, &b); cfg.transparent = b ? 1 : 0; }
  }
  cfg.delegate = &v->dg;
  w->win = tinyWebWindowCreate(&cfg);
  if (!w->win) {
    const TinyError* err = nullptr;
    tinyGetLastError(&err);
    napi_throw_error(env, nullptr, err && err->message[0] ? err->message : "tinyWebWindowCreate failed");
    return nullptr;
  }
  v->view = tinyWebWindowGetWebView(w->win);
  v->own = false;
  v->width = cfg.width;
  v->height = cfg.height;
  return jsthis;
}

#define GET_WIN(what) Window* w = nullptr; napi_value jsthis_; size_t argc_ = 0; \
  napi_get_cb_info(env, info, &argc_, nullptr, &jsthis_, nullptr); \
  if (napi_unwrap(env, jsthis_, reinterpret_cast<void**>(&w)) != napi_ok || !w) { napi_throw_error(env, nullptr, what ": not a Window"); return nullptr; }

VIEW_METHOD(WinShow) { ARGS(1); GET_WIN("show"); bool on = true; if (argc) napi_get_value_bool(env, args[0], &on); tiny_status st = tinyWebWindowShow(w->win, on ? 1 : 0); if (st != TINY_OK) return ThrowStatus(env, st, "show"); return nullptr; }
VIEW_METHOD(WinMove) { ARGS(4); GET_WIN("move"); int x = 0, y = 0, cw = 0, ch = 0; GetInt(env, args[0], &x); GetInt(env, args[1], &y); GetInt(env, args[2], &cw); GetInt(env, args[3], &ch); tiny_status st = tinyWebWindowMove(w->win, x, y, cw, ch); if (st != TINY_OK) return ThrowStatus(env, st, "move"); return nullptr; }
VIEW_METHOD(WinTitle) { ARGS(1); GET_WIN("setTitle"); std::string t; if (!GetUtf8(env, args[0], &t)) { napi_throw_error(env, nullptr, "setTitle: string expected"); return nullptr; } tiny_status st = tinyWebWindowSetTitle(w->win, t.c_str()); if (st != TINY_OK) return ThrowStatus(env, st, "setTitle"); return nullptr; }
VIEW_METHOD(WinHandle) { GET_WIN("handle"); napi_value big; if (napi_create_bigint_uint64(env, (uint64_t)(uintptr_t)tinyWebWindowGetHandle(w->win), &big) != napi_ok) return Int(env, (int)(intptr_t)tinyWebWindowGetHandle(w->win)); return big; }
VIEW_METHOD(WinClose) {
  GET_WIN("close");
  if (!w->win) return nullptr;
  tiny_status st = tinyWebWindowDestroy(w->win);
  w->win = nullptr;
  /* the window owned the kernel view: the borrowed View object is dead now */
  napi_value vobj;
  View* bv = nullptr;
  if (napi_get_reference_value(env, w->view_ref, &vobj) == napi_ok && vobj && napi_unwrap(env, vobj, reinterpret_cast<void**>(&bv)) == napi_ok && bv)
    bv->view = nullptr;
  if (st != TINY_OK) return ThrowStatus(env, st, "close");
  return nullptr;
}
VIEW_METHOD(WinGetView) { GET_WIN("view"); napi_value obj; NAPI_CALL(env, napi_get_reference_value(env, w->view_ref, &obj)); return obj; }

/* ------------------------------------------------------------- module level */

napi_value MethodVersion(napi_env env, napi_callback_info info) {
  int major = 0, minor = 0, patch = 0;
  const char* tag = "";
  tinyGetVersion(&major, &minor, &patch, &tag);
  napi_value obj;
  NAPI_CALL(env, napi_create_object(env, &obj));
  napi_set_named_property(env, obj, "major", Int(env, major));
  napi_set_named_property(env, obj, "minor", Int(env, minor));
  napi_set_named_property(env, obj, "patch", Int(env, patch));
  napi_set_named_property(env, obj, "tag", Str(env, tag));
  napi_set_named_property(env, obj, "nodeApi", Int(env, NAPI_VERSION));
  return obj;
}

/* kernel log -> stderr ("tiny: message (file:line)") */
void LogToStderr(void*, TinyLogLevel level, const char* msg, const char* file, int line) {
  static const char* const names[] = {"debug", "info", "warn", "error"};
  fprintf(stderr, "tiny %s: %s (%s:%d)\n", names[level & 3], msg, file ? file : "?", line);
  fflush(stderr);
}

napi_value MethodInit(napi_env env, napi_callback_info info) {
  ARGS(1);
  TinyConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.struct_size = sizeof(TinyConfig);
  cfg.log_level = TINY_LOG_WARN;
  cfg.headless = 0;
  std::string data_dir, locale, languages, ua, proxy;
  napi_value opts = argc ? args[0] : nullptr, val;
  napi_valuetype t;
  if (opts) {
    if (napi_get_named_property(env, opts, "log", &val) == napi_ok) {
      napi_typeof(env, val, &t);
      if (t == napi_boolean) {
        bool on = false;
        napi_get_value_bool(env, val, &on);
        if (on) { cfg.log_fn = &LogToStderr; cfg.log_level = TINY_LOG_INFO; }
      } else if (t == napi_string) {
        std::string level;
        GetUtf8(env, val, &level);
        cfg.log_fn = &LogToStderr;
        cfg.log_level = level == "debug" ? TINY_LOG_DEBUG : level == "error" ? TINY_LOG_ERROR : level == "warn" ? TINY_LOG_WARN : TINY_LOG_INFO;
      } else if (t == napi_number) {
        int level = 0;
        GetInt(env, val, &level);
        cfg.log_fn = &LogToStderr;
        cfg.log_level = static_cast<TinyLogLevel>(level < 0 ? 0 : level > 3 ? 3 : level);
      }
    }
    if (napi_get_named_property(env, opts, "dataDir", &val) == napi_ok) { napi_typeof(env, val, &t); if (t == napi_string) { GetUtf8(env, val, &data_dir); cfg.data_dir = data_dir.c_str(); } }
    if (napi_get_named_property(env, opts, "locale", &val) == napi_ok) { napi_typeof(env, val, &t); if (t == napi_string) { GetUtf8(env, val, &locale); cfg.locale = locale.c_str(); } }
    if (napi_get_named_property(env, opts, "acceptLanguages", &val) == napi_ok) { napi_typeof(env, val, &t); if (t == napi_string) { GetUtf8(env, val, &languages); cfg.accept_languages = languages.c_str(); } }
    if (napi_get_named_property(env, opts, "userAgent", &val) == napi_ok) { napi_typeof(env, val, &t); if (t == napi_string) { GetUtf8(env, val, &ua); cfg.user_agent = ua.c_str(); } }
    if (napi_get_named_property(env, opts, "proxy", &val) == napi_ok) { napi_typeof(env, val, &t); if (t == napi_string) { GetUtf8(env, val, &proxy); cfg.proxy = proxy.c_str(); } else if (t == napi_null) cfg.proxy = nullptr; }
    if (napi_get_named_property(env, opts, "deviceScaleFactor", &val) == napi_ok) { napi_typeof(env, val, &t); if (t == napi_number) napi_get_value_double(env, val, &cfg.device_scale_factor); }
    if (napi_get_named_property(env, opts, "remoteDebuggingPort", &val) == napi_ok) { napi_typeof(env, val, &t); if (t == napi_number) GetInt(env, val, &cfg.remote_debugging_port); }
    if (napi_get_named_property(env, opts, "headless", &val) == napi_ok) { bool h = false; napi_typeof(env, val, &t); if (t == napi_boolean && napi_get_value_bool(env, val, &h) == napi_ok && h) cfg.headless = 1; }
  }
  tiny_status st = tinyInitialize(&cfg);
  if (st != TINY_OK) return ThrowStatus(env, st, "init");
  return Bool(env, true);
}

napi_value MethodShutdown(napi_env env, napi_callback_info info) {
  tiny_status st = tinyShutdown();
  if (st != TINY_OK) return ThrowStatus(env, st, "shutdown");
  return Bool(env, true);
}

napi_value MethodPump(napi_env env, napi_callback_info info) {
  tiny_status st = tinyWebWindowPumpOnce();
  if (st != TINY_OK) return ThrowStatus(env, st, "pump");
  return Bool(env, true);
}

napi_value MethodRemoteAddress(napi_env env, napi_callback_info info) {
  char* addr = nullptr;
  tiny_status st = tinyGetRemoteDebuggingAddress(&addr);
  if (st != TINY_OK) { napi_value null; napi_get_null(env, &null); return null; }
  napi_value out = Str(env, addr ? addr : "");
  tinyFreeString(addr);
  return out;
}

napi_value MethodStat(napi_env env, napi_callback_info info) {
  ARGS(1);
  int id = 0;
  GetInt(env, args[0], &id);
  long long value = 0;
  tiny_status st = tinyGetStat(id, &value);
  if (st != TINY_OK) return ThrowStatus(env, st, "stat");
  napi_value big;
  napi_create_bigint_int64(env, value, &big);
  return big;
}

void FinalizeModule(void*) {
  if (g_view_ctor) {
    /* the ctor reference is per-env; the env is gone when this runs */
    g_view_ctor = nullptr;
  }
}

}  // namespace

NAPI_MODULE_INIT() {
  napi_property_attributes attrs = napi_default_method;
  const napi_property_descriptor view_props[] = {
      {"setHandler", nullptr, SetHandler, nullptr, nullptr, nullptr, attrs, nullptr},
      {"loadURL", nullptr, LoadURL, nullptr, nullptr, nullptr, attrs, nullptr},
      {"loadHTML", nullptr, LoadHTML, nullptr, nullptr, nullptr, attrs, nullptr},
      {"stop", nullptr, Stop, nullptr, nullptr, nullptr, attrs, nullptr},
      {"reload", nullptr, Reload, nullptr, nullptr, nullptr, attrs, nullptr},
      {"resize", nullptr, Resize, nullptr, nullptr, nullptr, attrs, nullptr},
      {"tick", nullptr, Tick, nullptr, nullptr, nullptr, attrs, nullptr},
      {"paint", nullptr, Paint, nullptr, nullptr, nullptr, attrs, nullptr},
      {"eval", nullptr, Eval, nullptr, nullptr, nullptr, attrs, nullptr},
      {"bind", nullptr, Bind, nullptr, nullptr, nullptr, attrs, nullptr},
      {"mouse", nullptr, Mouse, nullptr, nullptr, nullptr, attrs, nullptr},
      {"mouseLeave", nullptr, MouseLeave, nullptr, nullptr, nullptr, attrs, nullptr},
      {"wheel", nullptr, Wheel, nullptr, nullptr, nullptr, attrs, nullptr},
      {"keyRaw", nullptr, KeyRaw, nullptr, nullptr, nullptr, attrs, nullptr},
      {"char", nullptr, Char, nullptr, nullptr, nullptr, attrs, nullptr},
      {"key", nullptr, Key, nullptr, nullptr, nullptr, attrs, nullptr},
      {"focus", nullptr, Focus, nullptr, nullptr, nullptr, attrs, nullptr},
      {"imeSetComposition", nullptr, ImeSetComposition, nullptr, nullptr, nullptr, attrs, nullptr},
      {"imeCommit", nullptr, ImeCommit, nullptr, nullptr, nullptr, attrs, nullptr},
      {"imeCancel", nullptr, ImeCancel, nullptr, nullptr, nullptr, attrs, nullptr},
      {"imeIsComposing", nullptr, ImeIsComposing, nullptr, nullptr, nullptr, attrs, nullptr},
      {"textInputType", nullptr, TextInputType, nullptr, nullptr, nullptr, attrs, nullptr},
      {"tooltip", nullptr, Tooltip, nullptr, nullptr, nullptr, attrs, nullptr},
      {"executeCommand", nullptr, ExecuteCommand, nullptr, nullptr, nullptr, attrs, nullptr},
      {"contextMenuAction", nullptr, ContextMenuAction, nullptr, nullptr, nullptr, attrs, nullptr},
      {"devtoolsAttach", nullptr, DevtoolsAttach, nullptr, nullptr, nullptr, attrs, nullptr},
      {"devtoolsSend", nullptr, DevtoolsSend, nullptr, nullptr, nullptr, attrs, nullptr},
      {"devtoolsDetach", nullptr, DevtoolsDetach, nullptr, nullptr, nullptr, attrs, nullptr},
      {"openDevTools", nullptr, OpenDevTools, nullptr, nullptr, nullptr, attrs, nullptr},
      {"remoteDebuggingUrl", nullptr, RemoteDebuggingUrl, nullptr, nullptr, nullptr, attrs, nullptr},
      {"deviceScaleFactor", nullptr, GetScale, nullptr, nullptr, nullptr, attrs, nullptr},
      {"size", nullptr, GetSize, nullptr, nullptr, nullptr, attrs, nullptr},
      {"close", nullptr, Close, nullptr, nullptr, nullptr, attrs, nullptr},
  };
  napi_value view_ctor;
  NAPI_CALL(env, napi_define_class(env, "View", NAPI_AUTO_LENGTH, ViewCtor, nullptr,
                                   sizeof(view_props) / sizeof(view_props[0]), view_props, &view_ctor));
  NAPI_CALL(env, napi_create_reference(env, view_ctor, 1, &g_view_ctor));
  const napi_property_descriptor win_props[] = {
      {"show", nullptr, WinShow, nullptr, nullptr, nullptr, attrs, nullptr},
      {"move", nullptr, WinMove, nullptr, nullptr, nullptr, attrs, nullptr},
      {"setTitle", nullptr, WinTitle, nullptr, nullptr, nullptr, attrs, nullptr},
      {"handle", nullptr, WinHandle, nullptr, nullptr, nullptr, attrs, nullptr},
      {"view", nullptr, WinGetView, nullptr, nullptr, nullptr, attrs, nullptr},
      {"close", nullptr, WinClose, nullptr, nullptr, nullptr, attrs, nullptr},
  };
  napi_value win_ctor;
  NAPI_CALL(env, napi_define_class(env, "Window", NAPI_AUTO_LENGTH, WindowCtor, nullptr,
                                   sizeof(win_props) / sizeof(win_props[0]), win_props, &win_ctor));
  ExportFn(env, exports, "version", MethodVersion);
  ExportFn(env, exports, "init", MethodInit);
  ExportFn(env, exports, "shutdown", MethodShutdown);
  ExportFn(env, exports, "pump", MethodPump);
  ExportFn(env, exports, "remoteDebuggingAddress", MethodRemoteAddress);
  ExportFn(env, exports, "stat", MethodStat);
  NAPI_CALL(env, napi_set_named_property(env, exports, "View", view_ctor));
  NAPI_CALL(env, napi_set_named_property(env, exports, "Window", win_ctor));
  NAPI_CALL(env, napi_set_named_property(env, exports, "handlers", Str(env,
      "console loading title url tooltip loadError close imeCaret contextMenu "
      "alert confirm prompt fileChooser createView cursor cdp closing")));
  return exports;
}

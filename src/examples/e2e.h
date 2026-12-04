/* tiny_e2e - end-to-end test harness for the tiny kernel.
 *
 * The harness drives the kernel through its public C API only (what an
 * embedder has) and asserts on what pages actually compute: DOM geometry,
 * computed styles, pixels, events, callbacks, CDP traffic. No screenshots
 * to eyeball - every check is a comparison.
 *
 * Layout: e2e.h (framework) + e2e_core.cc / e2e_web.cc / e2e_devtools.cc
 * (tests) + e2e_main.cc. Run: tiny_e2e [--only a,b] [--server URL]
 */

#ifndef TINY_E2E_H_
#define TINY_E2E_H_

#include <windows.h>
#include <mmsystem.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <time.h>

#include "tiny.h"

/* ---- reporting ---- */
extern int g_pass;
extern int g_fail;
extern std::string g_current;
void Pass(const char* what);
void Fail(const char* file, int line, const std::string& what);
#define CHECK(cond, what) \
  do { \
    if (cond) { \
      Pass(what); \
    } else { \
      Fail(__FILE__, __LINE__, std::string(what) + "  [cond false]"); \
    } \
  } while (0)
#define CHECK_EQ(a, b) \
  do { \
    const std::string _a = E2E::ToStr(a), _b = E2E::ToStr(b); \
    if (_a == _b) { \
      Pass((_b + " == " + _a).c_str()); \
    } else { \
      Fail(__FILE__, __LINE__, "expected " + _b + ", got " + _a); \
    } \
  } while (0)
#define CHECK_NEAR(a, b, tol) \
  do { \
    const double _a = (a), _b = (b), _t = (tol); \
    if (_a >= _b - _t && _a <= _b + _t) { \
      Pass(E2E::ToStr(_b).c_str()); \
    } else { \
      Fail(__FILE__, __LINE__, "expected ~" + E2E::ToStr(_b) + ", got " + E2E::ToStr(_a)); \
    } \
  } while (0)

struct TestCase {
  const char* name;
  void (*fn)();
};
std::vector<TestCase>& Tests();
#define E2E_TEST(test_name) \
  static void test_name(); \
  static struct Register##test_name { \
    Register##test_name() { \
      TestCase t; \
      t.name = #test_name; \
      t.fn = &test_name; \
      Tests().push_back(t); \
    } \
  } g_register##test_name; \
  static void test_name()

/* ---- a debuggable view under test ---- */
struct ConsoleLine {
  int level;
  std::string msg, source;
  int line;
};
struct View {
  TinyWebView* view;
  TinyWebViewDelegate dg;
  int width, height;
  double scale;
  std::vector<unsigned char> pixels;
  /* captured callbacks */
  std::string title, url;
  int load_state, progress;
  bool got_loading, got_done;
  std::vector<ConsoleLine> console;
  std::string tooltip;
  std::vector<int> cursors;
  std::string alert_msg;
  int confirm_answer;
  std::string confirm_msg;
  int prompt_answer;
  std::string prompt_msg, prompt_value;
  int menu_calls, menu_handled;
  std::string menu_link;
  std::vector<TinyContextMenuItem> menu_items;
  int chooser_calls, chooser_multiple, chooser_count;
  std::string chooser_accept, chooser_paths;
  int create_view_calls;
  std::string error_url, error_desc;
  int error_provisional;
  int close_calls;
  std::vector<View*> children;
  View* parent;
  bool dead;
  bool deny_create;   /* refuse window.open (the host denies popups) */

  /* create_view = false: a wrapper around a view owned elsewhere (the
   * DevTools front-end): no view is created or destroyed */
  View(int w, int h, double s, View* creator, bool create_view = true);
  ~View();
};

extern std::string g_data_dir;  /* TinyConfig.data_dir used by the harness */

namespace E2E {

inline std::string ToStr(const std::string& s) { return s; }
inline std::string ToStr(const char* s) { return s ? s : "(null)"; }
inline std::string ToStr(int v) { char b[32]; _snprintf(b, sizeof(b), "%d", v); return b; }
inline std::string ToStr(unsigned v) { return ToStr(static_cast<int>(v)); }
inline std::string ToStr(double v) { char b[32]; _snprintf(b, sizeof(b), "%g", v); return b; }
inline std::string ToStr(bool v) { return v ? "true" : "false"; }

/* every live view (for the pump) */
std::vector<View*>& AllViews();
/* pump every live view for |ms| (ticks + window messages) */
void Pump(int ms);
/* pump until the predicate (a JS expression) is true or the timeout hits */
bool WaitJs(View* v, const char* js, int timeout_ms = 5000);
bool WaitLoaded(View* v, int timeout_ms = 8000);
/* evaluate and return the result as a string ("" + a recorded failure on error) */
std::string Js(View* v, const char* src);
std::string Js(View* v, const std::string& src);
bool JsBool(View* v, const char* src);
double JsNum(View* v, const char* src);
/* load html at an origin; waits for the load event */
bool Load(View* v, const std::string& html, const char* origin = "http://e2e.local/page.html");
bool LoadURL(View* v, const char* url);
/* reload and wait for the new document's load to be done */
bool Reload(View* v, int timeout_ms = 8000);
/* paint into v->pixels */
void Paint(View* v);
unsigned Pixel(View* v, int css_x, int css_y);              /* 0xAARRGGBB */
int NonWhite(View* v, int x, int y, int w, int h);            /* count of non-white px */
int Dark(View* v, int x, int y, int w, int h);                /* count of dark px */
/* layout rect helpers (CSS px) */
int Num(const std::string& json, const char* key);
std::string RectJs(const char* selector);
/* CSS px rect / computed style / page loader shared by the test files */
struct R {
  int x, y, w, h;
};
inline bool GetRect(View* v, const char* selector, R* out) {
  const std::string j = Js(v, RectJs(selector));
  if (j.empty() || j == "null") return false;
  out->x = Num(j, "x");
  out->y = Num(j, "y");
  out->w = Num(j, "w");
  out->h = Num(j, "h");
  return true;
}
inline std::string Cs(View* v, const char* selector, const char* prop) {
  return Js(v, std::string("(function(){var e=document.querySelector('") + selector +
                          "');return e?getComputedStyle(e)['" + prop + "']:'(missing)';})()");
}
inline bool SetHtml(View* v, const char* body, const char* css = "") {
  const std::string html = std::string("<!DOCTYPE html><html><head><meta charset=utf-8><style>") +
                           css + "</style></head><body style='margin:0'>" + body + "</body></html>";
  return Load(v, html);
}
/* input: CSS px coordinates; device px = css * scale */
void Mouse(View* v, int type, int css_x, int css_y, int button = TINY_BUTTON_LEFT,
           unsigned mods = 0);
void Click(View* v, int x, int y);
void RightClick(View* v, int x, int y);
void Move(View* v, int x, int y);
void Wheel(View* v, double dx, double dy, int x = 10, int y = 10);
void KeyRaw(View* v, int type, unsigned vk, unsigned mods = 0);
/* one typed character: RawKeyDown + Char + KeyUp (VK derived from the char) */
void TypeChar(View* v, const char* utf8_char, unsigned mods = 0);
void TypeText(View* v, const char* utf8_text);
void Press(View* v, unsigned vk, unsigned mods = 0);  /* no char event */
void Focus(View* v, bool on = true);
std::string ClipGet();
void ClipSet(const std::string& utf8);
extern const char* kServer;

}  // namespace E2E

using namespace E2E;

#endif  /* TINY_E2E_H_ */
